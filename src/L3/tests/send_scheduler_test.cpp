#include "amp/L3/SendScheduler.h"
#include "amp/L3/TrafficClass.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <vector>

namespace pp::amp {
namespace {

std::vector<uint8_t> Frame(const size_t bytes, const uint8_t tag = 0) {
  return std::vector<uint8_t>(bytes, tag);
}

std::vector<uint32_t> TakeAll(SendScheduler& s, const int64_t now_ms) {
  std::vector<uint32_t> order;
  while (auto taken = s.Take(now_ms)) {
    order.push_back(taken->stream);
  }
  return order;
}

TEST(TrafficClassTest, PresetsPutEachClassInItsTier) {
  EXPECT_EQ(TrafficPreset(TrafficClass::Control).tier, TrafficTier::Immediate);
  EXPECT_EQ(TrafficPreset(TrafficClass::Audio).tier, TrafficTier::Immediate);
  EXPECT_EQ(TrafficPreset(TrafficClass::Interactive).tier, TrafficTier::Immediate);
  EXPECT_EQ(TrafficPreset(TrafficClass::LiveVideo).tier, TrafficTier::Shared);
  EXPECT_EQ(TrafficPreset(TrafficClass::Messages).tier, TrafficTier::Shared);
  EXPECT_EQ(TrafficPreset(TrafficClass::ForegroundTransfer).tier, TrafficTier::Shared);
  EXPECT_EQ(TrafficPreset(TrafficClass::Background).tier, TrafficTier::Leftover);
  EXPECT_GT(TrafficPreset(TrafficClass::LiveVideo).weight, TrafficPreset(TrafficClass::Messages).weight);
  EXPECT_LT(TrafficPreset(TrafficClass::Control).deadline_ms, TrafficPreset(TrafficClass::Audio).deadline_ms);
}

TEST(TrafficClassTest, ChannelClassesMapToDefaults) {
  EXPECT_EQ(DefaultTrafficClass(ChannelClass::Control), TrafficClass::Control);
  EXPECT_EQ(DefaultTrafficClass(ChannelClass::RealtimeControl), TrafficClass::Control);
  EXPECT_EQ(DefaultTrafficClass(ChannelClass::Transactional), TrafficClass::Messages);
  EXPECT_EQ(DefaultTrafficClass(ChannelClass::Bulk), TrafficClass::ForegroundTransfer);
  EXPECT_EQ(DefaultTrafficClass(ChannelClass::Realtime), TrafficClass::LiveVideo);
}

TEST(TrafficClassTest, DelayQuantileReadsTheHistogram) {
  TrafficClassStats stats;
  EXPECT_EQ(stats.DelayQuantileMs(0.5), -1);
  stats.delay_buckets[0] = 90; // 0 ms
  stats.delay_buckets[6] = 10; // ≤ 50 ms
  EXPECT_EQ(stats.DelayQuantileMs(0.5), 0);
  EXPECT_EQ(stats.DelayQuantileMs(0.95), 50);
  stats.delay_buckets[kTrafficDelayBucketCount - 1] = 1000; // past the last bound
  EXPECT_EQ(stats.DelayQuantileMs(0.95), kTrafficDelayBucketsMs.back() + 1);
}

TEST(TrafficClassTest, BackgroundTransfersPauseWhileTierOneIsActive) {
  TrafficStats stats;
  EXPECT_FALSE(TrafficBudgetFor(TrafficClass::Background, stats, 10'000).paused) << "nothing sent yet";
  stats.classes[static_cast<size_t>(TrafficClass::Audio)].last_sent_ms = 9'000;
  EXPECT_TRUE(TrafficBudgetFor(TrafficClass::Background, stats, 10'000).paused) << "a call's audio a second ago";
  EXPECT_FALSE(TrafficBudgetFor(TrafficClass::ForegroundTransfer, stats, 10'000).paused) << "tier 2 shares";
  EXPECT_FALSE(TrafficBudgetFor(TrafficClass::Background, stats, 9'000 + kTierOneActiveWindowMs).paused)
      << "the call went quiet";
  stats.classes[static_cast<size_t>(TrafficClass::Control)].last_sent_ms = 20'000;
  EXPECT_FALSE(TrafficBudgetFor(TrafficClass::Background, stats, 20'000).paused) << "control alone is no live session";
  stats.classes[static_cast<size_t>(TrafficClass::Interactive)].last_sent_ms = 20'000;
  EXPECT_TRUE(TrafficBudgetFor(TrafficClass::Background, stats, 20'500).paused);
  EXPECT_EQ(TrafficBudgetFor(TrafficClass::Background, stats, 20'500).bytes_per_s, 0u);
}

// The device's policy (pp-specs traffic-classes TC013): a held class waits, whatever else may go; let go, it goes.
TEST(SendSchedulerTest, AHeldClassWaitsUntilThePolicyLetsItGo) {
  SendScheduler s;
  s.Push(1, TrafficClass::Background, Frame(100), 0);
  s.Push(2, TrafficClass::Messages, Frame(100), 0);
  s.SetPolicy(TrafficPolicy{}.Hold(TrafficClass::Background));
  EXPECT_EQ(TakeAll(s, 0), std::vector<uint32_t>{2}) << "only what the policy lets go";
  EXPECT_FALSE(s.Peek(0).has_value()) << "the held frame is no head to choose";
  EXPECT_EQ(s.Frames(), 1u) << "kept, in its stream";
  s.SetPolicy(TrafficPolicy{});
  EXPECT_EQ(TakeAll(s, 0), std::vector<uint32_t>{1});
}

TEST(SendSchedulerTest, TiersGoInOrder) {
  SendScheduler s;
  s.Push(3, TrafficClass::Background, Frame(100), 0);
  s.Push(2, TrafficClass::Messages, Frame(100), 0);
  s.Push(1, TrafficClass::Control, Frame(100), 0);
  EXPECT_EQ(TakeAll(s, 0), (std::vector<uint32_t>{1, 2, 3}));
  EXPECT_EQ(s.Frames(), 0u);
  EXPECT_EQ(s.Bytes(), 0u);
}

TEST(SendSchedulerTest, TierOneIsEarliestDeadlineFirst) {
  SendScheduler s;
  // Audio queued at 0 is due at 150; control queued at 100 is due at 100; interactive queued at 0 at 500.
  s.Push(7, TrafficClass::Interactive, Frame(50), 0);
  s.Push(5, TrafficClass::Audio, Frame(50), 0);
  s.Push(6, TrafficClass::Control, Frame(50), 100);
  EXPECT_EQ(TakeAll(s, 100), (std::vector<uint32_t>{6, 5, 7}));
}

TEST(SendSchedulerTest, AStreamKeepsItsOrder) {
  SendScheduler s;
  for (uint8_t i = 0; i < 5; ++i) {
    s.Push(1, TrafficClass::Messages, Frame(10, i), 0);
  }
  for (uint8_t i = 0; i < 5; ++i) {
    auto taken = s.Take(0);
    ASSERT_TRUE(taken.has_value());
    EXPECT_EQ(taken->wire.front(), i);
  }
}

TEST(SendSchedulerTest, TierTwoSharesByWeight) {
  SendScheduler s;
  for (int i = 0; i < 400; ++i) {
    s.Push(1, TrafficClass::LiveVideo, Frame(1000), 0); // weight 4
    s.Push(2, TrafficClass::Messages, Frame(1000), 0);  // weight 2
  }
  std::map<uint32_t, size_t> taken;
  for (int i = 0; i < 300; ++i) {
    auto t = s.Take(0);
    ASSERT_TRUE(t.has_value());
    ++taken[t->stream];
  }
  // 2:1 by weight, within a frame or two of a round.
  EXPECT_NEAR(static_cast<double>(taken[1]) / static_cast<double>(taken[2]), 2.0, 0.1);
}

TEST(SendSchedulerTest, EqualStreamsShareFairly) {
  SendScheduler s;
  for (int i = 0; i < 50; ++i) {
    s.Push(1, TrafficClass::ForegroundTransfer, Frame(1200), 0);
    s.Push(2, TrafficClass::ForegroundTransfer, Frame(1200), 0);
  }
  std::map<uint32_t, size_t> taken;
  for (int i = 0; i < 40; ++i) {
    ++taken[s.Take(0)->stream];
  }
  EXPECT_NEAR(static_cast<double>(taken[1]), static_cast<double>(taken[2]), 3.0);
}

TEST(SendSchedulerTest, TierThreeWaitsForTierTwo) {
  SendScheduler s;
  s.Push(9, TrafficClass::Background, Frame(10), 0);
  s.Push(2, TrafficClass::Messages, Frame(10), 0);
  s.Push(2, TrafficClass::Messages, Frame(10), 0);
  EXPECT_EQ(TakeAll(s, 0), (std::vector<uint32_t>{2, 2, 9}));
}

TEST(SendSchedulerTest, AStreamOverItsCapYieldsToOthers) {
  SendScheduler s;
  ASSERT_GT(TrafficPreset(TrafficClass::Audio).rate_cap_bytes_per_s, 0u);
  // More than one burst's worth of tier 1 at once, and a tier-2 frame behind it.
  for (int i = 0; i < 20; ++i) {
    s.Push(1, TrafficClass::Audio, Frame(1000), 0);
  }
  s.Push(2, TrafficClass::Messages, Frame(1000), 0);
  const std::vector<uint32_t> order = TakeAll(s, 0);
  ASSERT_EQ(order.size(), 21u) << "work-conserving: nothing is left waiting while the link could take it";
  // The burst goes first; past its cap, audio yields to tier 2, then has the link to itself again.
  const auto messages = std::find(order.begin(), order.end(), 2u);
  ASSERT_NE(messages, order.end());
  const auto burst = static_cast<size_t>(messages - order.begin());
  EXPECT_GT(burst, 0u);
  EXPECT_LT(burst, 20u);
  for (size_t i = 0; i < order.size(); ++i) {
    if (i != burst) {
      EXPECT_EQ(order[i], 1u) << i;
    }
  }
}

TEST(SendSchedulerTest, ChargeCountsDirectSendsAgainstTheCap) {
  SendScheduler s;
  s.Charge(1, TrafficClass::Messages, 1'000'000, 0);
  EXPECT_EQ(s.Streams(), 0u) << "an uncapped stream sent at once leaves nothing to remember";
  // Audio sent straight to the link past its burst: its next queued frame yields to tier 2's.
  s.Charge(1, TrafficClass::Audio, 100'000, 0);
  s.Push(1, TrafficClass::Audio, Frame(100), 0);
  s.Push(2, TrafficClass::Messages, Frame(100), 0);
  EXPECT_EQ(TakeAll(s, 0), (std::vector<uint32_t>{2, 1}));
  // Once its bucket refilled, it is first again.
  s.Push(2, TrafficClass::Messages, Frame(100), 10'000);
  s.Push(1, TrafficClass::Audio, Frame(100), 10'000);
  EXPECT_EQ(TakeAll(s, 10'000), (std::vector<uint32_t>{1, 2}));
}

TEST(SendSchedulerTest, SetClassMovesAWaitingStream) {
  SendScheduler s;
  s.Push(1, TrafficClass::Background, Frame(10), 0);
  s.Push(1, TrafficClass::Background, Frame(10), 0);
  s.Push(2, TrafficClass::Messages, Frame(10), 0);
  s.SetClass(1, TrafficClass::Control); // raised: its file was opened
  EXPECT_EQ(TakeAll(s, 0), (std::vector<uint32_t>{1, 1, 2}));
}

TEST(SendSchedulerTest, ForgetDropsAStreamsFrames) {
  SendScheduler s;
  s.Push(1, TrafficClass::Messages, Frame(10), 0);
  s.Push(1, TrafficClass::Messages, Frame(10), 0);
  s.Push(2, TrafficClass::Messages, Frame(30), 0);
  EXPECT_EQ(s.Forget(1), 2u);
  EXPECT_EQ(s.Frames(), 1u);
  EXPECT_EQ(s.Bytes(), 30u);
  EXPECT_FALSE(s.Waiting(1));
  EXPECT_EQ(TakeAll(s, 0), (std::vector<uint32_t>{2}));
}

TEST(SendSchedulerTest, SweepForgetsIdleStreamsOnceTheirBucketIsFull) {
  SendScheduler s;
  s.Charge(1, TrafficClass::Audio, 5000, 0);
  s.Sweep(0);
  EXPECT_EQ(s.Streams(), 1u) << "its bucket still owes";
  s.Sweep(10'000);
  EXPECT_EQ(s.Streams(), 0u);
}

} // namespace
} // namespace pp::amp
