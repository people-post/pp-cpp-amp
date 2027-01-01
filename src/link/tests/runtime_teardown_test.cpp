#include "support/amp_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <chrono>
#include <memory>
#include <utility>

// A task still queued when its runtime goes is destroyed with it, and what it holds may post to that runtime as it
// goes (an answer's destructor that reports on the lane). The runtime drops those posts: a host crashed on
// macOS, where libc++'s ~unique_ptr nulled the runtime's core before deleting it, and posted into freed queues elsewhere.

namespace amp_test {
namespace {

using pp::amp::AmpRuntime;
using std::chrono::hours;
using std::chrono::milliseconds;

/** Posts, arms and cancels on `rt` when it is destroyed, then counts itself. */
struct PostsWhenDestroyed {
  PostsWhenDestroyed(AmpRuntime& runtime, std::shared_ptr<int> count) : rt(&runtime), destroyed(std::move(count)) {}
  PostsWhenDestroyed(const PostsWhenDestroyed&) = delete;
  PostsWhenDestroyed& operator=(const PostsWhenDestroyed&) = delete;
  AmpRuntime* rt;
  std::shared_ptr<int> destroyed;
  ~PostsWhenDestroyed() {
    rt->PostToIo([] {});
    rt->PostDeferred([] {});
    const AmpRuntime::TimerId id = rt->PostAfter(milliseconds{1}, [] {});
    rt->CancelTimer(id);
    rt->CancelTimer(1);
    ++*destroyed;
  }
};

/** A task that holds a PostsWhenDestroyed (copies of the task share it). */
AmpRuntime::IoTask Holding(AmpRuntime& rt, const std::shared_ptr<int>& destroyed) {
  auto held = std::make_shared<PostsWhenDestroyed>(rt, destroyed);
  return [held] {};
}

TEST(RuntimeTeardownTest, ATaskDestroyedWithItsRuntimeMayPostToIt) {
  ASSERT_GE(sodium_init(), 0);
  auto created = AmpTestHarness::Create();
  ASSERT_TRUE(created.isOk());
  auto h = std::move(created.value());
  AmpRuntime& rt = *h->runtime_a;
  const auto destroyed = std::make_shared<int>(0);

  // Off the lane: waiting to join the lane's queues.
  rt.PostToIo(Holding(rt, destroyed));
  rt.PostDeferred(Holding(rt, destroyed));
  rt.PostAfter(hours{1}, Holding(rt, destroyed));
  // On the lane: in its queues and timers.
  rt.WithIoLock([&] {
    rt.PostToIo(Holding(rt, destroyed));
    rt.PostDeferred(Holding(rt, destroyed));
    rt.PostAfter(hours{1}, Holding(rt, destroyed));
  });

  h->stack_a.reset();
  h->runtime_a = nullptr;
  EXPECT_EQ(*destroyed, 6) << "each held task went with its runtime, and what it posted then was dropped";
}

/** Counts its own destruction. */
struct Counted {
  explicit Counted(std::shared_ptr<int> count) : gone(std::move(count)) {}
  Counted(const Counted&) = delete;
  Counted& operator=(const Counted&) = delete;
  ~Counted() { ++*gone; }
  std::shared_ptr<int> gone;
};

/**
 * When destroyed, posts four tasks to `rt` (queue, first, deferred, timer), each holding a Counted and counting a run.
 */
struct PostsCountedWhenDestroyed {
  PostsCountedWhenDestroyed(AmpRuntime& runtime, std::shared_ptr<int> count_gone, std::shared_ptr<int> count_ran)
      : rt(&runtime), gone(std::move(count_gone)), ran(std::move(count_ran)) {}
  PostsCountedWhenDestroyed(const PostsCountedWhenDestroyed&) = delete;
  PostsCountedWhenDestroyed& operator=(const PostsCountedWhenDestroyed&) = delete;
  AmpRuntime* rt;
  std::shared_ptr<int> gone;
  std::shared_ptr<int> ran;
  ~PostsCountedWhenDestroyed() {
    const auto task = [this] { return [held = std::make_shared<Counted>(gone), count = ran] { ++*count; }; };
    rt->PostToIo(task());
    rt->PostToIo(task(), pp::amp::TrafficTier::Immediate);
    rt->PostDeferred(task());
    rt->PostAfter(milliseconds{1}, task());
  }
};

// A stop drops what is queued on the lane, and refuses what a dropped task posts as it goes (a callback holding a job
// whose end is posted): none of it is lost undestroyed, none of it runs after a restart, and later posts run.
TEST(RuntimeTeardownTest, AStopDropsWhatItsDroppedTasksPostAsTheyGo) {
  ASSERT_GE(sodium_init(), 0);
  auto created = AmpTestHarness::Create();
  ASSERT_TRUE(created.isOk());
  auto h = std::move(created.value());
  AmpRuntime& rt = *h->runtime_a;
  const auto gone = std::make_shared<int>(0);
  const auto ran = std::make_shared<int>(0);
  const auto holding = [&]() -> AmpRuntime::IoTask {
    auto held = std::make_shared<PostsCountedWhenDestroyed>(rt, gone, ran);
    return [held] {};
  };

  rt.WithIoLock([&] {
    rt.PostToIo(holding());
    rt.PostToIo(holding(), pp::amp::TrafficTier::Immediate);
    rt.PostDeferred(holding());
    rt.PostAfter(hours{1}, holding());
  });
  rt.PostToIo(holding()); // off the lane
  rt.Stop();
  EXPECT_EQ(*gone, 5 * 4) << "each task a dropped one posted as it went was dropped too";

  rt.Start();
  bool posted_after = false;
  rt.PostToIo([&posted_after] { posted_after = true; });
  h->clock->Advance(10);
  (void)rt.Drive();
  EXPECT_EQ(*ran, 0);
  EXPECT_TRUE(posted_after) << "after the stop, posts are taken again";
}

} // namespace
} // namespace amp_test
