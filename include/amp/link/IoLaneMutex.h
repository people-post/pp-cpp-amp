#pragma once

#include <atomic>
#include <mutex>
#include <thread>

namespace pp::amp {

/**
 * The io lane's lock (MeshRuntime's io lock, PeerLinkManager's strand): a recursive mutex that tells its owner each
 * time a thread lets go of it for the last time (its outermost unlock), still holding it. MeshRuntime learns so that
 * a thread other than the driver changed the lane — posted work, armed a timer, sent a reliable packet, dialed — and
 * wakes an idle driver when that made something due before its planned wake (MeshRuntime::Drive's next_due).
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

  void lock() {
    Probe();
    mu_.lock();
    if (++depth_ == 1) {
      owner_.store(std::this_thread::get_id(), std::memory_order_release);
    }
  }
  bool try_lock() {
    Probe();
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
