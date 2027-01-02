#include "support/amp_test_harness.h"

#include "amp/link/PeerLinkManager.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <chrono>
#include <memory>
#include <optional>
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
 * When destroyed, posts five tasks to `rt` (queue, first, deferred, a timer after a delay and one at a time) and adds
 * two ticks (plain, due), each holding a Counted and counting a run; counts a tick taken (a nonzero id).
 */
struct PostsCountedWhenDestroyed {
  PostsCountedWhenDestroyed(AmpRuntime& runtime, std::shared_ptr<int> count_gone, std::shared_ptr<int> count_ran,
                            std::shared_ptr<int> count_ticks)
      : rt(&runtime), gone(std::move(count_gone)), ran(std::move(count_ran)), ticks(std::move(count_ticks)) {}
  PostsCountedWhenDestroyed(const PostsCountedWhenDestroyed&) = delete;
  PostsCountedWhenDestroyed& operator=(const PostsCountedWhenDestroyed&) = delete;
  AmpRuntime* rt;
  std::shared_ptr<int> gone;
  std::shared_ptr<int> ran;
  std::shared_ptr<int> ticks;
  ~PostsCountedWhenDestroyed() {
    const auto task = [this] { return [held = std::make_shared<Counted>(gone), count = ran] { ++*count; }; };
    rt->PostToIo(task());
    rt->PostToIo(task(), pp::amp::TrafficTier::Immediate);
    rt->PostDeferred(task());
    rt->PostAfter(milliseconds{1}, task());
    rt->PostAt(rt->NowMs() + 1, task());
    *ticks += rt->AddIoTick(task()) != 0 ? 1 : 0;
    *ticks += rt->AddIoDueTick([held = std::make_shared<Counted>(gone), count = ran] {
      ++*count;
      return AmpRuntime::kIoTickIdle;
    }) != 0
                  ? 1
                  : 0;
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
  const auto ticks = std::make_shared<int>(0);
  const auto holding = [&]() -> AmpRuntime::IoTask {
    auto held = std::make_shared<PostsCountedWhenDestroyed>(rt, gone, ran, ticks);
    return [held] {};
  };

  rt.WithIoLock([&] {
    rt.PostToIo(holding());
    rt.PostToIo(holding(), pp::amp::TrafficTier::Immediate);
    rt.PostDeferred(holding());
    rt.PostAfter(hours{1}, holding());
    rt.AddIoTick(holding());
  });
  rt.PostToIo(holding()); // off the lane
  rt.Stop();
  EXPECT_EQ(*gone, 6 * 7) << "each task a dropped one posted or added as it went was dropped too";
  EXPECT_EQ(*ticks, 0) << "a tick added while stopping is refused";

  rt.Start();
  bool posted_after = false;
  rt.PostToIo([&posted_after] { posted_after = true; });
  h->clock->Advance(10);
  (void)rt.Drive();
  EXPECT_EQ(*ran, 0);
  EXPECT_TRUE(posted_after) << "after the stop, posts are taken again";
}

/**
 * A runtime with a link to "b", and four waits under way on it, each callback holding a PostsCountedWhenDestroyed and
 * counting its answer: opens awaited by key, by link and for a key with no link, and a dial nobody answers.
 */
struct WaitsAtAStop {
  std::unique_ptr<AmpTestHarness> h;
  std::shared_ptr<int> gone = std::make_shared<int>(0);
  std::shared_ptr<int> ran = std::make_shared<int>(0);
  std::shared_ptr<int> ticks = std::make_shared<int>(0);
  std::shared_ptr<int> answered = std::make_shared<int>(0);
  static constexpr int kWaits = 4;

  static std::unique_ptr<WaitsAtAStop> Make() {
    auto created = AmpTestHarness::Create();
    if (!created.isOk()) {
      return nullptr;
    }
    auto w = std::make_unique<WaitsAtAStop>();
    w->h = std::move(created.value());
    AmpTestHarness& h = *w->h;
    AmpRuntime& rt = *h.runtime_a;
    if (!h.mgr_a().RegisterEndpoint("b", h.ma_b)) {
      return nullptr;
    }
    bool associated = false;
    h.mgr_a().EnsureAssociation("b", [&](pp::amp::LinkRoe result) { associated = static_cast<bool>(result); });
    h.PumpUntil([&] { return associated; });
    const auto link = rt.ConnectedLinkFor("b");
    if (!link) {
      return nullptr;
    }
    pp::adp::IpEndpoint silent = h.addr_b;
    silent.port = static_cast<uint16_t>(silent.port + 1); // nobody listens there
    const auto silent_ma = pp::amp::FormatAdpMultiaddr(silent, "QmNobody");
    if (!silent_ma || !h.mgr_a().RegisterEndpoint("c", *silent_ma)) {
      return nullptr;
    }
    WaitsAtAStop* raw = w.get();
    const auto holder = [raw, &rt] {
      return std::make_shared<PostsCountedWhenDestroyed>(rt, raw->gone, raw->ran, raw->ticks);
    };
    const auto open_cb = [&]() -> pp::amp::ChannelOpenCb {
      return [held = holder(), answered = raw->answered](pp::amp::ChannelOpenRoe) { ++*answered; };
    };
    rt.AwaitChannelOpen("b", 7, hours{1}, open_cb());
    rt.AwaitChannelOpen(*link, 9, hours{1}, open_cb());
    rt.AwaitChannelOpen("nobody", 11, hours{1}, open_cb());
    rt.EnsureAssociation("c", [held = holder(), answered = raw->answered](pp::amp::LinkRoe) { ++*answered; });
    return w;
  }
};

// The contract's first half: a wait under way at a stop (an open awaited, a dial) gets no callback, then or after a
// restart, however long the restarted runtime runs.
TEST(RuntimeTeardownTest, AWaitUnderWayAtAStopIsNotAnsweredThenOrAfterARestart) {
  ASSERT_GE(sodium_init(), 0);
  auto w = WaitsAtAStop::Make();
  ASSERT_NE(w, nullptr);
  AmpRuntime& rt = *w->h->runtime_a;
  rt.Stop();
  EXPECT_EQ(*w->answered, 0);
  rt.Start();
  for (int i = 0; i < 3; ++i) {
    w->h->clock->Advance(2 * 3600 * 1000); // past every wait's hour
    (void)rt.Drive();
  }
  EXPECT_EQ(*w->answered, 0) << "nothing answers after a restart";
  EXPECT_EQ(*w->ran, 0);
}

// The contract's second half: what a wait's callback captured is released by the time Stop returns, and what it posts
// as it goes is dropped with the stop's queues.
TEST(RuntimeTeardownTest, WhatAWaitsCallbackCapturedIsReleasedWhenStopReturns) {
  ASSERT_GE(sodium_init(), 0);
  auto w = WaitsAtAStop::Make();
  ASSERT_NE(w, nullptr);
  w->h->runtime_a->Stop();
  EXPECT_EQ(*w->gone, WaitsAtAStop::kWaits * 7) << "each callback went with the stop, and each of its posts too";
  EXPECT_EQ(*w->ran, 0);
}

// A wait begun once Stop has dropped those under way is answered as the lane runs again, as a post made then is run: an
// open on a link the stop ended hears LinkGone, one for a key with no link its deadline, a dial nobody answers fails.
TEST(RuntimeTeardownTest, AWaitBegunAfterAStopIsAnsweredWhenTheLaneRunsAgain) {
  ASSERT_GE(sodium_init(), 0);
  auto w = WaitsAtAStop::Make();
  ASSERT_NE(w, nullptr);
  AmpTestHarness& h = *w->h;
  AmpRuntime& rt = *h.runtime_a;
  const auto link = rt.ConnectedLinkFor("b");
  ASSERT_TRUE(link.has_value());
  rt.Stop();

  std::optional<pp::amp::ChannelOpenErr> on_link;
  std::optional<pp::amp::ChannelOpenErr> no_link;
  std::optional<bool> dialled;
  rt.AwaitChannelOpen(*link, 9, hours{1}, [&](pp::amp::ChannelOpenRoe r) { on_link = r.error().GetCode(); });
  rt.AwaitChannelOpen("nobody", 11, milliseconds{100},
                      [&](pp::amp::ChannelOpenRoe r) { no_link = r.error().GetCode(); });
  rt.EnsureAssociation("c", [&](pp::amp::LinkRoe r) { dialled = static_cast<bool>(r); });
  EXPECT_FALSE(on_link || no_link || dialled) << "not at the call";

  rt.Start();
  for (int i = 0; i < 120 && !(on_link && no_link && dialled); ++i) {
    h.clock->Advance(1000); // a dial's timeouts run out within these two minutes
    h.PumpBoth();
  }
  EXPECT_EQ(on_link, pp::amp::ChannelOpenErr::LinkGone);
  EXPECT_EQ(no_link, pp::amp::ChannelOpenErr::Timeout);
  EXPECT_EQ(dialled, false);
  EXPECT_EQ(*w->answered, 0) << "the waits under way at the stop stay unanswered";
}

/** When destroyed, cancels a timer and removes a tick of `rt`, named after it was made. */
struct CancelsWhenDestroyed {
  explicit CancelsWhenDestroyed(AmpRuntime& runtime) : rt(&runtime) {}
  CancelsWhenDestroyed(const CancelsWhenDestroyed&) = delete;
  CancelsWhenDestroyed& operator=(const CancelsWhenDestroyed&) = delete;
  AmpRuntime* rt;
  AmpRuntime::TimerId timer = 0;
  AmpRuntime::IoTickId tick = 0;
  ~CancelsWhenDestroyed() {
    rt->CancelTimer(timer);
    rt->RemoveIoTick(tick);
  }
};

// A task a stop drops may cancel a timer or remove a tick as it goes, one the stop is dropping too: each goes once.
TEST(RuntimeTeardownTest, ADroppedTaskMayCancelATimerOrRemoveATickTheStopDrops) {
  ASSERT_GE(sodium_init(), 0);
  auto created = AmpTestHarness::Create();
  ASSERT_TRUE(created.isOk());
  auto h = std::move(created.value());
  AmpRuntime& rt = *h->runtime_a;
  const auto gone = std::make_shared<int>(0);
  const auto ran = std::make_shared<int>(0);
  const auto counted = [&] { return [held = std::make_shared<Counted>(gone), count = ran] { ++*count; }; };

  rt.WithIoLock([&] {
    auto in_timer = std::make_shared<CancelsWhenDestroyed>(rt);
    auto in_tick = std::make_shared<CancelsWhenDestroyed>(rt);
    rt.PostAfter(hours{1}, [in_timer] {}); // first: dropped before the timer it cancels
    in_timer->timer = rt.PostAfter(hours{1}, counted());
    rt.AddIoTick([in_tick] {}); // first: dropped before the tick it removes
    in_tick->tick = rt.AddIoTick(counted());
    ASSERT_NE(in_timer->timer, 0U);
    ASSERT_NE(in_tick->tick, 0U);
  });
  rt.Stop();
  EXPECT_EQ(*gone, 2) << "the cancelled timer and the removed tick, each once";

  rt.Start();
  h->clock->Advance(10);
  (void)rt.Drive();
  EXPECT_EQ(*ran, 0);
  EXPECT_EQ(*gone, 2);
}

} // namespace
} // namespace amp_test
