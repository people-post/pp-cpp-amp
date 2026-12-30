// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md): not installed, and not on a consumer's
// include path (v8). A host uses AmpStack and AmpRuntime instead.
#pragma once

#include "amp/L1/Connection.h"
#include "amp/L1/ReplayWindow.h"
#include "amp/L3/Capability.h"
#include "amp/L3/ChannelMux.h"
#include "amp/L3/ChannelSession.h"
#include "amp/link/CarrierLane.h"
#include "amp/link/CodedFailure.h"
#include "amp/link/LinkEvents.h"
#include "amp/link/LinkIdentity.h"
#include "amp/link/MshAdpHandshake.h"
#include "amp/link/Types.h"
#include "amp/L2/Session.h"
#include "amp/L2/Types.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace pp::amp {

class PeerLink;

/**
 * Host ports PeerLink needs — owned by the consumer (PeerLink), installed by the
 * composition root (PeerLinkManager). Speaks link needs, not manager types.
 * A lower peer must not `#include` a higher one.
 */
struct PeerLinkHostPorts {
  /** Wall/clock for handshake start and mux timers. */
  std::function<int64_t()> now_ms;
  /** Derive authenticated PeerId from MSH identity public key (empty → fingerprint fallback). */
  std::function<std::string(const ByteVector& identity_public_key)> derive_peer_id;
  /**
   * After mux attach: return false if this link lost dual-dial election and must demote.
   * Host schedules drop; PeerLink does not call DropLink itself.
   */
  std::function<bool(PeerLink& link)> on_established;
  /** Request parent erase of this link (by handle — its key may be reused) after the stack unwinds (A027). */
  std::function<void(LinkHandle link)> schedule_drop;
  /** Request parent erase of a Connected link whose connection closed (deferred like schedule_drop). */
  std::function<void(LinkHandle link)> schedule_drop_closed;
  /** Dual-dial: adopt the loser's dial alias onto the surviving Connected link of its kind (`transport`). */
  std::function<void(std::string remote_peer_id, std::string dial_alias, TransportClass transport)>
      schedule_adopt_alias;
  /** True if a Connected link of kind `transport` (direct or relayed) exists for remote PeerId. */
  std::function<bool(const std::string& remote_peer_id, TransportClass transport)> has_other_connected;
};

/** One ADP association + AMP session + channel mux to a remote peer. Io-thread affine.
 *  Carrier-backed links ([A024]) use a bridged ChannelSession instead of ADP Connection. */
class PeerLink {
public:
  enum class Err : int32_t {
    Ok = 0,
    NoConnection,
    TransportFailed,
    TransportUnavailable,
    HandshakeFailed,
    DialTimeout,
    CarrierClosed,
    CarrierEnqueueFailed,
    DualDialLost,
    NotConnected,
    RekeyInFlight,
    Ch0NotOpen,
    /** The peer answered with version negotiation: it speaks another wire version. */
    VersionMismatch,
    Generic,
  };

  using Failure = CodedFailure<Err>;
  using LinkRoe = CodedRoe<void, Err>;
  using CompleteCb = std::function<void(LinkRoe)>;

  PeerLink(std::string peer_key, std::string remote_peer_id, bool outbound, std::shared_ptr<adp::Connection> connection,
           MshIdentity local_identity, PeerLinkHostPorts host);

  /** Nested Session over circuit carrier (no ADP Connection). */
  PeerLink(std::string peer_key, std::string remote_peer_id, bool outbound, std::shared_ptr<ChannelSession> carrier,
           MshIdentity local_identity, PeerLinkHostPorts host);

  ~PeerLink();

  PeerLink(const PeerLink&) = delete;
  PeerLink& operator=(const PeerLink&) = delete;

  void StartOutboundHandshake(CompleteCb on_established);
  void StartInboundHandshake(CompleteCb on_established);

  void HandleAdpPayload(std::span<const uint8_t> payload);

  PeerLinkPhase Phase() const { return phase_; }
  bool IsOutbound() const { return outbound_; }
  bool IsCarrierBacked() const { return carrier_ != nullptr; }
  TransportClass Transport() const { return IsCarrierBacked() ? TransportClass::Carrier : TransportClass::Adp; }
  LinkId Id() const { return link_id_; }
  uint32_t Generation() const { return generation_; }
  LinkHandle Handle() const { return LinkHandle{link_id_, generation_}; }
  const std::string& PeerKey() const { return peer_key_; }
  const std::string& RemotePeerId() const { return remote_peer_id_; }
  /** Came up through a punch (BurstDial) — set by the manager at establish. */
  bool Punched() const { return punched_; }
  void MarkPunched() { punched_ = true; }
  /** Dialed for yielding work and not claimed by the host's own since (LinkWork; the manager sets and clears it). */
  bool IsYielding() const { return yielding_; }
  void SetYielding(const bool yielding) { yielding_ = yielding; }
  const ByteVector& RemoteIdentityPublicKey() const { return remote_identity_public_key_; }
  adp::Connection* ConnectionOrNull() { return connection_.get(); }
  const adp::Connection* ConnectionOrNull() const { return connection_.get(); }
  ChannelMux* Mux() { return mux_.get(); }
  const ChannelMux* Mux() const { return mux_.get(); }
  Session* GetSession() { return session_.get(); }
  ChannelSession* Carrier() { return carrier_.get(); }
  const ChannelSession* Carrier() const { return carrier_.get(); }
  /** Carrier-backed: the link its carrier channel is on (set as it is built; LinkSnapshotEx::carrier_remote). */
  LinkHandle CarriedOn() const { return carried_on_; }
  void SetCarriedOn(LinkHandle via) { carried_on_ = via; }

  const CapabilityPayload* RemoteCapability() const { return remote_capability_ ? &*remote_capability_ : nullptr; }

  void MarkWarm();
  void MarkHot();
  void ClearWarm();
  /** Kept alive (warm or hot) by a product mark, a channel open on it, or a link it carries. */
  bool IsWarm() const { return GetKeepaliveTier() != KeepaliveTier::None; }
  /**
   * The highest of the product mark (MarkWarm / MarkHot), the open channels' ChannelPolicy::keepalive and the
   * tier of the carrier-backed links riding this link's mux (SetCarriedKeepaliveTier).
   */
  KeepaliveTier GetKeepaliveTier() const;
  /** The product mark alone (what MarkWarm / MarkHot / ClearWarm set). */
  KeepaliveTier MarkedKeepaliveTier() const { return keepalive_tier_; }
  /**
   * The highest tier of the nested links carried over this link (PeerLinkManager sets it each sweep): a nested
   * link sends no keepalives of its own, so the link below it keeps the cadence its riders want.
   */
  void SetCarriedKeepaliveTier(KeepaliveTier tier) { carried_keepalive_tier_ = tier; }
  KeepaliveTier CarriedKeepaliveTier() const { return carried_keepalive_tier_; }
  /**
   * Nothing keeps the link alive any more (no mark, no channel asking) but it still announces a cadence:
   * tell the peer it stopped, as ClearWarm does, so both ends return to the cold window.
   */
  void StopKeepaliveIfUnheld();

  /** Scheduled keepalive announcing `interval_ms` (echo requested — docs/architecture/KEEPALIVE.md). */
  LinkRoe SendKeepalive(int64_t now_ms, uint32_t interval_ms);
  int64_t LastKeepaliveTxMs() const { return last_keepalive_tx_ms_; }
  void SetLastKeepaliveTxMs(int64_t ms) { last_keepalive_tx_ms_ = ms; }

  /**
   * Network changed under this link (PeerLinkManager::OnNetworkChanged): it is probed until an
   * authenticated packet arrives after `SuspectSinceMs()`, and evicted if none does within the grace.
   */
  void MarkSuspect(int64_t now_ms) {
    suspect_since_ms_ = now_ms;
    suspect_rx_count_ = connection_ ? connection_->AuthRxCount() : 0;
    last_probe_ms_ = 0;
    suspect_from_verify_ = false;
  }
  /**
   * Asked to prove it is alive (PeerLinkManager::VerifyLink, or its sends went unanswered for its cold window): the
   * same probing, its own drop reason.
   */
  void MarkVerifying(int64_t now_ms) {
    if (suspect_since_ms_ != 0) {
      return; // already probing (a network change): that verdict answers this too
    }
    suspect_since_ms_ = now_ms;
    suspect_rx_count_ = connection_ ? connection_->AuthRxCount() : 0;
    last_probe_ms_ = 0;
    suspect_from_verify_ = true;
  }
  bool SuspectFromVerify() const { return suspect_from_verify_; }
  void ClearSuspect() {
    suspect_since_ms_ = 0;
    suspect_from_verify_ = false;
  }
  /** 0 when not suspect. */
  int64_t SuspectSinceMs() const { return suspect_since_ms_; }
  /** Heard from since it was marked suspect: an authenticated packet arrived after the mark (by count, not time). */
  bool HeardSinceSuspect() const { return connection_ && connection_->AuthRxCount() > suspect_rx_count_; }
  int64_t LastProbeMs() const { return last_probe_ms_; }
  /** Echo-requesting keepalive at the link's current cadence (ADP only). */
  LinkRoe SendProbe(int64_t now_ms);

  void RequestSessionRekey(std::function<void(Roe<void>)> on_complete);
  /**
   * Answer the peer's rekey requests at most once per `min_interval_ms` (A-ADV-07); one sooner is held until then.
   * `on_held` is told of each request held, `on_ack_ignored` of each ack nobody here asked for. 0: no limit.
   */
  void SetRekeyBudget(int64_t min_interval_ms, std::function<void()> on_held, std::function<void()> on_ack_ignored);
  /** When a held rekey request is answered (the sweep's deadline); std::nullopt when none is held. */
  std::optional<int64_t> HeldRekeyDueMs() const;
  /** Answer a held rekey request once its interval has passed (the sweep). */
  void TickHeldRekey(int64_t now_ms);
  void HandleSessionControl(std::span<const uint8_t> payload);

  /** Carrier-backed: resend unacked reliable-lane frames (Tick). */
  void TickCarrierLane(int64_t now_ms);
  /**
   * Carrier-backed initiator: resend the last handshake message when no reply came (Tick). A carrier is BestEffort
   * and nothing below resends: one lost message used to end the handshake at its dial budget (two lossy long legs
   * through a relay).
   */
  void TickCarrierHandshake(int64_t now_ms);
  /** First resend of a carrier handshake message after this; each next one waits twice as long, up to the max. */
  static constexpr int64_t kCarrierHandshakeResendMs = 500;
  static constexpr int64_t kCarrierHandshakeResendMaxMs = 1500;
  /**
   * Carrier-backed: the earliest Amp-clock ms TickCarrierHandshake or TickCarrierLane has something to send again
   * (std::nullopt: nothing waits) — the sweep's deadline for this link's resends.
   */
  std::optional<int64_t> CarrierResendDueMs() const;
  /** Carrier-backed: a reliable-lane frame ran out of attempts — the path is gone. */
  bool CarrierLaneFailed() const { return lane_ && lane_->Failed(); }

  /**
   * Carriers per tier (pp-specs traffic-classes TC008; pp-cpp-amp v9.2). `carrier`, another bridge to the peer through
   * the same hop, carries this link's `tier` (Immediate or Leftover) once it joins, with a lane and packet numbers of its
   * own, so the hop can forward the tier as such and a loss in one tier holds no other back; the first carrier keeps
   * the rest. The dialing end adds it once Connected. It joins once the peer's offer names kCarrierTiersFeature (a
   * Join, sent until the peer answers with its own; closed after kTierCarrierJoinAttempts), and is closed if the offer
   * does not. Until it joins, and once it ends, its tier rides the first carrier; what it sent and had no ack for is
   * sent there.
   */
  LinkRoe AddTierCarrier(TrafficTier tier, std::shared_ptr<ChannelSession> carrier);
  /**
   * The answering end: `carrier` came through the hop of this link's first carrier with `join` as its first frame. True
   * when the Join is this link's (its tag opens with this link's keys): the carrier is taken and the Join answered.
   */
  bool AcceptTierCarrier(const std::shared_ptr<ChannelSession>& carrier, std::span<const uint8_t> join);
  /** Whether `tier` rides a carrier of its own now. */
  bool TierCarrierJoined(TrafficTier tier) const;
  /** Whether the peer's offer names kCarrierTiersFeature. */
  bool PeerTakesCarrierTiers() const;
  /** Inner frames sent on the carrier of `tier` (Shared: the first carrier). */
  uint64_t CarrierFramesSent(TrafficTier tier) const { return carrier_frames_sent_[static_cast<size_t>(tier) - 1]; }
  /** Joins the dialing end sends before it gives a carrier up. */
  static constexpr int kTierCarrierJoinAttempts = 5;
  /** Unbind every carrier from its outer mux (the link goes while that mux still lives); tier carriers are closed. */
  void ReleaseCarrierHandlers();
  /** Orphan the carriers bound to `dying`, an outer link's mux about to go. */
  void OrphanCarriersOn(const ChannelMux* dying);
  /** A carrier's first frame, taken by the manager before this link existed (it looked for a Join first). */
  void HandleFirstCarrierFrame(std::span<const uint8_t> payload) { HandleCarrierFrame(payload); }

  int64_t HandshakeStartedMs() const { return handshake_started_ms_; }
  void FailHandshakeTimeout();
  /**
   * Its link is dropped while its handshake is under way: its dial ends with it, now, failing and naming `why`. Nothing
   * when the dial has already ended.
   */
  void EndDialWithDrop(const char* why);
  /**
   * Its link is dropped because another link to the same peer is connected: its handshake stops and its result is
   * never told (the dial it served is told by the manager, as ended for that other link). False when it had ended.
   */
  bool StopDialUntold();
  /** Its handshake's result is still to be told (the dial or accept that started it waits for it). */
  bool DialUnderWay() const { return establish_cb_ != nullptr; }
  /**
   * The peer closed the association during our handshake: it refused us, for the reason its Close gives. No
   * reason (a v6.0.0 peer) reads as before: refused, its link table most likely full (TransportFailed).
   */
  void FailRefused(const adp::ClosePayload& close = {});
  /** A queued send of its handshake found no route to the peer (Endpoint::FlushSends): the dial fails now. */
  void FailUnreachable();
  /** Its dial's peer speaks none of our wire version (`versions` from its negotiation reply). */
  void FailVersionMismatch(const std::vector<uint8_t>& versions);
  /** The peer speaks none of our MSH version (`versions` from its hello or its Close; `source` says which). */
  void FailMshVersionMismatch(std::vector<uint8_t> versions, const char* source);
  /** The last version mismatch this link failed on (wire or MSH, with who must update); unset otherwise. */
  const std::optional<VersionMismatchInfo>& LastVersionMismatch() const { return version_mismatch_; }
  /**
   * The association failed on the peer's word (DialAnswerKind): a Close, a reply naming versions we do not speak, a
   * handshake message from it that failed, or a handshake completed as another identity. Unset for a failure on this
   * side, a timeout, no route, and while the association has not failed. Where the packet came from is the
   * connection's (adp::Connection::TookOnlyFromOpenedAddress).
   */
  const std::optional<DialAnswerKind>& FailedOnPeersWord() const { return peers_word_; }
  void DemoteForScheduledDrop();

  /** Index / table ops — public so LinkTable needs no friendship into PeerLink. */
  void SetLinkIdentity(LinkId id, uint32_t generation) {
    link_id_ = id;
    generation_ = generation;
  }
  void RebindDialKey(std::string peer_key) { peer_key_ = std::move(peer_key); }

  /** How often a link reports the peer's best-effort arrivals back to it (receiver reports, v8.2). */
  static constexpr int64_t kReceiverReportIntervalMs = 100;
  /** Whether the peer's offer says it reads receiver reports (adp::kReceiverReportsFeature). */
  bool PeerReadsReceiverReports() const;
  /**
   * Send the peer a receiver report of its best-effort packets that arrived since the last one, at most every
   * kReceiverReportIntervalMs, on channel 0 as Control; only to a peer that reads them, over this link's own ADP
   * connection (a nested link's carrier reports for it).
   */
  void MaybeSendReceiverReport(int64_t now_ms);
  /** When MaybeSendReceiverReport next has one to send; nullopt: none waits. */
  std::optional<int64_t> ReceiverReportDueMs() const;
  /** The peer's receiver report (channel 0) on our best-effort packets. */
  void HandleReceiverReport(std::span<const uint8_t> payload);

  void ApplyRemoteCapability(CapabilityPayload payload) {
    remote_capability_ = std::move(payload);
    unreadable_capability_.reset();
    OnRemoteCapability();
  }
  /** The peer's offer did not decode: what its first byte was and why. */
  void NoteUnreadableCapability(UnreadableCapabilityOffer offer) { unreadable_capability_ = std::move(offer); }
  const UnreadableCapabilityOffer* UnreadableCapability() const {
    return unreadable_capability_ ? &*unreadable_capability_ : nullptr;
  }
  bool CapabilityExchangeStarted() const { return capability_exchange_started_; }
  void MarkCapabilityExchangeStarted() { capability_exchange_started_ = true; }
  bool CapabilityOfferSent() const { return capability_offer_sent_; }
  void MarkCapabilityOfferSent() { capability_offer_sent_ = true; }

  /** Exercises the MshChunk reassembly bound directly, without a live handshake. */
  Roe<std::optional<std::vector<uint8_t>>> PushMshChunkForTest(MshMessageType type, uint16_t index, uint16_t count,
                                                               std::span<const uint8_t> chunk) {
    return PushMshChunk(type, index, count, chunk);
  }

private:
  Roe<void> SendAdp(std::vector<uint8_t> payload, adp::QosClass qos);
  LinkRoe SendAdpLink(std::vector<uint8_t> payload, adp::QosClass qos);
  LinkRoe SendCarrierWire(std::vector<uint8_t> payload);
  /** A nested handshake's piece, on the first carrier, as Control: no deadline drops it while it waits. */
  LinkRoe SendCarrierHandshakeWire(std::vector<uint8_t> payload);
  /** On `carrier` (the first or a tier's), with `cls` for the outer link's scheduler (else the carrier's own class). */
  LinkRoe SendCarrierWireOn(ChannelSession* carrier, std::vector<uint8_t> payload,
                            std::optional<TrafficClass> cls = std::nullopt);
  void OnHandshakeComplete(Roe<MshAdpEstablished> established);
  void FinishEstablishment(MshAdpEstablished established);
  void FailAssociation(const Failure& failure);
  void FailAssociationMessage(const Error& error, Err code = Err::Generic);
  void AttachMuxTransport();
  void AttachCarrierFrameHandler();
  void HandleCarrierFrame(std::span<const uint8_t> payload);
  /** A carrier handshake message's piece (MshChunk): kept across resends until its message is whole. */
  void HandleCarrierMshChunk(std::span<const uint8_t> payload);
  void HandleLaneFrame(CarrierLane& lane, ChannelSession* via, AmpAdpPayloadKind kind,
                       std::span<const uint8_t> payload);
  void DeliverSealedCarrierWire(std::span<const uint8_t> wire);
  /** An opened frame to the mux, once Connected (a sealed packet before then is dropped; reliable ones resend). */
  void DeliverFrame(std::span<const uint8_t> frame);
  /**
   * A carrier-backed link's packet: [kind][number] then `frame` sealed with the session's keys (A029 H1), numbered in
   * the spaces of `spaces`' carrier (Shared: the first's).
   */
  Roe<std::vector<uint8_t>> SealCarrierFrame(adp::QosClass qos, std::span<const uint8_t> frame,
                                             TrafficTier spaces = TrafficTier::Shared);
  /** A carrier-backed link's frame budget: what one outer DATA frame carries, less the inner packet's wrapping. */
  size_t CarrierMaxFrameBytes() const;
  void FlushLaneBacklog();
  int64_t NowMs() const { return host_.now_ms ? host_.now_ms() : 0; }
  void StartHandshakeCommon(MshAdpHandshake::Role role, CompleteCb on_established);

  static Failure WrapConnectionFailure(const adp::Connection::Failure& child);

  /** A tier's carrier (carriers per tier): its session and lane; the dialing end's Join state until it joins. */
  struct TierCarrier {
    std::shared_ptr<ChannelSession> session;
    std::unique_ptr<CarrierLane> lane;
    bool joined = false;
    /** The dialing end: when its Join goes again (0: not now — joined, or waiting for the peer's offer). */
    int64_t join_at_ms = 0;
    int join_attempts = 0;
  };
  static size_t TierSlot(TrafficTier tier) { return tier == TrafficTier::Immediate ? 0 : 1; }
  static TrafficTier SlotTier(size_t slot) { return slot == 0 ? TrafficTier::Immediate : TrafficTier::Leftover; }
  /** `tier`'s carrier when it has joined; nullptr: the tier rides the first carrier. */
  TierCarrier* JoinedTierCarrier(TrafficTier tier);
  const TierCarrier* JoinedTierCarrier(TrafficTier tier) const;
  void AttachTierCarrierHandlers(size_t slot);
  void HandleTierCarrierFrame(size_t slot, std::span<const uint8_t> payload);
  /** Our Join on `slot`'s carrier; the dialing end counts it and sets when the next goes. */
  void SendJoin(size_t slot);
  bool JoinTagOpens(const CarrierJoin& join) const;
  /** `slot`'s carrier ends (closed, failed, or refused): its unacked frames go through the first carrier. */
  void DetachTierCarrier(size_t slot);
  /** The peer's offer came: tier carriers waiting for it join, or close when it names no kCarrierTiersFeature. */
  void OnRemoteCapability();

  /**
   * A carrier-backed link's replay windows: a hop between the two ends could replay an inner packet, and only the
   * window turns it away. The reliable one is wide: a lane resend arrives late, past newer best-effort traffic.
   */
  static constexpr size_t kCarrierBestEffortReplayWindow = 128;
  static constexpr size_t kCarrierReliableReplayWindow = 1024;

  LinkId link_id_;
  uint32_t generation_ = 0;
  std::string peer_key_;
  std::string remote_peer_id_;
  ByteVector remote_identity_public_key_;
  bool outbound_;
  std::shared_ptr<adp::Connection> connection_;
  std::shared_ptr<ChannelSession> carrier_;
  /** Carrier-backed only: reliable delivery for Reliable-class frames (CarrierLane). */
  std::unique_ptr<CarrierLane> lane_;
  /** Lane frames released in order before the mux existed (peer finished its handshake first). */
  std::vector<std::vector<uint8_t>> lane_backlog_;
  MshIdentity identity_;
  PeerLinkHostPorts host_;
  PeerLinkPhase phase_ = PeerLinkPhase::Handshaking;
  KeepaliveTier keepalive_tier_ = KeepaliveTier::None;
  KeepaliveTier carried_keepalive_tier_ = KeepaliveTier::None;
  int64_t last_keepalive_tx_ms_ = 0;
  int64_t suspect_since_ms_ = 0;
  uint64_t suspect_rx_count_ = 0;
  bool suspect_from_verify_ = false;
  int64_t last_probe_ms_ = 0;
  int64_t last_report_ms_ = 0;
  bool capability_exchange_started_ = false;
  bool capability_offer_sent_ = false;
  std::optional<CapabilityPayload> remote_capability_;
  std::optional<UnreadableCapabilityOffer> unreadable_capability_;
  std::optional<VersionMismatchInfo> version_mismatch_;
  std::optional<DialAnswerKind> peers_word_;

  std::unique_ptr<MshAdpHandshake> handshake_;
  /** Carrier-backed initiator: when the last handshake message goes again, and the wait after that. */
  int64_t carrier_msh_resend_at_ms_ = 0;
  int64_t carrier_msh_resend_interval_ms_ = 0;
  /**
   * Carrier-backed responder, once Connected: its Finished, sent again if the initiator's Finished comes again (ours
   * was lost). Cleared at the first sealed frame from the peer, which it sends only once it has ours.
   */
  std::vector<std::vector<uint8_t>> carrier_final_msh_;
  /** Shared with the connection, which seals and opens with it (adp::IPacketProtection). */
  std::shared_ptr<Session> session_;
  /** Carrier-backed only: inner packet numbers, per space (the nonce's), and their replay windows. */
  uint32_t carrier_tx_be_ = 0;
  uint32_t carrier_tx_rel_ = 0;
  adp::ReplayWindow carrier_rx_be_{kCarrierBestEffortReplayWindow, /*slide_on_gap=*/true};
  adp::ReplayWindow carrier_rx_rel_{kCarrierReliableReplayWindow, /*slide_on_gap=*/true};
  /** Carriers per tier: tier 1's and tier 3's (TierSlot). */
  std::array<TierCarrier, 2> tier_carriers_;
  /** Their packet spaces, kept past a carrier: what it sent may still come, late or through the first carrier. */
  struct TierSpaces {
    uint32_t tx_be = 0;
    uint32_t tx_rel = 0;
    adp::ReplayWindow rx_be{kCarrierBestEffortReplayWindow, /*slide_on_gap=*/true};
    adp::ReplayWindow rx_rel{kCarrierReliableReplayWindow, /*slide_on_gap=*/true};
  };
  std::array<TierSpaces, 2> tier_spaces_;
  std::array<uint64_t, 3> carrier_frames_sent_{};
  std::unique_ptr<ChannelMux> mux_;
  LinkHandle carried_on_{};
  ByteVector transcript_hash_;
  CompleteCb establish_cb_;

  MshMessageType msh_chunk_type_{};
  uint16_t msh_chunk_count_ = 0;
  std::vector<std::vector<uint8_t>> msh_chunk_parts_;
  size_t msh_chunk_bytes_ = 0;

  std::function<void(Roe<void>)> rekey_cb_;
  /** Ack the peer's rekey request to `target_epoch` and apply it. */
  void AnswerRekeyRequest(uint32_t target_epoch, int64_t now_ms);
  /** The rekey budget (SetRekeyBudget): its interval, the last rekey applied, a request held for it. */
  int64_t min_rekey_interval_ms_ = 0;
  std::optional<int64_t> last_rekey_ms_;
  std::optional<uint32_t> held_rekey_epoch_;
  /** The epoch our own request asked for, until its ack (an ack for no request is ignored under the budget). */
  std::optional<uint32_t> requested_rekey_epoch_;
  std::function<void()> on_rekey_held_;
  std::function<void()> on_rekey_ack_ignored_;
  int64_t handshake_started_ms_ = 0;
  Roe<std::optional<std::vector<uint8_t>>> PushMshChunk(MshMessageType type, uint16_t index, uint16_t count,
                                                        std::span<const uint8_t> chunk);
  bool punched_ = false;
  bool yielding_ = false;
};

} // namespace pp::amp
