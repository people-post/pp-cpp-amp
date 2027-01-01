// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md): not installed, and not on a consumer's
// include path (v8). A host uses AmpRuntime.
#pragma once

#include "amp/L3/TrafficClass.h"
#include "amp/link/AmpRuntime.h"
#include "amp/L1/Endpoint.h"
#include "amp/link/EndpointPump.h"
#include "amp/link/HostResolver.h"
#include "amp/link/IoLaneMutex.h"
#include "amp/link/LinkStateView.h"
#include "amp/link/LinkStatsView.h"
#include "amp/link/NamedTask.h"
#include "amp/link/PeerLinkManager.h"
#include "amp/L2/Types.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "amp/link/LinkIdentity.h"
#include "crypto/Types.h"
#include "common/Lifetime.h"
#include "common/SerialExecutor.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <limits>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <source_location>
#include <string>
#include <thread>
#include <typeinfo>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <source_location>
#include <string>
#include <thread>
#include <typeinfo>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace pp::amp {

/**
 * AmpRuntime's implementation (v8's pimpl): the io-thread composer for Endpoint + PeerLinkManager + EndpointPump that
 * AmpRuntime holds and forwards to. Its public methods are AmpRuntime's, documented there; the rest — the link
 * manager, the endpoint, the live-link reads — are Amp's own (RuntimeAccess reaches them for Amp's code and tests).
 *
 * Drive model (exclusive):
 * - Exactly one driver calls Pump/Tick/Drive (the driver thread, or the test harness
 *   acting as Amp). Nested Pump/Tick/Drive is refused. A driver thread that claims the
 *   runtime (ClaimDriver) is its only driver: a drive from any other thread is refused
 *   too (counted: RefusedDrives) — a second driver is a bug, not a race to serialize.
 * - PostToIo — work lane (SM steps, dial start, enqueue). Drained during Drive.
 * - PostDeferred — teardown lane (Abort, Close, DropLink, on_done). Runs after Tick
 *   and work drain so mux/session frames are off the stack.
 * - PostAfter — Amp-clock timers (sync windows, deadlines). Fired each Drive turn.
 *
 * Idle driver: each Drive says how soon the next turn has something to do (DriveResult::next_due — timers, resends,
 * the walks' deadlines, io ticks), and the driver waits until then or a datagram (Endpoint::WaitReadable). A change
 * another thread makes on the lane that is due sooner wakes it (SetWakeHandler): a post, an earlier timer, a
 * reliable send, anything at all while it waits longer than the housekeeping interval.
 */
class RuntimeCore {
public:
  using IoTask = std::function<void()>;
  using IoDueTick = std::function<std::chrono::milliseconds()>;
  static constexpr std::chrono::milliseconds kIoTickIdle = std::chrono::milliseconds::max();
  using IoTickId = uint64_t;
  using TimerId = uint64_t;
  using BurstDialCb = std::function<void(BurstDialResult)>;

  RuntimeCore(adp::Endpoint& endpoint, MshIdentity local_identity, std::string local_peer_id,
              PeerLinkConfig config = {});
  ~RuntimeCore();
  RuntimeCore(const RuntimeCore&) = delete;
  RuntimeCore& operator=(const RuntimeCore&) = delete;

  adp::Endpoint& GetEndpoint() { return endpoint_; }
  const std::string& LocalPeerId() const { return links_.LocalPeerId(); }

  PeerLinkManager& Links() { return links_; }
  const PeerLinkManager& Links() const { return links_; }

  void Start();
  void Stop();
  bool IsStarted() const { return started_; }

  bool IsDriving() const { return driving_.load(std::memory_order_acquire); }

  void ClaimDriver();
  void ReleaseDriver();
  bool OnDriverThread() const;
  uint64_t RefusedDrives() const { return refused_drives_.load(std::memory_order_relaxed); }

  void Pump();
  void Tick();
  DriveResult Drive();
  std::chrono::milliseconds NextDueIn() const;
  void SetWakeHandler(std::function<void()> wake);

  using SlowTurn = AmpRuntime::SlowTurn;
  void SetSlowTurnReporter(std::chrono::milliseconds threshold, std::function<void(const SlowTurn&)> report);

  void SetTurnBudget(std::chrono::microseconds budget);
  uint64_t TurnsOverBudget() const { return turns_over_budget_.load(std::memory_order_relaxed); }

  void PostToIo(IoTask task);
  void PostToIo(IoTask task, TrafficTier tier);

  std::shared_ptr<SerialExecutor> IoExecutor() const { return io_executor_; }

  void PostDeferred(IoTask task);

  TimerId PostAfter(std::chrono::milliseconds delay, IoTask task);
  TimerId PostAt(int64_t deadline_ms_abs, IoTask task);
  void CancelTimer(TimerId id);

  template <typename Fn>
  auto WithIoLock(Fn&& fn, const std::source_location where = std::source_location::current()) -> decltype(fn()) {
    IoLaneMutex::CallSiteScope site({where.file_name(), static_cast<uint32_t>(where.line())});
    std::lock_guard lock(io_mu_);
    return std::forward<Fn>(fn)();
  }
  template <typename Fn>
  auto WithIoLock(Fn&& fn, const std::source_location where = std::source_location::current()) const -> decltype(fn()) {
    IoLaneMutex::CallSiteScope site({where.file_name(), static_cast<uint32_t>(where.line())});
    std::lock_guard lock(io_mu_);
    return std::forward<Fn>(fn)();
  }

  IoTickId AddIoTick(IoTask tick);
  IoTickId AddIoDueTick(IoDueTick tick);
  void SetHousekeepingInterval(std::chrono::milliseconds interval);
  void RemoveIoTick(IoTickId id);

  LinkEventListenerId AddLinkEventListener(LinkEventListener listener);
  PeerConnectedListenerId AddPeerConnectedListener(PeerConnectedListener listener);
  void RemovePeerConnectedListener(PeerConnectedListenerId id);
  void RemoveLinkEventListener(LinkEventListenerId id);
  ChannelOpenListenerId AddChannelOpenListener(ChannelOpenListener listener);
  void RemoveChannelOpenListener(ChannelOpenListenerId id);

  void PublishLinkState();
  std::shared_ptr<const LinkStateView> LinkState() const;
  using LinkStateListener = std::function<void(const std::shared_ptr<const LinkStateView>& view)>;
  using LinkStateListenerId = uint64_t;
  LinkStateListenerId AddLinkStateListener(LinkStateListener listener);
  void RemoveLinkStateListener(LinkStateListenerId id);
  std::shared_ptr<const LinkStatsView> LinkStats() const;
  std::optional<adp::ConnectionStats> PublishedConnectionStats(LinkHandle handle);
  std::optional<LinkHandle> PublishedLinkByDialKey(const DialKey& key);
  size_t RequestDropLink(const DialKey& peer_key);
  void EnsureAssociation(const DialKey& peer_key, LinkCb on_complete);
  void EnsureAssociation(const DialKey& peer_key, LinkWork work, LinkCb on_complete);
  void OpenChannel(const DialKey& peer_key, const std::string& protocol_id, ChannelPolicy policy,
                   ChannelCb on_complete);
  void OpenChannel(LinkHandle link, const std::string& protocol_id, ChannelPolicy policy, ChannelCb on_complete);
  void AwaitChannelOpen(const DialKey& peer_key, uint32_t channel_id, std::chrono::milliseconds remaining,
                        ChannelOpenCb done);
  void AwaitChannelOpen(LinkHandle link, uint32_t channel_id, std::chrono::milliseconds remaining, ChannelOpenCb done);
  std::shared_ptr<ChannelSession> BindChannel(const DialKey& peer_key, uint32_t channel_id, ChannelPolicy policy,
                                              ChannelSession::FrameHandler on_frame,
                                              ChannelSession::ClosedCallback on_closed = {});
  std::shared_ptr<ChannelSession> BindChannel(LinkHandle link, uint32_t channel_id, ChannelPolicy policy,
                                              ChannelSession::FrameHandler on_frame,
                                              ChannelSession::ClosedCallback on_closed = {});
  std::optional<ChannelState> GetChannelState(LinkHandle link, uint32_t channel_id);
  pp::crypto::ByteVector RemoteIdentity(LinkHandle link);

  void SetInboundAdmission(std::function<bool()> admit);
  uint64_t InboundRefusedByAdmission() const;
  PeerLinkBudgetStats BudgetStats() const;
  PeerLinkCapStats CapStats() const;
  TrafficStats TrafficStatsSnapshot() const;
  void SetUplinkRate(uint64_t bytes_per_s);
  /** AmpRuntime::SetAttachedNetworks. */
  Roe<void> SetAttachedNetworks(const std::vector<std::string>& cidrs);
  void SetTrafficPolicy(const TrafficPolicy& policy);
  TrafficPolicy TrafficPolicyNow() const { return links_.PublishedTrafficPolicy(); }
  uint64_t UplinkRate() const { return links_.PublishedUplinkRate(); }
  bool UplinkLeftoverHeld() const { return links_.PublishedLeftoverHeld(); }
  size_t CountLinks() const;
  void SetListenAddrDisclosure(ListenAddrDisclosure disclosure);
  void SetAcceptInbound(bool accept);
  adp::EndpointStats DatagramStats() const;
  LinkSnapshotEx SnapshotByDialKey(const DialKey& key) const;
  LinkSnapshotEx SnapshotByPeerId(const std::string& peer_id, TransportClass prefer = TransportClass::Adp) const;
  std::optional<LinkSnapshotEx> SnapshotOf(LinkHandle handle) const;
  std::unordered_map<std::string, size_t> CountOpenChannelsByProtocol();
  std::vector<LinkSnapshotEx> LinksOfPeer(const std::string& peer_id) const;
  void VerifyLink(const DialKey& peer_key, std::chrono::milliseconds heard_within,
                  std::function<void(bool alive)> done);
  void SetRttObserver(std::function<void(int64_t rtt_ms)> observer);
  Roe<void> SendPrimer(const adp::IpEndpoint& peer, int ttl);
  int64_t NowMs() const;
  std::optional<LinkHandle> ConnectedLinkFor(const DialKey& peer_key) const;
  PeerLinkSnapshot GetLinkSnapshot(const DialKey& peer_key) const;
  bool IsConnected(const DialKey& peer_key) const;
  bool IsConnectedToPeerId(const std::string& peer_id) const;
  bool IsReachable(const std::string& peer_id) const;
  Roe<void> RegisterEndpoint(const DialKey& peer_key, const std::string& multiaddr,
                             AddressProof proof = AddressProof::Proved);
  Roe<void> RegisterEndpoints(const DialKey& peer_key, const std::vector<std::string>& multiaddrs,
                              AddressProof proof = AddressProof::Proved);
  Roe<bool> AppendEndpoint(const DialKey& peer_key, const std::string& multiaddr);
  bool RemoveEndpoint(const DialKey& peer_key, const std::string& multiaddr);
  bool KeepEndpoint(const DialKey& peer_key, const std::string& multiaddr);
  void UnregisterEndpoint(const DialKey& peer_key);
  std::optional<std::string> PreferredMultiaddr(const std::string& peer_id) const;
  std::optional<std::string> HeldMultiaddr(const std::string& peer_id) const;

  void SetProtocolHandler(const std::string& protocol_id, ProtocolHandler handler);
  void SetRefuseUnhandledOpens(bool refuse);
  void RemoveProtocolHandler(const std::string& protocol_id);
  void SetCapabilityHandler(CapabilityHandler handler);
  void SetLocalListenMultiaddrs(std::vector<std::string> multiaddrs);
  void SetAdvertisedProtocols(std::vector<std::string> protocols);
  void SetAdvertisedNodeInfo(std::string node_version, std::vector<std::string> features);
  std::optional<CapabilityPayload> RemoteCapability(const std::string& peer_id) const;
  std::optional<UnreadableCapabilityOffer> UnreadableCapability(const std::string& peer_id) const;
  CapabilityPayload LocalCapability() const;

  void MarkWarm(const DialKey& peer_key);
  void MarkHot(const DialKey& peer_key);
  void ClearWarm(const DialKey& peer_key);
  void ClearDialBackoff(const DialKey& peer_key);
  void NotifyNetworkChanged();
  void CheckSocket(SocketCheckReason reason);
  void SetSocketCheckObserver(std::function<void(const SocketCheck&)> observer);
  static constexpr std::chrono::milliseconds kSocketProbeFirstWait{300};
  static constexpr std::chrono::milliseconds kSocketProbeSecondWait{1000};
  static constexpr std::chrono::milliseconds kReceiveErrorCheckGap{5000};
  void AbortInflightDial(const DialKey& peer_key);

  void BurstDial(const std::vector<std::string>& multiaddrs, std::chrono::milliseconds window, BurstDialCb on_done,
                 BurstDialOptions options = {});

  void EstablishNestedOverCarrier(const DialKey& peer_key, std::shared_ptr<ChannelSession> carrier, bool initiator,
                                  LinkCb on_complete);
  void EnableNestedCarrierAccept(bool enable, std::string protocol_id = kAmpCircuitCarrierProtocolId);
  LinkRoe AddNestedCarrier(const DialKey& peer_key, TrafficTier tier, std::shared_ptr<ChannelSession> carrier);
  std::optional<bool> NestedPeerTakesCarrierTiers(const DialKey& peer_key);

  template <typename Fn>
  bool WithLiveLink(LinkHandle handle, Fn&& fn) {
    return links_.WithLiveLink(handle, std::forward<Fn>(fn));
  }
  template <typename Fn>
  bool WithLiveLinkByDialKey(const DialKey& key, Fn&& fn) {
    return links_.WithLiveLinkByDialKey(key, std::forward<Fn>(fn));
  }

  /** One port serves a protocol id at a time: false when another does. Any thread. */
  bool ClaimPortProtocol(const std::string& protocol_id);
  void ReleasePortProtocol(const std::string& protocol_id);
  /** The io lock (AmpRuntime::WithIoLock takes it). */
  IoLaneMutex& IoMutex() const { return io_mu_; }

private:
  /** On the lane: one probe (and, unless `second`, one more): `done(ok, why not)`. */
  void ProbeSocket(bool second, std::function<void(bool ok, std::string error)> done);
  void ReportSocketCheck(SocketCheck check);
  /** The endpoint's receive error observer (on the lane): a check, at most every kReceiveErrorCheckGap. */
  void OnReceiveError(const Error& error);
  std::atomic<bool> socket_check_running_{false};
  std::mutex socket_check_mu_;
  std::function<void(const SocketCheck&)> socket_check_observer_;
  int64_t last_receive_error_check_ms_ = std::numeric_limits<int64_t>::min();
  /** BurstDial's burst itself (after its primers and hold). */
  void StartBurstDial(const std::vector<std::string>& multiaddrs, std::chrono::milliseconds window,
                      BurstDialCb on_done);
  std::mutex port_protocols_mu_;
  std::unordered_set<std::string> port_protocols_;

  bool BeginDriveLocked();
  void EndDriveLocked();
  /** Runs the io ticks that are due, then drains posted work and the socket: datagrams handled; `ran` += tasks. */
  size_t PumpLocked(size_t& ran);
  void TickLocked();
  size_t RunDueIoTicksLocked(int64_t now);
  size_t DrainPostedIoLocked();
  size_t DrainDeferredLocked();
  size_t FireTimersLocked();
  /** Off the lane: a timer armed for `deadline_ms` ends the driver's wait, by OnLaneReleaseLocked's rule. */
  bool ClaimWakeForTimer(int64_t deadline_ms);
  /** A timer id, any thread: never 0. */
  TimerId NextTimerId();
  void ArmTimerLocked(TimerId id, int64_t deadline_ms_abs, IoTask task);
  /** The lane was active: walk and tick again within the housekeeping interval (not later than their due). */
  void PullHousekeepingLocked();
  /** Before a posted task or a timer: true when the turn is past its budget (and has run one); counts the turn once. */
  bool OverTurnBudgetLocked();
  /**
   * A link-state read any thread may make (IsConnected, the snapshots, ConnectedLinkFor …). On the lane (the io lock
   * held, or the driver thread) `live()`, as always. Off it, it does not wait for the lane's turn where it can help it:
   * the last published `View` (`published(view)`) while PublishLinkState is on and one is published; else `live()`
   * under the io lock when the lane is between turns (taken without a wait); only with nothing published while a turn
   * runs does `live()` wait for it.
   */
  template <typename View, typename Live, typename Published>
  auto ReadAnyThread(Live&& live, Published&& published) const -> decltype(live());
  /** Builds the view, and stores and tells it when it differs from the last (PublishLinkState). */
  void PublishLinkStateLocked();
  /** At each walk while publishing: the stats view, stored under a new generation. */
  void PublishLinkStatsLocked();
  /** At the end of every turn (Drive, Pump, Tick): publish when the dial book changed or a link event went out. */
  void PublishIfChangedLocked();
  /** What a post, a timer, a resend or a link's queued work makes due (cheap: no walk). */
  int64_t FastDueMsLocked(int64_t now) const;
  /** FastDueMsLocked, the walk's due and the io ticks'. */
  int64_t NextDueMsLocked(int64_t now) const;
  static std::chrono::milliseconds DueIn(int64_t due_ms, int64_t now);
  /** IoLaneMutex hook: a thread let go of the lane. */
  static void OnLaneRelease(void* self);
  void OnLaneReleaseLocked();
  /** Runs `task`, timing it as `part` of this turn while a slow-turn reporter is set. */
  void RunTimedLocked(const char* part, const IoTask& task);
  void NoteTurnPartLocked(const char* part, std::chrono::steady_clock::duration took, const std::type_info* what,
                          const char* name = nullptr);
  DriveResult DriveLocked();
  /** Under the io lock: the tasks posted from off the lane join io_queue_ / deferred_queue_, in their order. */
  void MergeOffLanePostsLocked();
  /** Off the lane: ends the driver's wait once, if a Drive armed it (wake_armed_). */
  void WakeForOffLanePost();

  struct IoTickEntry {
    IoTickId id = 0;
    IoTask tick;
    IoDueTick due_tick;
    /** When it runs next (Amp clock); INT64_MIN: at the next turn. */
    int64_t due_ms = std::numeric_limits<int64_t>::min();
    /** When it last ran; INT64_MIN: never. */
    int64_t last_ms = std::numeric_limits<int64_t>::min();
  };
  static constexpr int64_t kNotDue = std::numeric_limits<int64_t>::max();
  /** pump_idle_until_ms_ when no Drive has planned a wake. */
  static constexpr int64_t kNotWaiting = std::numeric_limits<int64_t>::min();

  struct TimerEntry {
    TimerId id = 0;
    int64_t deadline_ms = 0;
    IoTask task;
  };

  /**
   * Set first in the destructor: posts, timers and ticks are dropped from then on. Trivially destroyed, it still reads
   * while the members whose destruction may post are going.
   */
  std::atomic<bool> closing_{false};
  bool Closing() const { return closing_.load(std::memory_order_acquire); }
  /** Set while Stop drops the lane's queues: posts, timers and ticks are refused then, as when closing. */
  std::atomic<bool> stopping_{false};
  /** A post, a timer or a tick is refused: closing, or Stop dropping the queues. */
  bool Refusing() const { return Closing() || stopping_.load(std::memory_order_acquire); }
  adp::Endpoint& endpoint_;
  mutable IoLaneMutex io_mu_;
  PeerLinkManager links_;
  EndpointPump pump_;
  std::deque<IoTask> io_queue_;
  /** Tier-1 posts (PostToIo with TrafficTier::Immediate): each turn runs them before io_queue_'s. */
  std::deque<IoTask> first_queue_;
  std::deque<IoTask> deferred_queue_;
  /**
   * PostToIo / PostDeferred from a thread not holding the io lock: queued here under post_mu_ alone, merged into
   * io_queue_ / deferred_queue_ (MergeOffLanePostsLocked) at every drain and before every post made on the lane, so
   * posts keep their order. post_wake_ is wake_'s copy for those posters.
   */
  std::mutex post_mu_;
  std::deque<IoTask> off_lane_posts_;
  std::deque<IoTask> off_lane_first_;
  std::deque<IoTask> off_lane_deferred_;
  /** Timers armed off the lane (PostAfter / PostAt), in order: armed by the next merge. */
  struct OffLaneTimer {
    TimerId id = 0;
    int64_t deadline_ms = 0;
    IoTask task;
  };
  std::deque<OffLaneTimer> off_lane_timers_;
  std::function<void()> post_wake_;
  std::atomic<size_t> off_lane_count_{0};
  /**
   * Set when a Drive plans its wait; the first wake of that wait takes it (a post off the lane, or OnLaneReleaseLocked),
   * so a wait is ended once whoever ends it.
   */
  std::atomic<bool> wake_armed_{false};
  /** SetSlowTurnReporter's (slow_watch_: one is set) and this turn's slowest part. */
  bool slow_watch_ = false;

  /** SetTurnBudget's, in microseconds (0: none); the turn's start and whether it ran a budgeted task yet. */
  int64_t turn_budget_us_ = 0;
  std::chrono::steady_clock::time_point turn_started_{};
  bool turn_ran_budgeted_ = false;
  bool turn_over_budget_ = false;
  std::atomic<uint64_t> turns_over_budget_{0};

  std::atomic<bool> publish_links_{false};
  /** Held only to copy or swap `link_state_`: never across anything else. */
  mutable std::mutex link_state_mu_;
  std::shared_ptr<const LinkStateView> link_state_;
  /** Held only to copy or swap `link_stats_`. */
  mutable std::mutex link_stats_mu_;
  std::shared_ptr<const LinkStatsView> link_stats_;
  std::mutex link_state_listeners_mu_;
  std::vector<std::pair<LinkStateListenerId, LinkStateListener>> link_state_listeners_;
  LinkStateListenerId next_link_state_listener_ = 0;
  std::chrono::milliseconds slow_threshold_{0};
  std::function<void(const SlowTurn&)> slow_report_;
  struct TurnPart {
    std::chrono::steady_clock::duration took{};
    const char* part = "";
    const std::type_info* what = nullptr;
    /** A NamedTask's name: shown rather than `what`. */
    const char* name = nullptr;
  };
  TurnPart turn_slowest_;
  std::vector<TimerEntry> timers_;
  std::vector<IoTickEntry> io_ticks_;
  int64_t housekeeping_interval_ms_ = kDefaultHousekeepingInterval.count();
  /** When the link walk last ran (endpoint clock; INT64_MIN: never) and when it runs next. */
  int64_t last_sweep_ms_ = std::numeric_limits<int64_t>::min();
  int64_t sweep_due_ms_ = std::numeric_limits<int64_t>::min();
  /** The earliest timer deadline (may be early after a cancel: the next fire looks again). */
  int64_t timers_due_ms_ = kNotDue;
  /** A thread other than the driver changed the lane since the last turn. */
  bool touched_ = false;
  /** EndDriveLocked to the lock's release: that release is the drive's own. */
  bool ending_drive_ = false;
  /** When the last Drive's next_due ends (Amp clock), until a wake; kNotWaiting: none. */
  std::atomic<int64_t> pump_idle_until_ms_{kNotWaiting};
  /** housekeeping_interval_ms_ for a timer armed off the lane (it decides the wake without the io lock). */
  std::atomic<int64_t> housekeeping_interval_mirror_ms_{kDefaultHousekeepingInterval.count()};
  std::function<void()> wake_;
  IoTickId next_io_tick_id_ = 1;
  std::atomic<TimerId> next_timer_id_{1};
  bool started_ = false;
  std::atomic<bool> driving_{false};
  /** The thread inside Pump/Tick/Drive now (none outside a drive). */
  std::atomic<std::thread::id> driving_thread_{};
  /** ClaimDriver's thread (none: unclaimed). */
  std::atomic<std::thread::id> claimed_driver_{};
  std::atomic<uint64_t> refused_drives_{0};
  /** Resolves `/dns*` candidates off the strand. Last: destroyed first, so no lookup posts into a
   *  runtime that is going. */
  HostResolver resolver_;
  /** Gates IoExecutor's calls into this runtime (invalidated first thing in the destructor). */
  Lifetime io_lifetime_;
  std::shared_ptr<SerialExecutor> io_executor_;
};

} // namespace pp::amp
