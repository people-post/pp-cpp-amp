#include "amp/link/RuntimeCore.h"

#include "amp/L1/IpNetworks.h"
#include "amp/L3/ChannelMux.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/PeerLink.h"
#include "common/LogText.h"

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <type_traits>
#include <typeinfo>
#if defined(__GNUG__)
#include <cxxabi.h>
#endif
#include <atomic>
#include <utility>
#include <vector>

namespace pp::amp {

namespace {

/** A type's name as C++ writes it (GCC / Clang mangle typeid names; MSVC's are readable already). */
std::string DemangledTypeName(const std::type_info& type) {
#if defined(__GNUG__)
  int status = 0;
  char* demangled = abi::__cxa_demangle(type.name(), nullptr, nullptr, &status);
  std::string name = status == 0 && demangled != nullptr ? demangled : type.name();
  std::free(demangled);
  return name;
#else
  return type.name();
#endif
}

/** The runtimes whose io lock this thread holds through IoExecutor::RunAndWait, innermost last. */
std::vector<const RuntimeCore*>& RunningAndWaiting() {
  thread_local std::vector<const RuntimeCore*> runtimes;
  return runtimes;
}

/** A AmpRuntime's io lane as a SerialExecutor (AmpRuntime::IoExecutor). */
class IoLaneExecutor final : public SerialExecutor {
public:
  /** `with_runtime`: runs its argument on the runtime, or not at all once the runtime is gone. */
  using WithRuntime = std::function<void(const std::function<void(RuntimeCore&)>&)>;

  explicit IoLaneExecutor(WithRuntime with_runtime) : with_runtime_(std::move(with_runtime)) {}

  void Post(Task task) override {
    with_runtime_([&task](RuntimeCore& runtime) { runtime.PostToIo(std::move(task)); });
  }

  bool RunsTasksOnCurrentThread() const override {
    bool on = false;
    with_runtime_([&on](RuntimeCore& runtime) {
      const auto& running = RunningAndWaiting();
      on = runtime.OnDriverThread() || std::find(running.begin(), running.end(), &runtime) != running.end();
    });
    return on;
  }

  TimerId PostAfter(std::chrono::milliseconds delay, Task task) override {
    TimerId id = 0;
    with_runtime_([&](RuntimeCore& runtime) { id = runtime.PostAfter(delay, std::move(task)); });
    return id;
  }

  void CancelTimer(TimerId id) override {
    with_runtime_([id](RuntimeCore& runtime) { runtime.CancelTimer(id); });
  }

  void RunAndWait(const Task& task) override {
    if (!task) {
      return;
    }
    // A lifecycle edge (a library's start or stop, its wiring): a setup call, so not an off-lane wait.
    IoLaneMutex::SetupScope setup;
    bool ran = false;
    with_runtime_([&](RuntimeCore& runtime) {
      runtime.WithIoLock([&]() {
        auto& running = RunningAndWaiting();
        running.push_back(&runtime);
        struct Leave {
          std::vector<const RuntimeCore*>& running;
          ~Leave() { running.pop_back(); }
        } leave{running};
        ran = true;
        task();
      });
    });
    if (!ran) {
      task(); // the runtime is gone: nothing runs on its lane any more
    }
  }

private:
  WithRuntime with_runtime_;
};

} // namespace

RuntimeCore::RuntimeCore(adp::Endpoint& endpoint, MshIdentity local_identity, std::string local_peer_id,
                         PeerLinkConfig config)
    : endpoint_(endpoint),
      links_(endpoint, std::move(local_identity), std::move(local_peer_id), std::move(config), io_mu_),
      pump_(endpoint, links_),
      resolver_([this](std::function<void()> fn) { PostToIo(std::move(fn)); }) {
  links_.SetCompletionPoster([this](std::function<void()> fn) { PostToIo(std::move(fn)); });
  links_.SetHostResolver([this](const std::string& host, HostFamily family, uint16_t port,
                                std::function<void(Roe<adp::IpEndpoint>)> done) {
    resolver_.Resolve(host, family, port, std::move(done));
  });
  io_executor_ = std::make_shared<IoLaneExecutor>(
      io_lifetime_.Bind([this](const std::function<void(RuntimeCore&)>& fn) { fn(*this); }));
  io_mu_.SetReleaseHook(this, &RuntimeCore::OnLaneRelease);
  // A dead socket fails every receive: the runtime checks it itself (CheckSocket), not each host.
  endpoint_.SetReceiveErrorObserver([this](const Error& error) { OnReceiveError(error); });
}

RuntimeCore::~RuntimeCore() {
  IoLaneMutex::SetupScope setup; // teardown: may wait off the lane
  // From here a post, a timer or a tick is dropped: what this destructor destroys (a queued task, a link's callback)
  // may post to the runtime it belonged to, and the members it would land in are going.
  closing_.store(true, std::memory_order_release);
  endpoint_.SetReceiveErrorObserver(nullptr); // the endpoint outlives this runtime
  io_lifetime_.InvalidateAndWait();
  // Taken out under the locks and destroyed after them, while every member is still alive (as Stop does).
  std::deque<IoTask> dropped_queue;
  std::deque<IoTask> dropped_deferred;
  std::deque<IoTask> dropped_posts;
  std::deque<IoTask> dropped_off_lane_deferred;
  std::deque<OffLaneTimer> dropped_off_lane_timers;
  std::vector<TimerEntry> dropped_timers;
  std::vector<IoTickEntry> dropped_ticks;
  {
    std::lock_guard lock(io_mu_);
    io_mu_.SetReleaseHook(nullptr, nullptr); // the members it reads go before the lock does
    wake_ = nullptr;
    dropped_queue.swap(io_queue_);
    for (IoTask& task : first_queue_) {
      dropped_queue.push_back(std::move(task));
    }
    first_queue_.clear();
    dropped_deferred.swap(deferred_queue_);
    dropped_timers.swap(timers_);
    dropped_ticks.swap(io_ticks_);
    std::lock_guard posts(post_mu_);
    post_wake_ = nullptr;
    dropped_posts.swap(off_lane_posts_);
    for (IoTask& task : off_lane_first_) {
      dropped_posts.push_back(std::move(task));
    }
    off_lane_first_.clear();
    dropped_off_lane_deferred.swap(off_lane_deferred_);
    dropped_off_lane_timers.swap(off_lane_timers_);
    off_lane_count_.store(0, std::memory_order_release);
  }
}

void RuntimeCore::Start() {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(io_mu_);
  started_ = true;
}

void RuntimeCore::Stop() {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(io_mu_);
  // Tell every peer before going quiet: a silent stop left each one holding our link until its
  // alive timeout — enough short-lived clients filled a server's max_links and it refused new peers.
  // Completions / events the drops post are discarded below with the rest of the queue.
  links_.CloseAllLinks();
  started_ = false;
  claimed_driver_.store(std::thread::id{}, std::memory_order_release); // a restart claims afresh
  // From here to the end of the drops a post, a timer or a tick is refused, as in the destructor: what a dropped task
  // posts as it goes is destroyed where it was posted. Taken out, then destroyed: a dropped task may also cancel a
  // timer or remove a tick, and those act on the emptied members.
  stopping_.store(true, std::memory_order_release);
  links_.DropChannelOpenWaiters(); // no answer: what a wait's callback holds goes here, what it posts is refused
  {
    std::deque<IoTask> dropped_queue;
    std::deque<IoTask> dropped_deferred;
    std::vector<TimerEntry> dropped_timers;
    std::vector<IoTickEntry> dropped_ticks;
    std::deque<IoTask> dropped_posts;
    std::deque<IoTask> dropped_off_lane_deferred;
    std::deque<OffLaneTimer> dropped_off_lane_timers;
    dropped_queue.swap(io_queue_);
    for (IoTask& task : first_queue_) {
      dropped_queue.push_back(std::move(task));
    }
    first_queue_.clear();
    dropped_deferred.swap(deferred_queue_);
    dropped_timers.swap(timers_);
    dropped_ticks.swap(io_ticks_);
    {
      std::lock_guard posts(post_mu_); // not recursive: what these hold is destroyed after it
      dropped_posts.swap(off_lane_posts_);
      for (IoTask& task : off_lane_first_) {
        dropped_posts.push_back(std::move(task));
      }
      off_lane_first_.clear();
      dropped_off_lane_deferred.swap(off_lane_deferred_);
      dropped_off_lane_timers.swap(off_lane_timers_);
      off_lane_count_.store(0, std::memory_order_release);
    }
  }
  stopping_.store(false, std::memory_order_release);
  wake_armed_.store(false, std::memory_order_release);
  timers_due_ms_ = kNotDue;
  last_sweep_ms_ = std::numeric_limits<int64_t>::min();
  sweep_due_ms_ = std::numeric_limits<int64_t>::min();
  pump_idle_until_ms_.store(kNotWaiting, std::memory_order_release);
  touched_ = false;
}

bool RuntimeCore::BeginDriveLocked() {
  if (driving_.load(std::memory_order_relaxed)) {
    // Nested Pump/Tick/Drive is forbidden — callers must Post/PostDeferred instead.
    return false;
  }
  const std::thread::id claimed = claimed_driver_.load(std::memory_order_acquire);
  if (claimed != std::thread::id{} && claimed != std::this_thread::get_id()) {
    refused_drives_.fetch_add(1, std::memory_order_relaxed); // a second driver
    return false;
  }
  driving_.store(true, std::memory_order_release);
  driving_thread_.store(std::this_thread::get_id(), std::memory_order_release);
  // Every turn (Drive, Pump, Tick) starts its budget afresh.
  turn_ran_budgeted_ = false;
  turn_over_budget_ = false;
  if (turn_budget_us_ > 0) {
    turn_started_ = std::chrono::steady_clock::now();
  }
  return true;
}

void RuntimeCore::EndDriveLocked() {
  driving_thread_.store(std::thread::id{}, std::memory_order_release);
  driving_.store(false, std::memory_order_release);
  ending_drive_ = true; // the release that follows is this drive's own (OnLaneReleaseLocked)
}

void RuntimeCore::ClaimDriver() {
  claimed_driver_.store(std::this_thread::get_id(), std::memory_order_release);
  io_mu_.SetDriver(std::this_thread::get_id()); // it takes the lock between turns too: never an off-lane wait
}

void RuntimeCore::ReleaseDriver() {
  claimed_driver_.store(std::thread::id{}, std::memory_order_release);
  io_mu_.SetDriver(std::thread::id{});
}

bool RuntimeCore::OnDriverThread() const {
  const std::thread::id self = std::this_thread::get_id();
  const std::thread::id claimed = claimed_driver_.load(std::memory_order_acquire);
  if (claimed != std::thread::id{}) {
    return claimed == self;
  }
  return driving_thread_.load(std::memory_order_acquire) == self;
}

void RuntimeCore::SetHousekeepingInterval(const std::chrono::milliseconds interval) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(io_mu_);
  housekeeping_interval_ms_ = std::max<int64_t>(0, interval.count());
  housekeeping_interval_mirror_ms_.store(housekeeping_interval_ms_, std::memory_order_relaxed);
}

void RuntimeCore::SetWakeHandler(std::function<void()> wake) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(io_mu_);
  {
    std::lock_guard posts(post_mu_);
    post_wake_ = wake;
  }
  wake_ = std::move(wake);
}

void RuntimeCore::OnLaneRelease(void* self) {
  static_cast<RuntimeCore*>(self)->OnLaneReleaseLocked();
}

void RuntimeCore::OnLaneReleaseLocked() {
  if (std::exchange(ending_drive_, false)) {
    return; // a Drive letting go: it planned its wake with everything it did
  }
  // Another thread (or the driver between turns): what it did is seen by the next turn. Wake an idle driver when that
  // turn is needed before the one it planned. While it waits longer than the housekeeping interval any change wakes
  // it, so a change only the walk acts on (a dial, a mark, a network change) is looked at within the interval — as
  // when the driver polled every few ms.
  touched_ = true;
  const int64_t until = pump_idle_until_ms_.load(std::memory_order_acquire);
  if (!wake_ || until == kNotWaiting) {
    return;
  }
  const int64_t now = endpoint_.GetClock().NowMs();
  if (until <= now) {
    return; // already due (or woken): the driver is on its way
  }
  if (until - now <= housekeeping_interval_ms_ && FastDueMsLocked(now) >= until) {
    return;
  }
  pump_idle_until_ms_.store(now, std::memory_order_release);    // one wake per wait
  if (wake_armed_.exchange(false, std::memory_order_acq_rel)) { // not already ended by a post off the lane
    wake_();
  }
}

void RuntimeCore::MergeOffLanePostsLocked() {
  if (off_lane_count_.load(std::memory_order_acquire) == 0) {
    return;
  }
  std::lock_guard posts(post_mu_);
  for (IoTask& task : off_lane_posts_) {
    io_queue_.push_back(std::move(task));
  }
  for (IoTask& task : off_lane_first_) {
    first_queue_.push_back(std::move(task));
  }
  for (IoTask& task : off_lane_deferred_) {
    deferred_queue_.push_back(std::move(task));
  }
  for (OffLaneTimer& timer : off_lane_timers_) {
    ArmTimerLocked(timer.id, timer.deadline_ms, std::move(timer.task));
  }
  if (!off_lane_timers_.empty()) {
    PullHousekeepingLocked(); // a change another thread made: the walk looks again soon, as one under the lock
  }
  off_lane_posts_.clear();
  off_lane_first_.clear();
  off_lane_deferred_.clear();
  off_lane_timers_.clear();
  off_lane_count_.store(0, std::memory_order_release);
}

void RuntimeCore::WakeForOffLanePost() {
  if (!wake_armed_.exchange(false, std::memory_order_acq_rel)) {
    return; // not waiting, or its wait was already ended: the driver sees the post at its next drain
  }
  std::function<void()> wake;
  {
    std::lock_guard posts(post_mu_);
    wake = post_wake_;
  }
  if (wake) {
    wake(); // outside post_mu_: a wake handler that posts would otherwise take it twice
  }
}

void RuntimeCore::PullHousekeepingLocked() {
  if (last_sweep_ms_ != std::numeric_limits<int64_t>::min()) {
    sweep_due_ms_ = std::min(sweep_due_ms_, last_sweep_ms_ + housekeeping_interval_ms_);
  }
  for (auto& entry : io_ticks_) {
    if (entry.last_ms != std::numeric_limits<int64_t>::min()) {
      entry.due_ms = std::min(entry.due_ms, entry.last_ms + housekeeping_interval_ms_);
    }
  }
}

int64_t RuntimeCore::FastDueMsLocked(const int64_t now) const {
  if (!io_queue_.empty() || !first_queue_.empty() || !deferred_queue_.empty() ||
      off_lane_count_.load(std::memory_order_acquire) > 0) {
    return now;
  }
  return std::min({timers_due_ms_, endpoint_.NextResendDueMs(), links_.EveryTickDueMsLocked(now)});
}

int64_t RuntimeCore::NextDueMsLocked(const int64_t now) const {
  int64_t due = std::min(FastDueMsLocked(now), sweep_due_ms_);
  for (const auto& entry : io_ticks_) {
    due = std::min(due, entry.due_ms);
  }
  return due;
}

std::chrono::milliseconds RuntimeCore::DueIn(const int64_t due_ms, const int64_t now) {
  if (due_ms == kNotDue) {
    return DriveResult::kNothingDue;
  }
  return std::chrono::milliseconds(due_ms <= now ? 0 : due_ms - now);
}

std::chrono::milliseconds RuntimeCore::NextDueIn() const {
  std::lock_guard lock(io_mu_);
  const int64_t now = endpoint_.GetClock().NowMs();
  return DueIn(NextDueMsLocked(now), now);
}

size_t RuntimeCore::RunDueIoTicksLocked(const int64_t now) {
  std::vector<IoTickId> ids;
  for (const auto& entry : io_ticks_) {
    if (housekeeping_interval_ms_ == 0 || entry.due_ms <= now) {
      ids.push_back(entry.id);
    }
  }
  for (const IoTickId id : ids) {
    // A copy: the tick may remove itself (or another) from io_ticks_.
    IoTask tick;
    IoDueTick due_tick;
    for (const auto& entry : io_ticks_) {
      if (entry.id == id) {
        tick = entry.tick;
        due_tick = entry.due_tick;
        break;
      }
    }
    std::chrono::milliseconds again{housekeeping_interval_ms_};
    const auto tick_started = slow_watch_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (due_tick) {
      again = due_tick();
    } else if (tick) {
      tick();
    }
    if (slow_watch_) {
      NoteTurnPartLocked("io tick", std::chrono::steady_clock::now() - tick_started,
                         due_tick ? &due_tick.target_type() : (tick ? &tick.target_type() : nullptr));
    }
    for (auto& entry : io_ticks_) {
      if (entry.id == id) {
        entry.last_ms = now;
        // Never more often than the housekeeping interval: a busy node runs its ticks at that cadence, as before.
        entry.due_ms =
            again == kIoTickIdle ? kNotDue : now + std::max<int64_t>(again.count(), housekeeping_interval_ms_);
        break;
      }
    }
  }
  return ids.size();
}

size_t RuntimeCore::PumpLocked(size_t& ran) {
  // An io tick that ran is not activity by itself (it would keep itself at the cadence); what it posts is.
  (void)RunDueIoTicksLocked(endpoint_.GetClock().NowMs());
  ran += DrainPostedIoLocked();
  if (!slow_watch_) {
    return pump_.Pump();
  }
  const auto started = std::chrono::steady_clock::now();
  const size_t received = pump_.Pump();
  NoteTurnPartLocked("datagrams", std::chrono::steady_clock::now() - started, nullptr);
  return received;
}

void RuntimeCore::TickLocked() {
  const int64_t now = endpoint_.GetClock().NowMs();
  const bool sweep = housekeeping_interval_ms_ == 0 || now >= sweep_due_ms_;
  const auto walk_started = slow_watch_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  pump_.Tick(sweep);
  if (slow_watch_) {
    NoteTurnPartLocked("link walk", std::chrono::steady_clock::now() - walk_started, nullptr);
  }
  if (sweep) {
    if (publish_links_.load(std::memory_order_acquire)) {
      PublishLinkStateLocked(); // after the walk: what it changed (a drop, a timeout) is in this view
      PublishLinkStatsLocked();
    }
    last_sweep_ms_ = now;
    // The earliest deadline the walk found, but not sooner than the interval: a busy node always has one due.
    const int64_t found = links_.SweepDueMs();
    sweep_due_ms_ = found == PeerLinkManager::kNotDue ? kNotDue : std::max(found, now + housekeeping_interval_ms_);
  }
}

size_t RuntimeCore::DrainPostedIoLocked() {
  MergeOffLanePostsLocked();
  // Tier 1 first (pp-specs traffic-classes TC014): an audio frame or a control reply never waits behind a turn's other
  // posts. Not held by the time budget (tier-1 tasks are short), only by the same count.
  size_t first = 0;
  for (; first < 32 && !first_queue_.empty(); ++first) {
    auto task = std::move(first_queue_.front());
    first_queue_.pop_front();
    if (task) {
      RunTimedLocked("posted task", task);
    }
  }
  size_t budget = 0;
  for (; budget < 32 && !io_queue_.empty() && !OverTurnBudgetLocked(); ++budget) {
    auto task = std::move(io_queue_.front());
    io_queue_.pop_front();
    if (task) {
      RunTimedLocked("posted task", task);
    }
  }
  return first + budget;
}

size_t RuntimeCore::DrainDeferredLocked() {
  // Drain all deferred posted this turn (teardown must not wait on a budget).
  MergeOffLanePostsLocked();
  size_t ran = 0;
  while (!deferred_queue_.empty()) {
    auto batch = std::move(deferred_queue_);
    deferred_queue_.clear();
    for (auto& task : batch) {
      if (task) {
        RunTimedLocked("deferred task", task);
      }
      ++ran;
    }
  }
  return ran;
}

size_t RuntimeCore::FireTimersLocked() {
  MergeOffLanePostsLocked(); // a timer armed off the lane meanwhile, already due, fires in this turn
  const int64_t now = endpoint_.GetClock().NowMs();
  if (now < timers_due_ms_) {
    return 0; // none due (the earliest is known)
  }
  std::vector<TimerEntry> due;
  int64_t next = kNotDue;
  for (auto it = timers_.begin(); it != timers_.end();) {
    if (it->deadline_ms <= now) {
      if (it->task) {
        due.push_back(std::move(*it));
      }
      it = timers_.erase(it);
    } else {
      next = std::min(next, it->deadline_ms);
      ++it;
    }
  }
  timers_due_ms_ = next; // before the tasks: a timer they arm lowers it
  size_t fired = 0;
  for (; fired < due.size(); ++fired) {
    if (OverTurnBudgetLocked()) {
      // The rest wait for the next turn, first in line and still cancellable; it is due at once.
      timers_.insert(timers_.begin(), std::make_move_iterator(due.begin() + static_cast<std::ptrdiff_t>(fired)),
                     std::make_move_iterator(due.end()));
      timers_due_ms_ = std::min(timers_due_ms_, now);
      break;
    }
    RunTimedLocked("timer", due[fired].task);
  }
  return fired;
}

RuntimeCore::TimerId RuntimeCore::NextTimerId() {
  TimerId id = next_timer_id_.fetch_add(1, std::memory_order_relaxed);
  while (id == 0) { // wrapped
    id = next_timer_id_.fetch_add(1, std::memory_order_relaxed);
  }
  return id;
}

void RuntimeCore::ArmTimerLocked(const TimerId id, int64_t deadline_ms_abs, IoTask task) {
  timers_.push_back(TimerEntry{id, deadline_ms_abs, std::move(task)});
  timers_due_ms_ = std::min(timers_due_ms_, deadline_ms_abs);
}

void RuntimeCore::Pump() {
  IoLaneMutex::DriverScope driving; // the thread driving the lane by hand
  std::lock_guard lock(io_mu_);
  if (!BeginDriveLocked()) {
    return;
  }
  touched_ = false;
  size_t ran = 0;
  const size_t received = PumpLocked(ran);
  ran += DrainDeferredLocked();
  if (received > 0 || ran > 0) {
    PullHousekeepingLocked();
  }
  PublishIfChangedLocked();
  EndDriveLocked();
}

void RuntimeCore::Tick() {
  IoLaneMutex::DriverScope driving; // the thread driving the lane by hand
  std::lock_guard lock(io_mu_);
  if (!BeginDriveLocked()) {
    return;
  }
  touched_ = false;
  TickLocked();
  // Dial timeout / WhenChannelOpen completions are PostToIo'd from Tick; drain so a
  // single Pump→Tick cycle (harness AdvanceMs / Drive) observes waiter callbacks.
  size_t ran = DrainPostedIoLocked();
  ran += DrainDeferredLocked();
  ran += FireTimersLocked();
  ran += DrainDeferredLocked();
  if (ran > 0) {
    PullHousekeepingLocked();
  }
  PublishIfChangedLocked();
  EndDriveLocked();
}

DriveResult RuntimeCore::Drive() {
  IoLaneMutex::DriverScope driving; // the thread driving the lane by hand
  std::optional<SlowTurn> slow;
  std::function<void(const SlowTurn&)> report;
  DriveResult result;
  {
    std::lock_guard lock(io_mu_);
    // From the turn's start under the lock: waiting for the lock is not the turn's.
    const auto started = std::chrono::steady_clock::now();
    turn_slowest_ = TurnPart{};
    result = DriveLocked();
    if (slow_watch_ && slow_report_) {
      const auto total = std::chrono::steady_clock::now() - started;
      if (total > slow_threshold_) {
        SlowTurn turn;
        turn.total = std::chrono::duration_cast<std::chrono::milliseconds>(total);
        turn.slowest = std::chrono::duration_cast<std::chrono::milliseconds>(turn_slowest_.took);
        turn.slowest_part = turn_slowest_.part;
        if (turn_slowest_.name != nullptr) {
          turn.slowest_what = turn_slowest_.name;
        } else if (turn_slowest_.what != nullptr) {
          turn.slowest_what = DemangledTypeName(*turn_slowest_.what);
        }
        slow = std::move(turn);
        report = slow_report_;
      }
    }
  }
  if (slow && report) {
    report(*slow); // outside the io lock: the host logs, and may take locks of its own
  }
  return result;
}

DriveResult RuntimeCore::DriveLocked() {
  if (!BeginDriveLocked()) {
    return DriveResult{0, false, std::chrono::milliseconds(std::max<int64_t>(housekeeping_interval_ms_, 1))};
  }
  // Turn order: work ticks → UDP pump → mux Tick → work drain → deferred → timers → deferred. What the round sends
  // goes out at its end, grouped by peer (a hop's fan-out of one frame to a member is one GSO send).
  const bool touched = std::exchange(touched_, false);
  endpoint_.CorkSends();
  size_t ran = 0;
  const size_t received = PumpLocked(ran);
  // Activity before the walk: it runs in this turn if its interval has passed (it sees what changed), else soon.
  const bool active = touched || ran > 0 || received > 0;
  if (active) {
    PullHousekeepingLocked();
  }
  TickLocked();
  size_t ran_after = DrainPostedIoLocked();
  ran_after += DrainDeferredLocked();
  ran_after += FireTimersLocked();
  ran_after += DrainDeferredLocked();
  if (ran_after > 0) {
    PullHousekeepingLocked(); // work the walk did not see: the next walk within the interval
  }
  if ((active || ran_after > 0) && housekeeping_interval_ms_ > 0) {
    // Ticks that the activity made due (their interval passed) run now rather than in a turn of their own.
    (void)RunDueIoTicksLocked(endpoint_.GetClock().NowMs());
  }
  endpoint_.FlushSends();
  PublishIfChangedLocked();
  const bool worked = touched || ran > 0 || ran_after > 0;
  // Armed before the due is computed: a post off the lane that lands after this either is counted below (due now) or
  // finds the wake armed — it can never land unseen in between.
  wake_armed_.store(true, std::memory_order_release);
  const int64_t now = endpoint_.GetClock().NowMs();
  const int64_t due = NextDueMsLocked(now);
  pump_idle_until_ms_.store(due == kNotDue ? std::numeric_limits<int64_t>::max() - 1 : due, std::memory_order_release);
  EndDriveLocked();
  return DriveResult{received, worked, DueIn(due, now)};
}

void RuntimeCore::SetSlowTurnReporter(const std::chrono::milliseconds threshold,
                                      std::function<void(const SlowTurn&)> report) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(io_mu_);
  slow_threshold_ = threshold;
  slow_report_ = std::move(report);
  slow_watch_ = static_cast<bool>(slow_report_);
}

void RuntimeCore::SetTurnBudget(const std::chrono::microseconds budget) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(io_mu_);
  turn_budget_us_ = std::max<int64_t>(0, budget.count());
}

bool RuntimeCore::OverTurnBudgetLocked() {
  if (turn_budget_us_ == 0) {
    return false;
  }
  if (!turn_ran_budgeted_) {
    turn_ran_budgeted_ = true; // each turn runs at least one
    return false;
  }
  if (std::chrono::steady_clock::now() - turn_started_ < std::chrono::microseconds(turn_budget_us_)) {
    return false;
  }
  if (!std::exchange(turn_over_budget_, true)) {
    turns_over_budget_.fetch_add(1, std::memory_order_relaxed);
  }
  return true;
}

void RuntimeCore::RunTimedLocked(const char* part, const IoTask& task) {
  if (!slow_watch_) {
    task();
    return;
  }
  const auto started = std::chrono::steady_clock::now();
  task();
  NoteTurnPartLocked(part, std::chrono::steady_clock::now() - started, &task.target_type(), TaskName(task));
}

void RuntimeCore::NoteTurnPartLocked(const char* part, const std::chrono::steady_clock::duration took,
                                     const std::type_info* what, const char* name) {
  if (took > turn_slowest_.took) {
    turn_slowest_ = TurnPart{took, part, what, name};
  }
}

void RuntimeCore::PostToIo(IoTask task) {
  if (!task || Refusing()) {
    return;
  }
  if (io_mu_.HeldByThisThread()) {
    // On the lane (a task, a callback, WithIoLock): straight into the queue, after what came before it from off the
    // lane, so the order holds and it can still run in this turn.
    std::lock_guard lock(io_mu_);
    MergeOffLanePostsLocked();
    io_queue_.push_back(std::move(task));
    return;
  }
  {
    std::lock_guard posts(post_mu_);
    off_lane_posts_.push_back(std::move(task));
    off_lane_count_.fetch_add(1, std::memory_order_acq_rel);
  }
  WakeForOffLanePost();
}

void RuntimeCore::PostToIo(IoTask task, const TrafficTier tier) {
  if (tier != TrafficTier::Immediate) {
    PostToIo(std::move(task));
    return;
  }
  if (!task || Refusing()) {
    return;
  }
  if (io_mu_.HeldByThisThread()) {
    std::lock_guard lock(io_mu_);
    MergeOffLanePostsLocked();
    first_queue_.push_back(std::move(task));
    return;
  }
  {
    std::lock_guard posts(post_mu_);
    off_lane_first_.push_back(std::move(task));
    off_lane_count_.fetch_add(1, std::memory_order_acq_rel);
  }
  WakeForOffLanePost();
}

void RuntimeCore::PostDeferred(IoTask task) {
  if (!task || Refusing()) {
    return;
  }
  if (io_mu_.HeldByThisThread()) {
    std::lock_guard lock(io_mu_);
    MergeOffLanePostsLocked();
    deferred_queue_.push_back(std::move(task));
    return;
  }
  {
    std::lock_guard posts(post_mu_);
    off_lane_deferred_.push_back(std::move(task));
    off_lane_count_.fetch_add(1, std::memory_order_acq_rel);
  }
  WakeForOffLanePost();
}

RuntimeCore::TimerId RuntimeCore::PostAfter(std::chrono::milliseconds delay, IoTask task) {
  if (!task || Refusing()) {
    return 0;
  }
  const int64_t delay_ms = delay.count() < 0 ? 0 : delay.count();
  return PostAt(endpoint_.GetClock().NowMs() + delay_ms, std::move(task)); // the Amp clock reads on any thread
}

RuntimeCore::TimerId RuntimeCore::PostAt(int64_t deadline_ms_abs, IoTask task) {
  if (!task || Refusing()) {
    return 0;
  }
  const TimerId id = NextTimerId();
  if (io_mu_.HeldByThisThread()) {
    std::lock_guard lock(io_mu_);
    MergeOffLanePostsLocked(); // after the timers armed off the lane before it
    ArmTimerLocked(id, deadline_ms_abs, std::move(task));
    return id;
  }
  {
    std::lock_guard posts(post_mu_);
    off_lane_timers_.push_back(OffLaneTimer{id, deadline_ms_abs, std::move(task)});
    off_lane_count_.fetch_add(1, std::memory_order_acq_rel);
  }
  if (ClaimWakeForTimer(deadline_ms_abs)) {
    WakeForOffLanePost(); // due before the wait the driver planned (or that wait is long)
  }
  return id;
}

bool RuntimeCore::ClaimWakeForTimer(const int64_t deadline_ms) {
  // As OnLaneReleaseLocked decides for a change made under the lock: wake an idle driver when the timer is due before
  // the wake it planned, or when it waits longer than the housekeeping interval; one wake per wait.
  int64_t until = pump_idle_until_ms_.load(std::memory_order_acquire);
  const int64_t now = endpoint_.GetClock().NowMs();
  if (until == kNotWaiting || until <= now) {
    return false;
  }
  if (until - now <= housekeeping_interval_mirror_ms_.load(std::memory_order_relaxed) && deadline_ms >= until) {
    return false;
  }
  return pump_idle_until_ms_.compare_exchange_strong(until, now, std::memory_order_acq_rel);
}

void RuntimeCore::CancelTimer(TimerId id) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  if (id == 0 || Closing()) {
    return;
  }
  std::lock_guard lock(io_mu_);
  MergeOffLanePostsLocked(); // one armed off the lane a moment ago is cancelled too
  for (auto it = timers_.begin(); it != timers_.end(); ++it) {
    if (it->id == id) {
      timers_.erase(it);
      return;
    }
  }
}

RuntimeCore::IoTickId RuntimeCore::AddIoTick(IoTask tick) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  if (!tick || Refusing()) {
    return 0;
  }
  std::lock_guard lock(io_mu_);
  const IoTickId id = next_io_tick_id_++;
  if (next_io_tick_id_ == 0) {
    next_io_tick_id_ = 1;
  }
  IoTickEntry entry;
  entry.id = id;
  entry.tick = std::move(tick);
  io_ticks_.push_back(std::move(entry));
  return id;
}

RuntimeCore::IoTickId RuntimeCore::AddIoDueTick(IoDueTick tick) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  if (!tick || Refusing()) {
    return 0;
  }
  std::lock_guard lock(io_mu_);
  const IoTickId id = next_io_tick_id_++;
  if (next_io_tick_id_ == 0) {
    next_io_tick_id_ = 1;
  }
  IoTickEntry entry;
  entry.id = id;
  entry.due_tick = std::move(tick);
  io_ticks_.push_back(std::move(entry));
  return id;
}

void RuntimeCore::RemoveIoTick(const IoTickId id) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  if (id == 0 || Closing()) {
    return;
  }
  std::lock_guard lock(io_mu_);
  for (auto it = io_ticks_.begin(); it != io_ticks_.end(); ++it) {
    if (it->id == id) {
      io_ticks_.erase(it);
      return;
    }
  }
}

void RuntimeCore::PublishLinkState() {
  if (publish_links_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  PostToIo([this] { // the first views without waiting for a walk
    PublishLinkStateLocked();
    PublishLinkStatsLocked();
  });
}

std::shared_ptr<const LinkStateView> RuntimeCore::LinkState() const {
  {
    std::lock_guard lock(link_state_mu_);
    if (link_state_) {
      return link_state_;
    }
  }
  static const auto kEmpty = std::make_shared<const LinkStateView>();
  return kEmpty;
}

std::shared_ptr<const LinkStatsView> RuntimeCore::LinkStats() const {
  {
    std::lock_guard lock(link_stats_mu_);
    if (link_stats_) {
      return link_stats_;
    }
  }
  static const auto kEmpty = std::make_shared<const LinkStatsView>();
  return kEmpty;
}

std::optional<adp::ConnectionStats> RuntimeCore::PublishedConnectionStats(const LinkHandle handle) {
  if (!OnDriverThread()) {
    if (const auto view = LinkStats(); view->generation > 0) {
      return view->StatsOf(handle);
    }
  }
  return links_.LinkConnectionStats(handle); // on the lane (no wait), or nothing published yet
}

std::optional<LinkHandle> RuntimeCore::PublishedLinkByDialKey(const DialKey& key) {
  if (!OnDriverThread()) {
    if (const auto view = LinkStats(); view->generation > 0) {
      return view->LinkByDialKey(key);
    }
  }
  std::optional<LinkHandle> found;
  links_.WithLiveLinkByDialKey(key, [&](PeerLink& link) { found = link.Handle(); });
  return found;
}

template <typename View, typename Live, typename Published>
auto RuntimeCore::ReadAnyThread(Live&& live, Published&& published) const -> decltype(live()) {
  if (io_mu_.HeldByThisThread() || OnDriverThread()) {
    return live(); // on the lane: as it always was
  }
  if (publish_links_.load(std::memory_order_acquire)) {
    std::shared_ptr<const View> view;
    if constexpr (std::is_same_v<View, LinkStateView>) {
      view = LinkState();
    } else {
      view = LinkStats();
    }
    if (view->generation > 0) {
      return published(*view); // no io lock: never a wait for the lane
    }
  }
  if (io_mu_.TryLockUnprobed()) {
    std::lock_guard lock(io_mu_, std::adopt_lock); // between turns: the live answer, taken without a wait
    return live();
  }
  return live(); // a turn runs and nothing is published: this waits for it (an off-lane reporter is told)
}

void RuntimeCore::PublishLinkStatsLocked() {
  const auto started = slow_watch_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  auto next = std::make_shared<LinkStatsView>(links_.BuildLinkStatsView());
  {
    std::lock_guard lock(link_stats_mu_); // only the lane stores
    next->generation = (link_stats_ ? link_stats_->generation : 0) + 1;
    link_stats_ = std::move(next);
  }
  if (slow_watch_) {
    NoteTurnPartLocked("link stats", std::chrono::steady_clock::now() - started, nullptr);
  }
}

RuntimeCore::LinkStateListenerId RuntimeCore::AddLinkStateListener(LinkStateListener listener) {
  std::lock_guard lock(link_state_listeners_mu_);
  const LinkStateListenerId id = ++next_link_state_listener_;
  link_state_listeners_.emplace_back(id, std::move(listener));
  return id;
}

void RuntimeCore::RemoveLinkStateListener(const LinkStateListenerId id) {
  std::lock_guard lock(link_state_listeners_mu_);
  std::erase_if(link_state_listeners_, [id](const auto& entry) { return entry.first == id; });
}

void RuntimeCore::PublishIfChangedLocked() {
  if (links_.TakeLinkStateChanged() && publish_links_.load(std::memory_order_acquire)) {
    // A registration or a link event this turn: readers off the lane see it now, not at the next walk — the snapshots
    // and handles too, so a reader's IsConnected and SnapshotByDialKey agree.
    PublishLinkStateLocked();
    PublishLinkStatsLocked();
  }
}

void RuntimeCore::PublishLinkStateLocked() {
  const auto started = slow_watch_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
  auto next = std::make_shared<LinkStateView>(links_.BuildLinkStateView());
  std::shared_ptr<const LinkStateView> previous;
  {
    std::lock_guard lock(link_state_mu_);
    previous = link_state_;
  }
  const bool changed = !previous || !previous->SameStateAs(*next);
  if (changed) {
    next->generation = (previous ? previous->generation : 0) + 1;
    std::lock_guard lock(link_state_mu_); // only the lane stores: nothing came in between
    link_state_ = next;
  }
  if (slow_watch_) {
    NoteTurnPartLocked("link state", std::chrono::steady_clock::now() - started, nullptr);
  }
  if (!changed) {
    return;
  }
  std::vector<LinkStateListener> listeners;
  {
    std::lock_guard lock(link_state_listeners_mu_);
    listeners.reserve(link_state_listeners_.size());
    for (const auto& [_, listener] : link_state_listeners_) {
      listeners.push_back(listener);
    }
  }
  const std::shared_ptr<const LinkStateView> view = next;
  for (const auto& listener : listeners) {
    if (!listener) {
      continue;
    }
    const auto called = slow_watch_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    listener(view);
    if (slow_watch_) {
      NoteTurnPartLocked("link-state listener", std::chrono::steady_clock::now() - called, &listener.target_type());
    }
  }
}

LinkEventListenerId RuntimeCore::AddLinkEventListener(LinkEventListener listener) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  return links_.AddLinkEventListener(std::move(listener));
}

PeerConnectedListenerId RuntimeCore::AddPeerConnectedListener(PeerConnectedListener listener) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  return links_.AddPeerConnectedListener(std::move(listener));
}

void RuntimeCore::RemovePeerConnectedListener(const PeerConnectedListenerId id) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  links_.RemovePeerConnectedListener(id);
}

void RuntimeCore::RemoveLinkEventListener(const LinkEventListenerId id) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  if (Closing()) {
    // Closing (set only in ~RuntimeCore): PostToIo drops from now on and the queues go unrun, so no delivery starts
    // again. Skip only the io lock (as RemoveIoTick does); still clear the listener's flag and erase it, under the
    // strand lock alone, so "never called again" does not rest on that.
    links_.RemoveLinkEventListener(id);
    return;
  }
  // Under the io lock, as RemoveIoTick: a delivery running on the lane finishes first, and one posted and not yet run
  // skips it (PeerLinkManager's registered flag), so once this returns the listener is never called again.
  std::lock_guard lock(io_mu_);
  links_.RemoveLinkEventListener(id);
}

ChannelOpenListenerId RuntimeCore::AddChannelOpenListener(ChannelOpenListener listener) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  return links_.AddChannelOpenListener(std::move(listener));
}

void RuntimeCore::RemoveChannelOpenListener(const ChannelOpenListenerId id) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  links_.RemoveChannelOpenListener(id);
}

size_t RuntimeCore::RequestDropLink(const DialKey& peer_key) {
  std::lock_guard lock(io_mu_);
  return links_.RequestDropLink(peer_key);
}

void RuntimeCore::EnsureAssociation(const DialKey& peer_key, LinkCb on_complete) {
  links_.EnsureAssociation(peer_key, std::move(on_complete));
}

void RuntimeCore::EnsureAssociation(const DialKey& peer_key, const LinkWork work, LinkCb on_complete) {
  links_.EnsureAssociation(peer_key, work, std::move(on_complete));
}

void RuntimeCore::OpenChannel(const DialKey& peer_key, const std::string& protocol_id, ChannelPolicy policy,
                              ChannelCb on_complete) {
  links_.OpenChannel(peer_key, protocol_id, std::move(policy), std::move(on_complete));
}

void RuntimeCore::OpenChannel(const LinkHandle link, const std::string& protocol_id, ChannelPolicy policy,
                              ChannelCb on_complete) {
  links_.OpenChannelOnLink(link, protocol_id, std::move(policy), std::move(on_complete));
}

void RuntimeCore::AwaitChannelOpen(const DialKey& peer_key, const uint32_t channel_id,
                                   const std::chrono::milliseconds remaining, ChannelOpenCb done) {
  links_.AwaitChannelOpen(peer_key, channel_id, remaining, std::move(done));
}

void RuntimeCore::AwaitChannelOpen(const LinkHandle link, const uint32_t channel_id,
                                   const std::chrono::milliseconds remaining, ChannelOpenCb done) {
  links_.AwaitChannelOpenOnLink(link, channel_id, remaining, std::move(done));
}

std::shared_ptr<ChannelSession> RuntimeCore::BindChannel(const DialKey& peer_key, uint32_t channel_id,
                                                         ChannelPolicy policy, ChannelSession::FrameHandler on_frame,
                                                         ChannelSession::ClosedCallback on_closed) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  return links_.BindChannel(peer_key, channel_id, std::move(policy), std::move(on_frame), std::move(on_closed));
}

std::shared_ptr<ChannelSession> RuntimeCore::BindChannel(const LinkHandle link, const uint32_t channel_id,
                                                         ChannelPolicy policy, ChannelSession::FrameHandler on_frame,
                                                         ChannelSession::ClosedCallback on_closed) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  return links_.BindChannelOnLink(link, channel_id, std::move(policy), std::move(on_frame), std::move(on_closed));
}

std::optional<ChannelState> RuntimeCore::GetChannelState(const LinkHandle link, const uint32_t channel_id) {
  std::optional<ChannelState> state;
  (void)links_.WithLiveLink(link, [&](PeerLink& live) {
    if (const ChannelMux* mux = live.Mux()) {
      state = mux->State(channel_id);
    }
  });
  return state;
}

pp::crypto::ByteVector RuntimeCore::RemoteIdentity(const LinkHandle link) {
  pp::crypto::ByteVector key;
  (void)links_.WithLiveLink(link, [&](PeerLink& live) { key = live.RemoteIdentityPublicKey(); });
  return key;
}

void RuntimeCore::SetInboundAdmission(std::function<bool()> admit) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  links_.SetInboundAdmission(std::move(admit));
}

uint64_t RuntimeCore::InboundRefusedByAdmission() const {
  return links_.InboundRefusedByAdmission();
}

PeerLinkBudgetStats RuntimeCore::BudgetStats() const {
  return links_.BudgetStats();
}

PeerLinkCapStats RuntimeCore::CapStats() const {
  return links_.CapStats();
}

void RuntimeCore::SetTrafficPolicy(const TrafficPolicy& policy) {
  PostToIo([this, policy] { links_.SetTrafficPolicy(policy); });
}

void RuntimeCore::SetUplinkRate(const uint64_t bytes_per_s) {
  PostToIo([this, bytes_per_s] { links_.SetUplinkRate(bytes_per_s); });
}

TrafficStats RuntimeCore::TrafficStatsSnapshot() const {
  return links_.TrafficStatsSnapshot();
}

size_t RuntimeCore::CountLinks() const {
  return links_.CountLinks(); // lock-free on any thread
}

Roe<void> RuntimeCore::SetAttachedNetworks(const std::vector<std::string>& cidrs) {
  auto networks = adp::ParseIpPrefixes(cidrs);
  if (!networks) {
    return networks.error();
  }
  endpoint_.SetAttachedNetworks(std::move(*networks));
  return {};
}

void RuntimeCore::SetListenAddrDisclosure(ListenAddrDisclosure disclosure) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  links_.SetListenAddrDisclosure(std::move(disclosure));
}

void RuntimeCore::SetAcceptInbound(const bool accept) {
  IoLaneMutex::SetupScope setup;                           // setup or teardown: may wait off the lane
  WithIoLock([&] { endpoint_.SetAcceptEnabled(accept); }); // the lane reads it on every new association
}

adp::EndpointStats RuntimeCore::DatagramStats() const {
  return endpoint_.Stats();
}

std::unordered_map<std::string, size_t> RuntimeCore::CountOpenChannelsByProtocol() {
  return WithIoLock([&] { return links_.CountOpenChannelsByProtocol(); });
}

std::vector<LinkSnapshotEx> RuntimeCore::LinksOfPeer(const std::string& peer_id) const {
  return ReadAnyThread<LinkStatsView>([&] { return links_.LinksOfPeer(peer_id); },
                                      [&](const LinkStatsView& view) { return view.LinksOfPeer(peer_id); });
}

void RuntimeCore::VerifyLink(const DialKey& peer_key, const std::chrono::milliseconds heard_within,
                             std::function<void(bool alive)> done) {
  links_.VerifyLink(peer_key, heard_within, std::move(done));
}

void RuntimeCore::SetRttObserver(std::function<void(int64_t rtt_ms)> observer) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  WithIoLock([&] { endpoint_.SetRttObserver(std::move(observer)); });
}

Roe<void> RuntimeCore::SendPrimer(const adp::IpEndpoint& peer, const int ttl) {
  return WithIoLock([&] { return endpoint_.SendPrimer(peer, ttl); }); // the driver's socket, between its sends
}

int64_t RuntimeCore::NowMs() const {
  return endpoint_.GetClock().NowMs();
}

std::optional<LinkHandle> RuntimeCore::ConnectedLinkFor(const DialKey& peer_key) const {
  return ReadAnyThread<LinkStateView>([&] { return links_.ConnectedLinkFor(peer_key); },
                                      [&](const LinkStateView& view) { return view.ConnectedLinkFor(peer_key); });
}

bool RuntimeCore::ClaimPortProtocol(const std::string& protocol_id) {
  std::lock_guard lock(port_protocols_mu_);
  return port_protocols_.insert(protocol_id).second;
}

void RuntimeCore::ReleasePortProtocol(const std::string& protocol_id) {
  std::lock_guard lock(port_protocols_mu_);
  port_protocols_.erase(protocol_id);
}

LinkSnapshotEx RuntimeCore::SnapshotByDialKey(const DialKey& key) const {
  return ReadAnyThread<LinkStatsView>([&] { return links_.GetSnapshotByDialKey(key); },
                                      [&](const LinkStatsView& view) { return view.SnapshotByDialKey(key); });
}

LinkSnapshotEx RuntimeCore::SnapshotByPeerId(const std::string& peer_id, TransportClass prefer) const {
  return ReadAnyThread<LinkStatsView>(
      [&] { return links_.GetSnapshotByPeerId(peer_id, prefer); },
      [&](const LinkStatsView& view) { return view.SnapshotByPeerId(peer_id, prefer); });
}

std::optional<LinkSnapshotEx> RuntimeCore::SnapshotOf(const LinkHandle handle) const {
  return ReadAnyThread<LinkStatsView>([&] { return links_.GetSnapshotByHandle(handle); },
                                      [&](const LinkStatsView& view) { return view.SnapshotOf(handle); });
}

CapabilityPayload RuntimeCore::LocalCapability() const {
  return WithIoLock([&] { return links_.LocalCapability(); }); // the advertised set is the lane's
}

PeerLinkSnapshot RuntimeCore::GetLinkSnapshot(const DialKey& peer_key) const {
  return ReadAnyThread<LinkStateView>([&] { return links_.GetLinkSnapshot(peer_key); },
                                      [&](const LinkStateView& view) { return view.GetLinkSnapshot(peer_key); });
}

bool RuntimeCore::IsConnected(const DialKey& peer_key) const {
  return ReadAnyThread<LinkStateView>([&] { return links_.IsConnected(peer_key); },
                                      [&](const LinkStateView& view) { return view.IsConnected(peer_key); });
}

bool RuntimeCore::IsConnectedToPeerId(const std::string& peer_id) const {
  return ReadAnyThread<LinkStateView>([&] { return links_.IsConnectedToPeerId(peer_id); },
                                      [&](const LinkStateView& view) { return view.IsConnectedToPeerId(peer_id); });
}

bool RuntimeCore::IsReachable(const std::string& peer_id) const {
  return ReadAnyThread<LinkStateView>([&] { return links_.IsReachable(peer_id); },
                                      [&](const LinkStateView& view) { return view.IsReachable(peer_id); });
}

Roe<void> RuntimeCore::RegisterEndpoint(const DialKey& peer_key, const std::string& multiaddr,
                                        const AddressProof proof) {
  return links_.RegisterEndpoint(peer_key, multiaddr, proof);
}

Roe<bool> RuntimeCore::AppendEndpoint(const DialKey& peer_key, const std::string& multiaddr) {
  return links_.AppendEndpoint(peer_key, multiaddr);
}

bool RuntimeCore::RemoveEndpoint(const DialKey& peer_key, const std::string& multiaddr) {
  return links_.RemoveEndpoint(peer_key, multiaddr);
}

bool RuntimeCore::KeepEndpoint(const DialKey& peer_key, const std::string& multiaddr) {
  return links_.KeepEndpoint(peer_key, multiaddr);
}

void RuntimeCore::UnregisterEndpoint(const DialKey& peer_key) {
  links_.UnregisterEndpoint(peer_key);
}

Roe<void> RuntimeCore::RegisterEndpoints(const DialKey& peer_key, const std::vector<std::string>& multiaddrs,
                                         const AddressProof proof) {
  return links_.RegisterEndpoints(peer_key, multiaddrs, proof);
}

std::optional<std::string> RuntimeCore::PreferredMultiaddr(const std::string& peer_id) const {
  return ReadAnyThread<LinkStateView>([&] { return links_.PreferredMultiaddr(peer_id); },
                                      [&](const LinkStateView& view) { return view.PreferredMultiaddr(peer_id); });
}

std::optional<std::string> RuntimeCore::HeldMultiaddr(const std::string& peer_id) const {
  return ReadAnyThread<LinkStateView>([&] { return links_.HeldMultiaddr(peer_id); },
                                      [&](const LinkStateView& view) { return view.HeldMultiaddr(peer_id); });
}

void RuntimeCore::SetProtocolHandler(const std::string& protocol_id, ProtocolHandler handler) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  links_.SetProtocolHandler(protocol_id, std::move(handler));
}

void RuntimeCore::SetRefuseUnhandledOpens(const bool refuse) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  links_.SetRefuseUnhandledOpens(refuse);
}

void RuntimeCore::RemoveProtocolHandler(const std::string& protocol_id) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  links_.RemoveProtocolHandler(protocol_id);
}

void RuntimeCore::SetCapabilityHandler(CapabilityHandler handler) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  links_.SetCapabilityHandler(std::move(handler));
}

void RuntimeCore::SetLocalListenMultiaddrs(std::vector<std::string> multiaddrs) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  links_.SetLocalListenMultiaddrs(std::move(multiaddrs));
}

void RuntimeCore::SetAdvertisedProtocols(std::vector<std::string> protocols) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  links_.SetAdvertisedProtocols(std::move(protocols));
}

void RuntimeCore::SetAdvertisedNodeInfo(std::string node_version, std::vector<std::string> features) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  links_.SetAdvertisedNodeInfo(std::move(node_version), std::move(features));
}

std::optional<CapabilityPayload> RuntimeCore::RemoteCapability(const std::string& peer_id) const {
  return links_.RemoteCapability(peer_id);
}

std::optional<UnreadableCapabilityOffer> RuntimeCore::UnreadableCapability(const std::string& peer_id) const {
  return links_.UnreadableCapability(peer_id);
}

void RuntimeCore::MarkWarm(const DialKey& peer_key) {
  links_.MarkWarm(peer_key);
}

void RuntimeCore::MarkHot(const DialKey& peer_key) {
  links_.MarkHot(peer_key);
}

void RuntimeCore::ClearWarm(const DialKey& peer_key) {
  links_.ClearWarm(peer_key);
}

void RuntimeCore::ClearDialBackoff(const DialKey& peer_key) {
  links_.ClearDialBackoff(peer_key);
}

void RuntimeCore::AbortInflightDial(const DialKey& peer_key) {
  links_.AbortInflightDial(peer_key);
}

void RuntimeCore::NotifyNetworkChanged() {
  PostToIo([this]() { (void)links_.OnNetworkChanged(); });
}

namespace {

/** Where a socket probe goes: the socket's own address, or loopback of its family when it is bound to any. */
adp::IpEndpoint SocketProbeTarget(const adp::IpEndpoint& local) {
  const size_t n = local.family == adp::IpEndpoint::Family::V4 ? 4 : 16;
  const bool any = std::all_of(local.addr.begin(), local.addr.begin() + static_cast<std::ptrdiff_t>(n),
                               [](uint8_t b) { return b == 0; });
  if (!any) {
    return local;
  }
  if (local.family == adp::IpEndpoint::Family::V4) {
    return adp::IpEndpoint::V4(127, 0, 0, 1, local.port);
  }
  adp::IpEndpoint loopback;
  loopback.family = adp::IpEndpoint::Family::V6;
  loopback.addr[15] = 1;
  loopback.port = local.port;
  return loopback;
}

} // namespace

void RuntimeCore::SetSocketCheckObserver(std::function<void(const SocketCheck&)> observer) {
  std::lock_guard lock(socket_check_mu_);
  socket_check_observer_ = std::move(observer);
}

void RuntimeCore::CheckSocket(const SocketCheckReason reason) {
  if (socket_check_running_.exchange(true, std::memory_order_acq_rel)) {
    return; // a check is running: its outcome covers this request
  }
  PostToIo([this, reason]() {
    ProbeSocket(false, [this, reason](const bool ok, std::string error) {
      SocketCheck check;
      check.reason = reason;
      if (ok) {
        check.was_alive = check.alive = true;
        ReportSocketCheck(std::move(check));
        return;
      }
      check.error = std::move(error);
      // On the lane: no send or receive runs beside the reopen.
      const uint16_t port_before = endpoint_.Io().LocalEndpoint().port;
      if (auto reopened = endpoint_.Io().Reopen(); !reopened) {
        check.error += "; reopen failed: " + reopened.error().message;
        ReportSocketCheck(std::move(check));
        return;
      }
      check.reopened = true;
      check.port_changed = endpoint_.Io().LocalEndpoint().port != port_before;
      NotifyNetworkChanged(); // what a network change does: probe every link, the silent ones go fast
      ProbeSocket(false, [this, check = std::move(check)](const bool alive, std::string after) mutable {
        check.alive = alive;
        if (!alive) {
          check.error += "; after reopen: " + after;
        }
        ReportSocketCheck(std::move(check));
      });
    });
  });
}

void RuntimeCore::ProbeSocket(const bool second, std::function<void(bool ok, std::string error)> done) {
  const uint64_t rx_before = endpoint_.Stats().rx_datagrams;
  // Our wire version, too short to read: any endpoint drops it before an association sees it.
  static constexpr uint8_t kProbe[] = {static_cast<uint8_t>(adp::kWireVersion << 4)};
  if (auto sent = endpoint_.SendRaw(SocketProbeTarget(endpoint_.Io().LocalEndpoint()), kProbe); !sent) {
    done(false, sent.error().message);
    return;
  }
  const auto wait = second ? kSocketProbeSecondWait : kSocketProbeFirstWait;
  PostAfter(wait, [this, second, rx_before, done = std::move(done)]() mutable {
    if (endpoint_.Stats().rx_datagrams > rx_before) {
      done(true, {});
      return;
    }
    if (!second) {
      ProbeSocket(true, std::move(done)); // a busy lane gets a second, longer chance
      return;
    }
    done(false,
         "nothing received in " + std::to_string((kSocketProbeFirstWait + kSocketProbeSecondWait).count()) + " ms");
  });
}

void RuntimeCore::ReportSocketCheck(SocketCheck check) {
  socket_check_running_.store(false, std::memory_order_release);
  std::function<void(const SocketCheck&)> observer;
  {
    std::lock_guard lock(socket_check_mu_);
    observer = socket_check_observer_;
  }
  if (observer) {
    observer(check);
  }
}

void RuntimeCore::OnReceiveError(const Error& /*error*/) {
  const int64_t now = NowMs();
  if (last_receive_error_check_ms_ != std::numeric_limits<int64_t>::min() &&
      now - last_receive_error_check_ms_ < kReceiveErrorCheckGap.count()) {
    return; // a dead socket fails every round: one check now and then
  }
  last_receive_error_check_ms_ = now;
  CheckSocket(SocketCheckReason::ReceiveError);
}

void RuntimeCore::BurstDial(const std::vector<std::string>& multiaddrs, const std::chrono::milliseconds window,
                            BurstDialCb on_done, BurstDialOptions options) {
  if (!on_done) {
    return;
  }
  if (options.primer_ttls.empty() && options.hold.count() <= 0) {
    StartBurstDial(multiaddrs, window, std::move(on_done));
    return;
  }
  // Prime now; the peers are being punched until the burst settles (a link to one that lands meanwhile is punched).
  std::vector<std::string> peers;
  for (const std::string& multiaddr : multiaddrs) {
    auto parsed = ParseAdpMultiaddr(multiaddr);
    if (!parsed) {
      continue;
    }
    if (!parsed->IsHostname()) {
      for (const int ttl : options.primer_ttls) {
        (void)SendPrimer(parsed->endpoint, ttl); // an IO without per-datagram TTL sends none: the burst still runs
      }
    }
    if (!parsed->peer_id.empty() && std::find(peers.begin(), peers.end(), parsed->peer_id) == peers.end()) {
      peers.push_back(parsed->peer_id);
    }
  }
  links_.NotePunching(peers, true);
  BurstDialCb done = [this, peers, on_done = std::move(on_done)](BurstDialResult result) mutable {
    links_.NotePunching(peers, false);
    on_done(std::move(result));
  };
  if (options.hold.count() <= 0) {
    StartBurstDial(multiaddrs, window, std::move(done));
    return;
  }
  PostAfter(options.hold, [this, multiaddrs, window, done = std::move(done)]() mutable {
    StartBurstDial(multiaddrs, window, std::move(done));
  });
}

namespace {

/**
 * Of the addresses a burst was given, the one naming `peer_id` whose endpoint is where the peer's direct link stands
 * (an IPv4-mapped address read as its IPv4 address); empty when the link stands at none of them.
 */
std::string GivenAddressOfLink(const LinkSnapshotEx& link, const std::string& peer_id,
                               const std::vector<std::string>& given) {
  // The peer's direct link only: a carrier link stands at no address of the peer's (its remote is unset).
  if (link.transport != TransportClass::Adp || link.path_kind == LinkPathKind::Carrier ||
      link.base.phase != PeerLinkPhase::Connected || !link.remote) {
    return {};
  }
  const adp::IpEndpoint remote = adp::Unmapped(*link.remote);
  for (const std::string& ma : given) {
    if (auto parsed = ParseAdpMultiaddr(ma);
        parsed && !parsed->IsHostname() && parsed->peer_id == peer_id && adp::Unmapped(parsed->endpoint) == remote) {
      return ma;
    }
  }
  return {};
}

} // namespace

void RuntimeCore::StartBurstDial(const std::vector<std::string>& multiaddrs, const std::chrono::milliseconds window,
                                 BurstDialCb on_done) {
  constexpr size_t kMaxAddrs = 8;
  std::vector<std::string> addrs;
  addrs.reserve(std::min(multiaddrs.size(), kMaxAddrs));
  for (const std::string& ma : multiaddrs) {
    if (addrs.size() >= kMaxAddrs) {
      break;
    }
    if (ma.empty() || !ParseAdpMultiaddr(ma)) {
      continue;
    }
    bool dup = false;
    for (const std::string& existing : addrs) {
      if (existing == ma) {
        dup = true;
        break;
      }
    }
    if (!dup) {
      addrs.push_back(ma);
    }
  }

  auto settle = [this](BurstDialResult result, BurstDialCb done, std::shared_ptr<std::vector<std::string>> keys,
                       std::shared_ptr<std::vector<std::string>> peer_ids) {
    PostDeferred([this, result = std::move(result), done = std::move(done), keys = std::move(keys),
                  peer_ids = std::move(peer_ids)]() mutable {
      if (keys) {
        for (size_t i = 0; i < keys->size(); ++i) {
          const std::string& key = (*keys)[i];
          // After PeerId adopt the winner may no longer live under amp:burst:*.
          if (result.ok && peer_ids && i < peer_ids->size() && IsConnectedToPeerId((*peer_ids)[i])) {
            continue;
          }
          auto snap = SnapshotByDialKey(key);
          if (result.ok && snap.base.phase == PeerLinkPhase::Connected && snap.transport == TransportClass::Adp) {
            continue;
          }
          AbortInflightDial(key);
        }
        // Burst keys are per job: without this the dial book kept one per punch target forever.
        for (const std::string& key : *keys) {
          UnregisterEndpoint(key);
        }
      }
      if (done) {
        done(std::move(result));
      }
    });
  };

  if (addrs.empty()) {
    BurstDialResult early;
    early.error = "no peer_addrs";
    early.code = LinkErr::EndpointNotRegistered;
    settle(std::move(early), std::move(on_done), nullptr, nullptr);
    return;
  }

  const int window_ms = window.count() > 0 ? static_cast<int>(window.count()) : 2000;
  struct State {
    std::atomic<bool> settled{false};
    std::vector<std::string> keys;
    std::vector<std::string> peer_ids;
    std::vector<std::string> multiaddrs;
    std::string last_error;
    std::optional<LinkErr> last_code;
    BurstDialCb on_done;
  };
  auto state = std::make_shared<State>();
  state->on_done = std::move(on_done);

  auto finish = [state, settle](BurstDialResult result) {
    if (state->settled.exchange(true, std::memory_order_acq_rel)) {
      return;
    }
    auto keys = std::make_shared<std::vector<std::string>>(state->keys);
    auto peer_ids = std::make_shared<std::vector<std::string>>(state->peer_ids);
    settle(std::move(result), std::move(state->on_done), std::move(keys), std::move(peer_ids));
  };

  for (size_t i = 0; i < addrs.size(); ++i) {
    const std::string& ma = addrs[i];
    auto parsed = ParseAdpMultiaddr(ma);
    if (!parsed) {
      state->last_error = "peer addr is not an ADP multiaddr";
      continue;
    }
    const std::string peer_id = parsed->peer_id;
    if (IsConnectedToPeerId(peer_id)) {
      BurstDialResult ok;
      ok.ok = true;
      ok.dialed = GivenAddressOfLink(SnapshotByPeerId(peer_id), peer_id, addrs);
      finish(std::move(ok));
      return;
    }
    // The key shows up in link events and logs: the peer id in it as a log carries one (CS029).
    const std::string key = std::string(kBurstDialKeyPrefix) + std::to_string(i) + ":" + logging::LogId(peer_id);
    // The address is proved for this dial only as it is for the peer: under the peer's own key.
    if (auto registered = links_.RegisterEndpointProvedAsFor(key, ma, peer_id); !registered) {
      if (IsConnectedToPeerId(peer_id)) {
        BurstDialResult ok;
        ok.ok = true;
        ok.dialed = GivenAddressOfLink(SnapshotByPeerId(peer_id), peer_id, addrs);
        finish(std::move(ok));
        return;
      }
      state->last_error = registered.error().message;
      continue;
    }
    state->keys.push_back(key);
    state->peer_ids.push_back(peer_id);
    state->multiaddrs.push_back(ma);
    EnsureAssociation(key, [state](LinkRoe result) {
      if (state->settled.load(std::memory_order_acquire)) {
        return;
      }
      if (!result) {
        state->last_error = result.error().message;
        state->last_code = result.error().GetCode();
      }
    });
  }

  if (state->keys.empty()) {
    BurstDialResult fail;
    fail.error = state->last_error.empty() ? "no peer_addrs" : state->last_error;
    fail.code = state->last_code.value_or(LinkErr::EndpointNotRegistered);
    finish(std::move(fail));
    return;
  }

  PostAfter(std::chrono::milliseconds(window_ms), [finish, state]() {
    if (state->settled.load(std::memory_order_acquire)) {
      return;
    }
    BurstDialResult fail;
    fail.error = state->last_error.empty() ? "punch burst window expired" : state->last_error;
    fail.code = state->last_code.value_or(LinkErr::DialTimeout);
    if (!state->multiaddrs.empty()) {
      fail.dialed = state->multiaddrs.back();
    }
    finish(std::move(fail));
  });

  // The poll reposts itself: the posted task owns it, and it reaches itself only weakly. A strong
  // self-capture was a cycle that leaked every burst's state and callbacks (LeakSanitizer).
  auto poll = std::make_shared<std::function<void()>>();
  *poll = [this, state, finish, addrs, weak_poll = std::weak_ptr<std::function<void()>>(poll)]() {
    if (state->settled.load(std::memory_order_acquire)) {
      return;
    }
    for (size_t i = 0; i < state->peer_ids.size(); ++i) {
      if (IsConnectedToPeerId(state->peer_ids[i])) {
        BurstDialResult ok;
        ok.ok = true;
        ok.dialed = GivenAddressOfLink(SnapshotByPeerId(state->peer_ids[i]), state->peer_ids[i], addrs);
        finish(std::move(ok));
        return;
      }
    }
    if (state->settled.load(std::memory_order_acquire)) {
      return;
    }
    auto self = weak_poll.lock();
    if (!self) {
      return;
    }
    PostToIo([self = std::move(self), state]() {
      if (!state->settled.load(std::memory_order_acquire)) {
        (*self)();
      }
    });
  };
  PostToIo([poll]() { (*poll)(); });
}

void RuntimeCore::EstablishNestedOverCarrier(const DialKey& peer_key, std::shared_ptr<ChannelSession> carrier,
                                             bool initiator, LinkCb on_complete) {
  links_.EstablishNestedOverCarrier(peer_key, std::move(carrier), initiator, std::move(on_complete));
}

LinkRoe RuntimeCore::AddNestedCarrier(const DialKey& peer_key, const TrafficTier tier,
                                      std::shared_ptr<ChannelSession> carrier) {
  return links_.AddTierCarrier(peer_key, tier, std::move(carrier));
}

std::optional<bool> RuntimeCore::NestedPeerTakesCarrierTiers(const DialKey& peer_key) {
  return links_.NestedPeerTakesCarrierTiers(peer_key);
}

void RuntimeCore::EnableNestedCarrierAccept(bool enable, std::string protocol_id) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  links_.EnableNestedCarrierAccept(enable, std::move(protocol_id));
}

} // namespace pp::amp
