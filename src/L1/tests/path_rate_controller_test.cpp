#include "amp/L1/PathRateController.h"

#include <gtest/gtest.h>

#include <algorithm>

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

// By our clock, a report's samples are held for a second and no longer.
TEST(PathRateControllerTest, AReportsSamplesAreHeldASecondByOurClock) {
  PathRateController c;
  const auto report = [&](const uint32_t seq, const int64_t now) {
    ReportFeedback f;
    f.samples.push_back(DelaySample{seq, now, 5'000'000, 1000}); // the receiver's clock stands still
    c.OnReport(f, now);
  };
  report(1, 0);
  report(2, 1'000);
  EXPECT_EQ(c.DeliveredHeld(), 2u) << "a second on";
  report(3, 1'001);
  EXPECT_EQ(c.DeliveredHeld(), 2u) << "past a second: the first goes";
}

// A report's arrival times are the receiver's word: ones that stand still or go back do not keep every sample.
TEST(PathRateControllerTest, ArrivalTimesThatStandStillOrGoBackDoNotPileUp) {
  for (const int64_t step : {int64_t{0}, int64_t{-1}}) {
    PathRateController c;
    uint32_t seq = 1;
    int64_t now = 0;
    for (; now < 20'000; now += 100) {
      c.OnSent(10'000, now);
      ReportFeedback f;
      for (int i = 0; i < 10; ++i, ++seq) {
        f.samples.push_back(DelaySample{seq, now, static_cast<uint32_t>(5'000'000 + step * seq), 1000});
      }
      c.OnReport(f, now);
    }
    EXPECT_LE(c.DeliveredHeld(), 120u) << "step " << step << ": at most about a second of reports by our clock";
  }
}

// A queue delay from arrival times far off (the receiver's clock is its own) is read as deep, not as months: a cut
// it makes holds the next one back for seconds at most.
TEST(PathRateControllerTest, AnArrivalTimeFarOffHoldsCutsBackForSecondsAtMost) {
  PathRateController c;
  uint32_t seq = 1;
  int64_t now = Drive(c, 0, 2'000, 400'000, [](int64_t) { return 20; }, seq); // the base: 20 ms
  ReportFeedback far;
  far.samples.push_back(DelaySample{seq++, now, static_cast<uint32_t>(now + 7'000'000 + 2'000'000'000), 1000});
  c.OnSent(40'000, now);
  c.OnReport(far, now);
  const PathEstimate after = c.Estimate(now);
  ASSERT_GT(after.bytes_per_s, 0u) << "cut";
  EXPECT_LE(after.queue_delay_ms, PathRateController::kMaxQueueDelayMs);
  // The path runs clear past that hold and sends well under the limit: the limit goes. Then a real queue (120 ms
  // over the base) is cut again.
  now = Drive(c, now + 100, 12'000, 20'000, [](int64_t) { return 20; }, seq);
  ASSERT_EQ(c.Estimate(now).bytes_per_s, 0u);
  now = Drive(c, now, 300, 400'000, [](int64_t) { return 140; }, seq);
  EXPECT_GT(c.Estimate(now).bytes_per_s, 0u) << "cut again";
}

// One report that shows more than a second of arrivals: the receive rate is the last second's, by the receiver's clock.
TEST(PathRateControllerTest, TheReceiveRateIsTheLastSecondsByTheReceiversClock) {
  PathRateController c;
  ReportFeedback f;
  uint32_t seq = 1;
  for (int64_t t = 0; t < 3'000; t += 10, ++seq) {
    const size_t bytes = t < 2'000 ? 100 : 1000; // 10 kB/s, then 100 kB/s in the last second
    f.samples.push_back(DelaySample{seq, t, static_cast<uint32_t>(t + 20), bytes});
  }
  c.OnSent(1000, 3'000);
  c.OnReport(f, 3'000);
  EXPECT_NEAR(static_cast<double>(c.Estimate(3'000).delivered_bytes_per_s), 100'000.0, 5'000.0);
}

// The deepest queue reads as itself; one more reads as the deepest.
TEST(PathRateControllerTest, TheDeepestQueueReadsAsItselfAndOneMoreAsTheDeepest) {
  for (const int64_t queue : {PathRateController::kMaxQueueDelayMs - 1, PathRateController::kMaxQueueDelayMs,
                              PathRateController::kMaxQueueDelayMs + 1}) {
    PathRateController c;
    const auto report = [&](const uint32_t seq, const int64_t sent, const int64_t owd) {
      ReportFeedback f;
      f.samples.push_back(DelaySample{seq, sent, static_cast<uint32_t>(sent + owd + 7'000'000), 1000});
      c.OnReport(f, sent);
    };
    report(1, 0, 40);              // the base
    report(2, 50, 40 + 4 * queue); // the smoothed delay moves a quarter of the way: 40 + queue
    EXPECT_EQ(c.Estimate(50).queue_delay_ms, std::min(queue, PathRateController::kMaxQueueDelayMs)) << queue;
  }
}

// A round trip far above its base (an ack held back long) reads as the deepest queue, no deeper.
TEST(PathRateControllerTest, ARoundTripFarAboveItsBaseReadsAsTheDeepestQueue) {
  PathRateController c;
  int64_t now = 0;
  for (; now < 2'000; now += 50) {
    c.OnRttSample(40, now);
  }
  c.OnRttSample(4'000'000, now);
  EXPECT_EQ(c.Estimate(now).queue_delay_ms, PathRateController::kMaxQueueDelayMs);
}

// Delay samples far apart: the smoothed delay may lag below the lowest recent one; the queue then reads as none.
TEST(PathRateControllerTest, AQueueNeverReadsBelowNone) {
  PathRateController c;
  ReportFeedback low;
  low.samples.push_back(DelaySample{1, 0, 7'000'010, 1000});
  c.OnReport(low, 0);
  ReportFeedback high;
  high.samples.push_back(DelaySample{2, 11'000, 7'011'100, 1000});
  c.OnReport(high, 11'000);
  EXPECT_EQ(c.Estimate(11'000).queue_delay_ms, 0);
}

} // namespace
} // namespace pp::adp
