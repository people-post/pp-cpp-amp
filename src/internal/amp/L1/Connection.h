// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md): not installed, and not on a consumer's
// include path (v8). A host uses AmpStack and AmpRuntime instead.
#pragma once

#include <algorithm>

#include "amp/L1/BestEffortFeedback.h"
#include "amp/L1/PathRateController.h"
#include "amp/L1/Clock.h"
#include "amp/L1/HmacBinder.h"
#include "amp/L1/PacketProtection.h"
#include "amp/L1/Types.h"
#include "amp/L1/CodedFailure.h"
#include "amp/L1/ReplayWindow.h"

#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace pp::adp {

class Endpoint;

struct OpenParams {
  PeerKey key;
  AssocId id{};
  bool mint_id = true; // if true, Endpoint mints id when id is all-zero
  IpEndpoint peer{};
  int64_t skew_ms = kDefaultSkewMs;
  size_t replay_window = kDefaultReplayWindow;
  size_t reliable_window = kDefaultReliableWindow;
  int64_t rtx_interval_ms = kDefaultRtxIntervalMs;
  int max_rtx = kDefaultMaxRtx;
  /** The reliable congestion limit a new connection starts at (tests that fill the whole window at once raise it). */
  size_t initial_reliable_cwnd = kInitialReliableCwnd;
  /** Liveness floor for a cold connection (see LivenessWindowMs). */
  int64_t alive_timeout_ms = kAliveTimeoutMs;

  /** Copy a deployment's transport tuning into these parameters. */
  void ApplyTuning(const AdpTuning& tuning) {
    reliable_window = tuning.reliable_window;
    replay_window = tuning.replay_window;
    rtx_interval_ms = tuning.rtx_interval_ms;
    max_rtx = tuning.max_rtx;
    skew_ms = tuning.skew_ms;
    alive_timeout_ms = tuning.alive_timeout_ms;
  }
  /**
   * Pre-auth hardening, lifted by UpgradeBinder once the association is real: retransmits cap
   * at kPreAuthMaxRtx instead of max_rtx (reflection amplification), and inbound Close /
   * Keepalive are ignored (both are trivially forgeable pre-auth — the binder key is still the
   * well-known pre-session key). Set by Endpoint for accepted connections and by
   * PeerLinkManager for its own outbound dials; explicit Open() calls (tests, and any other
   * direct L1 use) are unaffected.
   */
  bool reduce_rtx_until_authenticated = false;
  /**
   * A dialer's own association (PeerLinkManager's outbound dials; with
   * reduce_rtx_until_authenticated): before it authenticates, its handshake is resent on a doubling
   * interval up to kPreAuthDialMaxRtx times, and a Close from the peer is taken as a refusal — like
   * a TCP reset, forgeable only by one who sees the association id on the path, who could as well
   * drop the packets. Accepted associations still ignore a pre-auth Close.
   */
  bool dialer_backoff = false;
};

// ConnectionStats is in the supported L1/Types.h (v7.8); this header keeps naming it through its include.

class Connection : public std::enable_shared_from_this<Connection> {
public:
  enum class Err : int32_t {
    Ok = 0,
    Closed,
    PayloadTooLarge,
    SeqWrap,
    WindowFull,
    WireError,
    /** The send failed with no route to the peer (see PeerUnreachable). */
    Unreachable,
  };

  using Failure = CodedFailure<Err>;
  template <typename T>
  using Roe = CodedRoe<T, Err>;

  static Roe<std::shared_ptr<Connection>> Open(Endpoint& endpoint, OpenParams params);

  /**
   * Send the peer a Close and forget the association. `reason` rides the Close's payload (empty for Unspecified,
   * exactly as v6.0.0 sends it); `versions` only with CloseReason::UnsupportedMshVersion (the ones we speak).
   */
  void Close(CloseReason reason = CloseReason::Unspecified, std::span<const uint8_t> versions = {});
  /** Forget the association without a word to the peer (a full handshake backlog drops a hello silently). */
  void Abandon();
  bool IsClosed() const { return closed_; }
  /** The peer closed it (a Close received; before authentication, only on a dialer: a refusal). */
  bool PeerClosed() const { return peer_closed_; }
  /** Why the peer closed it (its Close's payload); Unspecified until PeerClosed, or from a v6.0.0 peer. */
  const ClosePayload& PeerClose() const { return peer_close_; }
  /** A send reported no route to the peer (IsUnreachableSendError): the association is unusable. */
  bool PeerUnreachable() const { return peer_unreachable_; }
  /** A send queued for later (Endpoint::FlushSends) found no route to the peer. */
  void MarkPeerUnreachable() { peer_unreachable_ = true; }
  /** A dialer's peer answered with version negotiation: it speaks none of our wire version. */
  bool PeerVersionMismatch() const { return peer_version_mismatch_; }
  /** The wire versions that peer said it speaks (empty unless PeerVersionMismatch). */
  const std::vector<uint8_t>& PeerWireVersions() const { return peer_wire_versions_; }
  /**
   * The endpoint received version negotiation naming this association. Only a dialer before authentication takes it
   * (it is unauthenticated: an established association ignores it, so a forged one cannot end a link).
   */
  void HandleVersionNegotiation(const std::vector<uint8_t>& versions, const IpEndpoint& from);
  /**
   * Every packet this association took came from the address it was opened to (OpenParams::peer): each packet that
   * passed its check (HMAC'd or sealed) and each version negotiation it took. False once one came from elsewhere.
   * Addresses are compared as IPv4 for an IPv4-mapped IPv6 address (::ffff:a.b.c.d), and an IPv6 address with its
   * scope: a link-local address opened without a scope does not match a packet that arrived with its interface's.
   */
  bool TookOnlyFromOpenedAddress() const { return !took_from_elsewhere_; }

  void SetPeerEndpoint(IpEndpoint peer);
  /**
   * Also lifts the pre-auth Reliable retransmit cap (see kPreAuthMaxRtx): a forged ClientHello
   * cannot make an unauthenticated association resend the same reflected packet 21x toward a
   * spoofed victim address.
   *
   * The key is read here and not kept (the binder keeps only its keyed HMAC state). Refused, with nothing changed,
   * unless it is kKeyBytes long (WireError).
   */
  Roe<void> UpgradeBinder(std::span<const uint8_t> key);

  /**
   * The session's keys, once the handshake made them (A029 H1): from here on data goes sealed (DataBestEffort /
   * DataReliable, the packet number as nonce) and plain data is refused, but for a duplicate of the handshake's own
   * reliable packets, acked so their sender stops resending.
   */
  void SetProtection(std::shared_ptr<const IPacketProtection> protection);
  bool Sealing() const { return protection_ != nullptr; }
  /** The HMAC key before UpgradeBinder (the pre-session key), kept for the handshake's own packets (see below). */
  bool HasPreUpgradeKeyForTest() const { return pre_upgrade_key_.has_value(); }
  /**
   * Where this association sends: the address it was opened to (an accepted one: where its first datagram came from),
   * moved to a fresh packet's address once the association is authenticated (OnPathChange).
   */
  IpEndpoint PeerEndpoint() const { return peer_; }
  /**
   * Accepted, and its first datagram came from an endpoint this socket had sent nothing to in the last
   * Endpoint::kUnaskedWindowMs: no NAT state this host made let it in. False for an association this host opened.
   */
  bool UnaskedInbound() const { return unasked_inbound_; }
  void SetUnaskedInbound(bool unasked) { unasked_inbound_ = unasked; }
  /** Amp-clock ms of the last authenticated RX; 0 if none yet. */
  int64_t LastAuthRxMs() const { return last_auth_rx_ms_; }
  /**
   * Amp-clock ms it has been quiet since: the later of its last authenticated RX and the moment this side last let go
   * of its keepalive cadence (StopKeepalive). A link let go just now is not idle, however long it was quiet before.
   */
  int64_t QuietSinceMs() const { return std::max(last_auth_rx_ms_, let_go_ms_); }
  /**
   * Amp-clock ms of the first data packet sent since the last authenticated RX; 0 when nothing sent since is
   * unanswered. A link that sends and hears nothing back for PeerLinkConfig::unanswered_send_window is probed
   * (docs/architecture/KEEPALIVE.md).
   */
  int64_t UnansweredSinceMs() const { return unanswered_since_ms_; }
  /** Authenticated packets received so far: "heard since" by count, not by a clock's millisecond. */
  uint64_t AuthRxCount() const { return auth_rx_count_; }
  AssocId Id() const { return id_; }
  /** Io-thread affine, like the rest of the connection. */
  const ConnectionStats& Stats() const { return stats_; }

  Roe<void> Send(QosClass qos, std::span<const uint8_t> payload);

  /** Slots left before the next Reliable Send returns WindowFull. */
  size_t ReliableCreditsRemaining() const {
    const size_t window = ReliableWindowNow();
    if (outstanding_.size() >= window) {
      return 0;
    }
    return window - outstanding_.size();
  }
  /** How many reliable packets may be in flight now: reliable_window, under the congestion limit (v9.10). */
  size_t ReliableWindowNow() const {
    return std::max<size_t>(1, std::min(params_.reliable_window, static_cast<size_t>(cwnd_)));
  }

  void OnMessage(MessageHandler handler) { on_message_ = std::move(handler); }
  /** Called once a datagram has acknowledged reliable packets (window freed): queued sends may go now. */
  void OnReliableAcked(std::function<void()> handler) { on_reliable_acked_ = std::move(handler); }
  /** Called once when the connection closes — locally, by the peer, or refused: its owner drops it then. */
  void OnClosed(std::function<void()> handler) { on_closed_ = std::move(handler); }
  /** Reliable packets sent and not yet acknowledged or given up. */
  bool HasOutstanding() const { return !outstanding_.empty(); }
  void OnPathChange(PathChangeHandler handler) { on_path_change_ = std::move(handler); }

  /** Heard from within its liveness window, or let go less than the cold window ago (AliveUntilMs). */
  bool LooksAlive(int64_t now_ms) const;
  /**
   * The last ms it looks alive at: its last authenticated RX plus LivenessWindowMs, or, when this side let go of its
   * keepalive cadence since that RX (StopKeepalive), the moment it let go plus the cold window, whichever is later.
   * Letting go never shortens a link's life: a link quiet under a long cadence gets the cold window from the moment
   * it is let go, not from its last RX. Only the first let-go since an RX counts, so a cadence taken and dropped again
   * on a peer that is gone adds one cold window, not one each time. 0 if nothing was heard yet.
   */
  int64_t AliveUntilMs() const;
  /** max(kAliveTimeoutMs, 5/2 × max(local, peer keepalive interval)). */
  int64_t LivenessWindowMs() const;
  /** Interval the peer announced in its last keepalive (0 = none / stopped). */
  uint32_t PeerKeepaliveIntervalMs() const { return peer_keepalive_interval_ms_; }
  /** The cadence this side keeps alive at (0: cold — no keepalives, silence means idle). */
  uint32_t LocalKeepaliveIntervalMs() const { return local_keepalive_interval_ms_; }

  /**
   * Scheduled keepalive: announces our cadence (widens both sides' liveness window) and asks the
   * peer to echo, so the sender keeps receiving and NAT stays open in both directions.
   */
  Roe<void> SendKeepalive(int64_t now_ms, uint32_t interval_ms);
  /** Tier dropped to cold: tell the peer our cadence stopped (interval 0, no echo). */
  Roe<void> StopKeepalive(int64_t now_ms);
  /**
   * Liveness probe: a keepalive at our current cadence (unchanged) that asks for an echo. Used after
   * a local network change; the probe from our new address also moves the peer's path to it.
   */
  Roe<void> SendProbe(int64_t now_ms);

  /**
   * Receiver reports (BestEffortFeedback): this side's arrivals since the last report, to send the peer (nullopt: none),
   * and the peer's report on ours, which updates Stats() and gives the samples.
   */
  std::optional<ReceiverReport> TakeReceiverReport() { return feedback_.TakeReport(); }
  bool HasArrivalsToReport() const { return feedback_.HasArrivals(); }
  ReportFeedback OnReceiverReport(const ReceiverReport& report);
  /** The path's congestion controller (PathRateController): what it says now; a step if one is due. */
  PathEstimate PathEstimateNow(int64_t now_ms) const { return rate_controller_.Estimate(now_ms); }
  bool PathActive(int64_t now_ms) const { return rate_controller_.Active(now_ms); }
  void UpdatePathRate(int64_t now_ms);
  /** Whether the path's controller sets limits (PeerLinkConfig::congestion_control); it measures either way. */
  void SetCongestionControl(bool on) {
    rate_controller_.SetActing(on);
    stats_.path_limit_bytes_per_s = 0;
  }

  /** Drive retransmits / close drain. */
  void Tick(int64_t now_ms);
  /** When Tick next has a packet to resend or give up on (Amp-clock ms); nullopt: none in flight. */
  std::optional<int64_t> NextRetransmitMs() const;

  /** Called after HMAC+decode success, or once a sealed packet opened. */
  void HandleAuthenticated(const WirePacket& pkt, const IpEndpoint& from, int64_t now_ms);

  /** Verify HMAC and decode, or open a sealed packet; then HandleAuthenticated. */
  void HandleDatagram(const IpEndpoint& from, std::span<const uint8_t> datagram, int64_t now_ms);

  const HmacBinder& Binder() const { return binder_; }
  /** Out-of-order Reliable payloads currently held awaiting the gap to fill. */
  size_t ReliableHoldSizeForTest() const { return rx_rel_hold_.size(); }

private:
  bool unasked_inbound_ = false;
  Connection(Endpoint& endpoint, OpenParams params);

  Roe<void> SendPacket(PacketType type, uint32_t seq, std::span<const uint8_t> payload, int64_t now_ms,
                       const PeerKey* key = nullptr);
  /** A sealed packet: its clear header, then `payload` sealed by protection_ under (space, number = seq). */
  Roe<std::vector<uint8_t>> SealDatagram(PacketType type, uint32_t seq, std::span<const uint8_t> payload) const;
  /** Open a sealed datagram into a WirePacket (seq = its number), or fail: forged, or no keys yet. */
  Roe<WirePacket> OpenDatagram(std::span<const uint8_t> datagram, int64_t now_ms) const;
  /** Plain data after the session has keys: only a handshake duplicate passes (to be acked), else dropped. */
  bool RefusePlainAfterKeys(const WirePacket& pkt);
  /**
   * A datagram that fails the current key but passes the pre-upgrade one. The handshake straddles the upgrade: the
   * end that finishes first upgrades while its last handshake packet (and the peer's ack of it) may still be in
   * flight under the old key. Taken only to settle those packets — an ack of one we sent under the old key, or a
   * duplicate of the peer's (acked, never delivered again). The pre-session key is public, so nothing else from it
   * is trusted: no delivery, no liveness, no path move.
   */
  void HandlePreUpgradeKeyPacket(const WirePacket& pkt, int64_t now_ms);
  Roe<void> SendPacketAsFailure(PacketType type, uint32_t seq, std::span<const uint8_t> payload, int64_t now_ms);
  uint32_t TruncTs(int64_t now_ms) const;
  bool AcceptSkew(uint32_t ts, int64_t now_ms) const;
  /**
   * A fresh packet came from `from`: an association with no peer address takes it; any other moves its peer to it
   * only once authenticated (the binder key upgraded, UpgradeBinder), so a handshake keeps sending where it began.
   */
  void MaybeLearnPath(const IpEndpoint& from);
  /** A fresh authenticated packet came at `now_ms`: tell the endpoint when its peer is outside (NoteHeardOutside). */
  void NoteHeard(int64_t now_ms);
  /** Deliver contiguous Reliable payloads only (hold OOO until the gap fills). */
  void DeliverReliableInOrder();

  Endpoint* endpoint_ = nullptr;
  AssocId id_{};
  HmacBinder binder_;
  std::shared_ptr<const IPacketProtection> protection_;
  /** Plain datagrams taken before protection_ (PreSessionBudget::per_association). */
  uint32_t plain_rx_before_keys_ = 0;
  /** Set by the first UpgradeBinder: the key the handshake's packets went out under (params_.key, public). */
  std::optional<PeerKey> pre_upgrade_key_;
  IpEndpoint peer_{};
  OpenParams params_;
  bool closed_ = false;
  bool peer_closed_ = false;
  ClosePayload peer_close_;
  bool peer_unreachable_ = false;
  bool peer_version_mismatch_ = false;
  std::vector<uint8_t> peer_wire_versions_;
  /** A packet this association took came from another address than params_.peer (TookOnlyFromOpenedAddress). */
  bool took_from_elsewhere_ = false;
  void NoteTakenFrom(const IpEndpoint& from);
  /** params_.max_rtx to restore once UpgradeBinder proves the association is real (post-MSH). */
  int authenticated_max_rtx_ = 0;
  /**
   * Interval before the next resend: the timeout doubled `doublings` times. Before UpgradeBinder,
   * rtx_interval_ms (doubled only for a dialer's handshake).
   */
  int64_t RetransmitIntervalMs(int doublings) const;
  /**
   * Doublings a new packet starts with (RFC 6298 §5.7): the most any resend has backed off since the
   * last clean round trip, which clears it.
   */
  int rto_backoff_ = 0;
  /** This association's retransmit timeout from its round trips (see kRtoGranularityMs). */
  int64_t RtoMs() const;
  /**
   * Set by UpgradeBinder. Before it, the binder key is the well-known pre-session key (anyone
   * can forge a valid HMAC), so Close / Keepalive — which can tear down or degrade the
   * association — are ignored rather than trusted.
   */
  bool authenticated_ = false;

  uint32_t tx_seq_be_ = 0;
  uint32_t tx_seq_rel_ = 0;
  ReplayWindow rx_be_;
  ReplayWindow rx_rel_;
  /** Next Reliable seq to deliver to OnMessage (1-based, matches tx). */
  uint32_t rx_rel_next_deliver_ = 1;
  struct HeldReliable {
    bool sealed = false;
    std::vector<uint8_t> payload;
  };
  std::unordered_map<uint32_t, HeldReliable> rx_rel_hold_;

  MessageHandler on_message_;
  std::function<void()> on_reliable_acked_;
  std::function<void()> on_closed_;
  /** closed_ and the endpoint's unregister, then on_closed_. */
  void MarkClosed();
  PathChangeHandler on_path_change_;
  int64_t last_auth_rx_ms_ = 0;
  /**
   * Whether peer_ is outside this host's networks (Endpoint::IsOutside), as judged for `outside_judged_peer_` under the
   * endpoint's networks generation `outside_judged_generation_`: judged again when either changes (a path change, the
   * networks replaced), so each packet costs one atomic load and a compare.
   */
  bool outside_ = false;
  bool outside_judged_ = false;
  IpEndpoint outside_judged_peer_{};
  uint64_t outside_judged_generation_ = 0;
  /** When this side last let go of its keepalive cadence (StopKeepalive) after an RX; 0 if not since. */
  int64_t let_go_ms_ = 0;
  int64_t unanswered_since_ms_ = 0;
  uint64_t auth_rx_count_ = 0;
  /** Newest authenticated wire timestamp (serial order): seq-0 control packets are fresh only past it. */
  uint32_t max_auth_rx_ts_ = 0;
  bool have_auth_rx_ts_ = false;
  uint32_t local_keepalive_interval_ms_ = 0;
  uint32_t peer_keepalive_interval_ms_ = 0;

  Roe<void> SendKeepalivePacket(int64_t now_ms, uint32_t interval_ms, uint8_t flags);
  void HandleKeepalive(const WirePacket& pkt, int64_t now_ms);

  struct Outstanding {
    /** Sent plain or sealed: a resend goes as it first went (the peer may not have keys yet). */
    PacketType type = PacketType::PlainReliable;
    /** Sent before UpgradeBinder: resent under pre_upgrade_key_, the key the peer may still be checking with. */
    bool before_upgrade = false;
    uint32_t seq = 0;
    std::vector<uint8_t> payload;
    int64_t next_rtx_ms = 0;
    int attempts = 0;
    /** The resends its timer made (attempts less the fast ones): each doubles the next timeout. */
    int timeouts = 0;
    /** tx_seq_rel_ when it last went out: acks for this many past it (kFastRetransmitAfter) mean that copy is lost. */
    uint32_t sent_mark = 0;
    /** rto_backoff_ when first sent: its resends double from there. */
    int base_backoff = 0;
    /** First send (a round-trip sample when acked before any retransmit). */
    int64_t first_sent_ms = 0;
  };
  std::deque<Outstanding> outstanding_;
  /** The reliable congestion limit (packets, fractional while it grows by 1/cwnd an ack) and its slow-start bound. */
  double cwnd_ = 0;     // from params_.initial_reliable_cwnd
  double ssthresh_ = 0; // 0: none yet (slow start up to reliable_window)
  /** A loss of a packet at or before this seq was answered already: one cut per window of data. */
  uint32_t recovery_seq_ = 0;
  /** The highest reliable seq acked (fast retransmit's measure). */
  uint32_t highest_acked_rel_ = 0;
  /** The sender filled the window since the flight was last empty: acks may grow it (an idle limit never grows). */
  bool window_filled_ = false;
  /** A first ack for `seq`: the limit grows if the window was filled. */
  void GrowWindowOnAck(uint32_t seq);
  /** `seq` was lost (a timeout or a gap): halve the limit unless this window's loss was answered already. */
  void CutWindowOnLoss(uint32_t seq);
  /** Resend `o` now (a timeout or a gap): the timer doubles from here. */
  void Resend(Outstanding& o, int64_t now_ms);
  /** Resend at once each first-sent packet kFastRetransmitAfter or more behind the highest acked. */
  void FastRetransmit(int64_t now_ms);
  ConnectionStats stats_;
  BestEffortFeedback feedback_;
  PathRateController rate_controller_;
  /** Stats() follows the controller after each of its steps. */
  void NotePathEstimate(int64_t now_ms);
  void NoteRttSample(int64_t rtt_ms);
};

} // namespace pp::adp
