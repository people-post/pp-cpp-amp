#pragma once

#include "amp/L1/Types.h"
#include "amp/L3/Capability.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "amp/L3/TrafficClass.h"
#include "amp/L3/Types.h"
#include "amp/link/AmpGuest.h"
#include "amp/link/IoLaneMutex.h"
#include "amp/link/LinkEvents.h"
#include "amp/link/LinkIdentity.h"
#include "amp/link/LinkStateView.h"
#include "amp/link/LinkStatsView.h"
#include "amp/link/NamedTask.h"
#include "amp/link/ProtocolPort.h"
#include "amp/link/Types.h"
#include "common/Error.h"
#include "common/SerialExecutor.h"
#include "crypto/Types.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <source_location>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pp::amp {

class RuntimeCore;
struct RuntimeAccess;

/** Result of AmpRuntime::BurstDial (parallel ephemeral ADP dials). */
struct BurstDialResult {
  bool ok = false;
  /**
   * When ok: of the addresses dialled (the first eight distinct ADP addresses given), the one the peer's direct link
   * stands at (its endpoint, an IPv4-mapped address read as its IPv4 address); empty when the link stands at none of
   * them (it came up from another address) (v10.1).
   * A given host-name address is never the one named. Else: the last address dialled, empty when none was.
   */
  std::string dialed;
  std::string error;
  /**
   * Why it failed, as a dial's code (none when ok): no address to dial is EndpointNotRegistered, the window running out
   * with no answer is DialTimeout, else the last dial's own code. `error` stays its text.
   */
  std::optional<LinkErr> code;
};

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
  /**
   * It did not: it was closed and bound again (DatagramIo::Reopen: on its port when it can; a port the system picked
   * that is now in use is given up for another), and the links probed.
   */
  bool reopened = false;
  /**
   * The reopen came back on another port (v9.31): the socket's LocalEndpoint() says it. What the host states of its
   * addresses, its port mappings and its records follow it.
   */
  bool port_changed = false;
  /** Alive now: the first probe answered, or the one after the reopen did. */
  bool alive = false;
  /** Why it was dead, and why the reopen or the probe after it failed. */
  std::string error;
};

/**
 * How a burst opens the way through NATs (v7.3; a host's NAT lab). Default: neither — the burst starts at once.
 */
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
 * One Amp node's link plane, as a host drives and uses it: the product entry for link ops (ADR_LINK_PLANE;
 * docs/HOST_API.md). Made by AmpStack::Create (the socket, the identity, the peer table); a host names peers, links
 * (LinkHandle) and channels, and never holds Amp's internal objects. The implementation is behind a pointer (v8): this
 * header includes no internal one.
 *
 * Drive model (exclusive):
 * - Exactly one driver calls Pump/Tick/Drive (an AmpDriver thread, or the test harness
 *   acting as Amp). Nested Pump/Tick/Drive is refused. A driver thread that claims the
 *   runtime (ClaimDriver) is its only driver: a drive from any other thread is refused
 *   too (counted: RefusedDrives) — a second driver is a bug, not a race to serialize.
 * - PostToIo — work lane (SM steps, dial start, enqueue). Drained during Drive.
 * - PostDeferred — teardown lane (Abort, Close, DropLink, on_done). Runs after Tick
 *   and work drain so mux/session frames are off the stack.
 * - PostAfter — Amp-clock timers (sync windows, deadlines). Fired each Drive turn.
 *
 * Idle driver: each Drive says how soon the next turn has something to do (DriveResult::next_due — timers, resends,
 * the walks' deadlines, io ticks), and the driver waits until then or a datagram on the socket. A change
 * another thread makes on the lane that is due sooner wakes it (SetWakeHandler): a post, an earlier timer, a
 * reliable send, anything at all while it waits longer than the housekeeping interval.
 */
/**
 * The most often AmpRuntime walks every link and runs an io tick — while the lane is active (datagrams, posted work,
 * timers, other threads' calls), and once after it; idle, a walk waits for the earliest deadline the last one found
 * and a tick for the time it asked for. Their deadlines are seconds long
 * (handshake and liveness timeouts, keepalives, FRAG sweeps, nested-carrier resends from 500 ms). What must be
 * prompt is not on it: resends of ADP reliable packets (every round, only connections with packets
 * in flight) and queued sends (flushed when an ack frees window). Walked every 5 ms, a node with 6k idle parked
 * clients spent ~85 % of its CPU walking (a stress lab, 2026-11-07).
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

class AmpRuntime {
public:
  using IoTask = std::function<void()>;
  /** An io tick that says how soon it wants to run again (kIoTickIdle: not before the lane is active again). */
  using IoDueTick = std::function<std::chrono::milliseconds()>;
  static constexpr std::chrono::milliseconds kIoTickIdle = std::chrono::milliseconds::max();
  using IoTickId = uint64_t;
  using TimerId = uint64_t;
  using BurstDialCb = std::function<void(BurstDialResult)>;

  /** Its IoExecutor's calls stop here: they are no-ops from now on (one running elsewhere is waited for). */
  ~AmpRuntime();
  AmpRuntime(const AmpRuntime&) = delete;
  AmpRuntime& operator=(const AmpRuntime&) = delete;

  const std::string& LocalPeerId() const;

  void Start();
  /**
   * Ends the runtime's links and work. A wait under way (`AwaitChannelOpen`, `EnsureAssociation`) gets no callback,
   * then or after a later `Start`; what its callback captured is released by the time Stop returns. A wait begun once
   * Stop has dropped those is answered as the lane runs again, as a post made then is run.
   */
  void Stop();
  bool IsStarted() const;

  /** True while Pump/Tick/Drive is on the stack (exclusive-driver guard). Any thread. */
  bool IsDriving() const;

  /**
   * The calling thread becomes this runtime's only driver until ReleaseDriver or Stop: Pump,
   * Tick and Drive from any other thread return at once, doing nothing. The thread that owns
   * the drive loop calls it as the loop starts (an AmpDriver, a pump of one's own).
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
  uint64_t RefusedDrives() const;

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
   * Any thread: how to end the driver's idle wait (AmpDriver sets it). Called by a thread other than the one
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
   * `report`, after the lock is let go. The lane must stay short: what blocks belongs on a worker (a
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
  uint64_t TurnsOverBudget() const;

  /**
   * Work lane — drained during Drive (after io ticks / before or with pump). Any thread, and it never waits for a drive
   * turn: a thread not holding the io lock queues the task under a lock of its own (the pump holds the io lock for a
   * whole turn, so waiting for it from a thread that holds a lock the lane may need — the UI's, inside a platform
   * callback — deadlocks). Tasks run in the order they were posted; one posted from the lane (a task,
   * a callback, inside WithIoLock) still runs in the same turn when the budget allows.
   */
  void PostToIo(IoTask task);
  /**
   * The same, by how urgent the task is (pp-specs traffic-classes TC014): a tier-1 task (TrafficTier::Immediate — an
   * audio frame, a control reply) runs before the turn's other posts, in the order tier-1 tasks were posted, and is not
   * held by the turn budget, so keep it short. Other tiers are PostToIo(task). Tier-1 and other posts keep their order
   * within each, not between them. Any thread, never a wait for a turn.
   */
  void PostToIo(IoTask task, TrafficTier tier);

  /**
   * The device's uplink, bytes per second, shared by every link (PeerLinkConfig::uplink_bytes_per_s; pp-specs
   * traffic-classes phase 2): past it frames wait and go by class across links, and best-effort ones past their
   * deadline are dropped. 0: no limit. Any thread: applied on the io lane.
   */
  void SetUplinkRate(uint64_t bytes_per_s);
  /**
   * The device's traffic policy (pp-specs traffic-classes TC013, phase 6): the classes it holds wait on every link — a
   * reliable frame queued in its order, a lossy one until its deadline drops it — and TransferBudget says them paused.
   * A class let go goes at once. Any thread (posted to the io lane).
   */
  void SetTrafficPolicy(const TrafficPolicy& policy);
  /** The policy now (any thread). */
  TrafficPolicy TrafficPolicyNow() const;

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
  std::shared_ptr<SerialExecutor> IoExecutor() const;

  /**
   * Teardown lane — AbortInflightDial, ChannelSession::Close, DropLink, completion
   * callbacks. Drained after Tick + PostToIo so handlers never run under mux delivery.
   */
  void PostDeferred(IoTask task);

  /**
   * Amp-clock delayed task (NowMs()). Prefer over steady_clock
   * polls so VirtualClock harnesses stay deterministic. Any thread, and it never waits for a drive turn: off the lane
   * the timer is armed by the next turn, as a post is; its id is valid at once (CancelTimer it).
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
    std::lock_guard lock(IoMutex());
    return std::forward<Fn>(fn)();
  }
  template <typename Fn>
  auto WithIoLock(Fn&& fn, const std::source_location where = std::source_location::current()) const -> decltype(fn()) {
    IoLaneMutex::CallSiteScope site({where.file_name(), static_cast<uint32_t>(where.line())});
    std::lock_guard lock(IoMutex());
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

  // --- The link plane ---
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
   * Each channel opened on a link (v9.12): this host's, and a peer's that a protocol handler took (ChannelOpenEvent);
   * on the PostToIo lane, off the open's stack. Any thread.
   */
  ChannelOpenListenerId AddChannelOpenListener(ChannelOpenListener listener);
  void RemoveChannelOpenListener(ChannelOpenListenerId id);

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
   * or when PublishLinkState was never called. For a thread that must not wait for the lane.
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
   * The connection stats of the link `handle` names (for a nested link, the one carrying it), for a reader off the
   * lane: the published stats (no io lock). On the lane's own thread, or while nothing is published, the live read (on
   * the lane it does not wait). nullopt when that link is gone.
   */
  std::optional<adp::ConnectionStats> PublishedConnectionStats(LinkHandle handle);
  /**
   * What a producer streaming over `handle` may send now (v8.5; LinkSendBudget): for a nested link, the path carrying it.
   * Any thread, as PublishedConnectionStats (the published stats: at most a housekeeping interval old). nullopt when that
   * link is gone.
   */
  std::optional<LinkSendBudget> SendBudget(LinkHandle handle);
  /** The link `key` names now — its own, or the one it is an alias of (published off the lane). */
  std::optional<LinkHandle> PublishedLinkByDialKey(const DialKey& key);
  /**
   * Drop the links `peer_key` (a dial key or PeerId) names, telling each peer: how many. Any thread. A dial under way
   * on such a link ends with it: its waiters hear the failure, and it no longer counts toward max_concurrent_dials
   * (no backoff; the dial's other addresses are not tried).
   */
  size_t RequestDropLink(const DialKey& peer_key);
  /** A Connected link for `peer_key`, dialing if there is none: for the host's own work (LinkWork::Own). */
  void EnsureAssociation(const DialKey& peer_key, LinkCb on_complete);
  /**
   * EnsureAssociation for `work` (v9.19; docs/architecture/YIELDING.md). The host's own claims the link, or the dial
   * in flight, for the host. A yielding dial starts only with headroom (kYieldingDialHeadroom, kYieldingLinkHeadroom)
   * and fails LinkErr::Yielded otherwise, or when the host's own dial takes it at a full table.
   */
  void EnsureAssociation(const DialKey& peer_key, LinkWork work, LinkCb on_complete);
  /**
   * Open `protocol_id` to `peer_key` (a dial key or a PeerId): on the Connected link ConnectedLinkFor names if there is
   * one, else after dialing. The channel's id, or why not; AwaitChannelOpen next. A key's link, for an open, a bind
   * (BindChannel), a wait (AwaitChannelOpen) or a read (ConnectedLinkFor, GetLinkSnapshot), is Amp's one rule (v8):
   * the key's own link — but a direct link to the same peer over a relayed (carrier-backed) one under the key: a
   * channel open while relayed stays where it is, a new one goes direct once a direct link is up — else the peer's
   * best Connected link (direct, then relayed).
   */
  void OpenChannel(const DialKey& peer_key, const std::string& protocol_id, ChannelPolicy policy,
                   ChannelCb on_complete);
  /**
   * Open `protocol_id` on the one link `link` names (a relay opening its target's protocol on that target's link):
   * LinkNotFound when the link is gone, AssociationNotReady when it is not connected. AwaitChannelOpen(link, …) next.
   */
  void OpenChannel(LinkHandle link, const std::string& protocol_id, ChannelPolicy policy, ChannelCb on_complete);
  /**
   * The channel's id once it is open, or why not: the peer refused it, the link it was opened on is gone, or
   * `remaining` ran out (ChannelOpenErr; an open that ran out of time is reset).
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

  // Admission, counts, disclosure, the socket (docs/HOST_API.md, step 3b).

  /**
   * A gate on new inbound associations, asked on the io lane before any handshake work; false refuses the newcomer at
   * once (its dialer takes it as a refusal). Empty: every newcomer goes on to the handshake. Any thread.
   */
  void SetInboundAdmission(std::function<bool()> admit);
  /** Inbound associations the admission gate refused, since start. Any thread. */
  uint64_t InboundRefusedByAdmission() const;
  /** What the budgets (PeerLinkConfig::budgets, A-ADV-01/05/07) turned away, since start. Any thread. */
  PeerLinkBudgetStats BudgetStats() const;
  /** What the link caps turned away, and what yielding work gave up, since start (v9.19). Any thread. */
  PeerLinkCapStats CapStats() const;
  /**
   * What this node's links sent, by traffic class, since start (pp-specs traffic-classes TC012): frames, bytes, how
   * long frames waited to be sent, refusals of a full send queue. Any thread.
   */
  TrafficStats TrafficByClass() const;
  /**
   * What a transfer outside the transport (HTTPS) of class `cls` may take now (TC010; TrafficBudgetFor): a Background
   * one is paused while a call's audio or a live session's interactive data is flowing. Any thread.
   */
  TrafficBudget TransferBudget(TrafficClass cls) const;
  /** Links in the link table now. Any thread, without the io lock: never a wait for the lane (v7.7.1). */
  size_t CountLinks() const;
  /**
   * Who is told our listen addresses in the capability offer: asked on the io lane with the remote PeerId (empty when
   * not known); must be cheap and thread-safe. Empty: every peer.
   */
  void SetListenAddrDisclosure(ListenAddrDisclosure disclosure);
  /** Whether this node takes inbound associations (a relay or a node does; one that only dials need not). */
  void SetAcceptInbound(bool accept);
  /** This node's socket traffic since it was made (datagrams, bytes, retransmits, round trips). Any thread. */
  adp::EndpointStats DatagramStats() const;
  /**
   * The link-state reads — SnapshotByDialKey, SnapshotByPeerId, LinksOfPeer, ConnectedLinkFor, GetLinkSnapshot,
   * IsConnected, IsConnectedToPeerId, IsReachable, PreferredMultiaddr, HeldMultiaddr (v10.3) — are any thread's
   * (v7.7.1). On the lane they
   * read the table, as always. Off it they do not wait for the lane's turn: while PublishLinkState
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
   * A NAT primer toward `peer` with IP TTL `ttl` (v7.3): a punch sends them before its burst, so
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
  AmpGuest Guest();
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
  /**
   * Where to dial `peer_key`: in front of its candidates, the key's own (a hold AppendEndpoint set on it stays).
   * `proof` says what the address stands on (AddressProof): the default, `Proved`, is the host's own word; `Unproven`
   * never takes back a proof the address has. A new key in a full book takes the place of one used least recently, or
   * is refused "amp link: dial book full" (PeerLinkConfig::dial_book_room). Past 16 candidates (v10.4) the last one
   * held only by an append goes first, then the last of the key's own; a hold goes with its address.
   */
  Roe<void> RegisterEndpoint(const DialKey& peer_key, const std::string& multiaddr,
                             AddressProof proof = AddressProof::Proved);
  /**
   * Replace `peer_key`'s own candidates, best first; `proof` as RegisterEndpoint (proofs addresses had are kept). One
   * the list names is the key's own, and a hold AppendEndpoint set on it stays (v10.4). A held address the list does
   * not name stays behind the list, held only, in its order, while the key has room, as RegisterEndpoint: one that
   * finds none goes with its hold, and RemoveEndpoint finds nothing of it. A list naming another PeerId than the key
   * holds keeps none.
   */
  Roe<void> RegisterEndpoints(const DialKey& peer_key, const std::vector<std::string>& multiaddrs,
                              AddressProof proof = AddressProof::Proved);
  /**
   * The networks this host is attached to: its interfaces' prefixes ("203.0.113.0/24", "2001:db8::/64"), replacing the
   * list held. A peer reached at an address inside one is on a local network, as one in the fixed local ranges is
   * (10/8, 172.16/12, 192.168/16, 169.254/16, 127/8, 100.64/10, ::1, fe80::/10, fc00::/7; an IPv4-mapped address by
   * its IPv4 address): its packets never count as heard from outside (LinkEvent::heard_outside). An IPv4-mapped
   * prefix is its IPv4 prefix ("::ffff:203.0.113.0/120" is "203.0.113.0/24"). Refused whole, keeping the list held,
   * when an entry does not parse, has a prefix of 0 (an IPv4-mapped one of 96) or beyond its family's bits, or there
   * are more than 64. Empty: none, the fixed ranges alone. Any thread; keep it current as the interfaces change.
   */
  Roe<void> SetAttachedNetworks(const std::vector<std::string>& cidrs);
  /**
   * Where else to dial `peer_key`, on another peer's word (v10.2): `multiaddr` behind its candidates, unproven
   * (AddressProof::Unproven), dialled after every address the key holds. A key the book has not is taken only as the
   * PeerId the address names, with this as its only address. The address dialled first, a dial in flight and the
   * backoff stay as they are. The append holds the address until RemoveEndpoint or KeepEndpoint (v10.4): one the
   * key holds as its own is held where it stands, still the key's own. True: the hold is set; false: an append holds
   * it already. Refused: an empty key; an address that does not parse, or names another PeerId than the key's; a new
   * key other than the PeerId the address names; a new address when the key's candidates are full (16); a new key in
   * a full book, which takes no other key's place (unlike RegisterEndpoint).
   * As RegisterEndpoint, it does not judge whether the address is dialable from here (a loopback or link-local one is
   * taken): a caller booking another peer's word refuses those itself.
   */
  Roe<bool> AppendEndpoint(const DialKey& peer_key, const std::string& multiaddr);
  /**
   * End the hold AppendEndpoint set on `multiaddr` (v10.2; v10.4 the hold). An address held only by it leaves,
   * wherever it stands in the key's candidates: dialled next when it went, the key's first is dialled next again; the
   * key's only address, the key goes with its backoff and last error (as UnregisterEndpoint; a link it has stays);
   * else the backoff stays. One that is the key's own (registered, proved by a dial of this host's, taken among the
   * peer's own addresses where this host takes them, or kept) stays where it stands. True: a hold was dropped; false:
   * none held it.
   */
  bool RemoveEndpoint(const DialKey& peer_key, const std::string& multiaddr);
  /**
   * Keep an address AppendEndpoint holds (v10.3) as the key's own, in whichever form it is named, and drop the hold:
   * RemoveEndpoint finds it no more, and HeldMultiaddr answers it as any other. Where it stands in the key's
   * candidates, the address dialled next and the backoff stay. For a host that finds the peer's own link at an
   * address it appended. True: a hold was there (held only, or the key's own and held, v10.4); false: none (taken
   * back, kept already, or never appended).
   */
  bool KeepEndpoint(const DialKey& peer_key, const std::string& multiaddr);
  /**
   * Forget the key's own addresses, its proofs and last error (a link it has stays). An address AppendEndpoint holds
   * stays (v10.4), the key's own or not, held only from then on, in its order, the first dialled next (a dial waiting
   * on a name's address goes on to it at once), with the key's backoff as it is: only RemoveEndpoint, a full book
   * letting the key go, or the stop takes it. With none held, the key goes with its backoff.
   */
  void UnregisterEndpoint(const DialKey& peer_key);
  /**
   * The address a dial of `peer_id` tries now, which may be one another peer stated (AppendEndpoint): HeldMultiaddr
   * for an address the key holds as its own. A dial key with a record answers with that record's active address; a
   * peer id with the first record (in the book's order) that names it and has one.
   */
  std::optional<std::string> PreferredMultiaddr(const std::string& peer_id) const;
  /**
   * The address the dial book holds for `peer_id` as its own (v10.3): an address there by AppendEndpoint alone is
   * passed over, so an append changes nothing this answers. A record's answer is its active address when that is its
   * own, else the first of its own in its list. A dial key whose record has one answers with it; else, as a peer id,
   * with the first record (in the book's order) that names it and has one. None: no address of its own anywhere.
   */
  std::optional<std::string> HeldMultiaddr(const std::string& peer_id) const;

  void SetProtocolHandler(const std::string& protocol_id, ProtocolHandler handler);
  /**
   * Refuse a peer's open of a protocol with no handler at once (RefusedNoHandler), rather than leave it for a handler set
   * later — product hosts whose handlers are the whole surface.
   */
  void SetRefuseUnhandledOpens(bool refuse);
  void RemoveProtocolHandler(const std::string& protocol_id);
  void SetCapabilityHandler(CapabilityHandler handler);
  void SetLocalListenMultiaddrs(std::vector<std::string> multiaddrs);
  void SetAdvertisedProtocols(std::vector<std::string> protocols);
  /** The node version and features this node's capability offer carries. */
  void SetAdvertisedNodeInfo(std::string node_version, std::vector<std::string> features);
  /** The last capability offer `peer_id` made; nullopt before one arrived. */
  std::optional<CapabilityPayload> RemoteCapability(const std::string& peer_id) const;
  /** A capability offer from `peer_id` this release could not read, if one came. */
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
  /** Local network changed: probe every ADP link, evict the silent ones fast. Any thread. */
  void NotifyNetworkChanged();
  /**
   * Is the UDP socket alive (v7.4; was the host's job, through the endpoint)? iOS can leave an app's
   * socket dead across a suspend or a path change: sends fail, or nothing ever arrives. The check sends a short
   * datagram from the socket to its own port (dropped unread) and waits for any datagram to arrive
   * (kSocketProbeFirstWait, then once more kSocketProbeSecondWait). A dead socket is reopened on its port when it can
   * — peers and relays reach us where they did; one the system picked that is now in use is given up for another —
   * the links are probed as after a network change, and the socket probed again.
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
   * live link (A026). Win = IsConnectedToPeerId (Connected ADP, not carrier). Dials the first eight distinct ADP
   * addresses given; the rest are not dialled.
   * Abort losers + on_done settle via PostDeferred. Prefer calling from PostToIo /
   * SM work already off the mux stack — do not start under ChannelMux delivery.
   * An address is proved for its burst dial (AddressProof) only when it is already proved under the peer's own key,
   * its PeerId (v9.25).
   */
  void BurstDial(const std::vector<std::string>& multiaddrs, std::chrono::milliseconds window, BurstDialCb on_done,
                 BurstDialOptions options = {});

  void EstablishNestedOverCarrier(const DialKey& peer_key, std::shared_ptr<ChannelSession> carrier, bool initiator,
                                  LinkCb on_complete);
  void EnableNestedCarrierAccept(bool enable, std::string protocol_id = kAmpCircuitCarrierProtocolId);
  /**
   * Carriers per tier (v9.2; pp-specs traffic-classes TC008): `carrier`, another bridge to the same peer through the
   * hop of the nested link under `peer_key`, carries that link's `tier` (Immediate or Leftover) once it joins, so the
   * hop forwards the tier as such. The dialing end, once the nested link is Connected; the peer must name
   * "amp-carrier-tiers/1" in its offer (NestedPeerTakesCarrierTiers), else the carrier is closed. The link owns the
   * carrier from here and closes it when it gives it up or goes itself (which ends the hop's bridge). Until it joins,
   * and once it ends, the tier rides the first carrier. On the io lane.
   */
  LinkRoe AddNestedCarrier(const DialKey& peer_key, TrafficTier tier, std::shared_ptr<ChannelSession> carrier);
  /** Whether the nested link's peer takes carriers per tier; nullopt: no such link, or its offer has not come yet. */
  std::optional<bool> NestedPeerTakesCarrierTiers(const DialKey& peer_key);

private:
  friend class AmpStack;
  friend class ProtocolPort;
  friend struct RuntimeAccess;

  explicit AmpRuntime(std::unique_ptr<RuntimeCore> core);
  IoLaneMutex& IoMutex() const;
  /** One port serves a protocol id at a time: false when another does. Any thread. */
  bool ClaimPortProtocol(const std::string& protocol_id);
  void ReleasePortProtocol(const std::string& protocol_id);

  std::unique_ptr<RuntimeCore> core_;
};

} // namespace pp::amp
