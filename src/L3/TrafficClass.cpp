#include "amp/L3/TrafficClass.h"

namespace pp::amp {

TrafficAttributes TrafficPreset(const TrafficClass cls) {
  TrafficAttributes a;
  switch (cls) {
    case TrafficClass::Control:
      // First, but capped: a busy DHT or a burst of signalling cannot hold a call's audio back for long.
      a.tier = TrafficTier::Immediate;
      a.deadline_ms = 0;
      a.rate_cap_bytes_per_s = 256 * 1024;
      break;
    case TrafficClass::Audio:
      a.tier = TrafficTier::Immediate;
      a.deadline_ms = 150;
      a.rate_cap_bytes_per_s = 64 * 1024;
      break;
    case TrafficClass::Interactive:
      a.tier = TrafficTier::Immediate;
      a.deadline_ms = 500;
      a.rate_cap_bytes_per_s = 64 * 1024;
      break;
    case TrafficClass::LiveVideo:
      a.tier = TrafficTier::Shared;
      a.deadline_ms = 100;
      a.weight = 4;
      break;
    case TrafficClass::Messages:
    case TrafficClass::ForegroundTransfer:
    case TrafficClass::Forwarded:
      a.tier = TrafficTier::Shared;
      a.weight = 2;
      break;
    case TrafficClass::Background:
      a.tier = TrafficTier::Leftover;
      break;
  }
  return a;
}

TrafficClass DefaultTrafficClass(const ChannelClass cls) {
  switch (cls) {
    case ChannelClass::Control:
    case ChannelClass::RealtimeControl:
      return TrafficClass::Control;
    case ChannelClass::Transactional:
      return TrafficClass::Messages;
    case ChannelClass::Bulk:
      return TrafficClass::ForegroundTransfer;
    case ChannelClass::Realtime:
      return TrafficClass::LiveVideo;
  }
  return TrafficClass::Messages;
}

const char* TrafficClassName(const TrafficClass cls) {
  switch (cls) {
    case TrafficClass::Control:
      return "control";
    case TrafficClass::Audio:
      return "audio";
    case TrafficClass::Interactive:
      return "interactive";
    case TrafficClass::LiveVideo:
      return "live_video";
    case TrafficClass::Messages:
      return "messages";
    case TrafficClass::ForegroundTransfer:
      return "foreground_transfer";
    case TrafficClass::Background:
      return "background";
    case TrafficClass::Forwarded:
      return "forwarded";
  }
  return "unknown";
}

TrafficBudget TrafficBudgetFor(const TrafficClass cls, const TrafficStats& stats, const int64_t now_ms) {
  TrafficBudget budget;
  if (TrafficPreset(cls).tier != TrafficTier::Leftover) {
    return budget;
  }
  for (const TrafficClass busy : {TrafficClass::Audio, TrafficClass::Interactive}) {
    const int64_t last = stats.Of(busy).last_sent_ms;
    if (last >= 0 && now_ms - last < kTierOneActiveWindowMs) {
      budget.paused = true;
    }
  }
  return budget;
}

int64_t TrafficClassStats::DelayQuantileMs(const double q) const {
  uint64_t total = 0;
  for (const uint64_t n : delay_buckets) {
    total += n;
  }
  if (total == 0) {
    return -1;
  }
  const double clamped = q < 0 ? 0 : (q > 1 ? 1 : q);
  // The rank of the sample at q, 1-based: the smallest bucket whose running count reaches it.
  auto rank = static_cast<uint64_t>(clamped * static_cast<double>(total));
  if (rank == 0) {
    rank = 1;
  }
  uint64_t seen = 0;
  for (size_t i = 0; i < delay_buckets.size(); ++i) {
    seen += delay_buckets[i];
    if (seen >= rank) {
      return i < kTrafficDelayBucketsMs.size() ? kTrafficDelayBucketsMs[i] : kTrafficDelayBucketsMs.back() + 1;
    }
  }
  return kTrafficDelayBucketsMs.back() + 1;
}

} // namespace pp::amp
