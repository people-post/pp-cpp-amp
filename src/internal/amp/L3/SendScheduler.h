// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md).
#pragma once

#include "amp/L3/TrafficClass.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <unordered_map>
#include <vector>

namespace pp::amp {

/**
 * Which tiers' reliable frames have window room. A link with one window has room for all of them or none (a bool reads
 * as that); a nested link with a lane per tier (circuit carriers per tier, pp-cpp-amp v9.2) has it per tier.
 */
struct TierCredit {
  std::array<bool, 3> tier{true, true, true};
  TierCredit(const bool all = true)
      : tier{all, all, all} {} // NOLINT(google-explicit-constructor): a bool is one for all
  bool For(const TrafficTier t) const { return tier[static_cast<size_t>(t) - 1]; }
};

/**
 * Orders the frames waiting to be sent, by their streams' traffic attributes (pp-specs traffic-classes DESIGN § 5):
 * tier 1 earliest deadline first, tier 2 by deficit round-robin over the weights, tier 3 only when tiers 1 and 2 have
 * nothing ready; each stream within its rate cap. Caps are work-conserving: a stream over its cap yields to every
 * stream within its own, and still sends when nothing else waits, so a cap never leaves the link idle. A stream's own frames stay in the order queued (a reliable channel's
 * seq, a message's fragments, its CLOSE after its data); streams interleave at frame boundaries.
 *
 * Owns the queues and each stream's rate-cap bucket; nothing else (no transport, no clock: callers pass the time).
 * Io-thread affine, like the ChannelMux that owns it.
 */
class SendScheduler {
public:
  /** A stream's frame, taken to be sent. */
  struct Taken {
    uint32_t stream = 0;
    TrafficClass cls = TrafficClass::Messages;
    std::vector<uint8_t> wire;
    /** When it was queued. */
    int64_t queued_ms = 0;
    /** An unreliable stream's (it goes best effort). */
    bool lossy = false;
    /** Relayed for another (TrafficOrigin::Forwarded). */
    bool forwarded = false;
  };

  /** Deficit round-robin's quantum per unit of weight: about one full packet. */
  static constexpr int64_t kQuantumBytes = 1500;

  /**
   * Queue `wire` for `stream`, behind the stream's frames already waiting. `cls` updates the stream's class. `lossy`: an
   * unreliable stream's (best effort), which needs no window credit and is dropped once older than its class's deadline.
   */
  void Push(uint32_t stream, TrafficClass cls, std::vector<uint8_t> wire, int64_t now_ms, bool lossy = false,
            bool forwarded = false);
  /**
   * The next frame to send at `now_ms`; nullopt when nothing that may go waits. Without `credit` for a tier (its reliable
   * window is full) only lossy streams' frames of that tier may go. Lossy frames past their deadline are dropped first (DrainDropped).
   */
  std::optional<Taken> Take(int64_t now_ms, TierCredit credit = true, bool forwarded_ok = true);

  /** How urgent the frame Take would give next is, for choosing between links (an uplink shared by several). */
  struct Head {
    TrafficTier tier = TrafficTier::Leftover;
    /** When it is due (queued + deadline): tier 1 orders by it. */
    int64_t due_ms = 0;
    /** When it was queued: equal ranks go to the one waiting longest. */
    int64_t queued_ms = 0;
    /** Its frame was relayed for another: it goes after this side's own of its tier. */
    bool forwarded = false;
  };
  /** The head Take would choose among (the best tier with a frame that may go, its earliest due); nullopt: none. */
  std::optional<Head> Peek(int64_t now_ms, TierCredit credit = true, bool forwarded_ok = true);
  /** Lossy frames dropped past their deadline since the last call, by class (then zeroed). */
  std::array<uint64_t, kTrafficClassCount> DrainDropped();

  /** Whether `stream` has frames waiting (a new frame of it must queue behind them). */
  bool Waiting(uint32_t stream) const;
  /** Charge `bytes` sent straight to the link (not through Take) against `stream`'s cap. */
  void Charge(uint32_t stream, TrafficClass cls, size_t bytes, int64_t now_ms);

  /** The device's policy (TC013): a held class's frames wait here, whatever the window or the uplink allow. */
  void SetPolicy(const TrafficPolicy& policy) { policy_ = policy; }
  /** Change a stream's class (a request raised or lowered, TC002): its waiting frames keep their order and age. */
  void SetClass(uint32_t stream, TrafficClass cls);
  /** Drop `stream`'s waiting frames and its state (its channel is gone); returns how many frames were dropped. */
  size_t Forget(uint32_t stream);
  /** Drop everything. */
  void Clear();
  /** Forget idle streams whose cap bucket is full again (nothing left to remember). */
  void Sweep(int64_t now_ms);

  size_t Frames() const { return frames_; }
  size_t Bytes() const { return bytes_; }
  /** Streams remembered (waiting, or with a cap bucket not yet full): for tests. */
  size_t Streams() const { return streams_.size(); }

private:
  struct Item {
    std::vector<uint8_t> wire;
    int64_t queued_ms = 0;
    bool forwarded = false;
  };
  struct Stream {
    TrafficClass cls = TrafficClass::Messages;
    TrafficAttributes attrs;
    std::deque<Item> items;
    /** Rate-cap bucket, in bytes; may go below zero by one frame (a frame is never split). */
    double tokens = 0;
    int64_t refilled_ms = 0;
    bool bucket_started = false;
    /** Deficit round-robin's credit (tiers 2 and 3). */
    int64_t deficit = 0;
    /** Bytes taken so far: equal deadlines go to the stream served least. */
    uint64_t served = 0;
    /** Unreliable: needs no window credit; its frames expire at their deadline. */
    bool lossy = false;
  };

  static size_t TierIndex(TrafficTier tier) { return static_cast<size_t>(tier) - 1; }
  static double BurstBytes(const TrafficAttributes& attrs);
  void Refill(Stream& s, int64_t now_ms) const;
  bool Eligible(Stream& s, int64_t now_ms) const;
  /**
   * May go at all now: its class not held by the device's policy; lossy, or its tier's window has room (credit_, set by
   * Take and Peek); and its head is this side's own,
   * or forwarded frames may go (forwarded_ok_: the uplink's forwarding share has room).
   */
  bool MayGo(const Stream& s) const {
    return !policy_.Holds(s.cls) && (s.lossy || credit_.For(s.attrs.tier)) &&
           (forwarded_ok_ || s.items.empty() || !s.items.front().forwarded);
  }
  /** Drop lossy frames older than their deadline (counted in dropped_). */
  void DropExpired(int64_t now_ms);
  Stream& StreamFor(uint32_t stream, TrafficClass cls);
  void Activate(uint32_t id, const Stream& s);
  void Deactivate(uint32_t id, TrafficTier tier);
  Taken TakeFrom(uint32_t id, Stream& s);
  std::optional<Taken> TakeEarliestDeadline(int64_t now_ms);
  std::optional<Taken> TakeRoundRobin(size_t tier, int64_t now_ms);
  /** Every waiting stream is over its cap: the one whose head waited longest goes anyway (work-conserving). */
  std::optional<Taken> TakeOverCap();

  std::unordered_map<uint32_t, Stream> streams_;
  /** Streams with frames waiting, per tier (tier 1's in no order; tiers 2 and 3 in round-robin order). */
  std::deque<uint32_t> active_[3];
  size_t frames_ = 0;
  size_t bytes_ = 0;
  TierCredit credit_ = true;
  TrafficPolicy policy_;
  bool forwarded_ok_ = true;
  std::array<uint64_t, kTrafficClassCount> dropped_{};
};

} // namespace pp::amp
