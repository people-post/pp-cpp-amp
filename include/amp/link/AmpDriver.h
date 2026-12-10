#pragma once

#include <chrono>
#include <cstdint>
#include <memory>

namespace pp::amp {

class AmpRuntime;
class DriverThread;

/**
 * A AmpRuntime's one driver, as a thread (docs/HOST_API.md, "One driver"; CR031 step 3e — pp-cpp-mesh's pump thread,
 * moved down so every host, a mesh or pp-ledger's standalone node, drives Amp the same way).
 *
 * Start claims the runtime (ClaimDriver) on the driver's thread and drives it there until Stop. A turn that drained a
 * full budget is followed by the next at once; an idle driver waits on the socket until the runtime's next deadline
 * (at most `max_wait`), a datagram, or work another thread posts to the lane (the runtime's wake handler). It never
 * spins on a socket that polls ready with nothing to read (DriverThread). While it runs, no other thread drives the
 * runtime: a Drive from elsewhere is refused and counted (AmpRuntime::RefusedDrives).
 *
 * The runtime must outlive the driver (or its Stop). Start and Stop from the host's thread, not the driver's.
 */
class AmpDriver {
public:
  /** The longest an idle driver waits when nothing is due sooner. */
  static constexpr std::chrono::milliseconds kMaxIdleWait{1000};

  explicit AmpDriver(AmpRuntime& runtime);
  /** Stops the driver. */
  ~AmpDriver();
  AmpDriver(const AmpDriver&) = delete;
  AmpDriver& operator=(const AmpDriver&) = delete;

  /** Start driving (no-op when running). */
  void Start(std::chrono::milliseconds max_wait = kMaxIdleWait);
  /** Stop driving and join; the runtime is released (it may be driven by hand again). Idempotent. */
  void Stop();
  bool IsRunning() const;

  /** The share of the last full second spent driving, not waiting (0..1; 1: it never catches up). Any thread. */
  double BusyFraction() const;
  /** Times the driver stopped polling a socket whose waits kept ending for nothing. Any thread. */
  uint64_t SpinGuards() const;

private:
  AmpRuntime& runtime_;
  /** The thread (internal; behind a pointer since v8, so this header includes no internal one). */
  std::unique_ptr<DriverThread> thread_;
};

} // namespace pp::amp
