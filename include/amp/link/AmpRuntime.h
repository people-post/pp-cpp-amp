#pragma once

#include "amp/L1/Endpoint.h"
#include "amp/link/AmpGuest.h"
#include "amp/link/EndpointPump.h"
#include "amp/link/HostResolver.h"
#include "amp/link/IoLaneMutex.h"
#include "amp/link/LinkStateView.h"
#include "amp/link/LinkStatsView.h"
#include "amp/link/NamedTask.h"
#include "amp/link/PeerLinkManager.h"
#include "amp/link/ProtocolPort.h"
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

namespace pp::amp {

/** Result of AmpRuntime::BurstDial (parallel ephemeral ADP dials). */
struct BurstDialResult {
  bool ok = false;
  std::string dialed;
  std::string error;
  /**
   * Why it failed, as a dial's code (none when ok): no address to dial is EndpointNotRegistered, the window running out
   * with no answer is DialTimeout, else the last dial's own code. `error` stays its text. LinkErr (link/Types.h) since
   * v7.8: PeerLinkManager::Err is the same enum (an alias), so a switch on either keeps compiling.
   */
  std::optional<LinkErr> code;
};

/**
 * How a burst opens the way through NATs (v7.3; pp-cpp-mesh's lab, L2). Default: neither — the burst starts at once.
 */
/** Why the UDP socket was checked (AmpRuntime::CheckSocket). */
enum class SocketCheckReason : uint8_t {
  /** The host's network changed (online). */
  NetworkChange,
  /** The host asked (e.g. its app came back to the foreground). */
  Requested,
  /** A receive failed (not "nothing ready") — iOS's defunct socket says ENOTCONN. Amp starts these itself. */
  ReceiveError,
};

/** What a socket check found and did (AmpRuntime::CheckSocket, v7.4). */
struct SocketCheck {
  SocketCheckReason reason = SocketCheckReason::Requested;
  /** The socket answered the first probe: nothing done. */
  bool was_alive = false;
  /** It did not: it was closed and bound again on its port (DatagramIo::Reopen), and the links probed. */
  bool reopened = false;
  /** Alive now: the first probe answered, or the one after the reopen did. */
  bool alive = false;
  /** Why it was dead, and why the reopen or the probe after it failed. */
  std::string error;
};

struct BurstDialOptions {
  /**
   * A NAT primer per address and TTL (SendPrimer), sent at once: this side's NAT maps the path before the peer's first
   * datagram reaches it (one that arrived first would have taken our port). Empty: no primers.
   */
  std::vector<int> primer_ttls;
  /**
   * From the primers to the burst: time for the peer, told of the punch at another moment, to prime its own NAT
   * before our burst reaches it. A link to a punched peer that lands from the primers until the burst settles counts
   * as punched (LinkPathKind::Punched), whichever side dialed it.
   */
  std::chrono::milliseconds hold{0};
};

/**
 * Io-thread composer for Endpoint + PeerLinkManager + EndpointPump.
 * Sole product entry for link ops (ADR_LINK_PLANE). Prefer these APIs over bare Links().
 *
 * Drive model (exclusive):
 * - Exactly one driver calls Pump/Tick/Drive (EndpointPump thread, or the test harness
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
/**
 * The most often AmpRuntime walks every link and runs an io tick — while the lane is active (datagrams, posted work,
 * timers, other threads' calls), and once after it; idle, a walk waits for the earliest deadline the last one found
 * and a tick for the time it asked for. Their deadlines are seconds long
 * (handshake and liveness timeouts, keepalives, FRAG sweeps, nested-carrier resends from 500 ms). What must be
 * prompt is not on it: resends of ADP reliable packets (Endpoint::Tick, every round, only connections with packets
 * in flight) and queued sends (flushed when an ack frees window). Walked every 5 ms, a node with 6k idle parked
 * clients spent ~85 % of its CPU walking (pp-browser STRESS_LAB, 2026-11-07).
 */
inline constexpr std::chrono::milliseconds kDefaultHousekeepingInterval{50};

/** One Drive turn: what it did and when the next one is due. */
struct DriveResult {
  /** Datagrams handled. */
  size_t received = 0;
  /**
   * It did more than read: ran posted or deferred work, fired a timer, or followed a change another thread made on
   * the lane. A wait that ended early followed by a turn that neither read nor worked was woken for nothing.
   */
  bool worked = false;
  /** How soon the next turn has something to do (0: at once; kNothingDue: nothing waits on time). */
  std::chrono::milliseconds next_due{0};
  static constexpr std::chrono::milliseconds kNothingDue = std::chrono::milliseconds::max();
};

/**
 * The class keeps its old name, MeshRuntime, until v8: a host that forward-declares `class MeshRuntime;` keeps building
 * on v7.x (an alias cannot be forward-declared). Write AmpRuntime (below); include this header rather than
 * forward-declare `class AmpRuntime;` until v8, when the class itself is AmpRuntime and the old name goes.
 */
class MeshRuntime {
public:
  using IoTask = std::function<void()>;
  /** An io tick that says how soon it wants to run again (kIoTickIdle: not before the lane is active again). */
  using IoDueTick = std::function<std::chrono::milliseconds()>;
  static constexpr std::chrono::milliseconds kIoTickIdle = std::chrono::milliseconds::max();
  using IoTickId = uint64_t;
  using TimerId = uint64_t;
  using BurstDialCb = std::function<void(BurstDialResult)>;

  MeshRuntime(adp::Endpoint& endpoint, MshIdentity local_identity, std::string local_peer_id,
              PeerLinkConfig config = {});
  /** Its IoExecutor's calls stop here: they are no-ops from now on (one running elsewhere is waited for). */
  ~MeshRuntime();
  MeshRuntime(const MeshRuntime&) = delete;
  MeshRuntime& operator=(const MeshRuntime&) = delete;

  adp::Endpoint& GetEndpoint() { return endpoint_; }
  const std::string& LocalPeerId() const { return links_.LocalPeerId(); }

  /**
   * Amp-internal / tests. Product L4 should use AmpRuntime helpers below.
   * Prefer not to grow new product call sites on Links().
   */
  PeerLinkManager& Links() { return links_; }
  const PeerLinkManager& Links() const { return links_; }

  void Start();
  void Stop();
  bool IsStarted() const { return started_; }

  /** True while Pump/Tick/Drive is on the stack (exclusive-driver guard). Any thread. */
  bool IsDriving() const { return driving_.load(std::memory_order_acquire); }

  /**
   * The calling thread becomes this runtime's only driver until ReleaseDriver or Stop: Pump,
   * Tick and Drive from any other thread return at once, doing nothing. The thread that owns
   * the drive loop calls it as the loop starts (a EndpointPump thread, a pump of one's own).
   * Unclaimed, any thread may drive, one at a time (test harnesses driving by hand).
   */
  void ClaimDriver();
  void ReleaseDriver();
  /**
   * True on the claimed driver thread, or — unclaimed — on the thread inside Pump/Tick/Drive:
   * where io work and handlers run. Code that would wait for posted io work must not run there
   * (it would wait on itself). Any thread.
   */
  bool OnDriverThread() const;
  /** Drives refused because another thread claimed the runtime (a second driver). Any thread. */
  uint64_t RefusedDrives() const { return refused_drives_.load(std::memory_order_relaxed); }

  void Pump();
  void Tick();
  /**
   * One turn: io ticks that are due, the UDP drain, resends, the walk when due, posted work, deferred work, timers.
   * Returns what it did and when the next turn is due; a refused drive (nested, or not the claimed driver) does
   * nothing and says the housekeeping interval.
   */
  DriveResult Drive();
  /** How soon a Drive has something to do now (as Drive's next_due). Any thread. */
  std::chrono::milliseconds NextDueIn() const;
  /**
   * Any thread: how to end the driver's idle wait (EndpointPumpThread::Wake). Called by a thread other than the one
   * driving, at most once per wait: with the io lock held when its change on the lane is due before the wake the last
   * Drive planned (next_due) — a timer sooner, a resend sooner — or when the driver waits longer than the housekeeping
   * interval (whatever it changed is then looked at within that interval, as before); without it, by PostToIo /
   * PostDeferred from a thread not holding the lane. Must not block or take the io lock. Unset: no wake (a driver of its
   * own polls).
   */
  void SetWakeHandler(std::function<void()> wake);

  /** A Drive turn that took longer than its threshold, and the part of it that took longest. */
  struct SlowTurn {
    std::chrono::milliseconds total{0};
    std::chrono::milliseconds slowest{0};
    /**
     * "posted task", "deferred task", "timer", "io tick", "datagrams" (reading and the protocol handlers), "link walk",
     * "link state" (building the published view), "link stats" (the published stats), "link-state listener".
     */
    const char* slowest_part = "";
    /**
     * A NamedTask's name (Named), else the task's, timer's or tick's callable as C++ names its type: a lambda's names
     * the function it was written in.
     */
    std::string slowest_what;
  };
  /**
   * Any thread: a Drive turn longer than `threshold` (wall clock, from the turn's start under the io lock) is told to
   * `report`, after the lock is let go. The lane must stay short: what blocks belongs on a worker (pp-browser #816: a
   * download run in a lane callback held the lock for its whole length). Unset (the default): nothing is timed.
   */
  void SetSlowTurnReporter(std::chrono::milliseconds threshold, std::function<void(const SlowTurn&)> report);

  /**
   * Any thread: a time budget for each Drive turn's posted tasks and timers (wall clock, from the turn's start under the
   * io lock). Past it, the turn runs no more of them: the rest run in the next turn, which is due at once, in the order
   * they would have run. So a burst (a reconnect storm, a large sync) cannot hold the lane and keep the socket, the link
   * walk and keepalives waiting. Each turn runs at least one. Deferred (teardown) work always runs to the end and
   * datagrams keep their per-pump count. 0 (the default): no time budget, only the per-drain task count.
   */
  void SetTurnBudget(std::chrono::microseconds budget);
  /** Turns that stopped at the budget with work left (SetTurnBudget). */
  uint64_t TurnsOverBudget() const { return turns_over_budget_.load(std::memory_order_relaxed); }

  /**
   * Work lane — drained during Drive (after io ticks / before or with pump). Any thread, and it never waits for a drive
   * turn: a thread not holding the io lock queues the task under a lock of its own (the pump holds the io lock for a
   * whole turn, so waiting for it from a thread that holds a lock the lane may need — the UI's, inside a platform
   * callback — deadlocks: pp-browser #816). Tasks run in the order they were posted; one posted from the lane (a task,
   * a callback, inside WithIoLock) still runs in the same turn when the budget allows.
   */
  void PostToIo(IoTask task);

  /**
   * This runtime's io lane as a SerialExecutor, for code that runs on it without driving it (a
   * library's control logic, a guest's servers) and for tests to swap for a manual one:
   * - Post = PostToIo; PostAfter / CancelTimer = Amp-clock timers (PostAfter / CancelTimer).
   * - RunsTasksOnCurrentThread: on the driver thread (OnDriverThread), or inside RunAndWait.
   * - RunAndWait runs the task on the caller under the io lock (WithIoLock): serialized with
   *   everything on the lane like a posted task, with no wait for a drive turn — so a thread that
   *   drives by hand cannot wait on itself. The task must not destroy this runtime.
   * Any thread. It may outlive the runtime: then posts and timers are dropped and RunAndWait runs
   * the task on the caller.
   */
  std::shared_ptr<SerialExecutor> IoExecutor() const { return io_executor_; }

  /**
   * Teardown lane — AbortInflightDial, ChannelSession::Close, DropLink, completion
   * callbacks. Drained after Tick + PostToIo so handlers never run under mux delivery.
   */
  void PostDeferred(IoTask task);

  /**
   * Amp-clock delayed task (`Endpoint::GetClock().NowMs()`). Prefer over steady_clock
   * polls so VirtualClock harnesses stay deterministic. Any thread, and it never waits for a drive turn: off the lane
   * the timer is armed by the next turn, as a post is (pp-browser #816); its id is valid at once (CancelTimer it).
   */
  TimerId PostAfter(std::chrono::milliseconds delay, IoTask task);
  /** Absolute Amp-clock deadline. */
  TimerId PostAt(int64_t deadline_ms_abs, IoTask task);
  /**
   * Once this returns the timer never fires. So it takes the io lock (off the lane it waits for the turn, as a teardown
   * does): a cancel that only queued could let the timer fire after it, into what its caller is about to destroy.
   */
  void CancelTimer(TimerId id);

  /**
   * `fn` under the io lock. Off the lane that waits for the pump's whole turn: an off-lane reporter
   * (IoLaneMutex::SetOffLaneReporter) is told the caller's file and line, unless it is a setup call (SetupScope).
   */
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

  /**
   * `tick` runs on the io lane at the housekeeping cadence (SetHousekeepingInterval) whether or not anything is due:
   * an idle driver then wakes that often. Prefer AddIoDueTick.
   */
  IoTickId AddIoTick(IoTask tick);
  /**
   * `tick` runs on the io lane when it asked to (its result: how soon it runs again), and at the housekeeping cadence
   * while the lane is active — never more often than that cadence. A deadline sweep returns its earliest deadline;
   * one that polls state other events change (a link gone, a session closed) is run soon after those events anyway.
   */
  IoTickId AddIoDueTick(IoDueTick tick);
  /**
   * How often the walks run — over every connection, every link and the io ticks (default
   * kDefaultHousekeepingInterval; 0: every round). Datagrams, posted tasks and timers are every round whatever this
   * says. A walk per round cost a busy node its links times its datagram rate.
   */
  void SetHousekeepingInterval(std::chrono::milliseconds interval);
  void RemoveIoTick(IoTickId id);

  // --- Product-facing link plane (forwards to PeerLinkManager under strand) ---
  /** Link lifecycle events; delivered on the PostToIo lane. */
  LinkEventListenerId AddLinkEventListener(LinkEventListener listener);
  /**
   * Told the PeerId of each link that becomes Connected with a known peer, after its capability exchange started (a
   * nested carrier link has none), on the io lane, off the establish stack (v7.3; a rendezvous park waits on it).
   * Later than LinkEvent::Kind::Connected, which is told before the exchange.
   */
  PeerConnectedListenerId AddPeerConnectedListener(PeerConnectedListener listener);
  void RemovePeerConnectedListener(PeerConnectedListenerId id);
  void RemoveLinkEventListener(LinkEventListenerId id);

  /**
   * Any thread: from now on the lane publishes the link plane's state at each walk (LinkStateView), for LinkState()
   * and the link-state listeners. Off by default: a host that reads none pays for none. Turning it on publishes once
   * on the lane's next turn. A rebuild costs the dial book plus the link table, at most once per housekeeping interval.
   */
  void PublishLinkState();
  /**
   * Any thread, with no io lock: the state as the lane last published it — what GetLinkSnapshot, IsConnected,
   * ConnectedLinkFor, IsConnectedToPeerId, IsReachable and CountLinks answered then; off the lane, those reads answer
   * from it themselves (v7.7.1). An empty view (generation 0) until the first publish
   * or when PublishLinkState was never called. For a thread that must not wait for the lane (pp-browser #816).
   */
  std::shared_ptr<const LinkStateView> LinkState() const;
  using LinkStateListener = std::function<void(const std::shared_ptr<const LinkStateView>& view)>;
  using LinkStateListenerId = uint64_t;
  /**
   * `listener` runs on the lane after each publish whose state differs from the one before (a new generation). Keep it
   * short: post to the UI, do not draw there. Any thread; a listener removed while a publish runs may run once more.
   */
  LinkStateListenerId AddLinkStateListener(LinkStateListener listener);
  void RemoveLinkStateListener(LinkStateListenerId id);
  /**
   * Any thread, with no io lock: every link's connection stats and snapshot as the lane last published them
   * (LinkStatsView, at each walk while PublishLinkState is on, and at the end of a turn that changed the link state).
   * Empty (generation 0) until then.
   */
  std::shared_ptr<const LinkStatsView> LinkStats() const;
  /**
   * PeerLinkManager::LinkConnectionStats(handle) for a reader off the lane: the published stats (no io lock). On the
   * lane's own thread, or while nothing is published, the live call (on the lane it does not wait).
   */
  std::optional<adp::ConnectionStats> PublishedConnectionStats(LinkHandle handle);
  /** The link WithLiveLinkByDialKey would find for `key`, by the same rule (published off the lane). */
  std::optional<LinkHandle> PublishedLinkByDialKey(const DialKey& key);
  /** PeerLinkManager::RequestDropLink under the strand. */
  size_t RequestDropLink(const DialKey& peer_key);
  void EnsureAssociation(const DialKey& peer_key, LinkCb on_complete);
  void OpenChannel(const DialKey& peer_key, const std::string& protocol_id, ChannelPolicy policy,
                   ChannelCb on_complete);
  /**
   * Open `protocol_id` on the one link `link` names (a relay opening its target's protocol on that target's link):
   * LinkNotFound when the link is gone, AssociationNotReady when it is not connected. AwaitChannelOpen(link, …) next.
   */
  void OpenChannel(LinkHandle link, const std::string& protocol_id, ChannelPolicy policy, ChannelCb on_complete);
  /**
   * Absolute Amp-clock deadline (`Endpoint::GetClock().NowMs()`). Prefer WhenChannelOpenIn.
   */
  void WhenChannelOpen(const DialKey& peer_key, uint32_t channel_id, int64_t deadline_ms_abs,
                       std::function<void(bool ok)> done);
  /** Remaining duration from Amp clock now → absolute deadline for WhenChannelOpen. */
  void WhenChannelOpenIn(const DialKey& peer_key, uint32_t channel_id, std::chrono::milliseconds remaining,
                         std::function<void(bool ok)> done);
  /**
   * The channel's id once it is open, or why not: the peer refused it, the link it was opened on is gone, or
   * `remaining` ran out (ChannelOpenErr). Prefer it to WhenChannelOpen / WhenChannelOpenIn, which leave at v8.
   */
  void AwaitChannelOpen(const DialKey& peer_key, uint32_t channel_id, std::chrono::milliseconds remaining,
                        ChannelOpenCb done);
  /** AwaitChannelOpen for a channel on the one link `link` names (an inbound handler's, or OpenChannel's pinned one). */
  void AwaitChannelOpen(LinkHandle link, uint32_t channel_id, std::chrono::milliseconds remaining, ChannelOpenCb done);
  std::shared_ptr<ChannelSession> BindChannel(const DialKey& peer_key, uint32_t channel_id, ChannelPolicy policy,
                                              ChannelSession::FrameHandler on_frame,
                                              ChannelSession::ClosedCallback on_closed = {});
  /**
   * Bind a channel on the one link `link` names: what an inbound-channel handler uses (its ProtocolHandler is given the
   * handle), since a channel is numbered per link and two links to one peer (direct and relayed) can carry the same
   * number. Empty when that link is gone or has no mux.
   */
  std::shared_ptr<ChannelSession> BindChannel(LinkHandle link, uint32_t channel_id, ChannelPolicy policy,
                                              ChannelSession::FrameHandler on_frame,
                                              ChannelSession::ClosedCallback on_closed = {});
  /** A channel's state on the one link `link` names; nullopt when that link is gone or has no mux. */
  std::optional<ChannelState> GetChannelState(LinkHandle link, uint32_t channel_id);
  /** The ML-DSA public key the peer on `link` proved in its handshake; empty when that link is gone. */
  pp::crypto::ByteVector RemoteIdentity(LinkHandle link);

  // What hosts used to reach through Links() and GetEndpoint() (docs/HOST_API.md, step 3b).

  /**
   * A gate on new inbound associations, asked on the io lane before any handshake work; false refuses the newcomer at
   * once (its dialer takes it as a refusal). Empty: every newcomer goes on to the handshake. Any thread.
   */
  void SetInboundAdmission(std::function<bool()> admit);
  /** Inbound associations the admission gate refused, since start. Any thread. */
  uint64_t InboundRefusedByAdmission() const;
  /** What the budgets (PeerLinkConfig::budgets, A-ADV-01/05/07) turned away, since start. Any thread. */
  PeerLinkBudgetStats BudgetStats() const;
  /** Links in the link table now. Any thread, without the io lock: never a wait for the lane (v7.7.1). */
  size_t CountLinks() const;
  /**
   * Who is told our listen addresses in the capability offer: asked on the io lane with the remote PeerId (empty when
   * not known); must be cheap and thread-safe. Empty: every peer.
   */
  using ListenAddrDisclosure = ::pp::amp::ListenAddrDisclosure;
  void SetListenAddrDisclosure(ListenAddrDisclosure disclosure);
  /** Whether this node takes inbound associations (a relay or a node does; one that only dials need not). */
  void SetAcceptInbound(bool accept);
  /** This node's socket traffic since it was made (datagrams, bytes, retransmits, round trips). Any thread. */
  adp::EndpointStats DatagramStats() const;
  /**
   * The link-state reads — SnapshotByDialKey, SnapshotByPeerId, LinksOfPeer, ConnectedLinkFor, GetLinkSnapshot,
   * IsConnected, IsConnectedToPeerId, IsReachable, PreferredMultiaddr — are any thread's (v7.7.1). On the lane they
   * read the table, as always. Off it they do not wait for the lane's turn (pp-browser #816): while PublishLinkState
   * is on they answer as the lane last published (LinkState, LinkStats: at most a housekeeping interval old, a link
   * event or a dial-book change at the end of its turn), with no io lock; else they read the table under the io lock
   * when the lane is between turns, taken without a wait. Only with nothing published while a turn runs does one wait
   * for it — a host whose readers must never wait (a UI's thread) turns PublishLinkState on.
   */
  LinkSnapshotEx SnapshotByDialKey(const DialKey& key) const;
  LinkSnapshotEx SnapshotByPeerId(const std::string& peer_id, TransportClass prefer = TransportClass::Adp) const;
  /**
   * The snapshot of the one link `handle` names (v7.8): its peer's PeerId, its own dial key, transport, path kind,
   * phase, keepalive tier and remote endpoint — what a relay reads of an inbound channel's link. nullopt when that link
   * (that generation of it) is gone. Any thread, as SnapshotByDialKey.
   */
  std::optional<LinkSnapshotEx> SnapshotOf(LinkHandle handle) const;
  /**
   * Open channels across every link, by protocol id (an operator's gauge). Any thread: off the lane it waits for the
   * lane's turn (the io lock), so a host reads it now and then, not on every frame.
   */
  std::unordered_map<std::string, size_t> CountOpenChannelsByProtocol();
  /**
   * Every Connected link to `peer_id` (ADP and carrier-backed): how many, and each one's handle and path. Any thread
   * (SnapshotByDialKey says how off the lane).
   */
  std::vector<LinkSnapshotEx> LinksOfPeer(const std::string& peer_id) const;
  /**
   * Whether the Connected ADP link to `peer_key` (dial key or PeerId) is alive: true at once when heard from within
   * `heard_within`, else after a probe (false when it is evicted for silence or goes). `done` runs on the io lane.
   */
  void VerifyLink(const DialKey& peer_key, std::chrono::milliseconds heard_within,
                  std::function<void(bool alive)> done);
  /** Each round-trip sample (ms), on the io lane (a host's histogram). Set before traffic starts. */
  void SetRttObserver(std::function<void(int64_t rtt_ms)> observer);
  /**
   * A NAT primer toward `peer` with IP TTL `ttl` (Endpoint::SendPrimer, v7.3): a punch sends them before its burst, so
   * this side's NAT maps the path before the peer's first datagram arrives (a NAT that sees the peer's first has
   * already given our port away). An error when the socket cannot set a datagram's TTL (nothing sent). Any thread.
   */
  Roe<void> SendPrimer(const adp::IpEndpoint& peer, int ttl);
  /** The Amp clock now (ms): the clock every Amp deadline is on. Any thread. */
  int64_t NowMs() const;
  /**
   * A port for `protocol_id` (docs/HOST_API.md § Step 3e): serve it, open it on a peer's link, warm a peer. Any number
   * of ports may open a protocol; one at a time serves it (ProtocolPort::Serve). This runtime must outlive its ports.
   */
  std::shared_ptr<ProtocolPort> Port(const std::string& protocol_id, ChannelPolicy policy);
  /**
   * A port with a policy per channel class (v7.7): control and media of one protocol id. Null when `policies` is empty
   * or names a class twice.
   */
  std::shared_ptr<ProtocolPort> Port(const std::string& protocol_id, PortPolicies policies);
  /**
   * The guest view of this node (AmpGuest, v7.6): what a library hosted on it uses — ports, the lane, the clock, dial
   * registration, counts — and not the host's controls. Any thread. This runtime must outlive it and its ports.
   */
  AmpGuest Guest() { return AmpGuest(*this); }
  /**
   * The Connected link an open by `peer_key` (a dial key or a PeerId) would use now (OpenChannel's rule), or none. Any
   * thread, as the other link-state reads (SnapshotByDialKey).
   */
  std::optional<LinkHandle> ConnectedLinkFor(const DialKey& peer_key) const;
  /** Any thread, as SnapshotByDialKey says. */
  PeerLinkSnapshot GetLinkSnapshot(const DialKey& peer_key) const;
  bool IsConnected(const DialKey& peer_key) const;
  bool IsConnectedToPeerId(const std::string& peer_id) const;
  bool IsReachable(const std::string& peer_id) const;
  Roe<void> RegisterEndpoint(const DialKey& peer_key, const std::string& multiaddr);
  Roe<void> RegisterEndpoints(const DialKey& peer_key, const std::vector<std::string>& multiaddrs);
  /** See PeerLinkManager::UnregisterEndpoint. */
  void UnregisterEndpoint(const DialKey& peer_key);
  std::optional<std::string> PreferredMultiaddr(const std::string& peer_id) const;

  void SetProtocolHandler(const std::string& protocol_id, ProtocolHandler handler);
  /** See PeerLinkManager::SetRefuseUnhandledOpens — product hosts whose handlers are the whole surface. */
  void SetRefuseUnhandledOpens(bool refuse);
  void RemoveProtocolHandler(const std::string& protocol_id);
  void SetCapabilityHandler(CapabilityHandler handler);
  void SetLocalListenMultiaddrs(std::vector<std::string> multiaddrs);
  void SetAdvertisedProtocols(std::vector<std::string> protocols);
  /** See PeerLinkManager::SetAdvertisedNodeInfo (N032). */
  void SetAdvertisedNodeInfo(std::string node_version, std::vector<std::string> features);
  /** See PeerLinkManager::RemoteCapability (N032). */
  std::optional<CapabilityPayload> RemoteCapability(const std::string& peer_id) const;
  /** See PeerLinkManager::UnreadableCapability (U6). */
  std::optional<UnreadableCapabilityOffer> UnreadableCapability(const std::string& peer_id) const;
  /**
   * A copy of the capability offer this node makes (v7.8): its PeerId, listen addresses (all of them: the disclosure
   * policy picks per peer who is told them), advertised protocols, wire and node version, features. Any thread: off
   * the lane it waits for the lane's turn (the io lock), as CountOpenChannelsByProtocol does — read it now and then.
   */
  CapabilityPayload LocalCapability() const;

  void MarkWarm(const DialKey& peer_key);
  void MarkHot(const DialKey& peer_key);
  void ClearWarm(const DialKey& peer_key);
  void ClearDialBackoff(const DialKey& peer_key);
  /** Local network changed: probe every ADP link, evict the silent ones fast (PeerLinkManager::OnNetworkChanged). Any thread. */
  void NotifyNetworkChanged();
  /**
   * Is the UDP socket alive (v7.4; pp-dude CR031 — was the host's job, through the endpoint)? iOS can leave an app's
   * socket dead across a suspend or a path change: sends fail, or nothing ever arrives. The check sends a short
   * datagram from the socket to its own port (dropped unread) and waits for any datagram to arrive
   * (kSocketProbeFirstWait, then once more kSocketProbeSecondWait). A dead socket is reopened on its port — peers and
   * relays reach us where they did — the links are probed as after a network change, and the socket probed again.
   * One check at a time: a request while one runs is covered by its outcome. A receive error starts one by itself, at
   * most every kReceiveErrorCheckGap. Every outcome goes to the socket check observer. Any thread.
   */
  void CheckSocket(SocketCheckReason reason);
  /** Told each socket check's outcome, on the io lane (a host re-learns its addresses after a reopen). */
  void SetSocketCheckObserver(std::function<void(const SocketCheck&)> observer);
  static constexpr std::chrono::milliseconds kSocketProbeFirstWait{300};
  static constexpr std::chrono::milliseconds kSocketProbeSecondWait{1000};
  static constexpr std::chrono::milliseconds kReceiveErrorCheckGap{5000};
  void AbortInflightDial(const DialKey& peer_key);

  /**
   * Parallel ephemeral dials to ADP multiaddrs within an Amp-clock window.
   * Registers under DialKeys `amp:burst:N:…` so inbound PeerId adopt can own the
   * live link (A026). Win = IsConnectedToPeerId (Connected ADP, not carrier).
   * Abort losers + on_done settle via PostDeferred. Prefer calling from PostToIo /
   * SM work already off the mux stack — do not start under ChannelMux delivery.
   */
  void BurstDial(const std::vector<std::string>& multiaddrs, std::chrono::milliseconds window, BurstDialCb on_done,
                 BurstDialOptions options = {});

  void EstablishNestedOverCarrier(const DialKey& peer_key, std::shared_ptr<ChannelSession> carrier, bool initiator,
                                  LinkCb on_complete);
  void EnableNestedCarrierAccept(bool enable, std::string protocol_id = kAmpCircuitCarrierProtocolId);

  template <typename Fn>
  bool WithLiveLink(LinkHandle handle, Fn&& fn) {
    return links_.WithLiveLink(handle, std::forward<Fn>(fn));
  }
  template <typename Fn>
  bool WithLiveLinkByDialKey(const DialKey& key, Fn&& fn) {
    return links_.WithLiveLinkByDialKey(key, std::forward<Fn>(fn));
  }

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
  friend class ProtocolPort;
  /** One port serves a protocol id at a time: false when another does. Any thread. */
  bool ClaimPortProtocol(const std::string& protocol_id);
  void ReleasePortProtocol(const std::string& protocol_id);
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

  adp::Endpoint& endpoint_;
  mutable IoLaneMutex io_mu_;
  PeerLinkManager links_;
  EndpointPump pump_;
  std::deque<IoTask> io_queue_;
  std::deque<IoTask> deferred_queue_;
  /**
   * PostToIo / PostDeferred from a thread not holding the io lock: queued here under post_mu_ alone, merged into
   * io_queue_ / deferred_queue_ (MergeOffLanePostsLocked) at every drain and before every post made on the lane, so
   * posts keep their order. post_wake_ is wake_'s copy for those posters.
   */
  std::mutex post_mu_;
  std::deque<IoTask> off_lane_posts_;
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

/** The runtime's name (v7.3; pp-dude CR031): a class in Amp is not named for the layer above it. */
using AmpRuntime = MeshRuntime;

} // namespace pp::amp
