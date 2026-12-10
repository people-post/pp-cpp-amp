#include "amp/link/DriverThread.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <thread>

// The driver's thread (AmpDriver's): from a host's pump thread tests, moved down with it (step 3e).

namespace pp::amp {
namespace {

// A tick that says more is waiting is followed by the next at once, not after the interval: a fixed nap after every
// tick capped what a node could take in, and the kernel dropped the rest (a stress lab, 2026-11-06).
TEST(DriverThreadTest, AFullDrainIsFollowedAtOnce) {
  std::atomic<int> ticks{0};
  DriverThread pump;
  pump.Start(
      [&ticks]() {
        ++ticks;
        return true; // always more waiting
      },
      std::chrono::milliseconds(1000));
  // Waited for, not counted in a fixed window: a loaded runner schedules the thread late (18 ticks in 120 ms on
  // macos-15, 2026-12-10). An idle pump ticks about twice in these two seconds.
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (ticks.load() < 50 && std::chrono::steady_clock::now() < until) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  pump.Stop();
  EXPECT_GE(ticks.load(), 50) << "an idle pump would have ticked about twice";
}

// The busy share is the part of a second spent in ticks: near 1 for a pump that never catches up, near 0 when idle.
TEST(DriverThreadTest, TheBusyShareFollowsTheTicks) {
  DriverThread busy;
  busy.Start(
      []() {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return true;
      },
      std::chrono::milliseconds(5));
  DriverThread idle;
  idle.Start([]() { return false; }, std::chrono::milliseconds(5));
  std::this_thread::sleep_for(std::chrono::milliseconds(2300));
  // The share follows the ticks: a thread that ticks all the time reads far above one that idles. Not near 1 on every
  // machine: the share is wall time, and on a loaded runner the thread waits to be scheduled between ticks (0.89 on a
  // quiet macos-15, 0.57 on the shared Mac runner while other builds ran, pp-cpp-amp main 2026-12-09).
  EXPECT_LT(idle.BusyFraction(), 0.2);
  EXPECT_GT(busy.BusyFraction(), idle.BusyFraction() + 0.3);
  busy.Stop();
  idle.Stop();
}

TEST(DriverThreadTest, StartStopJoins) {
  std::atomic<int> ticks{0};
  DriverThread pump;
  pump.Start(
      [&ticks]() {
        ++ticks;
        return false;
      },
      std::chrono::milliseconds(5));
  EXPECT_TRUE(pump.IsRunning());
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (ticks.load(std::memory_order_acquire) < 3 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_GE(ticks.load(std::memory_order_acquire), 3);
  pump.Stop();
  EXPECT_FALSE(pump.IsRunning());
  pump.Stop();
}

// An idle pump waits the way its host says (the socket's readiness), capped by its interval, and Stop ends that
// wait at once: a long wait never holds a Stop.
TEST(DriverThreadTest, AnIdleWaitIsTheHostsAndStopEndsIt) {
  std::mutex mu;
  std::condition_variable cv;
  bool woken = false;
  std::atomic<int> waits{0};
  std::atomic<int64_t> asked_ms{0};
  DriverThread pump;
  pump.SetIdleWait(
      [&](const std::chrono::milliseconds most) {
        asked_ms.store(most.count());
        waits.fetch_add(1);
        std::unique_lock lock(mu);
        cv.wait_for(lock, most, [&] { return woken; });
        return false;
      },
      [&] {
        {
          std::lock_guard lock(mu);
          woken = true;
        }
        cv.notify_all();
      });
  pump.Start([] { return false; }, std::chrono::milliseconds(10000));
  for (int i = 0; i < 200 && waits.load() == 0; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_GE(waits.load(), 1) << "an idle pump waited the host's way";
  EXPECT_EQ(asked_ms.load(), 10000) << "capped by its interval";
  const auto began = std::chrono::steady_clock::now();
  pump.Stop();
  EXPECT_LT(std::chrono::steady_clock::now() - began, std::chrono::seconds(2)) << "Stop woke the wait";
}

/** A tick for the pump tests: counts, and says what a drive would. */
struct FakeTicks {
  std::atomic<int> ticks{0};
  std::atomic<int64_t> next_due_ms{200};
  std::atomic<bool> worked{false};

  DriverThread::Turn operator()() {
    ticks.fetch_add(1);
    DriverThread::Turn turn;
    turn.worked = worked.load();
    turn.next_due = std::chrono::milliseconds(next_due_ms.load());
    return turn;
  }
};

int TicksAfter(const FakeTicks& fake, const std::chrono::milliseconds span) {
  const int before = fake.ticks.load();
  std::this_thread::sleep_for(span);
  return fake.ticks.load() - before;
}

// An idle pump waits until the tick's next deadline, not 5 ms: an idle phone woke 200 times a second for nothing.
// Nothing due: the cap.
TEST(DriverThreadTest, AnIdlePumpWaitsUntilTheNextDeadline) {
  FakeTicks fake;
  std::atomic<int64_t> asked_ms{0};
  DriverThread pump;
  pump.SetIdleWait(
      [&](const std::chrono::milliseconds most) {
        asked_ms.store(most.count());
        std::this_thread::sleep_for(most);
        return false;
      },
      [] {});
  pump.Start([&fake] { return fake(); }, std::chrono::milliseconds(1000));
  const int ticks = TicksAfter(fake, std::chrono::milliseconds(1000));
  EXPECT_GE(ticks, 3);
  EXPECT_LE(ticks, 7) << "about one per 200 ms deadline, not 200 a second";
  EXPECT_EQ(asked_ms.load(), 200) << "the wait is the deadline";
  fake.next_due_ms.store(std::chrono::milliseconds::max().count());
  (void)TicksAfter(fake, std::chrono::milliseconds(300));
  EXPECT_EQ(asked_ms.load(), 1000) << "nothing due: the cap";
  EXPECT_EQ(pump.SpinGuards(), 0u);
  pump.Stop();
}

// Work another thread puts on the lane wakes the pump at once (AmpRuntime's wake handler calls Wake), through the
// host's wait and through the pump's own.
TEST(DriverThreadTest, AWakeEndsTheWaitAtOnce) {
  for (const bool host_wait : {true, false}) {
    FakeTicks fake;
    fake.next_due_ms.store(10'000);
    fake.worked.store(true);
    std::mutex mu;
    std::condition_variable cv;
    bool woken = false;
    DriverThread pump;
    if (host_wait) {
      pump.SetIdleWait(
          [&](const std::chrono::milliseconds most) {
            std::unique_lock lock(mu);
            cv.wait_for(lock, most, [&] { return woken; });
            woken = false;
            return false;
          },
          [&] {
            {
              std::lock_guard lock(mu);
              woken = true;
            }
            cv.notify_all();
          });
    }
    pump.Start([&fake] { return fake(); }, std::chrono::milliseconds(10'000));
    for (int i = 0; i < 200 && fake.ticks.load() == 0; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50)); // waiting now
    const int before = fake.ticks.load();
    const auto began = std::chrono::steady_clock::now();
    pump.Wake();
    while (fake.ticks.load() == before && std::chrono::steady_clock::now() - began < std::chrono::seconds(5)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_LT(std::chrono::steady_clock::now() - began, std::chrono::milliseconds(500)) << "host wait: " << host_wait;
    pump.Stop();
  }
}

// A wait that ends at once for nothing (a socket "ready" for ever with nothing to read) followed by a tick that reads
// nothing is not repeated: the pump stops polling for a while and waits plainly. It spun at 100 % of a core.
TEST(DriverThreadTest, AWaitThatEndsAtOnceForNothingDoesNotSpin) {
  FakeTicks fake;
  fake.next_due_ms.store(100);
  std::atomic<int> polls{0};
  DriverThread pump;
  pump.SetIdleWait(
      [&](std::chrono::milliseconds) {
        polls.fetch_add(1);
        return true; // "readable", at once, every time
      },
      [] {});
  pump.Start([&fake] { return fake(); }, std::chrono::milliseconds(1000));
  const int ticks = TicksAfter(fake, std::chrono::milliseconds(1000));
  EXPECT_LE(ticks, 30) << "about one per 100 ms deadline, a few polls between guards — not a spin";
  EXPECT_GE(pump.SpinGuards(), 1u);
  EXPECT_LE(polls.load(), 12);
  pump.Stop();
}

// A tick that keeps saying "due now" and does nothing does not make a busy loop either: the guard's waits are at
// least the old 5 ms.
TEST(DriverThreadTest, ATickDueNowThatDoesNothingDoesNotSpin) {
  FakeTicks fake;
  fake.next_due_ms.store(0);
  DriverThread pump;
  pump.Start([&fake] { return fake(); }, std::chrono::milliseconds(1000));
  const int ticks = TicksAfter(fake, std::chrono::milliseconds(1000));
  EXPECT_LE(ticks, 300) << "at most the old 5 ms cadence";
  EXPECT_GE(pump.SpinGuards(), 1u);
  pump.Stop();
}

} // namespace
} // namespace pp::amp
