#include "amp/L1/PathRateController.h"

#include <gtest/gtest.h>

// A path's congestion controller (pp-specs traffic-classes TC006): delay-based, loss as a backstop; it acts only on
// congestion, and lets its limit go once the path is clear and sends well under it.

namespace pp::adp {
namespace {

/** `n` best-effort packets sent `interval` ms apart from `from_ms`, each arriving `owd(i)` ms later, one report. */
template <typename Owd>
ReportFeedback Report(const uint32_t first_seq, const int n, const int64_t from_ms, const int64_t interval, Owd owd) {
  ReportFeedback f;
  for (int i = 0; i < n; ++i) {
    const int64_t sent = from_ms + i * interval;
    f.samples.push_back(DelaySample{first_seq + static_cast<uint32_t>(i), sent,
                                    static_cast<uint32_t>(sent + owd(i) + 7'000'000), 1000});
  }
  return f;
}

/** Feed `ms` of traffic at `bytes_per_s` with one-way delay `owd(t)`, a report every 100 ms; returns the time after. */
template <typename Owd>
int64_t Drive(PathRateController& c, int64_t now, const int64_t ms, const uint64_t bytes_per_s, Owd owd,
              uint32_t& seq) {
  const int64_t end = now + ms;
  for (; now < end; now += 100) {
    c.OnSent(bytes_per_s / 10, now);
    const int64_t at = now;
    c.OnReport(Report(seq, 10, now, 10, [&](int) { return owd(at); }), now);
    seq += 10;
  }
  return now;
}

TEST(PathRateControllerTest, NothingSeenNoLimit) {
  PathRateController c;
  const PathEstimate e = c.Estimate(0);
  EXPECT_EQ(e.bytes_per_s, 0u);
  EXPECT_EQ(e.queue_delay_ms, -1);
  EXPECT_FALSE(e.leftover_held);
  EXPECT_FALSE(c.Active(0));
}

TEST(PathRateControllerTest, AClearPathIsNeverLimited) {
  PathRateController c;
  uint32_t seq = 1;
  const int64_t now = Drive(c, 0, 5'000, 500'000, [](int64_t) { return 20; }, seq);
  const PathEstimate e = c.Estimate(now);
  EXPECT_EQ(e.bytes_per_s, 0u);
  EXPECT_LE(e.queue_delay_ms, 1);
  EXPECT_FALSE(e.leftover_held);
  EXPECT_GT(e.sent_bytes_per_s, 400'000u);
  EXPECT_TRUE(c.Active(now));
}

TEST(PathRateControllerTest, RisingDelayLimitsThenAClearPathGrowsAndLetsGo) {
  PathRateController c;
  uint32_t seq = 1;
  int64_t now = Drive(c, 0, 2'000, 400'000, [](int64_t) { return 20; }, seq); // the base: 20 ms
  // A queue builds: 120 ms over the base.
  now = Drive(c, now, 300, 400'000, [](int64_t) { return 140; }, seq);
  PathEstimate e = c.Estimate(now);
  EXPECT_GT(e.queue_delay_ms, PathRateController::kHighDelayMs);
  ASSERT_GT(e.bytes_per_s, 0u) << "congested: a limit";
  EXPECT_LT(e.bytes_per_s, 400'000u);
  EXPECT_TRUE(e.leftover_held) << "tier 3 stands back";
  const uint64_t limited = e.bytes_per_s;
  // The queue drains: the limit grows again.
  now = Drive(c, now, 1'000, limited, [](int64_t) { return 20; }, seq);
  e = c.Estimate(now);
  EXPECT_GT(e.bytes_per_s, limited);
  EXPECT_FALSE(e.leftover_held);
  // The path then sends far under its limit, clear: the limit goes.
  now = Drive(c, now, 3'000, 10'000, [](int64_t) { return 20; }, seq);
  EXPECT_EQ(c.Estimate(now).bytes_per_s, 0u);
}

TEST(PathRateControllerTest, LossAloneLimitsToAShareOfWhatArrives) {
  PathRateController c;
  int64_t now = 0;
  uint32_t seq = 1;
  for (int i = 0; i < 30; ++i, now += 100) {
    c.OnSent(10'000, now);
    ReportFeedback f = Report(seq, 5, now, 20, [](int) { return 20; }); // 5 kB arrive per 100 ms: 50 kB/s
    f.lost = 5;                                                         // and as much lost
    seq += 10;
    c.OnReport(f, now);
  }
  const PathEstimate e = c.Estimate(now);
  EXPECT_GT(e.loss, PathRateController::kHighLoss);
  EXPECT_NEAR(static_cast<double>(e.delivered_bytes_per_s), 50'000.0, 5'000.0);
  EXPECT_NEAR(static_cast<double>(e.bytes_per_s), 0.85 * static_cast<double>(e.delivered_bytes_per_s), 2'000.0);
}

TEST(PathRateControllerTest, TheFloorHolds) {
  PathRateController c;
  int64_t now = 0;
  uint32_t seq = 1;
  for (int i = 0; i < 30; ++i, now += 100) {
    c.OnSent(100, now);
    ReportFeedback f;
    f.samples.push_back(DelaySample{seq++, now, static_cast<uint32_t>(now + 20), 50});
    f.lost = 3;
    c.OnReport(f, now);
  }
  EXPECT_EQ(c.Estimate(now).bytes_per_s, PathRateController::kMinBytesPerS) << "a call's audio and control";
}

TEST(PathRateControllerTest, RoundTripsServeWhenNoReportsCome) {
  PathRateController c;
  int64_t now = 0;
  for (; now < 2'000; now += 50) {
    c.OnSent(20'000, now);
    c.OnRttSample(40, now);
  }
  for (const int64_t end = now + 1'000; now < end; now += 50) {
    c.OnSent(20'000, now);
    c.OnRttSample(200, now); // a queue on the round trip
  }
  const PathEstimate e = c.Estimate(now);
  EXPECT_GT(e.queue_delay_ms, PathRateController::kHighDelayMs);
  EXPECT_GT(e.bytes_per_s, 0u);
}

TEST(PathRateControllerTest, TheBaseIsTheLowestOfTheLastTenSeconds) {
  PathRateController c;
  uint32_t seq = 1;
  int64_t now = Drive(c, 0, 1'000, 100'000, [](int64_t) { return 10; }, seq);
  // The route changed: 30 ms more, for good. Within ten seconds it reads as queue; after, as the new base.
  now = Drive(c, now, 1'000, 100'000, [](int64_t) { return 40; }, seq);
  EXPECT_GE(c.Estimate(now).queue_delay_ms, 25);
  now = Drive(c, now, 11'000, 100'000, [](int64_t) { return 40; }, seq);
  EXPECT_LE(c.Estimate(now).queue_delay_ms, 1);
}

TEST(PathRateControllerTest, StepsAreSpacedOut) {
  PathRateController c;
  uint32_t seq = 1;
  int64_t now = Drive(c, 0, 2'000, 400'000, [](int64_t) { return 20; }, seq);
  now = Drive(c, now, 200, 400'000, [](int64_t) { return 200; }, seq);
  const int64_t last_step = now - 100; // Drive's last report (and step) was a step before the time it returns
  const uint64_t first = c.Estimate(last_step).bytes_per_s;
  ASSERT_GT(first, 0u);
  c.Update(last_step + 10); // within a step of the last
  EXPECT_EQ(c.Estimate(last_step + 10).bytes_per_s, first);
}

} // namespace
} // namespace pp::adp
