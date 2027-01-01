#include "amp/L1/PathRateController.h"

#include <algorithm>

namespace pp::adp {

namespace {

/** A limit the path has sent at under a quarter of, this long, goes (the path is not the bottleneck now). */
constexpr int64_t kReleaseAfterMs = 2000;

int64_t Ewma(const std::optional<int64_t> old, const int64_t sample) {
  return old ? *old + (sample - *old) / 4 : sample;
}

} // namespace

void PathRateController::BaseWindow::Note(const int64_t delay, const int64_t now_ms) {
  const int64_t second = now_ms / 1000;
  const size_t i = static_cast<size_t>(second % static_cast<int64_t>(mins.size()));
  if (!any || seconds[i] != second) {
    seconds[i] = second;
    mins[i] = delay;
  } else {
    mins[i] = std::min(mins[i], delay);
  }
  any = true;
}

std::optional<int64_t> PathRateController::BaseWindow::Base(const int64_t now_ms) const {
  if (!any) {
    return std::nullopt;
  }
  const int64_t second = now_ms / 1000;
  std::optional<int64_t> base;
  for (size_t i = 0; i < mins.size(); ++i) {
    if (seconds[i] != kEmpty && second - seconds[i] < static_cast<int64_t>(mins.size()) && seconds[i] <= second) {
      base = base ? std::min(*base, mins[i]) : mins[i];
    }
  }
  return base;
}

void PathRateController::OnSent(const size_t bytes, const int64_t now_ms) {
  const int64_t slot = now_ms / 100;
  const size_t i = static_cast<size_t>(slot % static_cast<int64_t>(sent_.size()));
  if (sent_slot_[i] != slot) {
    sent_slot_[i] = slot;
    sent_[i] = 0;
  }
  sent_[i] += bytes;
  last_sent_ms_ = now_ms;
}

uint64_t PathRateController::DeliveredPerSecond() const {
  if (delivered_.size() < 2) {
    return 0;
  }
  const auto span = static_cast<int32_t>(delivered_.back().arrival_ms - delivered_.front().arrival_ms);
  if (span < 100) {
    return 0; // too short to say
  }
  uint64_t bytes = 0;
  for (size_t i = 1; i < delivered_.size(); ++i) { // the first marks the start
    bytes += delivered_[i].bytes;
  }
  return bytes * 1000 / static_cast<uint64_t>(span);
}

uint64_t PathRateController::SentPerSecond(const int64_t now_ms) const {
  const int64_t slot = now_ms / 100;
  uint64_t total = 0;
  for (size_t i = 0; i < sent_.size(); ++i) {
    if (slot - sent_slot_[i] < static_cast<int64_t>(sent_.size()) && sent_slot_[i] <= slot) {
      total += sent_[i];
    }
  }
  return total; // ten 100 ms buckets: a second's bytes
}

void PathRateController::OnRttSample(const int64_t rtt_ms, const int64_t now_ms) {
  const int64_t sample = std::max<int64_t>(0, rtt_ms);
  rtt_base_.Note(sample, now_ms);
  rtt_ = Ewma(rtt_, sample);
  rtt_ms_ = now_ms;
  Update(now_ms);
}

void PathRateController::OnReport(const ReportFeedback& feedback, const int64_t now_ms) {
  for (const DelaySample& s : feedback.samples) {
    delivered_.push_back(Delivered{s.arrival_ms, s.bytes, now_ms});
    // The two clocks' offset is in every sample alike: only differences against the base count. The receiver's clock
    // is ms mod 2^32; so is the difference, read back as signed.
    const auto owd = static_cast<int64_t>(static_cast<int32_t>(s.arrival_ms - static_cast<uint32_t>(s.sent_ms)));
    owd_base_.Note(owd, now_ms);
    owd_ = Ewma(owd_, owd);
    owd_ms_ = now_ms;
  }
  // The last second by the receiver's clock (its arrivals come in order within reports), and by ours: arrival times
  // that stand still or go back keep no more than a second of reports.
  while (delivered_.size() > 1 &&
         (static_cast<int32_t>(delivered_.back().arrival_ms - delivered_.front().arrival_ms) > 1000 ||
          now_ms - delivered_.front().reported_ms > 1000)) {
    delivered_.pop_front();
  }
  const double total = static_cast<double>(feedback.samples.size() + feedback.lost);
  if (total > 0) {
    loss_ += (static_cast<double>(feedback.lost) / total - loss_) / 4;
  }
  Update(now_ms);
}

std::optional<int64_t> PathRateController::QueueDelay(const int64_t now_ms) const {
  // One way when reports are coming (fresher, and only this direction's queue); else the round trip.
  if (owd_ && now_ms - owd_ms_ < 1000) {
    if (const auto base = owd_base_.Base(now_ms)) {
      return std::clamp<int64_t>(*owd_ - *base, 0, kMaxQueueDelayMs);
    }
  }
  if (rtt_ && now_ms - rtt_ms_ < 1000) {
    if (const auto base = rtt_base_.Base(now_ms)) {
      return std::clamp<int64_t>(*rtt_ - *base, 0, kMaxQueueDelayMs);
    }
  }
  return std::nullopt;
}

void PathRateController::Update(const int64_t now_ms) {
  if (!acting_ || (last_step_ms_ >= 0 && now_ms - last_step_ms_ < kStepMs)) {
    return;
  }
  const auto queue = QueueDelay(now_ms);
  const uint64_t sent = SentPerSecond(now_ms);
  const bool congested = (queue && *queue > kHighDelayMs) || loss_ > kHighLoss;
  if (congested) {
    if (now_ms < hold_cuts_until_ms_) {
      return; // the last cut's queue is still draining
    }
    // A share of what arrived (what the bottleneck carries), else of what it sent; never below the floor.
    const uint64_t delivered = DeliveredPerSecond();
    const uint64_t from = delivered > 0 ? delivered : (rate_ == 0 ? sent : std::min(rate_, sent));
    rate_ = std::max<uint64_t>(kMinBytesPerS, static_cast<uint64_t>(static_cast<double>(from) * 0.85));
    under_since_ms_ = -1;
    last_step_ms_ = now_ms;
    // The queue drains at the bottleneck's rate less ours: give it about as long as it is deep, and a step.
    hold_cuts_until_ms_ = now_ms + std::max<int64_t>(kStepMs, queue.value_or(0) * 2) + kStepMs;
    return;
  }
  if (rate_ == 0) {
    return; // no limit: nothing to do while the path is fine
  }
  if (queue && *queue < kLowDelayMs) {
    rate_ = static_cast<uint64_t>(static_cast<double>(rate_) * 1.05) + 1;
    last_step_ms_ = now_ms;
  }
  // A path sending well under its limit is not held by it: once that lasts, the limit goes.
  if (sent * 4 < rate_) {
    if (under_since_ms_ < 0) {
      under_since_ms_ = now_ms;
    } else if (now_ms - under_since_ms_ >= kReleaseAfterMs && (!queue || *queue < kLowDelayMs)) {
      rate_ = 0;
      under_since_ms_ = -1;
    }
  } else {
    under_since_ms_ = -1;
  }
}

PathEstimate PathRateController::Estimate(const int64_t now_ms) const {
  PathEstimate e;
  e.bytes_per_s = rate_;
  const auto queue = QueueDelay(now_ms);
  e.queue_delay_ms = queue.value_or(-1);
  e.loss = loss_;
  e.leftover_held = (queue && *queue > kLeftoverDelayMs) || loss_ > kHighLoss / 2;
  e.sent_bytes_per_s = SentPerSecond(now_ms);
  e.delivered_bytes_per_s = DeliveredPerSecond();
  return e;
}

} // namespace pp::adp
