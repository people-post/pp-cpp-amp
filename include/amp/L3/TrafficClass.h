#pragma once
// Supported (docs/HOST_API.md): traffic classes, the presets of a stream's scheduling attributes (pp-specs
// programs/traffic-classes, TC001–TC003). Local to this side: nothing here goes on the wire.

#include "amp/L3/Types.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace pp::amp {

/**
 * How urgent a stream's bytes are, named so a product can ask for it (TC001). A class is a preset of
 * TrafficAttributes; the scheduler sees only the attributes.
 */
enum class TrafficClass : uint8_t {
  /** Handshakes, keepalives, session and call signalling, relay attach and quotes. Tier 1. */
  Control = 0,
  /** Voice in a call or any live session. Tier 1. */
  Audio = 1,
  /** In-session chat and reactions, captions, remote input, state kept in step. Tier 1. */
  Interactive = 2,
  /** Camera and screen sharing. Tier 2. */
  LiveVideo = 3,
  /** Chat, receipts, payments and quotes, card exchange. Tier 2. */
  Messages = 4,
  /** A file someone is waiting for. Tier 2. */
  ForegroundTransfer = 5,
  /** History sync, prefetch, backups, directory and DHT upkeep, metrics. Tier 3. */
  Background = 6,
  /** What this side relays for others (circuits, hops, the media relay). */
  Forwarded = 7,
};

inline constexpr size_t kTrafficClassCount = 8;

/**
 * Whose bytes a message carries (pp-specs traffic-classes TC008, v9.1): this side's own, or another's it relays (a
 * circuit, a hop, the media relay). A forwarded message keeps its own class — a relayed call still beats a relayed
 * file — and goes after this side's own of the same tier, within the forwarding share of the uplink
 * (PeerLinkConfig::forwarded_share). TrafficClass::Forwarded stays for a relay that cannot tell the class.
 */
enum class TrafficOrigin : uint8_t {
  Own = 0,
  Forwarded = 1,
};

/** 1 never waits (earliest deadline first); 2 shares what tier 1 leaves by weight; 3 takes only what is left. */
enum class TrafficTier : uint8_t {
  Immediate = 1,
  Shared = 2,
  Leftover = 3,
};

/** A stream's scheduling attributes (DESIGN § 2). */
struct TrafficAttributes {
  TrafficTier tier = TrafficTier::Shared;
  /**
   * Tier 1: how urgent a frame is, from the time it was queued (earliest deadline first). For an unreliable stream
   * also how long a frame is worth sending.
   */
  int64_t deadline_ms = 0;
  /** Its share within tier 2 (and among tier 3's streams). */
  uint32_t weight = 1;
  /** The most it may send, bytes per second; 0 is no cap. */
  uint64_t rate_cap_bytes_per_s = 0;
};

/** The attributes a class stands for. */
TrafficAttributes TrafficPreset(TrafficClass cls);

/**
 * The class a channel gets when its policy names none (TC002, until products choose): Control and RealtimeControl →
 * Control, Transactional → Messages, Bulk → ForegroundTransfer, Realtime → LiveVideo (a call names Audio for its voice).
 */
TrafficClass DefaultTrafficClass(ChannelClass cls);

/** The class's name in logs and metrics ("control", "audio", "interactive", "live_video", …). */
const char* TrafficClassName(TrafficClass cls);

/** Bounds (ms, inclusive) of the queueing-delay histogram's buckets; the last bucket counts everything above. */
inline constexpr std::array<int64_t, 12> kTrafficDelayBucketsMs = {0, 1, 2, 5, 10, 20, 50, 100, 200, 500, 1000, 5000};
inline constexpr size_t kTrafficDelayBucketCount = kTrafficDelayBucketsMs.size() + 1;

/** One class's counts since start (TC012). */
struct TrafficClassStats {
  /** Frames handed to the link, and their bytes (frame headers included, before sealing). */
  uint64_t frames = 0;
  uint64_t bytes = 0;
  /** Of those, frames that waited in the send queue (for window space or a rate cap). */
  uint64_t waited = 0;
  /** Frames refused because the send queue was full. */
  uint64_t refused = 0;
  /** Frames dropped in the queue past their deadline, never sent. */
  uint64_t deadline_drops = 0;
  /** Of `frames` and `bytes`: those this side forwarded for others (TrafficOrigin::Forwarded). */
  uint64_t forwarded_frames = 0;
  uint64_t forwarded_bytes = 0;
  /** Frames by how long they waited in the queue, by kTrafficDelayBucketsMs. */
  std::array<uint64_t, kTrafficDelayBucketCount> delay_buckets{};
  /** When a frame of the class last went to a link (Amp clock, ms); -1: never. */
  int64_t last_sent_ms = -1;

  /**
   * The queueing delay at quantile `q` (0.5 the median, 0.95 the 95th percentile), as its bucket's upper bound; -1
   * when nothing was sent, and past the last bound its value plus one.
   */
  int64_t DelayQuantileMs(double q) const;
};

/** Every class's counts (AmpRuntime::TrafficStats), indexed by TrafficClass. */
struct TrafficStats {
  std::array<TrafficClassStats, kTrafficClassCount> classes{};

  const TrafficClassStats& Of(TrafficClass cls) const { return classes[static_cast<size_t>(cls)]; }
};

/**
 * What a transfer outside the transport may take (TC010: HTTPS transfers pace themselves to it): paused, or the rate the
 * uplink allows now (its controller's estimate within the host's cap).
 */
struct TrafficBudget {
  /** Hold off: tier 1 is busy and the class is tier 3 (it takes only what is left), or the device's policy holds it. */
  bool paused = false;
  /** The most it may take, bytes per second; 0: no limit known. */
  uint64_t bytes_per_s = 0;
};

/**
 * What a producer streaming over one link may send now (AmpRuntime::SendBudget; pp-specs traffic-classes TC006: "one
 * controller per bitrate" — a call's adaptation takes it instead of estimating from its jitter buffer). The facts, not
 * a policy: what to send within them is the producer's.
 */
struct LinkSendBudget {
  /** The most the link's path should carry now, bytes per second: its controller's limit and the uplink's rate, the
   * lower; 0: no limit known (the path is clear). */
  uint64_t bytes_per_s = 0;
  /** The path's controller has limited it: congestion seen. */
  bool congested = false;
  /** Queueing delay over the path's base (ms; -1: not known yet). */
  int64_t queue_delay_ms = -1;
  /** Loss on its best-effort packets, smoothed (‰). */
  uint32_t loss_permille = 0;
  /** What arrived at the other end, bytes per second (0: not known). */
  uint64_t delivered_bytes_per_s = 0;
};

/**
 * The device's traffic policy (pp-specs traffic-classes TC013, phase 6): the classes it holds now — on a metered network
 * or in low-power mode Background, with the app in the background all but what goes on there. A held class waits: a
 * reliable frame stays queued in its order, a lossy one until its deadline drops it; its TransferBudget says paused.
 * The scheduler is the same; the policy says which classes may go (AmpRuntime::SetTrafficPolicy).
 */
struct TrafficPolicy {
  std::array<bool, kTrafficClassCount> held{};

  bool Holds(const TrafficClass cls) const { return held[static_cast<size_t>(cls)]; }
  TrafficPolicy& Hold(const TrafficClass cls) {
    held[static_cast<size_t>(cls)] = true;
    return *this;
  }
  bool HoldsAny() const {
    for (const bool h : held) {
      if (h) {
        return true;
      }
    }
    return false;
  }
  bool operator==(const TrafficPolicy&) const = default;
};

/** Tier 1 counts as active this long after its last audio or interactive frame. */
inline constexpr int64_t kTierOneActiveWindowMs = 2000;

/**
 * The budget for a transfer of class `cls` at `now_ms` (Amp clock), given what was sent (`stats`): a tier-3 class is
 * paused while audio or interactive frames went out within kTierOneActiveWindowMs (a call, a live session); every
 * other class has no limit until a rate estimate exists.
 */
TrafficBudget TrafficBudgetFor(TrafficClass cls, const TrafficStats& stats, int64_t now_ms);

} // namespace pp::amp
