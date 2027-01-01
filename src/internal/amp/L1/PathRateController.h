// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md).
#pragma once

#include "amp/L1/BestEffortFeedback.h"

#include <array>
#include <deque>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace pp::adp {

/** What a path's controller says now (pp-specs traffic-classes TC006). */
struct PathEstimate {
  /** The most the path should take, bytes per second; 0: no limit (no congestion seen, or it cleared). */
  uint64_t bytes_per_s = 0;
  /** Queueing delay over the path's base (ms): one-way from receiver reports, else round trip; -1: not known yet. */
  int64_t queue_delay_ms = -1;
  /** Loss on best-effort packets, smoothed (0–1). */
  double loss = 0;
  /** Tier 3 should stand back now (delay rising: LEDBAT's scavenger). */
  bool leftover_held = false;
  /** Bytes per second the path sent over the last second. */
  uint64_t sent_bytes_per_s = 0;
  /** Bytes per second that arrived, as the receiver's reports show (0: not known): what the path carries. */
  uint64_t delivered_bytes_per_s = 0;
};

/**
 * One path's congestion controller (pp-specs traffic-classes TC006, phase 2): delay-based, loss as a backstop.
 *
 * It reads the queueing delay as the latest delay over the lowest of the last ten seconds — one way, from receiver
 * reports on best-effort packets, or round trip, from reliable acks — up to kMaxQueueDelayMs, and the loss reports
 * show. It acts only when
 * that says the path is congested: until then it sets no limit, and behaviour is as without it. Past kHighDelayMs (or
 * kHighLoss) it limits the path to a share of what arrived (the receive rate reports show: what the bottleneck
 * carries), else of what it sent, and makes no further cut until the queue had time to drain; below kLowDelayMs it
 * grows the limit again, and lets it go once the path sends well under it. Tier 3 stands back from kLeftoverDelayMs. It budgets; it never judges:
 * nothing here says a path failed.
 *
 * Owns its samples and its rate; nothing else. Io-thread affine, like its Connection.
 */
class PathRateController {
public:
  static constexpr int64_t kHighDelayMs = 50;
  static constexpr int64_t kLowDelayMs = 15;
  static constexpr int64_t kLeftoverDelayMs = 10;
  static constexpr double kHighLoss = 0.10;
  /** The floor a limit never goes below: a call's audio and its control. */
  static constexpr uint64_t kMinBytesPerS = 16 * 1024;
  /** Steps are this far apart at least (a decrease, an increase). */
  static constexpr int64_t kStepMs = 100;
  /** The deepest queue it reads: a delay beyond it says the clocks differ, not that the queue is deeper. */
  static constexpr int64_t kMaxQueueDelayMs = 5'000;

  void OnSent(size_t bytes, int64_t now_ms);
  void OnRttSample(int64_t rtt_ms, int64_t now_ms);
  /** A receiver report's samples and losses (BestEffortFeedback::OnReport). */
  void OnReport(const ReportFeedback& feedback, int64_t now_ms);
  /** Take a step if one is due (called with each sample, and by the link's walk). */
  void Update(int64_t now_ms);
  /** Off (PeerLinkConfig::congestion_control false): it still reads the path's delay and loss, but sets no limit. */
  void SetActing(bool acting) {
    acting_ = acting;
    if (!acting_) {
      rate_ = 0;
    }
  }
  PathEstimate Estimate(int64_t now_ms) const;
  /** Whether the path sent anything in the last two seconds. */
  bool Active(int64_t now_ms) const { return last_sent_ms_ >= 0 && now_ms - last_sent_ms_ < 2000; }
  /** How many reported arrivals it holds for the receive rate. */
  size_t DeliveredHeld() const { return delivered_.size(); }

private:
  /** The lowest of a delay over the last ten seconds, in one-second buckets. */
  struct BaseWindow {
    BaseWindow() { seconds.fill(kEmpty); }
    static constexpr int64_t kEmpty = -1'000'000;
    std::array<int64_t, 10> mins{};
    /** Which second each bucket holds (kEmpty: none yet). */
    std::array<int64_t, 10> seconds{};
    bool any = false;
    void Note(int64_t delay, int64_t now_ms);
    std::optional<int64_t> Base(int64_t now_ms) const;
  };
  std::optional<int64_t> QueueDelay(int64_t now_ms) const;
  uint64_t SentPerSecond(int64_t now_ms) const;
  uint64_t DeliveredPerSecond() const;

  BaseWindow owd_base_;
  BaseWindow rtt_base_;
  /** Smoothed one-way delay and round trip (EWMA 1/4), and when each was last fed. */
  std::optional<int64_t> owd_;
  int64_t owd_ms_ = -1;
  std::optional<int64_t> rtt_;
  int64_t rtt_ms_ = -1;
  double loss_ = 0;
  /** Bytes sent per 100 ms bucket over the last second. */
  std::array<uint64_t, 10> sent_{};
  std::array<int64_t, 10> sent_slot_{};
  int64_t last_sent_ms_ = -1;
  uint64_t rate_ = 0;
  bool acting_ = true;
  int64_t last_step_ms_ = -1;
  /** No further cut before this: the queue a cut leaves takes time to drain. */
  int64_t hold_cuts_until_ms_ = -1;
  /** An arrival a report showed: the receiver's ms, its bytes, and when the report came by our clock. */
  struct Delivered {
    uint32_t arrival_ms = 0;
    size_t bytes = 0;
    int64_t reported_ms = 0;
  };
  /** The last second's arrivals, by the receiver's clock and by ours. */
  std::deque<Delivered> delivered_;
  /** When the path last sent well under its limit; a limit idle that long goes. */
  int64_t under_since_ms_ = -1;
};

} // namespace pp::adp
