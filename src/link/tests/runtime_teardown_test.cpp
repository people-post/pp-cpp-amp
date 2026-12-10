#include "support/mesh_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <chrono>
#include <memory>
#include <utility>

// A task still queued when its runtime goes is destroyed with it, and what it holds may post to that runtime as it
// goes (an answer's destructor that reports on the lane). The runtime drops those posts: pp-cpp-mesh #48 crashed on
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
  auto created = AmpMeshHarness::Create();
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

} // namespace
} // namespace amp_test
