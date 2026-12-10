#include "amp/L3/SendScheduler.h"
#include "amp/L3/UplinkPacer.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

// pp-specs traffic-classes phase 2: the device's uplink, shared by every link, past its rate the most urgent first.

namespace pp::amp {
namespace {

/** A link's frames, as its mux would hold them in its scheduler; what it sent goes into `log`. */
struct FakeLink final : PacedSender {
  FakeLink(std::string name, std::vector<std::string>* log) : name(std::move(name)), log(log) {}
  std::optional<SendScheduler::Head> PacedHead(const int64_t now_ms) override { return scheduler.Peek(now_ms, credit); }
  size_t PacedSend(const int64_t now_ms) override {
    auto taken = scheduler.Take(now_ms, credit);
    if (!taken) {
      return 0;
    }
    log->push_back(name + ":" + TrafficClassName(taken->cls));
    return taken->wire.size();
  }
  void Push(const TrafficClass cls, const size_t bytes, const int64_t now_ms, const bool lossy = false) {
    scheduler.Push(static_cast<uint32_t>(cls), cls, std::vector<uint8_t>(bytes, 0), now_ms, lossy);
  }
  std::string name;
  std::vector<std::string>* log;
  SendScheduler scheduler;
  bool credit = true;
};

TEST(UplinkPacerTest, WithoutARateNothingWaits) {
  UplinkPacer pacer;
  EXPECT_FALSE(pacer.Limited());
  EXPECT_TRUE(pacer.MaySendNow(0));
  pacer.Charge(1'000'000);
  EXPECT_TRUE(pacer.MaySendNow(0));
  EXPECT_FALSE(pacer.NextDueMs(0).has_value());
}

TEST(UplinkPacerTest, PastTheBurstFramesWaitForTheBucket) {
  UplinkPacer pacer;
  pacer.SetRate(100'000, 0); // 100 kB/s: a 10 kB burst
  EXPECT_TRUE(pacer.MaySendNow(0));
  pacer.Charge(10'001);
  EXPECT_FALSE(pacer.MaySendNow(0)) << "the burst is spent";
  EXPECT_TRUE(pacer.MaySendNow(1)) << "a millisecond refills 100 bytes";
  std::vector<std::string> log;
  FakeLink link("a", &log);
  link.Push(TrafficClass::Messages, 1000, 1);
  pacer.Charge(5'000);
  pacer.Wait(&link);
  EXPECT_FALSE(pacer.MaySendNow(1)) << "someone waits: a new frame queues behind";
  const auto due = pacer.NextDueMs(1);
  ASSERT_TRUE(due.has_value());
  EXPECT_GT(*due, 1);
  EXPECT_EQ(pacer.Release(1), 0u);
  EXPECT_EQ(pacer.Release(*due), 1000u);
  EXPECT_EQ(log, (std::vector<std::string>{"a:messages"}));
  EXPECT_EQ(pacer.Release(*due + 100), 0u) << "drained: it stopped waiting";
  EXPECT_EQ(pacer.Waiters(), 0u);
}

TEST(UplinkPacerTest, TheMostUrgentAcrossLinksGoesFirst) {
  UplinkPacer pacer;
  pacer.SetRate(1'000'000, 0);
  pacer.Charge(100'000); // the burst spent: everything waits
  std::vector<std::string> log;
  FakeLink file("file", &log);
  FakeLink call("call", &log);
  FakeLink sync("sync", &log);
  for (int i = 0; i < 3; ++i) {
    file.Push(TrafficClass::ForegroundTransfer, 1000, 0);
    sync.Push(TrafficClass::Background, 1000, 0);
  }
  call.Push(TrafficClass::Audio, 200, 5, /*lossy=*/true);
  pacer.Wait(&sync);
  pacer.Wait(&file);
  pacer.Wait(&call);
  (void)pacer.Release(10); // 10 kB refilled: room for all, the audio frame still within its deadline
  EXPECT_EQ(log, (std::vector<std::string>{"call:audio", "file:foreground_transfer", "file:foreground_transfer",
                                           "file:foreground_transfer", "sync:background", "sync:background",
                                           "sync:background"}));
}

TEST(UplinkPacerTest, EqualLinksTakeTurns) {
  UplinkPacer pacer;
  pacer.SetRate(1'000'000, 0);
  pacer.Charge(100'000); // the burst spent: everything waits
  std::vector<std::string> log;
  FakeLink a("a", &log);
  FakeLink b("b", &log);
  for (int i = 0; i < 2; ++i) {
    a.Push(TrafficClass::Messages, 1000, 0);
    b.Push(TrafficClass::Messages, 1000, 0);
  }
  pacer.Wait(&a);
  pacer.Wait(&b);
  (void)pacer.Release(1'000);
  EXPECT_EQ(log, (std::vector<std::string>{"a:messages", "b:messages", "a:messages", "b:messages"}));
}

TEST(UplinkPacerTest, ALinkWithAFullWindowSendsOnlyItsBestEffortFrames) {
  UplinkPacer pacer;
  pacer.SetRate(1'000'000, 0);
  pacer.Charge(100'000); // the burst spent: everything waits
  std::vector<std::string> log;
  FakeLink link("a", &log);
  link.credit = false;
  link.Push(TrafficClass::Messages, 1000, 0);
  link.Push(TrafficClass::LiveVideo, 1000, 0, /*lossy=*/true);
  pacer.Wait(&link);
  (void)pacer.Release(10);
  EXPECT_EQ(log, (std::vector<std::string>{"a:live_video"}));
  EXPECT_EQ(pacer.Waiters(), 0u) << "nothing more may go: it waits again when its window has room";
}

TEST(UplinkPacerTest, AForgottenLinkIsNotServed) {
  UplinkPacer pacer;
  pacer.SetRate(1'000'000, 0);
  pacer.Charge(100'000); // the burst spent: everything waits
  std::vector<std::string> log;
  FakeLink link("a", &log);
  link.Push(TrafficClass::Messages, 1000, 0);
  pacer.Wait(&link);
  pacer.Forget(&link);
  (void)pacer.Release(1'000);
  EXPECT_TRUE(log.empty());
}

TEST(UplinkPacerTest, LiftingTheRateReleasesEverything) {
  UplinkPacer pacer;
  pacer.SetRate(1'000'000, 0);
  pacer.Charge(100'000); // the burst spent: everything waits
  std::vector<std::string> log;
  FakeLink link("a", &log);
  for (int i = 0; i < 5; ++i) {
    link.Push(TrafficClass::Messages, 1000, 0);
  }
  pacer.Wait(&link);
  pacer.SetRate(0, 0);
  (void)pacer.Release(0);
  EXPECT_EQ(log.size(), 5u);
}

// The rate kept is the lower of the host's cap and the paths' estimate; either alone, or none.
TEST(UplinkPacerTest, TheRateIsTheLowerOfTheCapAndTheEstimate) {
  UplinkPacer pacer;
  pacer.SetEstimate(300'000, 0);
  EXPECT_EQ(pacer.Rate(), 300'000u);
  pacer.SetRate(100'000, 0);
  EXPECT_EQ(pacer.Rate(), 100'000u);
  pacer.SetEstimate(50'000, 0);
  EXPECT_EQ(pacer.Rate(), 50'000u);
  pacer.SetEstimate(0, 0);
  EXPECT_EQ(pacer.Rate(), 100'000u) << "no congestion: the cap alone";
  pacer.SetRate(0, 0);
  EXPECT_FALSE(pacer.Limited());
}

// The scavenger: while a path's delay rises, tier 3 waits — even with no rate — and the rest goes past it.
TEST(UplinkPacerTest, AHeldTierThreeWaitsAndTheRestGoes) {
  UplinkPacer pacer;
  pacer.SetLeftoverHeld(true);
  EXPECT_TRUE(pacer.Limited());
  EXPECT_FALSE(pacer.MaySendNow(0, TrafficTier::Leftover));
  EXPECT_TRUE(pacer.MaySendNow(0, TrafficTier::Shared));
  std::vector<std::string> log;
  FakeLink link("a", &log);
  link.Push(TrafficClass::Background, 1000, 0);
  link.Push(TrafficClass::Messages, 1000, 0);
  pacer.Wait(&link);
  (void)pacer.Release(0);
  EXPECT_EQ(log, (std::vector<std::string>{"a:messages"}));
  EXPECT_EQ(pacer.Waiters(), 1u) << "the background frame still waits";
  EXPECT_EQ(pacer.NextDueMs(0), std::optional<int64_t>(UplinkPacer::kHeldLookAgainMs)) << "looked at again later";
  pacer.SetLeftoverHeld(false);
  (void)pacer.Release(10);
  EXPECT_EQ(log, (std::vector<std::string>{"a:messages", "a:background"}));
}

TEST(SendSchedulerTest, LossyFramesPastTheirDeadlineAreDroppedAndCounted) {
  SendScheduler s;
  const int64_t deadline = TrafficPreset(TrafficClass::Audio).deadline_ms;
  s.Push(1, TrafficClass::Audio, std::vector<uint8_t>(100, 0), 0, /*lossy=*/true);
  s.Push(1, TrafficClass::Audio, std::vector<uint8_t>(100, 0), deadline, /*lossy=*/true);
  s.Push(2, TrafficClass::Messages, std::vector<uint8_t>(100, 0), 0); // reliable: never dropped
  const auto taken = s.Take(deadline + 1);
  ASSERT_TRUE(taken.has_value());
  EXPECT_EQ(taken->stream, 1u) << "the second audio frame, still in time";
  EXPECT_TRUE(taken->lossy);
  const auto dropped = s.DrainDropped();
  EXPECT_EQ(dropped[static_cast<size_t>(TrafficClass::Audio)], 1u);
  EXPECT_EQ(s.DrainDropped()[static_cast<size_t>(TrafficClass::Audio)], 0u) << "drained";
  ASSERT_TRUE(s.Take(10'000).has_value()) << "the reliable one waits as long as it takes";
  EXPECT_EQ(s.Frames(), 0u);
}

TEST(SendSchedulerTest, WithoutCreditOnlyLossyFramesGoAndPeekSaysWhich) {
  SendScheduler s;
  s.Push(1, TrafficClass::Control, std::vector<uint8_t>(10, 0), 0);
  s.Push(2, TrafficClass::LiveVideo, std::vector<uint8_t>(10, 0), 0, /*lossy=*/true);
  const auto head = s.Peek(0, /*credit=*/false);
  ASSERT_TRUE(head.has_value());
  EXPECT_EQ(head->tier, TrafficTier::Shared) << "the control frame needs window: video is what may go";
  const auto with_credit = s.Peek(0, /*credit=*/true);
  ASSERT_TRUE(with_credit.has_value());
  EXPECT_EQ(with_credit->tier, TrafficTier::Immediate);
  auto taken = s.Take(0, /*credit=*/false);
  ASSERT_TRUE(taken.has_value());
  EXPECT_EQ(taken->stream, 2u);
  EXPECT_FALSE(s.Take(0, /*credit=*/false).has_value());
  EXPECT_FALSE(s.Peek(0, /*credit=*/false).has_value());
  EXPECT_TRUE(s.Take(0, /*credit=*/true).has_value());
}

} // namespace
} // namespace pp::amp
