#include "amp/link/PeerLink.h"

#include "amp/L3/ChannelSessionAccess.h"
#include "amp/link/CodedFailure.h"
#include "amp/L3/Types.h"
#include "amp/link/AmpAdpCarrier.h"
#include "amp/link/Types.h"
#include "amp/L2/SessionControl.h"

#include <algorithm>
#include <functional>
#include <limits>

namespace pp::amp {

namespace {
/** Cap on lane_backlog_: frames the CarrierLane delivered before the mux exists to drain them. */
constexpr size_t kMaxLaneBacklogFrames = 256;

/** A carrier's packet space: the first carrier's (Shared) or a tier carrier's. */
adp::PacketSpace CarrierSpace(const TrafficTier tier, const bool reliable) {
  switch (tier) {
    case TrafficTier::Immediate:
      return reliable ? adp::PacketSpace::CarrierReliableTier1 : adp::PacketSpace::CarrierBestEffortTier1;
    case TrafficTier::Leftover:
      return reliable ? adp::PacketSpace::CarrierReliableTier3 : adp::PacketSpace::CarrierBestEffortTier3;
    case TrafficTier::Shared:
      break;
  }
  return reliable ? adp::PacketSpace::CarrierReliable : adp::PacketSpace::CarrierBestEffort;
}

/** The outer class a tier carrier's own frames (Join, lane acks) go as. */
TrafficClass TierCarrierClass(const TrafficTier tier) {
  return tier == TrafficTier::Immediate ? TrafficClass::Control : TrafficClass::Background;
}
} // namespace

PeerLink::Failure PeerLink::WrapConnectionFailure(const adp::Connection::Failure& child) {
  switch (child.GetCode()) {
    case adp::Connection::Err::Closed:
    case adp::Connection::Err::WindowFull:
      return Failure::Of(Err::TransportUnavailable,
                         detail::AppendFrom("amp link: transport unavailable", "adp", child.message));
    case adp::Connection::Err::PayloadTooLarge:
    case adp::Connection::Err::SeqWrap:
    case adp::Connection::Err::WireError:
    default:
      return Failure::Of(Err::TransportFailed, detail::AppendFrom("amp link: transport failed", "adp", child.message));
  }
}

PeerLink::PeerLink(std::string peer_key, std::string remote_peer_id, const bool outbound,
                   std::shared_ptr<adp::Connection> connection, MshIdentity local_identity, PeerLinkHostPorts host)
    : peer_key_(std::move(peer_key)),
      remote_peer_id_(std::move(remote_peer_id)),
      outbound_(outbound),
      connection_(std::move(connection)),
      identity_(std::move(local_identity)),
      host_(std::move(host)) {
  connection_->OnMessage([this](const adp::Message& message) {
    if (message.sealed) {
      DeliverFrame(message.payload);
      return;
    }
    HandleAdpPayload(message.payload);
  });
  connection_->OnReliableAcked([this]() {
    if (mux_) {
      mux_->OnTransportCredit(); // queued frames go at once, not at the next housekeeping walk
    }
  });
  // A Connected link whose connection closed is gone at once, not at the next housekeeping walk: a dial in between
  // would take the dead link ("send on closed connection") instead of a new one. A handshake's close is a refusal
  // its dialer hears through the sweep.
  connection_->OnClosed([this]() {
    if (phase_ == PeerLinkPhase::Connected && host_.schedule_drop_closed) {
      host_.schedule_drop_closed(Handle());
    }
  });
}

PeerLink::PeerLink(std::string peer_key, std::string remote_peer_id, const bool outbound,
                   std::shared_ptr<ChannelSession> carrier, MshIdentity local_identity, PeerLinkHostPorts host)
    : peer_key_(std::move(peer_key)),
      remote_peer_id_(std::move(remote_peer_id)),
      outbound_(outbound),
      carrier_(std::move(carrier)),
      lane_(std::make_unique<CarrierLane>()),
      identity_(std::move(local_identity)),
      host_(std::move(host)) {
  AttachCarrierFrameHandler();
}

PeerLink::~PeerLink() {
  // Drop the Connection message thunk before releasing shared_ptr — Endpoint may still
  // hold the Connection briefly after Unregister; a late Pump must not call into `this`.
  if (connection_) {
    connection_->OnMessage({});
    connection_->OnReliableAcked({});
    connection_->OnClosed({});
  }
  // Carrier is Bound to an outer Mux ([A024]). Orphan without touching mux_ — map destroy
  // order may have already freed that Mux (Windows SEH / SIGFPE on dead unordered_map).
  if (carrier_) {
    ChannelSessionAccess::OrphanFromMux(*carrier_);
    carrier_.reset();
  }
  for (auto& tier : tier_carriers_) {
    if (tier.session) {
      ChannelSessionAccess::OrphanFromMux(*tier.session);
      tier.session.reset();
    }
  }
}

void PeerLink::AttachCarrierFrameHandler() {
  if (!carrier_) {
    return;
  }
  carrier_->SetFrameHandler([this](Roe<std::vector<uint8_t>> frame) {
    if (!frame) {
      FailAssociationMessage(frame.error(), Err::CarrierClosed);
      return false;
    }
    HandleCarrierFrame(*frame);
    return true;
  });
  carrier_->SetClosedCallback([this](const ChannelEnd& end) {
    if (phase_ == PeerLinkPhase::Connected) {
      phase_ = PeerLinkPhase::Backoff;
      return;
    }
    FailAssociation(Failure::Of(Err::CarrierClosed, end.text[0] ? end.text : "amp carrier closed"));
  });
}

void PeerLink::StartHandshakeCommon(const MshAdpHandshake::Role role, CompleteCb on_established) {
  establish_cb_ = std::move(on_established);
  phase_ = PeerLinkPhase::Handshaking;
  handshake_started_ms_ = host_.now_ms ? host_.now_ms() : 0;
  handshake_ = std::make_unique<MshAdpHandshake>(
      role, identity_,
      [this](std::vector<uint8_t> payload) {
        if (IsCarrierBacked()) {
          if (outbound_) {
            carrier_msh_resend_interval_ms_ = kCarrierHandshakeResendMs;
            carrier_msh_resend_at_ms_ = NowMs() + carrier_msh_resend_interval_ms_;
          }
          auto sent = SendCarrierHandshakeWire(std::move(payload));
          if (!sent) {
            return Roe<void>(Error(sent.error().message));
          }
          return Roe<void>();
        }
        auto sent = SendAdpLink(std::move(payload), adp::QosClass::Reliable);
        if (!sent) {
          return Roe<void>(Error(sent.error().message));
        }
        return Roe<void>();
      },
      [this](Roe<MshAdpEstablished> established) { OnHandshakeComplete(std::move(established)); }, IsCarrierBacked());
}

void PeerLink::StartOutboundHandshake(CompleteCb on_established) {
  StartHandshakeCommon(MshAdpHandshake::Role::Initiator, std::move(on_established));
  if (auto started = handshake_->Start(); !started) {
    // MshAdpHandshake::Fail may already have invoked on_complete_ → FailAssociation.
    if (establish_cb_) {
      FailAssociationMessage(started.error(), Err::HandshakeFailed);
    }
  }
}

void PeerLink::StartInboundHandshake(CompleteCb on_established) {
  StartHandshakeCommon(MshAdpHandshake::Role::Responder, std::move(on_established));
}

void PeerLink::HandleCarrierFrame(const std::span<const uint8_t> payload) {
  auto lane_kind = AmpAdpCarrier::DecodeKind(payload);
  if (lane_kind && (*lane_kind == AmpAdpPayloadKind::LaneData || *lane_kind == AmpAdpPayloadKind::LaneAck)) {
    if (lane_) {
      HandleLaneFrame(*lane_, carrier_.get(), *lane_kind, payload);
    }
    return;
  }
  if (phase_ == PeerLinkPhase::Connected && mux_) {
    auto kind = AmpAdpCarrier::DecodeKind(payload);
    if (kind && *kind == AmpAdpPayloadKind::Msh) {
      // The initiator resent its Finished: ours was lost.
      if (const auto msh = AmpAdpCarrier::DecodeMshType(payload); msh && *msh == MshMessageType::Finished) {
        for (const auto& piece : carrier_final_msh_) {
          (void)SendCarrierHandshakeWire(piece);
        }
      }
      return;
    }
    if (!kind || !AmpAdpCarrier::IsSealedKind(*kind)) {
      return;
    }
    DeliverSealedCarrierWire(payload);
    return;
  }
  if (!handshake_) {
    return;
  }
  auto kind = AmpAdpCarrier::DecodeKind(payload);
  if (kind && *kind == AmpAdpPayloadKind::MshChunk) {
    HandleCarrierMshChunk(payload); // a message too large for one frame, in pieces
    return;
  }
  if (!kind || *kind != AmpAdpPayloadKind::Msh) {
    return;
  }
  auto msh_type = AmpAdpCarrier::DecodeMshType(payload);
  if (!msh_type) {
    return;
  }
  auto body = AmpAdpCarrier::DecodeMshBody(payload);
  if (!body) {
    return;
  }
  (void)handshake_->HandleMsh(*msh_type, *body);
}

void PeerLink::HandleCarrierMshChunk(const std::span<const uint8_t> payload) {
  auto chunk = AmpAdpCarrier::DecodeMshChunk(payload);
  if (!chunk) {
    return;
  }
  const auto [type, index, count, piece] = *chunk;
  // Pieces of another message than the one assembling: that one was superseded (the peer moved on, or a resend
  // of the one before came late). Start again; never fail the handshake on a lossy carrier's leftovers.
  if (msh_chunk_count_ != 0 && (type != msh_chunk_type_ || count != msh_chunk_count_)) {
    msh_chunk_count_ = 0;
    msh_chunk_parts_.clear();
    msh_chunk_bytes_ = 0;
  }
  auto assembled = PushMshChunk(type, index, count, piece);
  if (!assembled || !assembled->has_value()) {
    return;
  }
  auto msh_type = AmpAdpCarrier::DecodeMshType(assembled->value());
  auto body = AmpAdpCarrier::DecodeMshBody(assembled->value());
  if (msh_type && body) {
    (void)handshake_->HandleMsh(*msh_type, *body);
  }
}

void PeerLink::HandleAdpPayload(const std::span<const uint8_t> payload) {
  // Plain (HMAC'd) payloads are the handshake's: once Connected, data comes sealed (DeliverFrame).
  if (phase_ == PeerLinkPhase::Connected && mux_) {
    return;
  }

  if (!handshake_) {
    return;
  }
  auto kind = AmpAdpCarrier::DecodeKind(payload);
  if (!kind) {
    return;
  }
  if (*kind == AmpAdpPayloadKind::MshChunk) {
    auto chunk = AmpAdpCarrier::DecodeMshChunk(payload);
    if (!chunk) {
      return;
    }
    auto assembled = PushMshChunk(std::get<0>(*chunk), std::get<1>(*chunk), std::get<2>(*chunk), std::get<3>(*chunk));
    if (!assembled) {
      peers_word_ = DialAnswerKind::HandshakeMessage; // its pieces do not make a message
      FailAssociationMessage(assembled.error(), Err::HandshakeFailed);
      return;
    }
    if (!assembled->has_value()) {
      return;
    }
    auto msh_type = AmpAdpCarrier::DecodeMshType(assembled->value());
    if (!msh_type) {
      return;
    }
    auto body = AmpAdpCarrier::DecodeMshBody(assembled->value());
    if (!body) {
      return;
    }
    (void)handshake_->HandleMsh(*msh_type, *body);
    return;
  }
  if (*kind != AmpAdpPayloadKind::Msh) {
    return;
  }
  auto msh_type = AmpAdpCarrier::DecodeMshType(payload);
  if (!msh_type) {
    return;
  }
  auto body = AmpAdpCarrier::DecodeMshBody(payload);
  if (!body) {
    return;
  }
  (void)handshake_->HandleMsh(*msh_type, *body);
}

void PeerLink::HandleLaneFrame(CarrierLane& lane, ChannelSession* via, const AmpAdpPayloadKind kind,
                               const std::span<const uint8_t> payload) {
  if (kind == AmpAdpPayloadKind::LaneAck) {
    if (auto ack = AmpAdpCarrier::DecodeLaneAck(payload)) {
      lane.OnAck(*ack, NowMs());
      if (mux_) {
        mux_->OnTransportCredit(); // the lane's window moved
      }
    }
    return;
  }
  auto data = AmpAdpCarrier::DecodeLaneData(payload);
  if (!data) {
    return;
  }
  // Taken in while still handshaking too: the peer may finish first and send at once. The ack
  // goes back either way so its sender does not wait out an RTO.
  auto received = lane.OnData(data->first, data->second);
  (void)SendCarrierWireOn(via, AmpAdpCarrier::EncodeLaneAck(received.ack)); // on the carrier it came on, for its lane
  for (auto& inner : received.deliver) {
    // Bounded independent of the mux existing yet: the peer may still be handshaking, and
    // nothing drains this backlog before Connected (FlushLaneBacklog no-ops until then).
    if (lane_backlog_.size() >= kMaxLaneBacklogFrames) {
      break;
    }
    lane_backlog_.push_back(std::move(inner));
  }
  FlushLaneBacklog();
}

void PeerLink::FlushLaneBacklog() {
  if (phase_ != PeerLinkPhase::Connected || !mux_) {
    return;
  }
  auto backlog = std::move(lane_backlog_);
  lane_backlog_.clear();
  for (const auto& inner : backlog) {
    DeliverSealedCarrierWire(inner);
  }
}

void PeerLink::DeliverSealedCarrierWire(const std::span<const uint8_t> wire) {
  if (!session_) {
    return;
  }
  auto header = AmpAdpCarrier::DecodeSealedHeader(wire);
  if (!header) {
    return;
  }
  // The spaces of the carrier that numbered it (a tier carrier's frames may come through the first once it ended).
  TierSpaces* tier = header->tier == TrafficTier::Shared ? nullptr : &tier_spaces_[TierSlot(header->tier)];
  auto& window =
      tier ? (header->reliable ? tier->rx_rel : tier->rx_be) : (header->reliable ? carrier_rx_rel_ : carrier_rx_be_);
  if (window.Classify(header->number) != adp::ReplayWindow::Verdict::Fresh) {
    return; // a replay (or a lane resend we already took)
  }
  const auto space = CarrierSpace(header->tier, header->reliable);
  auto opened = session_->OpenPacket(space, header->number, wire.first(kCarrierSealedHeaderBytes),
                                     wire.subspan(kCarrierSealedHeaderBytes), NowMs());
  if (!opened) {
    return;
  }
  // Recorded only once it opened: a forged number must not shut out the real packet.
  (void)window.Accept(header->number);
  carrier_final_msh_.clear(); // the initiator has our Finished
  DeliverFrame(*opened);
}

void PeerLink::DeliverFrame(const std::span<const uint8_t> frame) {
  if (phase_ != PeerLinkPhase::Connected || !mux_) {
    return;
  }
  (void)mux_->OnFrameInbound(frame);
}

size_t PeerLink::CarrierMaxFrameBytes() const {
  // An inner packet must ride one DATA frame of the outer link whole (the hop's bridge forwards it as it is): a
  // frame larger than this would be fragmented twice, once by each mux.
  const size_t outer = carrier_ && ChannelSessionAccess::Mux(*carrier_)
                           ? ChannelSessionAccess::Mux(*carrier_)->MaxFrameBytes()
                           : ChannelMux::kDirectMaxFrameBytes;
  const size_t wrapping =
      kChannelHeaderBytes + kCarrierLaneHeaderBytes + kCarrierSealedHeaderBytes + adp::kPacketTagBytes;
  return outer > wrapping ? outer - wrapping : 0; // 0: no budget (SetMaxFrameBytes refuses it)
}

Roe<std::vector<uint8_t>> PeerLink::SealCarrierFrame(const adp::QosClass qos, const std::span<const uint8_t> frame,
                                                     const TrafficTier spaces) {
  if (!session_) {
    return Error("amp link: no session to seal with");
  }
  const bool reliable = qos == adp::QosClass::Reliable;
  TierSpaces* tier = spaces == TrafficTier::Shared ? nullptr : &tier_spaces_[TierSlot(spaces)];
  uint32_t& counter = tier ? (reliable ? tier->tx_rel : tier->tx_be) : (reliable ? carrier_tx_rel_ : carrier_tx_be_);
  if (counter == 0xffffffffu) {
    return Error("amp link: carrier packet numbers ran out");
  }
  const uint32_t number = ++counter;
  const auto header = AmpAdpCarrier::EncodeSealedHeader(reliable, number, spaces);
  std::vector<uint8_t> out;
  out.reserve(header.size() + frame.size() + adp::kPacketTagBytes);
  out.assign(header.begin(), header.end());
  const auto space = CarrierSpace(spaces, reliable);
  if (auto sealed = session_->SealPacket(space, number, header, frame, out); !sealed) {
    return sealed.error();
  }
  return out;
}

void PeerLink::TickCarrierHandshake(const int64_t now_ms) {
  if (!IsCarrierBacked() || !outbound_ || phase_ != PeerLinkPhase::Handshaking || !handshake_ ||
      carrier_msh_resend_at_ms_ == 0 || now_ms < carrier_msh_resend_at_ms_) {
    return;
  }
  carrier_msh_resend_interval_ms_ = std::min(carrier_msh_resend_interval_ms_ * 2, kCarrierHandshakeResendMaxMs);
  carrier_msh_resend_at_ms_ = now_ms + carrier_msh_resend_interval_ms_;
  if (auto chunks = handshake_->LastChunks()) {
    for (auto& chunk : *chunks) {
      (void)SendCarrierHandshakeWire(std::move(chunk));
    }
  }
}

std::optional<int64_t> PeerLink::CarrierResendDueMs() const {
  std::optional<int64_t> due;
  if (IsCarrierBacked() && outbound_ && phase_ == PeerLinkPhase::Handshaking && handshake_ &&
      carrier_msh_resend_at_ms_ != 0) {
    due = carrier_msh_resend_at_ms_;
  }
  if (lane_ && phase_ == PeerLinkPhase::Connected) {
    const auto earlier = [&due](const std::optional<int64_t> at) {
      if (at && (!due || *at < *due)) {
        due = at;
      }
    };
    earlier(lane_->NextResendMs());
    for (const auto& tier : tier_carriers_) {
      if (tier.session) {
        earlier(tier.lane->NextResendMs());
        if (tier.join_at_ms != 0) {
          earlier(tier.join_at_ms);
        }
      }
    }
  }
  return due;
}

void PeerLink::TickCarrierLane(const int64_t now_ms) {
  if (!lane_ || phase_ != PeerLinkPhase::Connected) {
    return;
  }
  for (auto& wire : lane_->DueResends(now_ms)) {
    (void)SendCarrierWire(std::move(wire));
  }
  for (size_t slot = 0; slot < tier_carriers_.size(); ++slot) {
    auto& tier = tier_carriers_[slot];
    if (!tier.session) {
      continue;
    }
    // A tier carrier that ended unheard (its outer mux went) or whose lane gave up: its tier goes back to the first.
    if (tier.session->IsClosed() || tier.lane->Failed() ||
        (!tier.joined && tier.join_at_ms != 0 && now_ms >= tier.join_at_ms &&
         tier.join_attempts >= kTierCarrierJoinAttempts)) {
      DetachTierCarrier(slot);
      continue;
    }
    for (auto& wire : tier.lane->DueResends(now_ms)) {
      (void)SendCarrierWireOn(tier.session.get(), std::move(wire));
    }
    if (!tier.joined && tier.join_at_ms != 0 && now_ms >= tier.join_at_ms) {
      SendJoin(slot);
    }
  }
}

PeerLink::TierCarrier* PeerLink::JoinedTierCarrier(const TrafficTier tier) {
  if (tier == TrafficTier::Shared) {
    return nullptr;
  }
  auto& carrier = tier_carriers_[TierSlot(tier)];
  return carrier.session && carrier.joined && !carrier.session->IsClosed() ? &carrier : nullptr;
}

const PeerLink::TierCarrier* PeerLink::JoinedTierCarrier(const TrafficTier tier) const {
  return const_cast<PeerLink*>(this)->JoinedTierCarrier(tier);
}

bool PeerLink::TierCarrierJoined(const TrafficTier tier) const {
  return JoinedTierCarrier(tier) != nullptr;
}

bool PeerLink::PeerTakesCarrierTiers() const {
  if (!remote_capability_) {
    return false;
  }
  const auto& features = remote_capability_->amp_features;
  return std::find(features.begin(), features.end(), kCarrierTiersFeature) != features.end();
}

PeerLink::LinkRoe PeerLink::AddTierCarrier(const TrafficTier tier, std::shared_ptr<ChannelSession> carrier) {
  if (!IsCarrierBacked() || phase_ != PeerLinkPhase::Connected || !mux_ || !session_) {
    return LinkRoe::error(Failure::Of(Err::NotConnected, "amp link: a tier carrier needs a connected nested link"));
  }
  if (!outbound_) {
    return LinkRoe::error(Failure::Of(Err::Generic, "amp link: the dialing end adds tier carriers"));
  }
  if (tier != TrafficTier::Immediate && tier != TrafficTier::Leftover) {
    return LinkRoe::error(Failure::Of(Err::Generic, "amp link: tier 1 and tier 3 have carriers of their own"));
  }
  if (!carrier || carrier->IsClosed()) {
    return LinkRoe::error(Failure::Of(Err::CarrierClosed, "amp link: the tier carrier is closed"));
  }
  if (remote_capability_ && !PeerTakesCarrierTiers()) {
    return LinkRoe::error(Failure::Of(Err::Generic, "amp link: the peer takes no carriers per tier"));
  }
  const size_t slot = TierSlot(tier);
  DetachTierCarrier(slot); // a new one for the tier replaces the old
  auto& entry = tier_carriers_[slot];
  entry.session = std::move(carrier);
  entry.lane = std::make_unique<CarrierLane>();
  (void)entry.session->SetTrafficClass(TierCarrierClass(tier));
  AttachTierCarrierHandlers(slot);
  if (remote_capability_) {
    SendJoin(slot);
  } // else when the offer comes (OnRemoteCapability)
  return LinkRoe();
}

bool PeerLink::AcceptTierCarrier(const std::shared_ptr<ChannelSession>& carrier, const std::span<const uint8_t> join) {
  if (!IsCarrierBacked() || outbound_ || phase_ != PeerLinkPhase::Connected || !mux_ || !session_ || !carrier ||
      ChannelSessionAccess::Mux(*carrier) == nullptr ||
      ChannelSessionAccess::Mux(*carrier) != ChannelSessionAccess::Mux(*carrier_)) {
    return false; // only through the hop the link itself came through
  }
  auto decoded = AmpAdpCarrier::DecodeJoin(join);
  if (!decoded || !JoinTagOpens(*decoded)) {
    return false;
  }
  const size_t slot = TierSlot(decoded->tier);
  DetachTierCarrier(slot);
  auto& entry = tier_carriers_[slot];
  entry.session = carrier;
  entry.lane = std::make_unique<CarrierLane>();
  entry.joined = true;
  (void)entry.session->SetTrafficClass(TierCarrierClass(decoded->tier));
  AttachTierCarrierHandlers(slot);
  SendJoin(slot);            // the answer
  mux_->OnTransportCredit(); // the tier's window is the new lane's now
  return true;
}

void PeerLink::AttachTierCarrierHandlers(const size_t slot) {
  ChannelSession* raw = tier_carriers_[slot].session.get();
  raw->SetFrameHandler([this, slot, raw](Roe<std::vector<uint8_t>> frame) {
    if (tier_carriers_[slot].session.get() != raw) {
      return false;
    }
    if (!frame) {
      DetachTierCarrier(slot);
      return false;
    }
    HandleTierCarrierFrame(slot, *frame);
    return true;
  });
  raw->SetClosedCallback([this, slot, raw](const ChannelEnd&) {
    if (tier_carriers_[slot].session.get() == raw) {
      DetachTierCarrier(slot);
    }
  });
}

void PeerLink::HandleTierCarrierFrame(const size_t slot, const std::span<const uint8_t> payload) {
  auto& entry = tier_carriers_[slot];
  const auto kind = AmpAdpCarrier::DecodeKind(payload);
  if (!kind) {
    return;
  }
  if (*kind == AmpAdpPayloadKind::Join) {
    const auto join = AmpAdpCarrier::DecodeJoin(payload);
    if (!join || join->tier != SlotTier(slot) || !JoinTagOpens(*join)) {
      return;
    }
    if (!outbound_) {
      SendJoin(slot); // our answer was lost: the dialing end sent its Join again
    } else if (!entry.joined) {
      entry.joined = true;
      entry.join_at_ms = 0;
      if (mux_) {
        mux_->OnTransportCredit(); // the tier's window is this carrier's lane's now
      }
    }
    return;
  }
  if (*kind == AmpAdpPayloadKind::LaneData || *kind == AmpAdpPayloadKind::LaneAck) {
    HandleLaneFrame(*entry.lane, entry.session.get(), *kind, payload);
    return;
  }
  if (phase_ == PeerLinkPhase::Connected && mux_ && AmpAdpCarrier::IsSealedKind(*kind)) {
    DeliverSealedCarrierWire(payload);
  }
}

void PeerLink::SendJoin(const size_t slot) {
  auto& entry = tier_carriers_[slot];
  if (!session_ || !entry.session) {
    return;
  }
  const TrafficTier tier = SlotTier(slot);
  const auto header = AmpAdpCarrier::EncodeJoinHeader(tier);
  std::vector<uint8_t> wire(header.begin(), header.end());
  // Number 0 of the tier's reliable space: never a packet's (they count from 1), and the tag proves the session.
  if (!session_->SealPacket(CarrierSpace(tier, /*reliable=*/true), 0, header, {}, wire)) {
    return;
  }
  (void)SendCarrierWireOn(entry.session.get(), std::move(wire));
  if (outbound_) {
    ++entry.join_attempts;
    const int64_t wait =
        std::min(kCarrierHandshakeResendMs << std::min(entry.join_attempts - 1, 4), kCarrierHandshakeResendMaxMs);
    entry.join_at_ms = NowMs() + wait;
  }
}

bool PeerLink::JoinTagOpens(const CarrierJoin& join) const {
  return session_ && static_cast<bool>(session_->OpenPacket(CarrierSpace(join.tier, /*reliable=*/true), 0, join.header,
                                                            join.tag, NowMs()));
}

void PeerLink::DetachTierCarrier(const size_t slot) {
  auto& entry = tier_carriers_[slot];
  if (!entry.session) {
    return;
  }
  const std::shared_ptr<ChannelSession> session = std::move(entry.session);
  const std::unique_ptr<CarrierLane> lane = std::move(entry.lane);
  entry = TierCarrier{};
  if (!session->IsClosed()) {
    session->CloseQuiet(); // its bridge goes with it
  }
  // Sent there and not acked: through the first carrier now, past its window (they must not be lost). Their numbers
  // are the tier's spaces', which the peer reads on any carrier.
  if (lane && lane_ && phase_ == PeerLinkPhase::Connected) {
    for (const auto& inner : lane->TakeUnacked()) {
      if (auto laned = lane_->Wrap(inner, NowMs(), /*past_window=*/true)) {
        (void)SendCarrierWire(std::move(*laned));
      }
    }
  }
  if (mux_) {
    mux_->OnTransportCredit(); // the tier's window is the first carrier's again
  }
}

void PeerLink::OnRemoteCapability() {
  for (size_t slot = 0; slot < tier_carriers_.size(); ++slot) {
    auto& entry = tier_carriers_[slot];
    if (!entry.session || entry.joined || entry.join_attempts != 0) {
      continue;
    }
    if (PeerTakesCarrierTiers()) {
      SendJoin(slot);
    } else {
      DetachTierCarrier(slot); // the peer would not read it
    }
  }
}

void PeerLink::ReleaseCarrierHandlers() {
  if (carrier_) {
    carrier_->ReleaseHandlers();
  }
  for (auto& entry : tier_carriers_) {
    if (entry.session) {
      // The link's own (AddTierCarrier): closed with it, which ends the hop's bridge too.
      entry.session->SetClosedCallback({});
      entry.session->CloseQuiet();
      entry.session->ReleaseHandlers();
    }
  }
}

void PeerLink::OrphanCarriersOn(const ChannelMux* dying) {
  if (carrier_ && ChannelSessionAccess::Mux(*carrier_) == dying) {
    ChannelSessionAccess::OrphanFromMux(*carrier_);
  }
  for (auto& entry : tier_carriers_) {
    if (entry.session && ChannelSessionAccess::Mux(*entry.session) == dying) {
      ChannelSessionAccess::OrphanFromMux(*entry.session);
    }
  }
}

Roe<std::optional<std::vector<uint8_t>>> PeerLink::PushMshChunk(const MshMessageType type, const uint16_t index,
                                                                const uint16_t count,
                                                                const std::span<const uint8_t> chunk) {
  if (count == 0 || index >= count) {
    return Error("amp link: bad msh chunk meta");
  }
  // A peer-declared count backs a msh_chunk_parts_.assign(count, {}) below: bound it to what the
  // largest real MSH message could ever need, not the full uint16_t range.
  if (count > kMaxMshChunkCount) {
    return Error("amp link: msh chunk count exceeds limit");
  }
  if (msh_chunk_count_ == 0) {
    msh_chunk_type_ = type;
    msh_chunk_count_ = count;
    msh_chunk_parts_.assign(count, {});
    msh_chunk_bytes_ = 0;
  }
  if (type != msh_chunk_type_ || count != msh_chunk_count_) {
    return Error("amp link: msh chunk stream mismatch");
  }
  if (msh_chunk_parts_[index].empty()) {
    if (msh_chunk_bytes_ + chunk.size() > kMaxMshMessageBytes) {
      return Error("amp link: msh chunk stream too large");
    }
    msh_chunk_bytes_ += chunk.size();
    msh_chunk_parts_[index].assign(chunk.begin(), chunk.end());
  }
  for (const auto& part : msh_chunk_parts_) {
    if (part.empty()) {
      return std::optional<std::vector<uint8_t>>{};
    }
  }
  std::vector<uint8_t> body;
  for (const auto& part : msh_chunk_parts_) {
    body.insert(body.end(), part.begin(), part.end());
  }
  msh_chunk_count_ = 0;
  msh_chunk_parts_.clear();
  msh_chunk_bytes_ = 0;
  auto wire = AmpAdpCarrier::EncodeMsh(msh_chunk_type_, body);
  if (!wire) {
    return wire.error();
  }
  return std::optional<std::vector<uint8_t>>{std::move(*wire)};
}

PeerLink::LinkRoe PeerLink::SendAdpLink(std::vector<uint8_t> payload, const adp::QosClass qos) {
  if (!connection_) {
    return LinkRoe::error(Failure::Of(Err::NoConnection, "amp link: no connection"));
  }
  auto sent = connection_->Send(qos, payload);
  if (!sent) {
    return LinkRoe::error(WrapConnectionFailure(sent.error()));
  }
  return LinkRoe();
}

Roe<void> PeerLink::SendAdp(std::vector<uint8_t> payload, const adp::QosClass qos) {
  auto sent = SendAdpLink(std::move(payload), qos);
  if (!sent) {
    return Error(sent.error().message);
  }
  return Roe<void>();
}

PeerLink::LinkRoe PeerLink::SendCarrierWire(std::vector<uint8_t> payload) {
  return SendCarrierWireOn(carrier_.get(), std::move(payload));
}

PeerLink::LinkRoe PeerLink::SendCarrierHandshakeWire(std::vector<uint8_t> payload) {
  // Control, not the carrier's own class: a call carrier's (LiveVideo) frames wait at most 100 ms for the uplink. A
  // handshake goes as one burst of pieces, and the tail of each burst missed that deadline whenever the path ran near
  // its floor rate. Every resend lost the same tail, so the link never came up. Control waits for its turn instead.
  return SendCarrierWireOn(carrier_.get(), std::move(payload), TrafficClass::Control);
}

PeerLink::LinkRoe PeerLink::SendCarrierWireOn(ChannelSession* carrier, std::vector<uint8_t> payload,
                                              const std::optional<TrafficClass> cls) {
  if (!carrier || carrier->IsClosed()) {
    return LinkRoe::error(Failure::Of(Err::CarrierClosed, "amp link: carrier closed"));
  }
  // A write that fails closes the carrier, whose closed callback ends the link (or the tier carrier): only a closed
  // one fails here.
  auto sent = cls ? carrier->Send(std::move(payload), *cls) : carrier->Send(std::move(payload));
  if (!sent && sent.error().GetCode() == ChannelSendErr::Closed) {
    return LinkRoe::error(Failure::Of(Err::CarrierEnqueueFailed, "amp link: carrier enqueue failed"));
  }
  return LinkRoe();
}

void PeerLink::OnHandshakeComplete(Roe<MshAdpEstablished> established) {
  if (!established) {
    if (established.error().code == MshAdpHandshake::kErrUnsupportedVersion) {
      // The peer's hello names another MSH version: an update, not a broken peer.
      std::vector<uint8_t> theirs;
      if (handshake_) {
        if (const auto version = handshake_->RemoteHelloVersion()) {
          theirs.push_back(*version);
        }
      }
      peers_word_ = DialAnswerKind::VersionReply;
      FailMshVersionMismatch(std::move(theirs), "its hello");
      return;
    }
    const int32_t code = established.error().code;
    if (code == MshAdpHandshake::kErrPeerMessage || code == MshAdpHandshake::kErrUnknownMessageType) {
      peers_word_ = DialAnswerKind::HandshakeMessage;
    }
    FailAssociationMessage(established.error(), Err::HandshakeFailed);
    return;
  }
  FinishEstablishment(std::move(*established));
}

void PeerLink::FinishEstablishment(MshAdpEstablished established) {
  transcript_hash_ = std::move(established.transcript_hash);
  remote_identity_public_key_ = std::move(established.remote_identity_public_key);
  // Outbound ADP dials to a known PeerId carry it as remote_peer_id_ from construction (inbound
  // accepts start it empty). Snapshot it before the handshake result overwrites the field, so a
  // handshake that authenticates as a *different* identity can be rejected below instead of
  // silently rebinding the dial to whoever answered. Carrier-backed (nested) links key by a
  // caller-chosen join key that is not necessarily a pre-known PeerId (FinishNestedCarrier
  // handles their identity/alias policy separately) — do not apply that check here.
  const std::string expected_peer_id = (outbound_ && !carrier_) ? remote_peer_id_ : std::string{};
  if (!remote_identity_public_key_.empty()) {
    if (host_.derive_peer_id) {
      if (auto derived = host_.derive_peer_id(remote_identity_public_key_); !derived.empty()) {
        remote_peer_id_ = std::move(derived);
      } else if (remote_peer_id_.empty()) {
        remote_peer_id_ = IdentityPublicKeyFingerprint(remote_identity_public_key_);
      }
    } else if (remote_peer_id_.empty()) {
      remote_peer_id_ = IdentityPublicKeyFingerprint(remote_identity_public_key_);
    }
  }
  if (!expected_peer_id.empty() && remote_peer_id_ != expected_peer_id) {
    peers_word_ = DialAnswerKind::OtherIdentity;
    FailAssociationMessage(Error("amp link: authenticated peer id does not match dial target"), Err::HandshakeFailed);
    return;
  }

  auto session =
      Session::FromMaterial(std::move(established.local_material), std::move(established.master_ikm), transcript_hash_);
  if (!session) {
    FailAssociationMessage(session.error(), Err::HandshakeFailed);
    return;
  }

  if (connection_) {
    if (auto upgraded = connection_->UpgradeBinder(session->AssocKey()); !upgraded) {
      FailAssociationMessage(Error(upgraded.error().message), Err::HandshakeFailed);
      return;
    }
  }
  session_ = std::make_shared<Session>(std::move(*session));
  mux_ = std::make_unique<ChannelMux>(session_->Material().initiator);
  if (IsCarrierBacked()) {
    if (auto budget = mux_->SetMaxFrameBytes(CarrierMaxFrameBytes()); !budget) {
      FailAssociationMessage(budget.error(), Err::HandshakeFailed); // the carrier's frames are too small to nest in
      return;
    }
  }
  if (connection_) {
    connection_->SetProtection(session_); // data goes sealed from here (A029 H1)
  }
  mux_->SetClock([this]() { return host_.now_ms ? host_.now_ms() : 0; });
  AttachMuxTransport();
  if (IsCarrierBacked() && !outbound_ && handshake_) {
    if (auto pieces = handshake_->LastChunks()) {
      carrier_final_msh_ = std::move(*pieces);
    }
  }
  handshake_.reset();
  phase_ = PeerLinkPhase::Connected;
  if (!host_.on_established || !host_.on_established(*this)) {
    // Dual-dial loser ([A026]): tear down this link after stack unwinds. If another Connected
    // Session to the same remote remains, association still succeeded for waiters.
    phase_ = PeerLinkPhase::Backoff;
    const std::string drop_key = peer_key_; // dial alias for the survivor
    const std::string remote = remote_peer_id_;
    const bool assoc_ok = !remote.empty() && host_.has_other_connected && host_.has_other_connected(remote);
    if (host_.schedule_drop) {
      host_.schedule_drop(Handle());
    }
    if (assoc_ok && outbound_ && host_.schedule_adopt_alias) {
      host_.schedule_adopt_alias(remote, drop_key);
    }
    if (establish_cb_) {
      if (assoc_ok) {
        establish_cb_(LinkRoe());
      } else {
        establish_cb_(LinkRoe::error(Failure::Of(Err::DualDialLost, "amp link: dual-dial election lost")));
      }
      establish_cb_ = nullptr;
    }
    return;
  }

  if (establish_cb_) {
    establish_cb_(LinkRoe());
    establish_cb_ = nullptr;
  }
  if (lane_) {
    FlushLaneBacklog();
  }
}

void PeerLink::FailAssociation(const Failure& failure) {
  phase_ = PeerLinkPhase::Backoff;
  handshake_.reset();
  if (establish_cb_) {
    establish_cb_(LinkRoe::error(failure));
    establish_cb_ = nullptr;
  }
}

void PeerLink::FailAssociationMessage(const Error& error, const Err code) {
  FailAssociation(Failure::Of(code, error.message));
}

void PeerLink::FailHandshakeTimeout() {
  FailAssociation(Failure::Of(Err::DialTimeout, "amp link: dial timeout"));
}

void PeerLink::EndDialWithDrop(const char* why, const bool association_may_stand) {
  if (!establish_cb_) {
    return;
  }
  const bool stands = association_may_stand && !remote_peer_id_.empty() && host_.has_other_connected &&
                      host_.has_other_connected(remote_peer_id_);
  if (stands) {
    phase_ = PeerLinkPhase::Backoff;
    handshake_.reset();
    auto established = std::move(establish_cb_);
    establish_cb_ = nullptr;
    established(LinkRoe());
    return;
  }
  FailAssociation(Failure::Of(Err::Generic, std::string("amp link: the dial's link was dropped (") + why + ")"));
}

void PeerLink::FailRefused(const adp::ClosePayload& close) {
  peers_word_ = DialAnswerKind::Close;
  switch (close.reason) {
    case adp::CloseReason::Unspecified:
      // No reason: a v6.0.0 peer, whose refusals are all a reasonless Close (most often a full table).
      FailAssociation(Failure::Of(Err::TransportFailed,
                                  "amp link: refused by the peer (no reason given; a v6.0.0 "
                                  "peer's link table is full or its admission refused us)"));
      return;
    case adp::CloseReason::TableFull:
      FailAssociation(Failure::Of(Err::TransportFailed, "amp link: refused by the peer (its link table is full)"));
      return;
    case adp::CloseReason::Admission:
      FailAssociation(Failure::Of(Err::TransportFailed, "amp link: refused by the peer (its admission policy)"));
      return;
    case adp::CloseReason::HandshakeFailed:
      FailAssociation(Failure::Of(Err::HandshakeFailed, "amp link: the peer failed the handshake"));
      return;
    case adp::CloseReason::UnsupportedMshVersion:
      FailMshVersionMismatch(close.versions, "its Close");
      return;
    case adp::CloseReason::Shutdown:
      FailAssociation(Failure::Of(Err::TransportFailed, "amp link: refused by the peer (it is shutting down)"));
      return;
  }
  FailAssociation(Failure::Of(Err::TransportFailed, "amp link: refused by the peer (reason " +
                                                        std::to_string(static_cast<unsigned>(close.reason)) + ")"));
}

void PeerLink::FailUnreachable() {
  FailAssociation(Failure::Of(Err::TransportFailed, "amp link: no route to the peer"));
}

namespace {

std::string SpokenVersions(const std::vector<uint8_t>& versions) {
  std::string spoken;
  for (const uint8_t v : versions) {
    spoken += (spoken.empty() ? "v" : ", v") + std::to_string(v);
  }
  return spoken.empty() ? "an unnamed version" : spoken;
}

const char* WhoUpdates(const VersionSkew skew) {
  switch (skew) {
    case VersionSkew::PeerNewer:
      return " (the peer is newer: this side must update)";
    case VersionSkew::PeerOlder:
      return " (the peer is older: it must update)";
    case VersionSkew::Unknown:
      break;
  }
  return "";
}

} // namespace

void PeerLink::FailVersionMismatch(const std::vector<uint8_t>& versions) {
  VersionMismatchInfo info;
  info.layer = VersionLayer::Wire;
  info.ours = adp::kWireVersion;
  info.theirs = versions;
  info.skew = CompareVersions(info.ours, info.theirs);
  const std::string message = "amp link: the peer speaks wire " + SpokenVersions(versions) + ", not v" +
                              std::to_string(adp::kWireVersion) + WhoUpdates(info.skew);
  version_mismatch_ = std::move(info);
  peers_word_ = DialAnswerKind::VersionReply;
  FailAssociation(Failure::Of(Err::VersionMismatch, message));
}

void PeerLink::FailMshVersionMismatch(std::vector<uint8_t> versions, const char* source) {
  VersionMismatchInfo info;
  info.layer = VersionLayer::Msh;
  info.ours = kMshVersion;
  info.theirs = std::move(versions);
  info.skew = CompareVersions(info.ours, info.theirs);
  const std::string message = std::string("amp link: the peer speaks MSH ") + SpokenVersions(info.theirs) + " (" +
                              source + "), not v" + std::to_string(kMshVersion) + WhoUpdates(info.skew);
  version_mismatch_ = std::move(info);
  FailAssociation(Failure::Of(Err::VersionMismatch, message));
}

void PeerLink::DemoteForScheduledDrop() {
  if (phase_ == PeerLinkPhase::Connected || phase_ == PeerLinkPhase::Handshaking || phase_ == PeerLinkPhase::Dialing) {
    phase_ = PeerLinkPhase::Backoff;
  }
  if (mux_) {
    mux_->ClearProtocolHandlers();
  }
}

void PeerLink::AttachMuxTransport() {
  mux_->SetTransportCredits([this](const TrafficTier tier) -> size_t {
    if (const auto* own = IsCarrierBacked() ? JoinedTierCarrier(tier) : nullptr) {
      return own->lane->Credits(); // the tier's own lane
    }
    if (IsCarrierBacked() && lane_) {
      return lane_->Credits();
    }
    if (IsCarrierBacked() || !connection_) {
      return std::numeric_limits<size_t>::max();
    }
    return connection_->ReliableCreditsRemaining();
  });
  mux_->SetTransport([this](const adp::QosClass qos, std::vector<uint8_t> frame) -> Roe<void> {
    if (IsCarrierBacked()) {
      // Its tier's carrier when that has joined (numbered in its spaces, on its lane); else the first carrier. The
      // outer link schedules it by its class either way.
      const TrafficClass cls = mux_->LastSendClass();
      const TrafficTier tier = TrafficPreset(cls).tier;
      TierCarrier* own = JoinedTierCarrier(tier);
      auto wire = SealCarrierFrame(qos, frame, own ? tier : TrafficTier::Shared);
      if (!wire) {
        return wire.error();
      }
      // Reliable-class frames ride the lane; best-effort (media) as is.
      CarrierLane* lane = own ? own->lane.get() : lane_.get();
      if (qos == adp::QosClass::Reliable && lane) {
        auto laned = lane->Wrap(*wire, NowMs());
        if (!laned) {
          return Error("amp link: carrier lane window full");
        }
        wire = std::move(*laned);
      }
      ++carrier_frames_sent_[static_cast<size_t>(own ? tier : TrafficTier::Shared) - 1];
      auto sent = SendCarrierWireOn(own ? own->session.get() : carrier_.get(), std::move(*wire), cls);
      if (!sent) {
        return Error(sent.error().message);
      }
      return Roe<void>();
    }
    return SendAdp(std::move(frame), qos); // the connection seals it
  });
}

KeepaliveTier PeerLink::GetKeepaliveTier() const {
  return std::max(
      {keepalive_tier_, carried_keepalive_tier_, mux_ ? mux_->ChannelsKeepaliveTier() : KeepaliveTier::None});
}

void PeerLink::StopKeepaliveIfUnheld() {
  if (!connection_ || IsCarrierBacked() || connection_->LocalKeepaliveIntervalMs() == 0 ||
      GetKeepaliveTier() != KeepaliveTier::None) {
    return;
  }
  last_keepalive_tx_ms_ = 0;
  (void)connection_->StopKeepalive(host_.now_ms ? host_.now_ms() : 0);
}

void PeerLink::MarkWarm() {
  keepalive_tier_ = KeepaliveTier::Warm;
}

void PeerLink::MarkHot() {
  keepalive_tier_ = KeepaliveTier::Hot;
}

void PeerLink::ClearWarm() {
  keepalive_tier_ = KeepaliveTier::None;
  // Back to the cold liveness window on both sides — unless a channel open on the link still keeps it up
  // (a call's path on a link chat had warmed): the mark is cleared, the channel's tier stays.
  StopKeepaliveIfUnheld();
}

PeerLink::LinkRoe PeerLink::SendKeepalive(const int64_t now_ms, const uint32_t interval_ms) {
  if (IsCarrierBacked() || !connection_) {
    return LinkRoe::error(Failure::Of(Err::TransportUnavailable, "amp link: keepalive unavailable"));
  }
  auto sent = connection_->SendKeepalive(now_ms, interval_ms);
  if (!sent) {
    return LinkRoe::error(WrapConnectionFailure(sent.error()));
  }
  last_keepalive_tx_ms_ = now_ms;
  return LinkRoe();
}

bool PeerLink::PeerReadsReceiverReports() const {
  if (!remote_capability_) {
    return false;
  }
  const auto& features = remote_capability_->amp_features;
  return std::find(features.begin(), features.end(), adp::kReceiverReportsFeature) != features.end();
}

void PeerLink::MaybeSendReceiverReport(const int64_t now_ms) {
  if (phase_ != PeerLinkPhase::Connected || !connection_ || !mux_ || IsCarrierBacked() ||
      now_ms - last_report_ms_ < kReceiverReportIntervalMs || !connection_->HasArrivalsToReport() ||
      !PeerReadsReceiverReports() || mux_->State(kCapabilityChannelId) != ChannelState::Open) {
    return;
  }
  auto report = connection_->TakeReceiverReport();
  if (!report) {
    return;
  }
  last_report_ms_ = now_ms;
  (void)mux_->SendData(kCapabilityChannelId, adp::ReceiverReportCodec::Encode(*report), TrafficClass::Control);
}

std::optional<int64_t> PeerLink::ReceiverReportDueMs() const {
  if (phase_ != PeerLinkPhase::Connected || !connection_ || IsCarrierBacked() || !connection_->HasArrivalsToReport() ||
      !PeerReadsReceiverReports()) {
    return std::nullopt;
  }
  return last_report_ms_ + kReceiverReportIntervalMs;
}

void PeerLink::HandleReceiverReport(const std::span<const uint8_t> payload) {
  if (!connection_) {
    return;
  }
  auto report = adp::ReceiverReportCodec::Decode(payload);
  if (!report) {
    return; // a later version's, or garbled: nothing to learn from it
  }
  (void)connection_->OnReceiverReport(*report);
}

PeerLink::LinkRoe PeerLink::SendProbe(const int64_t now_ms) {
  if (IsCarrierBacked() || !connection_) {
    return LinkRoe::error(Failure::Of(Err::TransportUnavailable, "amp link: probe unavailable"));
  }
  last_probe_ms_ = now_ms;
  auto sent = connection_->SendProbe(now_ms);
  if (!sent) {
    return LinkRoe::error(WrapConnectionFailure(sent.error()));
  }
  return LinkRoe();
}

void PeerLink::RequestSessionRekey(std::function<void(Roe<void>)> on_complete) {
  if (phase_ != PeerLinkPhase::Connected || !mux_ || !session_) {
    if (on_complete) {
      on_complete(Error("amp link: not connected"));
    }
    return;
  }
  if (rekey_cb_) {
    if (on_complete) {
      on_complete(Error("amp link: rekey already in flight"));
    }
    return;
  }
  SessionRekeyMessage msg;
  msg.kind = SessionControlKind::RekeyRequest;
  msg.target_epoch = session_->Material().session_epoch + 1;
  auto encoded = SessionControlCodec::Encode(msg);
  if (!encoded) {
    if (on_complete) {
      on_complete(encoded.error());
    }
    return;
  }
  if (mux_->State(kCapabilityChannelId) != ChannelState::Open) {
    if (on_complete) {
      on_complete(Error("amp link: ch0 not open"));
    }
    return;
  }
  const auto sent = mux_->SendData(kCapabilityChannelId, std::move(*encoded));
  if (!sent) {
    if (on_complete) {
      on_complete(sent.error());
    }
    return;
  }
  rekey_cb_ = std::move(on_complete);
  requested_rekey_epoch_ = msg.target_epoch;
}

void PeerLink::SetRekeyBudget(const int64_t min_interval_ms, std::function<void()> on_held,
                              std::function<void()> on_ack_ignored) {
  min_rekey_interval_ms_ = min_interval_ms;
  on_rekey_held_ = std::move(on_held);
  on_rekey_ack_ignored_ = std::move(on_ack_ignored);
}

std::optional<int64_t> PeerLink::HeldRekeyDueMs() const {
  if (!held_rekey_epoch_ || !last_rekey_ms_) {
    return std::nullopt;
  }
  return *last_rekey_ms_ + min_rekey_interval_ms_;
}

void PeerLink::TickHeldRekey(const int64_t now_ms) {
  const auto due = HeldRekeyDueMs();
  if (!due || now_ms < *due) {
    return;
  }
  const uint32_t target = *held_rekey_epoch_;
  held_rekey_epoch_.reset();
  if (phase_ != PeerLinkPhase::Connected || !mux_ || !session_ || target != session_->Material().session_epoch + 1) {
    return; // the link went, or a rekey since took that epoch
  }
  AnswerRekeyRequest(target, now_ms);
}

void PeerLink::AnswerRekeyRequest(const uint32_t target_epoch, const int64_t now_ms) {
  SessionRekeyMessage ack;
  ack.kind = SessionControlKind::RekeyAck;
  ack.target_epoch = target_epoch;
  if (auto encoded = SessionControlCodec::Encode(ack)) {
    (void)mux_->SendData(kCapabilityChannelId, std::move(*encoded));
  }
  if (session_->ApplyRekey(target_epoch, now_ms)) {
    last_rekey_ms_ = now_ms;
  }
}

void PeerLink::HandleSessionControl(const std::span<const uint8_t> payload) {
  if (phase_ != PeerLinkPhase::Connected || !mux_ || !session_) {
    return;
  }
  auto decoded = SessionControlCodec::Decode(payload);
  if (!decoded) {
    return;
  }
  const int64_t now_ms = host_.now_ms ? host_.now_ms() : 0;
  const uint32_t expected = session_->Material().session_epoch + 1;

  if (decoded->kind == SessionControlKind::RekeyRequest) {
    if (decoded->target_epoch != expected) {
      return;
    }
    // The rekey budget (A-ADV-07): sooner than the interval since the last rekey, the request waits for it. A
    // peer asking again for the same epoch meanwhile changes nothing; the sweep answers it once (TickHeldRekey).
    if (min_rekey_interval_ms_ > 0 && last_rekey_ms_ && now_ms - *last_rekey_ms_ < min_rekey_interval_ms_) {
      held_rekey_epoch_ = decoded->target_epoch;
      if (on_rekey_held_) {
        on_rekey_held_();
      }
      return;
    }
    held_rekey_epoch_.reset();
    AnswerRekeyRequest(decoded->target_epoch, now_ms);
    return;
  }

  if (decoded->kind == SessionControlKind::RekeyAck) {
    if (decoded->target_epoch != expected) {
      return;
    }
    if (min_rekey_interval_ms_ > 0 && requested_rekey_epoch_ != decoded->target_epoch) {
      // Nobody here asked for it: an ack is a peer's way to move our keys without the request's budget.
      if (on_rekey_ack_ignored_) {
        on_rekey_ack_ignored_();
      }
      return;
    }
    requested_rekey_epoch_.reset();
    if (auto applied = session_->ApplyRekey(decoded->target_epoch, now_ms); !applied) {
      if (rekey_cb_) {
        rekey_cb_(applied.error());
        rekey_cb_ = nullptr;
      }
      return;
    }
    last_rekey_ms_ = now_ms;
    if (rekey_cb_) {
      rekey_cb_(Roe<void>());
      rekey_cb_ = nullptr;
    }
  }
}

} // namespace pp::amp
