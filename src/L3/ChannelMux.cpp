#include "amp/L3/ChannelMux.h"

#include "amp/L3/AmpChannelLimits.h"
#include "amp/L3/Capability.h"

#include <algorithm>
#include <charconv>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace pp::amp {

namespace {

/** A channel's reassembly: lossy (BestEffort) channels drop an incomplete message instead of failing on it. */
MessageReassembly ReassemblyFor(const ChannelPolicy& policy) {
  return MessageReassembly(policy.max_message_bytes, 64, QosForClass(policy.cls) == adp::QosClass::BestEffort);
}

} // namespace

namespace {

int64_t DefaultNowMs() {
  return 0;
}

/**
 * Local ceiling for an inbound Open's declared max_message_bytes, by advertised channel class.
 * A peer's own byte count is a hint, not policy: without this, any channel — including a Control
 * one meant only for small JSON — could claim it wants up to kMaxBulkFrameBytes (~4 MiB) of
 * reassembly buffer per message.
 */
size_t LocalMaxMessageBytesCeiling(const ChannelClass cls) {
  return cls == ChannelClass::Bulk ? AmpChannelLimits::kMaxBulkFrameBytes : AmpChannelLimits::kMaxChatStreamJsonBytes;
}

std::shared_ptr<const ChannelMux::DataHandler> SharedHandler(ChannelMux::DataHandler handler) {
  return handler ? std::make_shared<const ChannelMux::DataHandler>(std::move(handler)) : nullptr;
}

constexpr std::string_view kPeerResetUnknownFrameType = "peer_reset: unknown-frame-type";
constexpr std::string_view kPeerResetCodePrefix = "peer_reset: code ";
constexpr std::string_view kPeerResetCodeOther = "peer_reset: code other";
/** Distinct "peer_reset: code N" reasons kept; a peer cycling codes cannot grow the table past this. */
constexpr size_t kMaxInternedResetReasons = 64;

} // namespace

const char* ChannelMux::PeerResetReason(const uint32_t code) {
  if (code == kChannelResetCodeDefault) {
    return kPeerResetReason;
  }
  if (code == kResetCodeUnknownFrameType) {
    return kPeerResetUnknownFrameType.data();
  }
  // Interned: a terminal reason is a `const char*` its handler may keep, so it must outlive the call.
  static std::mutex mu;
  static std::unordered_map<uint32_t, std::string> reasons;
  std::lock_guard lock(mu);
  if (auto it = reasons.find(code); it != reasons.end()) {
    return it->second.c_str();
  }
  if (reasons.size() >= kMaxInternedResetReasons) {
    return kPeerResetCodeOther.data();
  }
  auto [it, inserted] = reasons.emplace(code, std::string(kPeerResetCodePrefix) + std::to_string(code));
  return it->second.c_str();
}

ChannelEnd DescribeChannelEnd(const char* reason) {
  ChannelEnd end;
  if (!reason) {
    return end;
  }
  end.text = reason;
  const std::string_view text(reason);
  if (const auto code = ChannelMux::PeerResetCode(reason)) {
    end.reason = ChannelEndReason::PeerReset;
    end.reset_code = code;
    return end;
  }
  if (text == kPeerResetCodeOther) {
    end.reason = ChannelEndReason::PeerReset; // a code past the ones the reason table keeps: no code to give
    return end;
  }
  static constexpr struct {
    std::string_view text;
    ChannelEndReason reason;
  } kReasons[] = {
      {"close", ChannelEndReason::Closed},
      {"reset", ChannelEndReason::Reset},
      {"peer_close", ChannelEndReason::PeerClosed},
      {"open rejected", ChannelEndReason::OpenRefused},
      {ChannelMux::kOpenRejectedNoHandler, ChannelEndReason::OpenRefusedNoHandler},
      {ChannelMux::kReadTimeoutReason, ChannelEndReason::ReadTimeout},
      {ChannelMux::kBadMessageReason, ChannelEndReason::BadMessage},
      {ChannelMux::kUnknownFrameTypeReason, ChannelEndReason::UnknownFrameType},
      {"write_failed", ChannelEndReason::WriteFailed},
      {ChannelMux::kLinkDroppedReason, ChannelEndReason::LinkDropped},
      {ChannelMux::kMuxDestroyedReason, ChannelEndReason::MuxDestroyed},
  };
  for (const auto& known : kReasons) {
    if (text == known.text) {
      end.reason = known.reason;
      return end;
    }
  }
  return end;
}

std::optional<uint32_t> ChannelMux::PeerResetCode(const char* reason) {
  if (!reason) {
    return std::nullopt;
  }
  const std::string_view text(reason);
  if (text == kPeerResetReason) {
    return kChannelResetCodeDefault;
  }
  if (text == kPeerResetUnknownFrameType) {
    return kResetCodeUnknownFrameType;
  }
  if (text.size() <= kPeerResetCodePrefix.size() ||
      text.substr(0, kPeerResetCodePrefix.size()) != kPeerResetCodePrefix) {
    return std::nullopt;
  }
  const std::string_view digits = text.substr(kPeerResetCodePrefix.size());
  uint32_t code = 0;
  const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), code);
  if (ec != std::errc() || end != digits.data() + digits.size()) {
    return std::nullopt;
  }
  return code;
}

ChannelMux::ChannelMux(const bool initiator) : now_ms_(DefaultNowMs) {
  // Dual-open on one Session: initiator allocates odd ids, responder even — avoids OPEN glare.
  next_dynamic_id_ = initiator ? 1u : 2u;
}

ChannelMux::~ChannelMux() {
  lifetime_.reset();
  if (uplink_) {
    uplink_->Forget(this);
  }
  // Taken out first: a handler may end a session whose destructor unbinds another channel here.
  std::vector<std::pair<uint32_t, TerminalHandler>> handlers;
  for (auto& [id, channel] : channels_) {
    if (channel.on_terminal) {
      handlers.emplace_back(id, std::exchange(channel.on_terminal, nullptr));
    }
  }
  for (auto& [id, handler] : pending_terminal_handlers_) {
    if (handler) {
      handlers.emplace_back(id, std::exchange(handler, nullptr));
    }
  }
  for (auto& [id, handler] : handlers) {
    handler(id, kMuxDestroyedReason);
  }
}

void ChannelMux::SetTransport(TransportSend send) {
  transport_ = std::move(send);
}

void ChannelMux::SetTransportCredits(TransportCredits credits) {
  transport_credits_ = std::move(credits);
}

void ChannelMux::SetOpenBudget(const OpenBudget& budget, std::function<void()> on_over_budget) {
  open_budget_ = budget;
  on_open_over_budget_ = std::move(on_over_budget);
  opens_in_window_ = 0;
  open_window_ms_ = now_ms_();
}

bool ChannelMux::WasRefusedNoHandler(const uint32_t channel_id) const {
  return std::find(refused_no_handler_.begin(), refused_no_handler_.end(), channel_id) != refused_no_handler_.end();
}

bool ChannelMux::TakeOpenBudget() {
  if (open_budget_.per_window == 0) {
    return true;
  }
  const int64_t now = now_ms_();
  if (now - open_window_ms_ >= open_budget_.window_ms) {
    open_window_ms_ = now;
    opens_in_window_ = 0;
  }
  if (opens_in_window_ >= open_budget_.per_window) {
    return false;
  }
  ++opens_in_window_;
  return true;
}

void ChannelMux::SetClock(std::function<int64_t()> now_ms) {
  now_ms_ = std::move(now_ms);
}

ChannelMux::ChannelRecord* ChannelMux::ChannelById(const uint32_t channel_id) {
  auto it = channels_.find(channel_id);
  if (it == channels_.end()) {
    return nullptr;
  }
  return &it->second;
}

const ChannelMux::ChannelRecord* ChannelMux::ChannelById(const uint32_t channel_id) const {
  auto it = channels_.find(channel_id);
  if (it == channels_.end()) {
    return nullptr;
  }
  return &it->second;
}

Roe<void> ChannelMux::SendFrame(const ChannelFrame& frame, ChannelRecord& channel,
                                const std::optional<TrafficClass> cls) {
  if (!transport_) {
    return Error("amp mux: no transport");
  }
  auto wire = ChannelWire::Encode(frame);
  if (!wire) {
    return wire.error();
  }
  return SendWire(frame.header.channel_id, QosForClass(channel.policy.cls), std::move(*wire), cls);
}

bool ChannelMux::HasReliableCredit(const TrafficTier tier) const {
  return !transport_credits_ || transport_credits_(tier) > 0;
}

TierCredit ChannelMux::ReliableCredit() const {
  TierCredit credit;
  for (const TrafficTier tier : {TrafficTier::Immediate, TrafficTier::Shared, TrafficTier::Leftover}) {
    credit.tier[static_cast<size_t>(tier) - 1] = HasReliableCredit(tier);
  }
  return credit;
}

Roe<void> ChannelMux::Transport(const adp::QosClass qos, const TrafficClass cls, const std::vector<uint8_t>& wire) {
  if (!transport_) {
    return Error("amp mux: no transport");
  }
  last_send_qos_ = qos;
  last_send_cls_ = cls;
  if (lose_for_test_ && lose_for_test_(wire)) {
    return Roe<void>();
  }
  // The link seals at send time, not queue time: a rekey may happen while a frame waits.
  return transport_(qos, wire);
}

std::optional<TrafficClass> ChannelMux::MessageClass(const uint32_t channel_id, const std::optional<TrafficClass> cls) {
  if (!cls) {
    return std::nullopt;
  }
  const auto* channel = ChannelById(channel_id);
  if (channel && QosForClass(channel->policy.cls) == adp::QosClass::Reliable && TrafficClassOf(channel_id) != *cls) {
    (void)SetTrafficClass(channel_id, *cls); // a reliable channel's frames keep their order: the class is the channel's
  }
  return cls;
}

Roe<void> ChannelMux::SendWire(const uint32_t channel_id, const adp::QosClass qos, std::vector<uint8_t> wire,
                               const std::optional<TrafficClass> message_cls) {
  const bool lossy = qos != adp::QosClass::Reliable;
  const TrafficClass cls = lossy ? message_cls.value_or(TrafficClassOf(channel_id)) : TrafficClassOf(channel_id);
  const TrafficOrigin origin = sending_origin_;
  const bool forwarded = origin == TrafficOrigin::Forwarded;
  const int64_t now = NowMs();
  // The device's policy holds the class (TC013): its frame waits in its stream, in order — a lossy one until its
  // deadline drops it, a reliable one until the class is let go (each tick looks again).
  const bool held = uplink_ && uplink_->Policy().Holds(cls);
  if (lossy) {
    if (held) {
      scheduler_.Push(channel_id, cls, std::move(wire), now, /*lossy=*/true, forwarded);
      if (UplinkLimited()) {
        uplink_->Wait(this);
      }
      return Roe<void>();
    }
    if (!UplinkLimited()) {
      FlushQueued(); // what waited under a limit since lifted goes first, in order
      counters_->NoteSent(cls, wire.size(), 0, false, now, origin);
      return Transport(qos, cls, wire);
    }
    // At once while the uplink has room and none of this channel's frames waits (they keep their order); else it waits
    // for the uplink, and goes only while its deadline holds.
    if (!scheduler_.Waiting(channel_id) && uplink_->MaySendNow(now, TrafficPreset(cls).tier, forwarded)) {
      uplink_->Charge(wire.size(), forwarded);
      counters_->NoteSent(cls, wire.size(), 0, false, now, origin);
      return Transport(qos, cls, wire);
    }
    scheduler_.Push(channel_id, cls, std::move(wire), now, /*lossy=*/true, forwarded);
    uplink_->Wait(this);
    return Roe<void>();
  }
  FlushQueued();
  // FlushQueued sent all it could: with window left, nothing else waits (caps never hold the link idle).
  if (!held && !scheduler_.Waiting(channel_id) && HasReliableCredit(TrafficPreset(cls).tier) &&
      (!uplink_ || uplink_->MaySendNow(now, TrafficPreset(cls).tier, forwarded))) {
    scheduler_.Charge(channel_id, cls, wire.size(), now);
    if (uplink_) {
      uplink_->Charge(wire.size(), forwarded);
    }
    counters_->NoteSent(cls, wire.size(), 0, false, now, origin);
    return Transport(qos, cls, wire);
  }
  // Held by the policy, the window full, the uplink spent, or this channel already waiting: hold it, in order.
  if (scheduler_.Bytes() + wire.size() > tuning_.max_queued_bytes) {
    counters_->NoteRefused(cls);
    return Error("amp mux: send queue full");
  }
  scheduler_.Push(channel_id, cls, std::move(wire), now, /*lossy=*/false, forwarded);
  if (UplinkLimited()) {
    uplink_->Wait(this);
  }
  return Roe<void>();
}

void ChannelMux::SyncPolicy() {
  scheduler_.SetPolicy(uplink_ ? uplink_->Policy() : TrafficPolicy{});
}

void ChannelMux::FlushQueued() {
  if (scheduler_.Frames() == 0) {
    return;
  }
  SyncPolicy();
  const int64_t now = NowMs();
  if (UplinkLimited()) {
    // The uplink decides what goes, across links: this link joins its queue (again, if its window had been full).
    uplink_->Wait(this);
    (void)uplink_->Release(now);
    return;
  }
  for (;;) {
    auto taken = scheduler_.Take(now, ReliableCredit());
    if (!taken) {
      break;
    }
    counters_->NoteSent(taken->cls, taken->wire.size(), std::max<int64_t>(0, now - taken->queued_ms), true, now,
                        taken->forwarded ? TrafficOrigin::Forwarded : TrafficOrigin::Own);
    // A transport failure here has no caller to report to; the link layer
    // handles a dead connection, and the peer's reassembly times out.
    (void)Transport(taken->lossy ? adp::QosClass::BestEffort : adp::QosClass::Reliable, taken->cls, taken->wire);
  }
  CountDrops();
}

std::optional<SendScheduler::Head> ChannelMux::PacedHead(const int64_t now_ms, const bool forwarded_ok) {
  SyncPolicy();
  auto head = scheduler_.Peek(now_ms, ReliableCredit(), forwarded_ok);
  CountDrops();
  return head;
}

size_t ChannelMux::PacedSend(const int64_t now_ms, const bool forwarded_ok, bool& forwarded) {
  SyncPolicy();
  auto taken = scheduler_.Take(now_ms, ReliableCredit(), forwarded_ok);
  CountDrops();
  if (!taken) {
    return 0;
  }
  forwarded = taken->forwarded;
  const size_t bytes = taken->wire.size();
  counters_->NoteSent(taken->cls, bytes, std::max<int64_t>(0, now_ms - taken->queued_ms), true, now_ms,
                      taken->forwarded ? TrafficOrigin::Forwarded : TrafficOrigin::Own);
  (void)Transport(taken->lossy ? adp::QosClass::BestEffort : adp::QosClass::Reliable, taken->cls, taken->wire);
  return bytes;
}

void ChannelMux::CountDrops() {
  const auto dropped = scheduler_.DrainDropped();
  for (size_t i = 0; i < dropped.size(); ++i) {
    if (dropped[i] > 0) {
      counters_->NoteDeadlineDrops(static_cast<TrafficClass>(i), dropped[i]);
    }
  }
}

void ChannelMux::SetUplink(UplinkPacer* uplink) {
  if (uplink_ && uplink_ != uplink) {
    uplink_->Forget(this);
  }
  uplink_ = uplink;
}

void ChannelMux::DropQueued(const uint32_t channel_id) {
  (void)scheduler_.Forget(channel_id);
}

size_t ChannelMux::QueuedFrameCount() const {
  return scheduler_.Frames();
}

void ChannelMux::SetTrafficCounters(std::shared_ptr<TrafficCounters> counters) {
  if (counters) {
    counters_ = std::move(counters);
  }
}

Roe<void> ChannelMux::SetTrafficClass(const uint32_t channel_id, const TrafficClass cls) {
  auto* channel = ChannelById(channel_id);
  if (!channel) {
    return Error("amp mux: traffic class on unknown channel");
  }
  channel->policy.traffic = cls;
  scheduler_.SetClass(channel_id, cls);
  FlushQueued(); // a raised channel may go now
  return Roe<void>();
}

Roe<void> ChannelMux::SetKeepaliveTier(const uint32_t channel_id, const KeepaliveTier tier) {
  auto* channel = ChannelById(channel_id);
  if (!channel) {
    return Error("amp mux: keepalive tier on unknown channel");
  }
  channel->policy.keepalive = tier; // the link's walk reads it (ChannelsKeepaliveTier)
  return Roe<void>();
}

TrafficClass ChannelMux::TrafficClassOf(const uint32_t channel_id) const {
  const auto* channel = ChannelById(channel_id);
  return channel ? EffectiveTrafficClass(channel->policy) : TrafficClass::Messages;
}

Roe<uint32_t> ChannelMux::OpenOutbound(const std::string& protocol_id, ChannelPolicy policy,
                                       std::optional<uint32_t> fixed_id) {
  uint32_t id = 0;
  if (fixed_id.has_value()) {
    id = *fixed_id;
    if (channels_.contains(id)) {
      return Error("amp mux: channel id in use");
    }
  } else {
    id = next_dynamic_id_;
    next_dynamic_id_ += 2;
    if (id == kIllegalChannelId) {
      id = next_dynamic_id_;
      next_dynamic_id_ += 2;
    }
  }
  ChannelRecord rec;
  rec.id = id;
  rec.protocol_id = protocol_id;
  rec.policy = std::move(policy);
  rec.state = ChannelState::Opening;
  rec.dynamic = !fixed_id.has_value();
  rec.reassembly = ReassemblyFor(rec.policy);
  if (!channels_.emplace(id, std::move(rec)).second) {
    return Error("amp mux: channel id already recorded");
  }
  if (auto it = pending_handlers_.find(id); it != pending_handlers_.end()) {
    channels_.at(id).on_data = SharedHandler(std::move(it->second));
    pending_handlers_.erase(it);
  }
  if (auto it = pending_terminal_handlers_.find(id); it != pending_terminal_handlers_.end()) {
    channels_.at(id).on_terminal = std::move(it->second);
    pending_terminal_handlers_.erase(it);
  }

  auto* channel = ChannelById(id);
  if (!channel) {
    return Error("amp mux: channel missing after insert");
  }
  auto sent = SendOpen(*channel);
  if (!sent) {
    return sent.error();
  }
  // Found again: an answer can come within the send (a refusal ends the record).
  if (channel = ChannelById(id); channel && channel->dynamic && channel->state == ChannelState::Opening) {
    StartControlResend(open_resends_, *channel);
  }
  return id;
}

void ChannelMux::SetDataHandler(const uint32_t channel_id, DataHandler handler) {
  if (auto* channel = ChannelById(channel_id)) {
    channel->on_data = SharedHandler(std::move(handler));
    return;
  }
  pending_handlers_[channel_id] = std::move(handler);
}

Roe<void> ChannelMux::ApplyChannelPolicy(const uint32_t channel_id, ChannelPolicy policy) {
  auto* channel = ChannelById(channel_id);
  if (!channel) {
    return Error("amp mux: apply policy on unknown channel");
  }
  if (policy.max_message_bytes > AmpChannelLimits::kMaxBulkFrameBytes) {
    policy.max_message_bytes = AmpChannelLimits::kMaxBulkFrameBytes;
  }
  channel->policy = std::move(policy);
  channel->reassembly = ReassemblyFor(channel->policy);
  channel->read_clock_ms = -1; // a (re)bound reader gets a full read_timeout
  scheduler_.SetClass(channel_id, EffectiveTrafficClass(channel->policy));
  return Roe<void>();
}

void ChannelMux::SetTerminalHandler(const uint32_t channel_id, TerminalHandler handler) {
  if (auto* channel = ChannelById(channel_id)) {
    channel->on_terminal = std::move(handler);
    return;
  }
  pending_terminal_handlers_[channel_id] = std::move(handler);
}

void ChannelMux::NotifyTerminal(ChannelRecord& channel, const char* reason) {
  // Copy before invoke ([A027]): parent may unbind mid-callback.
  if (channel.on_terminal) {
    auto handler = channel.on_terminal;
    handler(channel.id, reason);
  }
}

void ChannelMux::SetProtocolHandler(const std::string& protocol_id, InboundOpenHandler handler) {
  if (handler) {
    protocol_handlers_[protocol_id] = std::move(handler);
  } else {
    protocol_handlers_.erase(protocol_id);
  }
}

void ChannelMux::ClearProtocolHandlers() {
  protocol_handlers_.clear();
}

std::vector<std::function<void()>> ChannelMux::DetachAllChannels() {
  std::vector<std::function<void()>> notices;
  lifetime_.reset(); // every session bound here stops calling in, told yet or not
  scheduler_.Clear();
  if (uplink_) {
    uplink_->Forget(this);
  }
  held_.clear();
  held_total_ = 0;
  open_resends_.clear(); // nothing more goes on a link that went
  ack_resends_.clear();
  for (auto& [id, channel] : channels_) {
    channel.state = ChannelState::Closed;
    channel.on_data = nullptr;
    // exchange, not move: libc++ leaves a moved-from std::function holding a (cloned) small target, and
    // ~ChannelMux then told the session the mux died before this notice said the link dropped.
    if (auto handler = std::exchange(channel.on_terminal, nullptr)) {
      notices.push_back([handler = std::move(handler), channel_id = id]() { handler(channel_id, kLinkDroppedReason); });
    }
  }
  // A session bound to a channel with no record yet (bound before the peer's OPEN came, or its open still to come)
  // waits here: it is told as well, or it kept the freed mux and never heard its channel end.
  for (auto& [id, handler] : pending_terminal_handlers_) {
    if (auto taken = std::exchange(handler, nullptr)) {
      notices.push_back([handler = std::move(taken), channel_id = id]() { handler(channel_id, kLinkDroppedReason); });
    }
  }
  pending_handlers_.clear();
  pending_terminal_handlers_.clear();
  pending_open_data_.clear();
  return notices;
}

Roe<void> ChannelMux::DeliverPayload(ChannelRecord& channel, std::vector<uint8_t> payload) {
  // Copy before invoke ([A027]): parent may unbind / TearDown mid-callback.
  if (channel.on_data) {
    const auto handler = channel.on_data;
    (*handler)(channel.id, std::move(payload));
    return Roe<void>();
  }
  return Roe<void>();
}

Roe<void> ChannelMux::RefuseOpen(const ChannelFrame& frame, const uint8_t result) {
  // No record: the id stays free, and nothing is left behind for a request nobody reads.
  ChannelRecord refused;
  refused.id = frame.header.channel_id;
  refused.policy.cls = frame.open.channel_class;
  ChannelFrame nack;
  nack.header.frame_type = ChannelFrameType::OpenAck;
  nack.header.channel_id = frame.header.channel_id;
  nack.header.channel_seq = 0;
  nack.open_ack_result = result;
  pending_terminal_handlers_.erase(frame.header.channel_id);
  return SendFrame(nack, refused);
}

Roe<void> ChannelMux::HandleOpen(ChannelFrame frame) {
  if (channels_.contains(frame.header.channel_id)) {
    return Error("amp mux: duplicate open"); // a repeat: our OpenAck goes again on its own schedule
  }
  if (control_resend_ && frame.header.channel_id != kCapabilityChannelId && EndedRecently(frame.header.channel_id)) {
    return Error("amp mux: open for a channel that ended here"); // a repeat that came late: not a new channel
  }
  if (frame.header.channel_id != kCapabilityChannelId) {
    // Dual-open scheme (ctor): the local side's own opens use odd ids if we are the session
    // initiator, even otherwise — so a genuine peer's opens must land on the opposite parity.
    const bool we_use_odd = next_dynamic_id_ % 2 == 1;
    const bool remote_id_is_odd = frame.header.channel_id % 2 == 1;
    if (remote_id_is_odd == we_use_odd) {
      return RefuseOpen(frame, kOpenAckBadIdParity);
    }
  }
  if (frame.header.channel_id != kCapabilityChannelId && !TakeOpenBudget()) {
    ++opens_over_budget_;
    if (on_open_over_budget_) {
      on_open_over_budget_();
    }
    return RefuseOpen(frame, kOpenAckTooManyChannels);
  }
  if (channels_.size() >= tuning_.max_concurrent_channels) {
    return RefuseOpen(frame, kOpenAckTooManyChannels);
  }
  const bool handled = frame.header.channel_id == kCapabilityChannelId ||
                       protocol_handlers_.contains(frame.open.protocol_id) ||
                       pending_handlers_.contains(frame.header.channel_id);
  if (refuse_unhandled_opens_ && !handled) {
    return RefuseOpen(frame, kOpenAckNoHandler);
  }
  ChannelRecord rec;
  rec.id = frame.header.channel_id;
  rec.protocol_id = frame.open.protocol_id;
  rec.policy.cls = frame.open.channel_class;
  if (frame.open.max_message_bytes > 0) {
    const size_t offered = frame.open.max_message_bytes;
    const size_t ceiling = LocalMaxMessageBytesCeiling(rec.policy.cls);
    rec.policy.max_message_bytes = offered > ceiling ? ceiling : offered;
  }
  rec.reassembly = ReassemblyFor(rec.policy);
  rec.state = ChannelState::Open;
  channels_.emplace(rec.id, std::move(rec));
  if (auto it = pending_handlers_.find(frame.header.channel_id); it != pending_handlers_.end()) {
    channels_.at(frame.header.channel_id).on_data = SharedHandler(std::move(it->second));
    pending_handlers_.erase(it);
  }
  if (auto it = pending_terminal_handlers_.find(frame.header.channel_id); it != pending_terminal_handlers_.end()) {
    channels_.at(frame.header.channel_id).on_terminal = std::move(it->second);
    pending_terminal_handlers_.erase(it);
  }

  const uint32_t taken_id = frame.header.channel_id;
  auto sent = SendOpenAck(channels_.at(taken_id));
  if (!sent) {
    return sent;
  }
  // Found again: the opener's answer can come within the send (a RESET ends the record).
  const auto* taken = ChannelById(taken_id);
  if (!taken) {
    return Roe<void>(); // it ended within the send: nobody is told of it
  }
  if (taken_id != kCapabilityChannelId) {
    StartControlResend(ack_resends_, *taken);
  }
  if (const auto it = protocol_handlers_.find(frame.open.protocol_id); it != protocol_handlers_.end()) {
    if (it->second) {
      it->second(frame.header.channel_id, frame.open.protocol_id);
    }
  }
  return Roe<void>();
}

Roe<void> ChannelMux::HandleOpenAck(ChannelFrame frame) {
  open_resends_.erase(frame.header.channel_id);
  auto* channel = ChannelById(frame.header.channel_id);
  if (!channel) {
    return Error("amp mux: open ack for unknown channel");
  }
  if (frame.open_ack_result != 0) {
    if (frame.open_ack_result == kOpenAckNoHandler) {
      refused_no_handler_.push_back(frame.header.channel_id);
      if (refused_no_handler_.size() > kRefusalsKept) {
        refused_no_handler_.pop_front();
      }
    }
    channel->state = ChannelState::Closed;
    pending_open_data_.erase(frame.header.channel_id);
    NotifyTerminal(*channel, frame.open_ack_result == kOpenAckNoHandler ? kOpenRejectedNoHandler : "open rejected");
    NoteEnded(frame.header.channel_id);
    channels_.erase(frame.header.channel_id);
    return Error("amp mux: open rejected");
  }
  if (control_resend_ && channel->state != ChannelState::Opening) {
    return Roe<void>(); // one sent again, or behind the peer's first frame: the channel opened, or this end closed it
  }
  channel->state = ChannelState::Open;
  FlushPendingOpenData(frame.header.channel_id);
  return Roe<void>();
}

void ChannelMux::FlushPendingOpenData(const uint32_t channel_id) {
  auto it = pending_open_data_.find(channel_id);
  if (it == pending_open_data_.end()) {
    return;
  }
  auto payload = std::move(it->second);
  pending_open_data_.erase(it);
  (void)SendData(channel_id, std::move(payload));
}

Roe<void> ChannelMux::DispatchFrame(ChannelFrame frame) {
  auto* channel = ChannelById(frame.header.channel_id);
  if (!channel && frame.header.frame_type != ChannelFrameType::Open) {
    return Error("amp mux: unknown channel");
  }

  switch (frame.header.frame_type) {
    case ChannelFrameType::Open:
      return HandleOpen(std::move(frame));
    case ChannelFrameType::OpenAck:
      return HandleOpenAck(std::move(frame));
    case ChannelFrameType::Reset:
      if (channel) {
        // The peer reads no more of this channel: what waits for window space would be sent for nothing
        // (a request it refused early can be megabytes).
        DropQueued(frame.header.channel_id);
        channel->state = ChannelState::Closed;
        NotifyTerminal(*channel, PeerResetReason(frame.reset_code));
        NoteEnded(frame.header.channel_id);
        channels_.erase(frame.header.channel_id);
      }
      return Roe<void>();
    case ChannelFrameType::Close:
      if (channel) {
        DropQueued(frame.header.channel_id); // as for Reset: the channel is gone on both sides
        channel->state = ChannelState::Closed;
        NotifyTerminal(*channel, "peer_close");
        NoteEnded(frame.header.channel_id);
        channels_.erase(frame.header.channel_id);
      }
      return Roe<void>();
    case ChannelFrameType::Data:
      if (!channel || channel->state != ChannelState::Open) {
        return Error("amp mux: data on closed channel");
      }
      if (QosForClass(channel->policy.cls) == adp::QosClass::Reliable) {
        if (frame.header.channel_seq != channel->rx_seq) {
          return Error("amp mux: out of order seq");
        }
        channel->rx_seq += 1;
      }
      channel->read_clock_ms = -1;
      return DeliverPayload(*channel, std::move(frame.payload));
    case ChannelFrameType::Frag: {
      if (!channel || channel->state != ChannelState::Open) {
        return Error("amp mux: frag on closed channel");
      }
      if (QosForClass(channel->policy.cls) == adp::QosClass::Reliable) {
        if (frame.header.channel_seq != channel->rx_seq) {
          return Error("amp mux: out of order frag seq");
        }
        channel->rx_seq += 1;
      }
      channel->read_clock_ms = -1;
      auto assembled = channel->reassembly.Push(frame.frag, now_ms_ ? now_ms_() : 0);
      if (!assembled) {
        const uint32_t id = channel->id;
        TerminalHandler handler = channel->on_terminal; // ResetChannel erases the record
        (void)ResetChannel(id);
        if (handler) {
          handler(id, kBadMessageReason);
        }
        return assembled.error();
      }
      if (!assembled->has_value()) {
        return Roe<void>();
      }
      return DeliverPayload(*channel, std::move(**assembled));
    }
    default:
      return Error("amp mux: unhandled frame type");
  }
}

Roe<void> ChannelMux::OnFrameInbound(const std::span<const uint8_t> wire) {
  auto frame = ChannelWire::Decode(wire);
  if (!frame) {
    return frame.error();
  }
  if (!ChannelWire::IsKnownFrameType(frame->header.frame_type)) {
    return AnswerUnknownFrame(*frame);
  }
  return AcceptFrame(std::move(*frame));
}

Roe<void> ChannelMux::AcceptFrame(ChannelFrame frame) {
  const uint32_t id = frame.header.channel_id;
  const ChannelFrameType type = frame.header.frame_type;
  if (!ack_resends_.empty() && type != ChannelFrameType::Open) {
    ack_resends_.erase(id); // the opener spoke on it: it has our OpenAck, or its channel opened without it
  }
  const bool sequenced =
      type == ChannelFrameType::Data || type == ChannelFrameType::Frag || type == ChannelFrameType::Close;
  if (!sequenced) {
    if (type == ChannelFrameType::Reset) {
      DropHeld(id); // abort: what it held is moot
    }
    auto handled = DispatchFrame(std::move(frame));
    if (type == ChannelFrameType::Open || type == ChannelFrameType::OpenAck) {
      if (ChannelById(id)) {
        DrainHeld(id); // what came before the open (or its ack) goes now, in order
      } else {
        DropHeld(id); // refused: its frames have nowhere to go
      }
    }
    return handled;
  }
  auto* channel = ChannelById(id);
  if (control_resend_ && channel && channel->state == ChannelState::Opening && channel->dynamic &&
      QosForClass(channel->policy.cls) != adp::QosClass::Reliable &&
      (type == ChannelFrameType::Data || type == ChannelFrameType::Frag)) {
    // A lossy channel we are opening, and the peer sends on it: only the end that took our OPEN can (a refusal is an
    // OpenAck with its result, never data), and our id is never used again. It opens as with the OpenAck, lost on the
    // way or behind; one that comes later finds it open. The frame waits with what came ahead of it (a CLOSE sent
    // after it), so all are read in the peer's order.
    open_resends_.erase(id);
    if (auto held = HoldFrame(std::move(frame)); !held) {
      return held;
    }
    channel->state = ChannelState::Open;
    FlushPendingOpenData(id);
    DrainHeld(id);
    return Roe<void>();
  }
  if (!channel || channel->state == ChannelState::Opening) {
    if (!channel && EndedRecently(id)) {
      return Error("amp mux: frame for a channel that ended"); // late: nothing to hold it for
    }
    return HoldFrame(std::move(frame)); // its OPEN (or our OPEN's ack) is still on the way
  }
  if (channel->state != ChannelState::Open || QosForClass(channel->policy.cls) != adp::QosClass::Reliable) {
    return DispatchFrame(std::move(frame)); // a lossy channel keeps no order; a closing one answers as before
  }
  const uint32_t seq = frame.header.channel_seq;
  if (seq < channel->rx_seq) {
    return Roe<void>(); // had it already
  }
  if (seq > channel->rx_seq) {
    return HoldFrame(std::move(frame)); // an earlier one of this channel is still on the way
  }
  auto handled = DispatchFrame(std::move(frame));
  DrainHeld(id);
  return handled;
}

Roe<void> ChannelMux::HoldFrame(ChannelFrame frame) {
  const uint32_t id = frame.header.channel_id;
  Held& held = held_[id];
  if (held.by_seq.size() >= kMaxHeldPerChannel || held_total_ >= kMaxHeldTotal) {
    // More than an honest peer's window: this side can no longer follow the channel.
    DropHeld(id);
    if (auto* channel = ChannelById(id)) {
      TerminalHandler handler = channel->on_terminal; // ResetChannel erases the record
      (void)ResetChannel(id);
      if (handler) {
        handler(id, kBadMessageReason);
      }
    }
    return Error("amp mux: too many frames held for one channel's order");
  }
  if (held.by_seq.empty()) {
    held.since_ms = NowMs();
  }
  if (held.by_seq.emplace(frame.header.channel_seq, std::move(frame)).second) {
    ++held_total_;
  }
  return Roe<void>();
}

void ChannelMux::DrainHeld(const uint32_t channel_id) {
  for (;;) {
    const auto it = held_.find(channel_id);
    if (it == held_.end()) {
      return;
    }
    auto* channel = ChannelById(channel_id);
    if (!channel) {
      DropHeld(channel_id); // it ended (a CLOSE among them, or a reset)
      return;
    }
    if (channel->state != ChannelState::Open) {
      return;
    }
    auto& by_seq = it->second.by_seq;
    const bool reliable = QosForClass(channel->policy.cls) == adp::QosClass::Reliable;
    // Already had: gone. Then the next in order (a lossy channel's: the lowest held).
    while (reliable && !by_seq.empty() && by_seq.begin()->first < channel->rx_seq) {
      by_seq.erase(by_seq.begin());
      --held_total_;
    }
    if (by_seq.empty() || (reliable && by_seq.begin()->first != channel->rx_seq)) {
      if (by_seq.empty()) {
        held_.erase(it);
      }
      return;
    }
    ChannelFrame next = std::move(by_seq.begin()->second);
    by_seq.erase(by_seq.begin());
    --held_total_;
    if (by_seq.empty()) {
      held_.erase(it);
    }
    (void)DispatchFrame(std::move(next)); // a handler may send, close or reset: looked up again each round
  }
}

void ChannelMux::DropHeld(const uint32_t channel_id) {
  const auto it = held_.find(channel_id);
  if (it == held_.end()) {
    return;
  }
  held_total_ -= it->second.by_seq.size();
  held_.erase(it);
}

bool ChannelMux::EndedRecently(const uint32_t channel_id) const {
  return std::find(ended_recently_.begin(), ended_recently_.end(), channel_id) != ended_recently_.end();
}

Roe<void> ChannelMux::SendOpen(ChannelRecord& channel) {
  ChannelFrame frame;
  frame.header.frame_type = ChannelFrameType::Open;
  frame.header.channel_id = channel.id;
  frame.header.channel_seq = 0;
  frame.open.protocol_id = channel.protocol_id;
  frame.open.channel_class = channel.policy.cls;
  const size_t max_bytes = channel.policy.max_message_bytes;
  frame.open.max_message_bytes = max_bytes > 0xFFFFFFFFu ? 0xFFFFFFFFu : static_cast<uint32_t>(max_bytes);
  return SendFrame(frame, channel);
}

Roe<void> ChannelMux::SendOpenAck(ChannelRecord& channel) {
  ChannelFrame ack;
  ack.header.frame_type = ChannelFrameType::OpenAck;
  ack.header.channel_id = channel.id;
  ack.header.channel_seq = 0;
  ack.open_ack_result = 0;
  return SendFrame(ack, channel);
}

void ChannelMux::PruneControlResends() {
  std::erase_if(open_resends_, [this](const auto& entry) {
    const auto* channel = ChannelById(entry.first);
    return !channel || channel->state != ChannelState::Opening;
  });
  std::erase_if(ack_resends_, [this](const auto& entry) {
    const auto* channel = ChannelById(entry.first);
    return !channel || channel->state != ChannelState::Open;
  });
}

void ChannelMux::StartControlResend(std::map<uint32_t, ControlResend>& resends, const ChannelRecord& channel) {
  if (!control_resend_ || QosForClass(channel.policy.cls) == adp::QosClass::Reliable) {
    return; // a Reliable channel's OPEN and OpenAck go on the link's reliable path
  }
  PruneControlResends();
  if (open_resends_.size() + ack_resends_.size() >= kControlResendChannelsAtMost) {
    return; // sent once, as a lossy frame
  }
  resends[channel.id] = ControlResend{NowMs() + kControlResendFirstMs, kControlResendFirstMs, 0};
}

void ChannelMux::TickControlResends(const int64_t now_ms) {
  PruneControlResends();
  // The due ids first, then the sends: a send can come back at once (its answer erases the entry).
  const auto tick = [this, now_ms](std::map<uint32_t, ControlResend>& resends, const bool open) {
    std::vector<uint32_t> due;
    for (auto& [id, resend] : resends) {
      if (now_ms >= resend.next_ms) {
        due.push_back(id);
        ++resend.sent;
        resend.wait_ms *= 2;
        resend.next_ms = now_ms + resend.wait_ms;
      }
    }
    for (const uint32_t id : due) {
      auto it = resends.find(id);
      if (it == resends.end()) {
        continue;
      }
      if (it->second.sent >= kControlResendsAtMost) {
        resends.erase(it);
      }
      auto* channel = ChannelById(id);
      if (channel && channel->state == (open ? ChannelState::Opening : ChannelState::Open)) {
        (void)(open ? SendOpen(*channel) : SendOpenAck(*channel));
      }
    }
  };
  tick(open_resends_, true);
  tick(ack_resends_, false);
}

void ChannelMux::NoteEnded(const uint32_t channel_id) {
  ended_recently_.push_back(channel_id);
  while (ended_recently_.size() > kEndedKept) {
    ended_recently_.pop_front();
  }
}

void ChannelMux::ExpireHeld(const int64_t now_ms) {
  for (auto it = held_.begin(); it != held_.end();) {
    const auto* channel = ChannelById(it->first);
    if ((!channel || channel->state != ChannelState::Open) &&
        now_ms - it->second.since_ms > tuning_.frag_assembly_timeout_ms) {
      held_total_ -= it->second.by_seq.size();
      it = held_.erase(it);
    } else {
      ++it;
    }
  }
}

Roe<void> ChannelMux::AnswerUnknownFrame(const ChannelFrame& frame) {
  const uint32_t id = frame.header.channel_id;
  const auto type = std::to_string(static_cast<unsigned>(frame.header.frame_type));
  if (id == kCapabilityChannelId) {
    // The link's own channel is never reset over a frame it may do without (Types.h: such a type must be optional).
    return Error("amp mux: unknown frame type " + type + " on channel 0, dropped");
  }
  if (auto* channel = ChannelById(id)) {
    // This side can no longer follow the channel: what the frame meant, and whether it took a seq, is unknown.
    TerminalHandler handler = channel->on_terminal; // ResetChannel erases the record
    (void)ResetChannel(id, kResetCodeUnknownFrameType);
    if (handler) {
      handler(id, kUnknownFrameTypeReason);
    }
    return Error("amp mux: unknown frame type " + type + ", channel reset");
  }
  // No such channel here: tell the sender all the same, so it stops waiting on an answer that will not come.
  ChannelRecord none;
  none.id = id;
  ChannelFrame reset;
  reset.header.frame_type = ChannelFrameType::Reset;
  reset.header.channel_id = id;
  reset.header.channel_seq = 0;
  reset.reset_code = kResetCodeUnknownFrameType;
  (void)SendFrame(reset, none);
  return Error("amp mux: unknown frame type " + type + " on an unknown channel");
}

void ChannelMux::AdvanceTxSeq(const uint32_t channel_id) {
  // A transport that delivers at once (tests, loopback) may close the channel during the send — the
  // peer's RESET, or a read-once reply — and erase its record: look it up again, never keep a pointer.
  if (auto* channel = ChannelById(channel_id)) {
    ++channel->tx_seq;
  }
}

namespace {

/** The origin of the message being sent, for its frames (ChannelMux::sending_origin_); the one before, after. */
class OriginScope {
public:
  OriginScope(TrafficOrigin& slot, const TrafficOrigin origin) : slot_(slot), before_(slot) { slot_ = origin; }
  ~OriginScope() { slot_ = before_; }
  OriginScope(const OriginScope&) = delete;
  OriginScope& operator=(const OriginScope&) = delete;

private:
  TrafficOrigin& slot_;
  TrafficOrigin before_;
};

} // namespace

Roe<void> ChannelMux::SendData(const uint32_t channel_id, const std::span<const uint8_t> payload,
                               const std::optional<TrafficClass> cls, const TrafficOrigin origin) {
  const OriginScope scope(sending_origin_, origin);
  auto* channel = ChannelById(channel_id);
  if (!channel || channel->state != ChannelState::Open) {
    return Error("amp mux: send on closed channel");
  }
  if (payload.size() > channel->policy.max_message_bytes) {
    return Error("amp mux: payload too large");
  }
  if (payload.size() > max_frame_bytes_ - kChannelHeaderBytes || !transport_) {
    return SendData(channel_id, std::vector<uint8_t>(payload.begin(), payload.end()), cls, origin); // fragments
  }
  ChannelHeader header;
  header.frame_type = ChannelFrameType::Data;
  header.channel_id = channel_id;
  header.channel_seq = channel->tx_seq;
  auto sent = SendWire(channel_id, QosForClass(channel->policy.cls), ChannelWire::EncodeData(header, payload),
                       MessageClass(channel_id, cls));
  if (!sent) {
    return sent.error();
  }
  AdvanceTxSeq(channel_id);
  return Roe<void>();
}

Roe<void> ChannelMux::SendData(const uint32_t channel_id, std::vector<uint8_t> payload,
                               const std::optional<TrafficClass> cls, const TrafficOrigin origin) {
  const OriginScope scope(sending_origin_, origin);
  auto* channel = ChannelById(channel_id);
  if (!channel || channel->state != ChannelState::Open) {
    return Error("amp mux: send on closed channel");
  }
  if (payload.size() > channel->policy.max_message_bytes) {
    return Error("amp mux: payload too large");
  }

  const size_t max_single = max_frame_bytes_ - kChannelHeaderBytes;
  if (payload.size() <= max_single) {
    ChannelFrame frame;
    frame.header.frame_type = ChannelFrameType::Data;
    frame.header.channel_id = channel_id;
    frame.header.channel_seq = channel->tx_seq;
    frame.payload = std::move(payload);
    const auto message_cls = MessageClass(channel_id, cls);
    channel = ChannelById(channel_id); // a raised channel's waiting frames may have gone (and a loopback answered)
    if (!channel || channel->state != ChannelState::Open) {
      return Error("amp mux: channel closed while sending");
    }
    auto sent = SendFrame(frame, *channel, message_cls);
    if (!sent) {
      return sent.error();
    }
    AdvanceTxSeq(channel_id);
    return Roe<void>();
  }

  const size_t chunk_bytes = max_frame_bytes_ - kChannelHeaderBytes - kChannelFragFieldsBytes;
  const size_t needed = (payload.size() + chunk_bytes - 1) / chunk_bytes;
  if (needed > kMaxFragmentsPerMessage) {
    // A wrapped count would send a message the peer can never assemble (a small link budget, a large message).
    return Error("amp mux: message needs more fragments than a frame counts");
  }
  const uint64_t msg_id = next_frag_msg_id_++;
  const auto frag_count = static_cast<uint16_t>(needed);
  // Fragments the window cannot take now wait in the send queue, so a message
  // larger than the window (or several at once) still goes out in full.
  const auto message_cls = MessageClass(channel_id, cls);
  channel = ChannelById(channel_id);
  if (!channel || channel->state != ChannelState::Open) {
    return Error("amp mux: channel closed while sending");
  }
  const adp::QosClass qos = QosForClass(channel->policy.cls);
  // Refuse up front rather than strand a partial message at the queue cap.
  if (qos == adp::QosClass::Reliable && scheduler_.Bytes() + payload.size() > tuning_.max_queued_bytes) {
    counters_->NoteRefused(EffectiveTrafficClass(channel->policy));
    return Error("amp mux: send queue full");
  }
  for (uint16_t i = 0; i < frag_count; ++i) {
    const size_t offset = static_cast<size_t>(i) * chunk_bytes;
    const size_t chunk_len = std::min(chunk_bytes, payload.size() - offset);
    ChannelHeader header;
    header.frame_type = ChannelFrameType::Frag;
    header.channel_id = channel_id;
    header.channel_seq = channel->tx_seq;
    auto wire = ChannelWire::EncodeFrag(header, msg_id, i, frag_count, static_cast<uint32_t>(payload.size()),
                                        std::span<const uint8_t>(payload.data() + offset, chunk_len));
    if (!wire) {
      return wire.error();
    }
    auto sent = SendWire(channel_id, qos, std::move(*wire), message_cls);
    if (!sent) {
      return sent.error();
    }
    // A transport that delivers at once (tests, loopback) may bring back the peer's RESET.
    channel = ChannelById(channel_id);
    if (!channel || channel->state != ChannelState::Open) {
      return Error("amp mux: channel closed while sending");
    }
    ++channel->tx_seq;
  }
  return Roe<void>();
}

Roe<void> ChannelMux::SetMaxFrameBytes(const size_t bytes) {
  if (bytes < kMinFrameBytes) {
    return Error("amp mux: frame budget below the minimum");
  }
  max_frame_bytes_ = bytes;
  return Roe<void>();
}

Roe<void> ChannelMux::ResetChannel(const uint32_t channel_id, const uint32_t code) {
  auto* channel = ChannelById(channel_id);
  if (!channel) {
    return Error("amp mux: reset unknown channel");
  }
  ChannelFrame frame;
  frame.header.frame_type = ChannelFrameType::Reset;
  frame.header.channel_id = channel_id;
  frame.header.channel_seq = channel->tx_seq++;
  frame.reset_code = code;
  channel->state = ChannelState::Closed;
  DropQueued(channel_id); // abort: unsent data is discarded
  auto sent = SendFrame(frame, *channel);
  NoteEnded(channel_id);
  channels_.erase(channel_id);
  return sent;
}

Roe<void> ChannelMux::CloseChannel(const uint32_t channel_id, std::string reason) {
  auto* channel = ChannelById(channel_id);
  if (!channel) {
    return Error("amp mux: close unknown channel");
  }
  ChannelFrame frame;
  frame.header.frame_type = ChannelFrameType::Close;
  frame.header.channel_id = channel_id;
  frame.header.channel_seq = channel->tx_seq++;
  frame.payload.assign(reason.begin(), reason.end());
  channel->state = ChannelState::Closing;
  return SendFrame(frame, *channel);
}

void ChannelMux::CountOpenChannels(std::unordered_map<std::string, size_t>& by_protocol) const {
  for (const auto& [id, channel] : channels_) {
    if (channel.state == ChannelState::Open) {
      ++by_protocol[channel.protocol_id];
    }
  }
}

bool ChannelMux::HasOpenChannelsBesidesCapability() const {
  for (const auto& [id, channel] : channels_) {
    if (id != kCapabilityChannelId && channel.state == ChannelState::Open) {
      return true;
    }
  }
  return false;
}

bool ChannelMux::CarriesOnlyYieldingWork() const {
  for (const auto& [id, channel] : channels_) {
    if (id != kCapabilityChannelId && channel.state != ChannelState::Closed && !channel.policy.yielding) {
      return false;
    }
  }
  return true;
}

ChannelState ChannelMux::State(const uint32_t channel_id) const {
  if (const auto* ch = ChannelById(channel_id)) {
    return ch->state;
  }
  return ChannelState::Closed;
}

ChannelClass ChannelMux::Class(const uint32_t channel_id) const {
  if (const auto* ch = ChannelById(channel_id)) {
    return ch->policy.cls;
  }
  return ChannelClass::Control;
}

KeepaliveTier ChannelMux::ChannelsKeepaliveTier() const {
  KeepaliveTier tier = KeepaliveTier::None;
  for (const auto& [id, channel] : channels_) {
    (void)id;
    if (channel.state == ChannelState::Open || channel.state == ChannelState::Opening) {
      tier = std::max(tier, channel.policy.keepalive);
    }
  }
  return tier;
}

Roe<void> ChannelMux::SendCapabilityOffer(ChannelMux& mux, const CapabilityPayload& offer) {
  auto encoded = CapabilityCodec::Encode(offer);
  if (!encoded) {
    return encoded.error();
  }
  return SendCapabilityOfferBytes(mux, std::move(*encoded));
}

Roe<void> ChannelMux::SendCapabilityOfferBytes(ChannelMux& mux, std::vector<uint8_t> encoded) {
  if (!mux.ChannelById(kCapabilityChannelId)) {
    auto id = mux.OpenOutbound(kCapabilityProtocolId, CapabilityChannelPolicy(), kCapabilityChannelId);
    if (!id) {
      return id.error();
    }
  }
  const auto state = mux.State(kCapabilityChannelId);
  if (state == ChannelState::Open) {
    return mux.SendData(kCapabilityChannelId, std::move(encoded));
  }
  if (state == ChannelState::Opening) {
    // Async ADP: OpenAck arrives on a later pump; queue DATA until then.
    mux.pending_open_data_[kCapabilityChannelId] = std::move(encoded);
    return Roe<void>();
  }
  return Error("amp mux: capability channel not usable");
}

Roe<void> ChannelMux::InjectFrameForTest(const uint32_t channel_id, std::vector<uint8_t> frame) {
  if (!transport_) {
    return Error("amp mux: no transport");
  }
  auto* channel = ChannelById(channel_id);
  if (!channel || channel->state != ChannelState::Open) {
    return Error("amp mux: inject on closed channel");
  }
  last_send_qos_ = QosForClass(channel->policy.cls);
  last_send_cls_ = TrafficClassOf(channel_id);
  return transport_(last_send_qos_, std::move(frame));
}

void ChannelMux::ExpireIdleReaders(const int64_t now_ms) {
  std::vector<uint32_t> expired;
  for (auto& [id, channel] : channels_) {
    if (channel.policy.read_timeout.count() <= 0 || channel.state == ChannelState::Closed) {
      continue;
    }
    if (channel.read_clock_ms < 0) {
      channel.read_clock_ms = now_ms;
    } else if (now_ms - channel.read_clock_ms >= channel.policy.read_timeout.count()) {
      expired.push_back(id);
    }
  }
  for (const uint32_t id : expired) {
    auto* channel = ChannelById(id);
    if (!channel) {
      continue; // an earlier notice's handler closed it
    }
    TerminalHandler handler = channel->on_terminal; // ResetChannel erases the record
    (void)ResetChannel(id);
    if (handler) {
      handler(id, kReadTimeoutReason);
    }
  }
}

std::optional<int64_t> ChannelMux::NextTickDueMs(const int64_t now_ms) const {
  std::optional<int64_t> due;
  const auto note = [&due](const int64_t at) {
    if (!due || at < *due) {
      due = at;
    }
  };
  for (const auto& [id, held] : held_) {
    const auto* channel = ChannelById(id);
    if (!channel || channel->state != ChannelState::Open) {
      note(held.since_ms + tuning_.frag_assembly_timeout_ms + 1); // ExpireHeld
    }
  }
  for (const auto* resends : {&open_resends_, &ack_resends_}) {
    for (const auto& [_, resend] : *resends) {
      note(resend.next_ms); // TickControlResends
    }
  }
  if (scheduler_.Frames() > 0 && !UplinkLimited()) {
    note(now_ms); // with a limited uplink its pacer says when (UplinkPacer::NextDueMs)
  }
  for (const auto& [_, channel] : channels_) {
    if (const auto started = channel.reassembly.OldestStartedMs()) {
      const int64_t timeout =
          channel.reassembly.Lossy() ? kLossyFragAssemblyTimeoutMs : tuning_.frag_assembly_timeout_ms;
      note(*started + timeout + 1); // SweepExpired drops a partial older than the timeout
    }
    if (channel.policy.read_timeout.count() > 0 && channel.state != ChannelState::Closed) {
      note(channel.read_clock_ms < 0 ? now_ms : channel.read_clock_ms + channel.policy.read_timeout.count());
    }
  }
  return due;
}

void ChannelMux::Tick(const int64_t now_ms) {
  for (auto& [_, channel] : channels_) {
    channel.reassembly.SweepExpired(
        now_ms, channel.reassembly.Lossy() ? kLossyFragAssemblyTimeoutMs : tuning_.frag_assembly_timeout_ms);
  }
  ExpireIdleReaders(now_ms);
  TickControlResends(now_ms);
  ExpireHeld(now_ms);
  FlushQueued();
  scheduler_.Sweep(now_ms);
}

} // namespace pp::amp
