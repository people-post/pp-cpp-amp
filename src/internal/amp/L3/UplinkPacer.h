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
  /**
   * The frame it would send next, at `now_ms` (its scheduler's Peek, with its window); nullopt: none may go.
   * `forwarded_ok` false: none relayed for another (the uplink's forwarding share is spent).
   */
  virtual std::optional<SendScheduler::Head> PacedHead(int64_t now_ms, bool forwarded_ok) = 0;
  /** Send that frame; the bytes it took (0: none went after all) and whether it was a forwarded one. */
  virtual size_t PacedSend(int64_t now_ms, bool forwarded_ok, bool& forwarded) = 0;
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
  /**
   * The host's cap, bytes per second (PeerLinkConfig::uplink_bytes_per_s; 0: none). The rate the pacer keeps is the
   * lower of it and the estimate. A new rate keeps the bucket's level (capped at the new burst).
   */
  void SetRate(uint64_t bytes_per_s, int64_t now_ms);
  /** What the paths' congestion controllers allow together (0: no limit known). */
  void SetEstimate(uint64_t bytes_per_s, int64_t now_ms);
  /** Tier 3 stands back (delay rising on a path: the scavenger): its frames wait, the others go. */
  void SetLeftoverHeld(bool held) { leftover_held_ = held; }
  bool LeftoverHeld() const { return leftover_held_; }
  /** The rate kept: the lower of the cap and the estimate (0: no limit). */
  uint64_t Rate() const { return rate_; }
  /** Frames may have to wait: a rate, or tier 3 held. */
  bool Limited() const { return rate_ > 0 || leftover_held_; }

  /**
   * Forwarded traffic's share of the uplink's rate (PeerLinkConfig::forwarded_share, 0–1; v9.1): with a rate, frames
   * relayed for others take at most this share, and go after this side's own of their tier. 1 (the default): no bound.
   */
  void SetForwardedShare(double share, int64_t now_ms);
  /** The device's policy (TC013): every mux on this uplink holds its classes (read where they schedule). */
  void SetPolicy(const TrafficPolicy& policy) { policy_ = policy; }
  const TrafficPolicy& Policy() const { return policy_; }
  double ForwardedShare() const { return forwarded_share_; }

  /**
   * Whether a frame of tier `tier` may go at once: nobody waits, the bucket has room (and, `forwarded`, the forwarding
   * share's), and its tier is not held.
   */
  bool MaySendNow(int64_t now_ms, TrafficTier tier = TrafficTier::Shared, bool forwarded = false);
  /** Bytes that went at once (MaySendNow), taken from the bucket (and, `forwarded`, the forwarding share's). */
  void Charge(size_t bytes, bool forwarded = false);
  /** `sender` has frames waiting for the uplink: served by Release. Once per sender. */
  void Wait(PacedSender* sender);
  /** `sender` is going (its link dropped): forgotten. */
  void Forget(PacedSender* sender);

  /** Send what the bucket allows now, the most urgent waiting frame first; the bytes sent. */
  size_t Release(int64_t now_ms);
  /** When Release next has something to do: now with room and a waiter; when the bucket has room again; nullopt. */
  std::optional<int64_t> NextDueMs(int64_t now_ms) const;

  size_t Waiters() const { return waiters_.size(); }
  /** While only held tier-3 frames wait, the pacer looks at them again this often. */
  static constexpr int64_t kHeldLookAgainMs = 100;
  /** A tenth of a rate's second, and at least two full packets: what may go in one burst. */
  static double BurstBytes(uint64_t bytes_per_s);

private:
  void Refill(int64_t now_ms);
  void ApplyRate(int64_t now_ms);

  /** The forwarding share's bucket: bounded only with a rate and a share below 1. */
  bool ForwardedBounded() const { return rate_ > 0 && forwarded_share_ < 1.0; }
  double forwarded_share_ = 1.0;
  TrafficPolicy policy_;
  double forwarded_tokens_ = 0;
  uint64_t cap_ = 0;
  uint64_t estimate_ = 0;
  bool leftover_held_ = false;
  /** The last Release stopped with only held tier-3 frames waiting: look again a step later, not at once. */
  bool only_leftover_waiting_ = false;
  /** The last Release stopped with only forwarded frames waiting and the share spent: look again when it refills. */
  bool only_forwarded_waiting_ = false;
  uint64_t rate_ = 0;
  double tokens_ = 0;
  int64_t refilled_ms_ = 0;
  std::vector<PacedSender*> waiters_;
  /** A sender's turn among equals: round-robin from the last one served. */
  size_t next_ = 0;
};

} // namespace pp::amp
