#include "support/mesh_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <thread>
#include <vector>

// Arming a timer never waits for a drive turn off the lane (pp-browser #816, step 5c): it is armed by the next turn,
// as a post is. Cancelling still takes the io lock: once CancelTimer returns, the timer never fires.

namespace pbr::test {
namespace {

using pp::amp::MeshRuntime;
using std::chrono::milliseconds;

std::unique_ptr<AmpMeshHarness> Harness() {
  EXPECT_GE(sodium_init(), 0);
  auto created = AmpMeshHarness::Create();
  EXPECT_TRUE(created.isOk());
  return std::move(created.value());
}

/** While it lives, another thread holds the io lane (a drive turn that does not end). */
class LaneHeld {
public:
  explicit LaneHeld(MeshRuntime& runtime) {
    thread_ = std::thread([&runtime, this] {
      runtime.WithIoLock([this] {
        holding_.set_value();
        let_go_.get_future().wait();
      });
    });
    holding_.get_future().wait();
  }
  ~LaneHeld() {
    let_go_.set_value();
    thread_.join();
  }

private:
  std::promise<void> holding_;
  std::promise<void> let_go_;
  std::thread thread_;
};

TEST(TimersOffLaneTest, ArmingOffTheLaneNeverWaitsAndTheTimerFiresInOrder) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  std::vector<int> fired;
  std::vector<MeshRuntime::TimerId> ids;
  {
    LaneHeld held(rt);
    auto armed = std::async(std::launch::async, [&] {
      ids.push_back(rt.PostAfter(milliseconds(0), [&] { fired.push_back(1); }));
      ids.push_back(rt.PostAfter(milliseconds(0), [&] { fired.push_back(2); }));
      ids.push_back(rt.PostAt(h->clock->NowMs() + 100, [&] { fired.push_back(3); }));
    });
    ASSERT_EQ(armed.wait_for(std::chrono::seconds(1)), std::future_status::ready) << "arming waited for the lane";
  }
  ASSERT_EQ(ids.size(), 3u);
  EXPECT_NE(ids[0], 0u);
  EXPECT_NE(ids[0], ids[1]);
  (void)rt.Drive();
  EXPECT_EQ(fired, (std::vector<int>{1, 2})) << "the due ones, in the order armed";
  h->clock->Advance(100);
  (void)rt.Drive();
  EXPECT_EQ(fired, (std::vector<int>{1, 2, 3}));
}

TEST(TimersOffLaneTest, ATimerArmedOffTheLaneCanBeCancelledBeforeItIsArmed) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  bool fired = false;
  const auto id = rt.PostAfter(milliseconds(0), [&] { fired = true; }); // queued: no turn has run
  rt.CancelTimer(id);
  (void)rt.Drive();
  EXPECT_FALSE(fired) << "the cancel takes the arm that was on its way";
}

TEST(TimersOffLaneTest, ATimerArmedOffTheLaneWakesAWaitingDriver) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  std::atomic<int> wakes{0};
  rt.SetWakeHandler([&] { wakes.fetch_add(1); });
  (void)rt.Drive(); // plans its wait: nothing due
  rt.PostAfter(milliseconds(10), [] {});
  EXPECT_GE(wakes.load(), 1) << "the timer may be due before the wait the driver planned";
  EXPECT_LE(rt.Drive().next_due, milliseconds(10)) << "the next turn knows of it";
}

TEST(TimersOffLaneTest, ARuntimeThatStopsDropsATimerArmedOffTheLane) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  auto alive = std::make_shared<int>(1);
  std::weak_ptr<int> watch = alive;
  rt.PostAfter(milliseconds(0), [alive = std::move(alive)] {});
  rt.Stop();
  EXPECT_TRUE(watch.expired()) << "dropped, and what it held let go";
}

} // namespace
} // namespace pbr::test
