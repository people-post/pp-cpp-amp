// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md): not installed, and not on a consumer's
// include path (v8). A host uses AmpStack and AmpRuntime instead.
#pragma once

#include "amp/L1/Connection.h"
#include "amp/L1/DatagramIo.h"
#include "amp/L1/IpNetworks.h"
#include "amp/L1/Types.h"

#include <atomic>
#include <chrono>
#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pp::adp {

class Endpoint {
public:
  /** Tuning for connections this endpoint accepts, and its pre-association skew check. */
  void SetTuning(const AdpTuning& tuning) { tuning_ = tuning; }
  const AdpTuning& Tuning() const { return tuning_; }

  Endpoint(std::shared_ptr<DatagramIo> io, std::shared_ptr<Clock> clock);

  DatagramIo& Io() { return *io_; }
  Clock& GetClock() { return *clock_; }
  const Clock& GetClock() const { return *clock_; }

  Roe<std::shared_ptr<Connection>> Open(OpenParams params);

  Roe<std::shared_ptr<Connection>> AcceptOrCreate(const AssocId& id, const PeerKey& key, const IpEndpoint& peer);

  std::shared_ptr<Connection> Find(const AssocId& id) const;

  /**
   * Drains up to `budget` datagrams (default kDefaultPumpBudget), not until EAGAIN, and returns how many: an
   * unbounded drain under a packet flood could hold a caller-shared lock (AmpRuntime's io_mu_)
   * for as long as packets keep arriving, starving every other PeerLinkManager op. The caller's
   * own loop (Tick cadence) picks up any remainder on the next call.
   */
  size_t Pump(size_t budget = kDefaultPumpBudget);
  /**
   * Told each receive error (an error from DatagramIo::RecvBatch: counted in EndpointStats::rx_errors), on the
   * reading thread. Its owner checks the socket (a host reopens a dead one); before, Pump dropped them and
   * a socket that kept failing went unnoticed. Set before traffic starts.
   */
  using ReceiveErrorObserver = std::function<void(const Error& error)>;
  void SetReceiveErrorObserver(ReceiveErrorObserver observer) { receive_error_observer_ = std::move(observer); }
  /**
   * The reading thread: block until a datagram may be ready, `timeout` passes, or WakeIdleWait() (DatagramIo::
   * WaitReadable). A driver waits here between pumps instead of sleeping blind.
   */
  bool WaitReadable(std::chrono::milliseconds timeout) { return io_->WaitReadable(timeout); }
  /** Any thread: end the driver's WaitReadable now. */
  void WakeIdleWait() { io_->WakeWaiter(); }
  /**
   * Resends: ticks the connections with reliable packets in flight (NoteResendPending), not every connection — a
   * walk over every association each round was a busy node's largest cost (a stress lab, 2026-11-07).
   */
  void Tick();
  /** `id` has a reliable packet in flight, to resend at `due_ms` (Amp clock): Tick looks at it until none is left. */
  void NoteResendPending(const AssocId& id, int64_t due_ms) {
    resend_pending_.insert(id);
    resend_due_ms_ = std::min(resend_due_ms_, due_ms);
  }
  /**
   * When Tick next has a resend to make (Amp-clock ms; kNoResendDue: no reliable packet in flight). Exact after
   * each Tick; earlier sends lower it. Under the driver's lock (a sender on another thread holds it too).
   */
  int64_t NextResendDueMs() const { return resend_pending_.empty() ? kNoResendDue : resend_due_ms_; }
  static constexpr int64_t kNoResendDue = std::numeric_limits<int64_t>::max();

  /**
   * Send one datagram. An association's (`assoc` set) is queued for FlushSends while corked — Ok then means queued,
   * and a send that finds no route at the flush tells the association (Connection::MarkPeerUnreachable). One with no
   * association (a socket probe, a version negotiation reply) goes at once: its caller reads the result.
   */
  Roe<void> SendRaw(const IpEndpoint& peer, std::span<const uint8_t> datagram, const AssocId* assoc = nullptr);
  /**
   * A NAT primer: one byte any endpoint drops (a datagram too short to read), sent at once with IP TTL `ttl`, so it
   * opens this side's NAT mapping toward `peer` and dies before the peer's NAT (a punch, before its burst). An error
   * when the IO cannot set a datagram's TTL: then nothing is sent.
   */
  Roe<void> SendPrimer(const IpEndpoint& peer, int ttl);
  /** The same, the datagram handed over: corked, it is kept as it is (no copy). */
  Roe<void> SendRaw(const IpEndpoint& peer, std::vector<uint8_t>&& datagram, const AssocId* assoc);

  /**
   * Queue sends until FlushSends — a driver's round (AmpRuntime::Drive). A hop forwards each frame's packets to
   * every member in one round; queued, each member's run of same-size packets goes in one GSO send.
   */
  void CorkSends() { corked_ = true; }
  /** Send what is queued (grouped by peer, in order within a peer) and stop queuing. */
  void FlushSends();
  /** A corked round flushes itself at this many queued datagrams. */
  static constexpr size_t kMaxCorkedSends = 256;

  void Unregister(const AssocId& id);

  void SetAcceptKey(PeerKey key) { accept_key_ = key; }
  void SetAcceptEnabled(bool on) { accept_enabled_ = on; }
  using AcceptHandler = std::function<void(std::shared_ptr<Connection>)>;
  void SetAcceptHandler(AcceptHandler handler) { accept_handler_ = std::move(handler); }
  /**
   * Backstop cap on newly *accepted* associations (explicit Open()/outbound dials are never
   * capped here). Independent of any higher-level link-table cap: even if a consumer forgets to
   * wire one, or its accept handler is slow to reject, conns_ cannot grow without bound.
   */
  void SetMaxAcceptedConnections(size_t max) { max_accepted_conns_ = max; }
  static constexpr size_t kDefaultMaxAcceptedConnections = 4096;
  /** What strangers may send before a handshake (A-ADV-01). Off by default; set before traffic starts. */
  void SetPreSessionBudget(const PreSessionBudget& budget) { pre_session_budget_ = budget; }
  const PreSessionBudget& GetPreSessionBudget() const { return pre_session_budget_; }

  /**
   * Whether this socket sent anything to `peer` in the last `window_ms` (Amp clock) — a datagram, a corked one, a
   * primer. An inbound association whose first datagram comes from an endpoint it had not sent to is *unasked*
   * (Connection::UnaskedInbound): no NAT state this host made let it in. While the memory is over its cap
   * (kSentToCap), every endpoint counts as sent to, for one window: an unasked mark must never be a guess. Any thread.
   */
  bool SentToWithin(const IpEndpoint& peer, int64_t window_ms) const;
  /** How long an endpoint sent to stays remembered: longer than common NATs keep an idle UDP mapping. */
  static constexpr int64_t kUnaskedWindowMs = 10 * 60 * 1000;
  /** At most this many endpoints remembered. */
  static constexpr size_t kSentToCap = 8192;

  /** Traffic totals so far. Any thread. */
  EndpointStats Stats() const;
  /**
   * Called with each round-trip sample (ms), on the thread that drives this Endpoint (for a
   * histogram). Set before traffic starts.
   */
  using RttObserver = std::function<void(int64_t rtt_ms)>;
  void SetRttObserver(RttObserver observer) { rtt_observer_ = std::move(observer); }

  // Counted by the associations (Connection); not for other callers.
  void NoteReliableSent() { reliable_sent_.fetch_add(1, std::memory_order_relaxed); }
  void NoteRetransmit() { retransmits_.fetch_add(1, std::memory_order_relaxed); }
  void NoteReliableLost() { reliable_lost_.fetch_add(1, std::memory_order_relaxed); }
  void NoteRejected() { rx_rejected_.fetch_add(1, std::memory_order_relaxed); }
  void NoteOverAssociationBudget() {
    rx_rejected_.fetch_add(1, std::memory_order_relaxed);
    rx_over_association_budget_.fetch_add(1, std::memory_order_relaxed);
  }
  void NoteRttSample(int64_t rtt_ms);

  /**
   * The networks this host is attached to (its interfaces' prefixes), set by its user: an address inside one is on a
   * local network, as one in a local range is (IsInLocalRange). Replaces the list whole. Any thread.
   */
  void SetAttachedNetworks(std::vector<IpPrefix> networks);
  /** Bumped by each SetAttachedNetworks: an association judged under an older one judges its peer again. Any thread. */
  uint64_t NetworksGeneration() const { return networks_generation_.load(std::memory_order_acquire); }
  /** `address` is past this host's local networks: neither in a local range nor in an attached network. Any thread. */
  bool IsOutside(const IpEndpoint& address) const;
  /**
   * An association whose peer is outside (IsOutside) took a fresh authenticated packet at `now_ms` (Amp clock).
   * Counted by the associations (Connection).
   */
  void NoteHeardOutside(IpEndpoint::Family family, int64_t now_ms);
  /** When an authenticated packet last came from a peer outside, of `family` (Amp-clock ms; 0: never). Any thread. */
  int64_t LastHeardOutsideMs(IpEndpoint::Family family) const;

private:
  void HandleDatagram(const IpEndpoint& from, std::span<const uint8_t> datagram);
  /** A datagram whose first nibble is not kWireVersion: a version negotiation reply, or another version's packet. */
  void HandleForeignVersion(const IpEndpoint& from, std::span<const uint8_t> datagram);
  /** Rate-limited (kVersionNegotiationPerSecond); never more bytes than the datagram it answers. */
  void ReplyVersionNegotiation(const IpEndpoint& from, std::span<const uint8_t> datagram);

  /** Count a datagram naming no association against its source's budget; false: over it (A-ADV-01). */
  bool TakeSourceBudget(const IpEndpoint& from, int64_t now_ms);

  /** Remember a send to `peer` (SentToWithin). */
  void NoteSentTo(const IpEndpoint& peer);

  /** Send queued datagrams `order[first, last)` (one peer, in order) as GSO runs. */
  void SendRuns(const std::vector<size_t>& order, size_t first, size_t last);

  struct CorkedSend {
    IpEndpoint peer;
    std::optional<AssocId> assoc;
    std::vector<uint8_t> bytes;
  };
  /** Queue one corked send (flushing at kMaxCorkedSends). */
  void Cork(const IpEndpoint& peer, const AssocId& assoc, std::vector<uint8_t> bytes);
  bool corked_ = false;
  std::vector<CorkedSend> corked_sends_;

  std::shared_ptr<DatagramIo> io_;
  std::shared_ptr<Clock> clock_;
  std::unordered_map<AssocId, std::shared_ptr<Connection>, AssocIdHash> conns_;
  /** Connections with reliable packets in flight (Tick's set). */
  std::unordered_set<AssocId, AssocIdHash> resend_pending_;
  /** The earliest resend among resend_pending_ (NextResendDueMs). */
  int64_t resend_due_ms_ = kNoResendDue;
  ReceiveErrorObserver receive_error_observer_;
  std::optional<PeerKey> accept_key_;
  bool accept_enabled_ = false;
  AcceptHandler accept_handler_;
  size_t max_accepted_conns_ = kDefaultMaxAcceptedConnections;
  int64_t negotiation_window_ms_ = 0;
  int negotiation_sent_in_window_ = 0;
  PreSessionBudget pre_session_budget_{};
  /** This window's datagrams naming no association, by source (TakeSourceBudget). */
  std::unordered_map<IpEndpoint, uint32_t, IpEndpointHash> source_counts_;
  int64_t source_window_ms_ = 0;
  /** The endpoints sent to, with the last send's Amp-clock ms (SentToWithin). Its own lock: sends come from any thread. */
  mutable std::mutex sent_to_mu_;
  std::unordered_map<IpEndpoint, int64_t, IpEndpointHash> sent_to_;
  /** Over the cap: every endpoint counts as sent to until then. */
  int64_t sent_to_overflow_until_ms_ = 0;

  mutable std::mutex networks_mu_;
  std::shared_ptr<const std::vector<IpPrefix>> networks_ = std::make_shared<const std::vector<IpPrefix>>();
  std::atomic<uint64_t> networks_generation_{0};
  std::atomic<int64_t> last_outside_rx_v4_ms_{0};
  std::atomic<int64_t> last_outside_rx_v6_ms_{0};

  std::atomic<uint64_t> tx_datagrams_{0};
  std::atomic<uint64_t> tx_bytes_{0};
  std::atomic<uint64_t> rx_datagrams_{0};
  std::atomic<uint64_t> rx_bytes_{0};
  std::atomic<uint64_t> rx_rejected_{0};
  std::atomic<uint64_t> reliable_sent_{0};
  std::atomic<uint64_t> retransmits_{0};
  std::atomic<uint64_t> reliable_lost_{0};
  std::atomic<uint64_t> rtt_samples_{0};
  std::atomic<uint64_t> rtt_sum_ms_{0};
  std::atomic<uint64_t> rx_errors_{0};
  std::atomic<uint64_t> rx_over_source_budget_{0};
  std::atomic<uint64_t> rx_over_association_budget_{0};
  RttObserver rtt_observer_;
  AdpTuning tuning_{};
};

} // namespace pp::adp
