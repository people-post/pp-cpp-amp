// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md).
#pragma once

#include "amp/L3/SendScheduler.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace pp::amp {

/** What the pacer serves: a link's mux, its frames waiting in its own SendScheduler. */
class PacedSender {
public:
  virtual ~PacedSender() = default;
  /** The frame it would send next, at `now_ms` (its scheduler's Peek, with its window); nullopt: none may go. */
  virtual std::optional<SendScheduler::Head> PacedHead(int64_t now_ms) = 0;
  /** Send that frame; the bytes it took (0: none went after all). */
  virtual size_t PacedSend(int64_t now_ms) = 0;
};

/**
 * The device's uplink, shared by every link (pp-specs traffic-classes TC003, phase 2): a token bucket at one rate, and
 * the links waiting for it. While a link's frames fit the bucket and nobody waits, they go at once; past it they wait in
 * their link's scheduler and the pacer sends them as the bucket refills, the most urgent first across links (tier, then
 * due time, then how long it waited). At rate 0 there is no limit: nothing ever waits for it.
 *
 * Owns the bucket and the waiting list; never a frame. Io-thread affine.
 */
class UplinkPacer {
public:
  /** Bytes per second; 0: no limit. A new rate keeps the bucket's level (capped at the new burst). */
  void SetRate(uint64_t bytes_per_s, int64_t now_ms);
  uint64_t Rate() const { return rate_; }
  bool Limited() const { return rate_ > 0; }

  /** Whether a frame of `sender` may go at once: no limit, or nobody waits and the bucket has room. */
  bool MaySendNow(int64_t now_ms);
  /** Bytes that went at once (MaySendNow), taken from the bucket. */
  void Charge(size_t bytes);
  /** `sender` has frames waiting for the uplink: served by Release. Once per sender. */
  void Wait(PacedSender* sender);
  /** `sender` is going (its link dropped): forgotten. */
  void Forget(PacedSender* sender);

  /** Send what the bucket allows now, the most urgent waiting frame first; the bytes sent. */
  size_t Release(int64_t now_ms);
  /** When Release next has something to do: now with room and a waiter; when the bucket has room again; nullopt. */
  std::optional<int64_t> NextDueMs(int64_t now_ms) const;

  size_t Waiters() const { return waiters_.size(); }
  /** A tenth of a rate's second, and at least two full packets: what may go in one burst. */
  static double BurstBytes(uint64_t bytes_per_s);

private:
  void Refill(int64_t now_ms);

  uint64_t rate_ = 0;
  double tokens_ = 0;
  int64_t refilled_ms_ = 0;
  std::vector<PacedSender*> waiters_;
  /** A sender's turn among equals: round-robin from the last one served. */
  size_t next_ = 0;
};

} // namespace pp::amp
