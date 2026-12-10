#include "amp/L3/TrafficCounters.h"

namespace pp::amp {

namespace {

size_t DelayBucket(const int64_t delay_ms) {
  for (size_t i = 0; i < kTrafficDelayBucketsMs.size(); ++i) {
    if (delay_ms <= kTrafficDelayBucketsMs[i]) {
      return i;
    }
  }
  return kTrafficDelayBucketsMs.size();
}

} // namespace

void TrafficCounters::NoteSent(const TrafficClass cls, const size_t bytes, const int64_t delay_ms, const bool waited,
                               const int64_t now_ms, const TrafficOrigin origin) {
  Class& c = classes_[static_cast<size_t>(cls)];
  if (origin == TrafficOrigin::Forwarded) {
    c.forwarded_frames.fetch_add(1, std::memory_order_relaxed);
    c.forwarded_bytes.fetch_add(bytes, std::memory_order_relaxed);
  }
  c.last_sent_ms.store(now_ms, std::memory_order_relaxed);
  c.frames.fetch_add(1, std::memory_order_relaxed);
  c.bytes.fetch_add(bytes, std::memory_order_relaxed);
  if (waited) {
    c.waited.fetch_add(1, std::memory_order_relaxed);
  }
  c.delay_buckets[DelayBucket(delay_ms)].fetch_add(1, std::memory_order_relaxed);
}

void TrafficCounters::NoteRefused(const TrafficClass cls) {
  classes_[static_cast<size_t>(cls)].refused.fetch_add(1, std::memory_order_relaxed);
}

void TrafficCounters::NoteDeadlineDrops(const TrafficClass cls, const uint64_t frames) {
  classes_[static_cast<size_t>(cls)].deadline_drops.fetch_add(frames, std::memory_order_relaxed);
}

TrafficStats TrafficCounters::Snapshot() const {
  TrafficStats stats;
  for (size_t i = 0; i < kTrafficClassCount; ++i) {
    const Class& c = classes_[i];
    TrafficClassStats& out = stats.classes[i];
    out.frames = c.frames.load(std::memory_order_relaxed);
    out.bytes = c.bytes.load(std::memory_order_relaxed);
    out.waited = c.waited.load(std::memory_order_relaxed);
    out.refused = c.refused.load(std::memory_order_relaxed);
    out.deadline_drops = c.deadline_drops.load(std::memory_order_relaxed);
    out.last_sent_ms = c.last_sent_ms.load(std::memory_order_relaxed);
    out.forwarded_frames = c.forwarded_frames.load(std::memory_order_relaxed);
    out.forwarded_bytes = c.forwarded_bytes.load(std::memory_order_relaxed);
    for (size_t b = 0; b < kTrafficDelayBucketCount; ++b) {
      out.delay_buckets[b] = c.delay_buckets[b].load(std::memory_order_relaxed);
    }
  }
  return stats;
}

} // namespace pp::amp
