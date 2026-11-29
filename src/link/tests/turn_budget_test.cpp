#include "support/mesh_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <chrono>
#include <memory>
#include <thread>
#include <vector>

// A time budget per drive turn (MeshRuntime::SetTurnBudget): past it, the turn's remaining posted tasks and timers wait
// for the next turn, which is due at once, in their order. Deferred work always runs to the end.

namespace pbr::test {
namespace {

using pp::amp::DriveResult;
using pp::amp::MeshRuntime;
using std::chrono::microseconds;
using std::chrono::milliseconds;

std::unique_ptr<AmpMeshHarness> Harness() {
  EXPECT_GE(sodium_init(), 0);
  auto created = AmpMeshHarness::Create();
  EXPECT_TRUE(created.isOk());
  return std::move(created.value());
}

void Slow() {
  std::this_thread::sleep_for(milliseconds(10));
}

TEST(TurnBudgetTest, PastTheBudgetTheRestOfThePostedTasksWaitForTheNextTurnInOrder) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  rt.SetTurnBudget(microseconds(5000));
  std::vector<int> ran;
  for (int i = 0; i < 3; ++i) {
    rt.PostToIo([&ran, i] {
      Slow();
      ran.push_back(i);
    });
  }
  DriveResult first = rt.Drive();
  EXPECT_EQ(ran, (std::vector<int>{0})) << "one, then the budget is spent";
  EXPECT_EQ(first.next_due, milliseconds(0)) << "the rest are due at once";
  EXPECT_EQ(rt.TurnsOverBudget(), 1u);
  (void)rt.Drive();
  (void)rt.Drive();
  EXPECT_EQ(ran, (std::vector<int>{0, 1, 2})) << "in the order they were posted";
  EXPECT_EQ(rt.TurnsOverBudget(), 2u) << "the last turn had nothing left";
}

TEST(TurnBudgetTest, QuickTasksUnderTheBudgetAllRunInOneTurn) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  rt.SetTurnBudget(microseconds(50000));
  int ran = 0;
  for (int i = 0; i < 10; ++i) {
    rt.PostToIo([&ran] { ++ran; });
  }
  (void)rt.Drive();
  EXPECT_EQ(ran, 10);
  EXPECT_EQ(rt.TurnsOverBudget(), 0u);
}

TEST(TurnBudgetTest, DueTimersPastTheBudgetWaitInOrderAndCanStillBeCancelled) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  rt.SetTurnBudget(microseconds(5000));
  std::vector<int> ran;
  std::vector<MeshRuntime::TimerId> ids;
  for (int i = 0; i < 3; ++i) {
    ids.push_back(rt.PostAfter(milliseconds(0), [&ran, i] {
      Slow();
      ran.push_back(i);
    }));
  }
  const DriveResult first = rt.Drive();
  ASSERT_EQ(ran, (std::vector<int>{0}));
  EXPECT_EQ(first.next_due, milliseconds(0));
  rt.CancelTimer(ids[1]); // between turns, from off the lane: the one left waiting is still a timer
  (void)rt.Drive();
  (void)rt.Drive();
  EXPECT_EQ(ran, (std::vector<int>{0, 2}));
}

TEST(TurnBudgetTest, DeferredWorkAlwaysRunsToTheEnd) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  rt.SetTurnBudget(microseconds(1000));
  int ran = 0;
  for (int i = 0; i < 3; ++i) {
    rt.PostDeferred([&ran] {
      Slow();
      ++ran;
    });
  }
  (void)rt.Drive();
  EXPECT_EQ(ran, 3) << "teardown never waits on a budget";
}

TEST(TurnBudgetTest, NoBudgetRunsThemAllAsBefore) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  int ran = 0;
  for (int i = 0; i < 3; ++i) {
    rt.PostToIo([&ran] {
      Slow();
      ++ran;
    });
  }
  (void)rt.Drive();
  EXPECT_EQ(ran, 3);
  EXPECT_EQ(rt.TurnsOverBudget(), 0u);

  rt.SetTurnBudget(microseconds(1000));
  rt.SetTurnBudget(microseconds(0)); // and turned off again
  for (int i = 0; i < 3; ++i) {
    rt.PostToIo([&ran] {
      Slow();
      ++ran;
    });
  }
  (void)rt.Drive();
  EXPECT_EQ(ran, 6);
}

} // namespace
} // namespace pbr::test
