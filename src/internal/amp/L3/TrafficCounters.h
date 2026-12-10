// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md).
#pragma once

#include "amp/L3/TrafficClass.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace pp::amp {

/**
 * Per-class send counts (TC012), shared by every link's mux in a runtime so they outlive the links. Written on the io
 * lane, read from any thread (relaxed atomics: each count is exact, a snapshot's counts are not taken at one instant).
 */
class TrafficCounters {
public:
  /** A frame handed to the link after waiting `delay_ms` in the queue (0 and `waited` false: it went at once). */
  void NoteSent(TrafficClass cls, size_t bytes, int64_t delay_ms, bool waited, int64_t now_ms,
                TrafficOrigin origin = TrafficOrigin::Own);
  void NoteRefused(TrafficClass cls);
  void NoteDeadlineDrops(TrafficClass cls, uint64_t frames);
  TrafficStats Snapshot() const;

private:
  struct Class {
    std::atomic<uint64_t> frames{0};
    std::atomic<uint64_t> bytes{0};
    std::atomic<uint64_t> waited{0};
    std::atomic<uint64_t> refused{0};
    std::atomic<uint64_t> deadline_drops{0};
    std::atomic<int64_t> last_sent_ms{-1};
    std::atomic<uint64_t> forwarded_frames{0};
    std::atomic<uint64_t> forwarded_bytes{0};
    std::array<std::atomic<uint64_t>, kTrafficDelayBucketCount> delay_buckets{};
  };
  std::array<Class, kTrafficClassCount> classes_{};
};

} // namespace pp::amp
