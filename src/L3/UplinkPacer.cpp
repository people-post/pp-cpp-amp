#include "amp/L3/UplinkPacer.h"

#include <algorithm>
#include <cmath>

namespace pp::amp {

double UplinkPacer::BurstBytes(const uint64_t bytes_per_s) {
  return std::max(static_cast<double>(bytes_per_s) / 10.0, 2.0 * SendScheduler::kQuantumBytes);
}

void UplinkPacer::SetRate(const uint64_t bytes_per_s, const int64_t now_ms) {
  cap_ = bytes_per_s;
  ApplyRate(now_ms);
}

void UplinkPacer::SetEstimate(const uint64_t bytes_per_s, const int64_t now_ms) {
  estimate_ = bytes_per_s;
  ApplyRate(now_ms);
}

void UplinkPacer::ApplyRate(const int64_t now_ms) {
  const uint64_t next = cap_ == 0 ? estimate_ : (estimate_ == 0 ? cap_ : std::min(cap_, estimate_));
  if (next == rate_) {
    return;
  }
  Refill(now_ms);
  if (rate_ == 0) {
    tokens_ = BurstBytes(next); // a limit begins with a full bucket
  }
  rate_ = next;
  refilled_ms_ = now_ms;
  if (rate_ > 0) {
    tokens_ = std::min(tokens_, BurstBytes(rate_));
  }
}

void UplinkPacer::Refill(const int64_t now_ms) {
  if (rate_ == 0) {
    refilled_ms_ = now_ms;
    return;
  }
  if (now_ms > refilled_ms_) {
    tokens_ = std::min(BurstBytes(rate_),
                       tokens_ + static_cast<double>(rate_) * static_cast<double>(now_ms - refilled_ms_) / 1000.0);
    refilled_ms_ = now_ms;
  }
}

bool UplinkPacer::MaySendNow(const int64_t now_ms, const TrafficTier tier) {
  if (leftover_held_ && tier == TrafficTier::Leftover) {
    return false;
  }
  if (rate_ == 0) {
    return true; // only tier 3 is ever held without a rate, and its frames never jump ahead of the waiting ones
  }
  Refill(now_ms);
  return waiters_.empty() && tokens_ > 0;
}

void UplinkPacer::Charge(const size_t bytes) {
  if (rate_ > 0) {
    tokens_ -= static_cast<double>(bytes); // may go below zero by one frame: a frame is never split
  }
}

void UplinkPacer::Wait(PacedSender* sender) {
  if (sender && std::find(waiters_.begin(), waiters_.end(), sender) == waiters_.end()) {
    waiters_.push_back(sender);
  }
}

void UplinkPacer::Forget(PacedSender* sender) {
  const auto it = std::find(waiters_.begin(), waiters_.end(), sender);
  if (it == waiters_.end()) {
    return;
  }
  const auto at = static_cast<size_t>(it - waiters_.begin());
  waiters_.erase(it);
  if (next_ > at) {
    --next_;
  }
  if (next_ >= waiters_.size()) {
    next_ = 0;
  }
}

size_t UplinkPacer::Release(const int64_t now_ms) {
  Refill(now_ms);
  only_leftover_waiting_ = false;
  size_t sent = 0;
  while (!waiters_.empty() && (rate_ == 0 || tokens_ > 0)) {
    // Each waiting link's head; one with nothing that may go (its window full, or drained) stops waiting: it waits
    // again when it has.
    std::vector<PacedSender*> still;
    std::vector<SendScheduler::Head> heads;
    for (size_t k = 0; k < waiters_.size(); ++k) {
      PacedSender* sender = waiters_[(next_ + k) % waiters_.size()]; // round-robin order from the last one served
      if (const auto head = sender->PacedHead(now_ms)) {
        still.push_back(sender);
        heads.push_back(*head);
      }
    }
    waiters_ = std::move(still);
    next_ = 0;
    if (waiters_.empty()) {
      break;
    }
    if (leftover_held_ && std::all_of(heads.begin(), heads.end(),
                                      [](const SendScheduler::Head& h) { return h.tier == TrafficTier::Leftover; })) {
      only_leftover_waiting_ = true; // they stand back while a path's delay rises
      break;
    }
    // The most urgent: the best tier; in tier 1 the earliest due; else the first in round-robin order.
    size_t best = 0;
    for (size_t i = 1; i < heads.size(); ++i) {
      const auto& h = heads[i];
      const auto& b = heads[best];
      if (h.tier < b.tier || (h.tier == b.tier && h.tier == TrafficTier::Immediate && h.due_ms < b.due_ms)) {
        best = i;
      }
    }
    const size_t bytes = waiters_[best]->PacedSend(now_ms);
    if (bytes == 0) {
      waiters_.erase(waiters_.begin() + static_cast<std::ptrdiff_t>(best));
      continue;
    }
    Charge(bytes);
    sent += bytes;
    next_ = (best + 1) % waiters_.size();
  }
  return sent;
}

std::optional<int64_t> UplinkPacer::NextDueMs(const int64_t now_ms) const {
  if (waiters_.empty()) {
    return std::nullopt;
  }
  if (only_leftover_waiting_) {
    return now_ms + kHeldLookAgainMs; // held tier 3: looked at again a step later
  }
  if (rate_ == 0) {
    return now_ms;
  }
  const double tokens = std::min(
      BurstBytes(rate_),
      tokens_ + static_cast<double>(rate_) * static_cast<double>(std::max<int64_t>(0, now_ms - refilled_ms_)) / 1000.0);
  if (tokens > 0) {
    return now_ms;
  }
  const auto wait = static_cast<int64_t>(std::ceil((-tokens + 1.0) * 1000.0 / static_cast<double>(rate_)));
  return now_ms + std::max<int64_t>(1, wait);
}

} // namespace pp::amp
