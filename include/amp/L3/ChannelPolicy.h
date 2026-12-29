#pragma once

#include "amp/L3/AmpChannelLimits.h"
#include "amp/L3/TrafficClass.h"
#include "amp/L3/Types.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <optional>

namespace pp::amp {

/**
 * Scheduled keepalive tier on a connected link (see docs/architecture/KEEPALIVE.md). A link keeps the highest tier
 * that its product mark (AmpRuntime::MarkWarm / MarkHot) or any channel open on it (ChannelPolicy::keepalive)
 * asks for.
 */
enum class KeepaliveTier {
  None = 0,
  Warm = 1,
  Hot = 2,
};

struct ChannelPolicy {
  ChannelClass cls = ChannelClass::Control;
  bool read_once = false;
  size_t max_message_bytes = AmpChannelLimits::kMaxChatStreamJsonBytes;
  /**
   * Reset the channel when nothing arrives on it for this long (0 = never). The
   * clock runs from open / Bind and restarts on every inbound DATA or FRAG, so on
   * a request/response channel it also covers the wait for the reply. The reader
   * gets a terminal notice with ChannelMux::kReadTimeoutReason; the peer a RESET.
   * Checked on ChannelMux::Tick, so it fires up to one tick late.
   */
  std::chrono::milliseconds read_timeout{0};
  /**
   * While this channel is open (bound), its link keeps at least this keepalive tier: a link that must stay
   * alive because of what rides it (a call's standby path) says so by the channel, and the tier goes when
   * the channel closes — whatever else shares the link keeps its own.
   */
  KeepaliveTier keepalive = KeepaliveTier::None;
  /**
   * How urgent this side's sends on the channel are (pp-specs traffic-classes TC001–TC002): which of its frames go
   * first when frames wait to be sent. Local only, never on the wire; nullopt: DefaultTrafficClass(cls). A bound
   * channel's class can change while it lasts (ChannelSession::SetTrafficClass).
   */
  std::optional<TrafficClass> traffic;
  /**
   * Yielding work (LinkWork::Yielding, v9.19; docs/architecture/YIELDING.md): what the host does for others, which
   * gives way to its own. Opened to a key with no link, its dial is a yielding dial. Opened without it, a channel
   * claims its link for the host for good. Bound with it, a channel the far side opened is yielding work; bound
   * without it, that channel keeps its link busy while it is open. A bind's policy says it, as for every field.
   */
  bool yielding = false;
};

/** The traffic class a policy's sends get: its own, or its channel class's default. */
inline TrafficClass EffectiveTrafficClass(const ChannelPolicy& policy) {
  return policy.traffic.value_or(DefaultTrafficClass(policy.cls));
}

/** Generic reliable JSON / control RPC profile (chat, history, dial-back, …). */
inline ChannelPolicy ControlJsonChannelPolicy(std::chrono::milliseconds read_timeout = std::chrono::milliseconds{
                                                  8000}) {
  ChannelPolicy policy;
  policy.cls = ChannelClass::Control;
  policy.read_once = true;
  policy.max_message_bytes = AmpChannelLimits::kMaxChatStreamJsonBytes;
  policy.read_timeout = read_timeout;
  return policy;
}

inline ChannelPolicy CapabilityChannelPolicy() {
  ChannelPolicy policy;
  policy.cls = ChannelClass::Control;
  policy.max_message_bytes = AmpChannelLimits::kMaxControlJsonFrameBytes;
  return policy;
}

/**
 * Core Bulk profile (FRAG up to AmpChannelLimits::kMaxBulkFrameBytes).
 * Product wrappers may copy this and set read_once / read_timeout.
 */
inline ChannelPolicy MakeBulkChannelPolicy() {
  ChannelPolicy policy;
  policy.cls = ChannelClass::Bulk;
  policy.max_message_bytes = AmpChannelLimits::kMaxBulkFrameBytes;
  return policy;
}

/** Large Reliable binary / content-addressed object transfer (product-neutral). */
inline ChannelPolicy BulkChannelPolicy() {
  return MakeBulkChannelPolicy();
}

/**
 * Call-media / realtime frames: BestEffort, each sent to the link as it comes (nothing queues for a best-effort
 * channel; under overload frames are lost where the bytes wait — the sockets, the network). No read timeout by default:
 * a muted or paused stream is legitimately silent. No keepalive tier: carriers and relay data lanes build on it, and
 * their links' tiers are their owners' (a call's own control channel keeps its path hot — a host's call-control policy;
 * a carrier's link keeps the tier of the nested link it carries — docs/architecture/KEEPALIVE.md).
 */
inline ChannelPolicy CallMediaChannelPolicy(std::chrono::milliseconds read_timeout = std::chrono::milliseconds{0}) {
  ChannelPolicy policy;
  policy.cls = ChannelClass::Realtime;
  policy.read_once = false;
  policy.max_message_bytes = AmpChannelLimits::kMaxCallMediaFrameBytes;
  policy.read_timeout = read_timeout;
  return policy;
}

/**
 * Outer splice for nested Session carrier ([A024]).
 * BestEffort (Realtime) so inner media FRAG bursts are not capped by ADP reliable_window.
 * Nested MSH is a few frames; MemoryDatagramIo tests are lossless. Dual QoS lanes later.
 */
inline ChannelPolicy CircuitCarrierChannelPolicy(std::chrono::milliseconds read_timeout = std::chrono::milliseconds{
                                                     0}) {
  return CallMediaChannelPolicy(read_timeout);
}

} // namespace pp::amp
