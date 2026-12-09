#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <thread>

namespace pp::amp {

/**
 * The io lane's lock (AmpRuntime's io lock, PeerLinkManager's strand): a recursive mutex that tells its owner each
 * time a thread lets go of it for the last time (its outermost unlock), still holding it. AmpRuntime learns so that
 * a thread other than the driver changed the lane — posted work, armed a timer, sent a reliable packet, dialed — and
 * wakes an idle driver when that made something due before its planned wake (AmpRuntime::Drive's next_due).
 */
class IoLaneMutex {
public:
  /** Called with the lock held, at a thread's outermost unlock. Must not throw; may not unlock. */
  using ReleaseHook = void (*)(void* context);

  /** True when the calling thread must not take the io lock where it is now (a host's rule, e.g. inside a UI callback). */
  using ForbiddenHere = bool (*)();
  /** Told, before the lock is taken, when a thread takes it where ForbiddenHere said it must not (it may abort). */
  using ForbiddenReport = void (*)();
  /**
   * Process-wide, any thread: every lock asks `forbidden` first and calls `report` when it says yes (pp-browser #816: a
   * thread holding the UI's lock that waits for the io lane deadlocks against the lane posting to the UI). Null: none.
   */
  static void SetLockProbe(ForbiddenHere forbidden, ForbiddenReport report) {
    report_.store(report, std::memory_order_release);
    forbidden_.store(forbidden, std::memory_order_release);
  }

  /** Where an io lock is taken: WithIoLock's caller (file null: a call inside Amp). */
  struct CallSite {
    const char* file = nullptr;
    uint32_t line = 0;
  };
  /**
   * Told, before the lock is taken, when a thread that drives no lane takes it outside a SetupScope: it waits for the
   * lane's whole turn (pp-browser #816, step 5). Process-wide; null: none (the default).
   */
  using OffLaneReport = void (*)(CallSite where);
  static void SetOffLaneReporter(OffLaneReport report) { off_lane_report_.store(report, std::memory_order_release); }

  /**
   * A setup or teardown call may take the io lock off the lane (a protocol handler set or removed, a start, a stop, a
   * timer cancelled): not reported while one is open on this thread. Nests.
   */
  class SetupScope {
  public:
    SetupScope() { ++Thread().setup_depth; }
    ~SetupScope() { --Thread().setup_depth; }
    SetupScope(const SetupScope&) = delete;
    SetupScope& operator=(const SetupScope&) = delete;
  };
  /** AmpRuntime: this thread is driving a lane by hand (Drive, Pump, Tick). Nests. */
  class DriverScope {
  public:
    DriverScope() { ++Thread().driver_depth; }
    ~DriverScope() { --Thread().driver_depth; }
    DriverScope(const DriverScope&) = delete;
    DriverScope& operator=(const DriverScope&) = delete;
  };
  /** WithIoLock: its caller's site while it takes the lock. */
  class CallSiteScope {
  public:
    explicit CallSiteScope(CallSite site) : previous_(Thread().site) { Thread().site = site; }
    ~CallSiteScope() { Thread().site = previous_; }
    CallSiteScope(const CallSiteScope&) = delete;
    CallSiteScope& operator=(const CallSiteScope&) = delete;

  private:
    CallSite previous_;
  };
  /** AmpRuntime::ClaimDriver / ReleaseDriver: the thread that drives this lane (none: unclaimed). Any thread. */
  void SetDriver(std::thread::id driver) { driver_.store(driver, std::memory_order_release); }

  void lock() {
    Probe();
    ProbeOffLane();
    mu_.lock();
    if (++depth_ == 1) {
      owner_.store(std::this_thread::get_id(), std::memory_order_release);
    }
  }
  bool try_lock() {
    Probe();
    ProbeOffLane();
    if (!mu_.try_lock()) {
      return false;
    }
    if (++depth_ == 1) {
      owner_.store(std::this_thread::get_id(), std::memory_order_release);
    }
    return true;
  }
  /**
   * try_lock without the probes (SetLockProbe, SetOffLaneReporter): they look for a thread that waits for the lane,
   * and this never waits. A read any thread may make takes the lock this way between the lane's turns (v7.7.1:
   * AmpRuntime::IsConnected and the other link-state reads).
   */
  bool TryLockUnprobed() {
    if (!mu_.try_lock()) {
      return false;
    }
    if (++depth_ == 1) {
      owner_.store(std::this_thread::get_id(), std::memory_order_release);
    }
    return true;
  }
  void unlock() {
    if (depth_ == 1) {
      if (hook_ != nullptr) {
        hook_(context_);
      }
      owner_.store(std::thread::id{}, std::memory_order_release);
    }
    --depth_;
    mu_.unlock();
  }

  /** The calling thread holds the lock (any depth). Any thread; only the holder can see itself here. */
  bool HeldByThisThread() const { return owner_.load(std::memory_order_acquire) == std::this_thread::get_id(); }

  /** Under the lock (or before any other thread can take it). `hook` null: none. */
  void SetReleaseHook(void* context, ReleaseHook hook) {
    context_ = context;
    hook_ = hook;
  }

private:
  static void Probe() {
    if (const ForbiddenHere forbidden = forbidden_.load(std::memory_order_acquire); forbidden && forbidden()) {
      if (const ForbiddenReport report = report_.load(std::memory_order_acquire)) {
        report();
      }
    }
  }

  struct ThreadState {
    int setup_depth = 0;
    int driver_depth = 0;
    CallSite site;
  };
  static ThreadState& Thread() {
    thread_local ThreadState state;
    return state;
  }
  void ProbeOffLane() const {
    const OffLaneReport report = off_lane_report_.load(std::memory_order_acquire);
    if (report == nullptr || HeldByThisThread()) {
      return; // none asked for, or a lock this thread already holds: no wait
    }
    const ThreadState& state = Thread();
    if (state.setup_depth > 0 || state.driver_depth > 0 ||
        driver_.load(std::memory_order_acquire) == std::this_thread::get_id()) {
      return;
    }
    report(state.site);
  }

  static inline std::atomic<OffLaneReport> off_lane_report_{nullptr};
  /** The thread that claimed this lane (AmpRuntime::ClaimDriver): it takes the lock between turns too. */
  std::atomic<std::thread::id> driver_{};
  static inline std::atomic<ForbiddenHere> forbidden_{nullptr};
  static inline std::atomic<ForbiddenReport> report_{nullptr};
  std::recursive_mutex mu_;
  /** Recursion depth of the holder (written only by it). */
  int depth_ = 0;
  /** The holder (none while free): set at its outermost lock, cleared before its outermost unlock. */
  std::atomic<std::thread::id> owner_{};
  void* context_ = nullptr;
  ReleaseHook hook_ = nullptr;
};

} // namespace pp::amp
