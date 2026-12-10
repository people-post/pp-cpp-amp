#pragma once

#include "amp/L1/Types.h"
#include "amp/L3/AmpChannelLimits.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace pp::amp {

/**
 * A frame's header: type, channel id, channel seq (no version byte: the packet's first byte carries the wire
 * version). It travels sealed, inside the packet (A029 H1).
 */
inline constexpr size_t kChannelHeaderBytes = 1 + 4 + 4;
/** A fragment's fields after the header: message id, index, count, total length. */
inline constexpr size_t kChannelFragFieldsBytes = 8 + 2 + 2 + 4;
inline constexpr uint32_t kCapabilityChannelId = 0;
/** Protocol of the capability channel each link keeps open (link plumbing, not a request). */
inline constexpr const char* kCapabilityProtocolId = "/pp-amp/capability/1.0.0";
inline constexpr uint32_t kIllegalChannelId = 0xFFFF'FFFFu;
inline constexpr int64_t kDefaultFragAssemblyTimeoutMs = 30'000;
/** A lossy (BestEffort) channel's partial message expires sooner: its sender never resends a fragment. */
inline constexpr int64_t kLossyFragAssemblyTimeoutMs = 1'000;

/**
 * Frame types. Rules for a type added later (release compatibility T9):
 * - A reader that does not know the type answers it with a RESET of its channel, code
 *   ChannelMux::kResetCodeUnknownFrameType (on channel 0, the link's own channel, it drops it instead). A v6.0.0
 *   reader drops it silently. So a new type is either optional (safe to lose) or used only once the peer's offer
 *   says it is understood.
 * - A new type must not use the channel seq (send it with seq 0 and do not advance the channel's): a reader that
 *   does not know it does not count it, and a reliable channel whose next DATA then carried the wrong seq would stall.
 * - Known types' bodies grow by appending fields: readers ignore bytes past the fields they know.
 */
enum class ChannelFrameType : uint8_t {
  Open = 0,
  OpenAck = 1,
  Data = 2,
  Close = 3,
  Reset = 4,
  Frag = 5,
};

enum class ChannelClass : uint8_t {
  Transactional = 0,
  Control = 1,
  Bulk = 2,
  Realtime = 3,
  RealtimeControl = 4,
};

enum class ChannelState : uint8_t {
  Closed = 0,
  Opening = 1,
  Open = 2,
  Closing = 3,
};

/**
 * The RESET code every reset sent so far carries (ChannelSession::Reset's default, a read timeout, a bad message;
 * ChannelMux::kResetCodeDefault is the same value). Amp's own codes are from 0x1'0000 up; the others are free for
 * products (v7.8: here, so a host needs no internal header to name it).
 */
inline constexpr uint32_t kChannelResetCodeDefault = 1;

/** Channel-mux policy a deployment may tune (PeerLinkConfig::mux; docs/TUNING.md). In L3/ChannelMux.h until v7.8. */
struct MuxTuning {
  size_t max_concurrent_channels = AmpChannelLimits::kMaxConcurrentChannels;
  /** Reliable bytes waiting for transport window space; SendData beyond it fails. */
  size_t max_queued_bytes = 32 * 1024 * 1024;
  /** A fragmented message not completed this long after its first fragment is dropped. */
  int64_t frag_assembly_timeout_ms = kDefaultFragAssemblyTimeoutMs;
};

/**
 * Channel opens one peer may send (A-ADV-05, docs/HOST_API.md "Budgets"; PeerLinkBudgets::opens). Zero is no limit: off
 * unless a host sets one (pp-cpp-mesh's role presets do; on at v8). Each open past the budget is refused as
 * kOpenAckTooManyChannels, which every release reads as a refusal (no wire change). In L3/ChannelMux.h until v7.8.
 */
struct OpenBudget {
  /** Opens a peer may send per window, refused or not. 0: no limit. */
  uint32_t per_window = 0;
  int64_t window_ms = 1000;
};

inline adp::QosClass QosForClass(ChannelClass cls) {
  switch (cls) {
    case ChannelClass::Realtime:
      return adp::QosClass::BestEffort;
    default:
      return adp::QosClass::Reliable;
  }
}

/** Why ChannelSession::Send did not send (docs/HOST_API.md). */
enum class ChannelSendErr : int32_t {
  Ok = 0,
  /** The session was closed already (or never bound). */
  Closed,
  /** The payload is larger than the channel's policy allows (`max_message_bytes`); the session is closed, as before. */
  TooLarge,
  /** The write failed for another reason; the session is closed. */
  Failed,
};

/** Why a channel ended, as a program reads it (ChannelEnd::reason); ChannelEnd::text is its log name. */
enum class ChannelEndReason : uint8_t {
  /** This side closed it (ChannelSession::Close). */
  Closed,
  /** This side reset it (ChannelSession::Reset). */
  Reset,
  /** The peer closed it. */
  PeerClosed,
  /** The peer reset it; `ChannelEnd::reset_code` says with which code when it can. */
  PeerReset,
  /** The peer refused the open. */
  OpenRefused,
  /** The peer refused the open because it serves no handler for the protocol. */
  OpenRefusedNoHandler,
  /** Nothing arrived within the channel's read timeout. */
  ReadTimeout,
  /** The peer sent a message this side could not read. */
  BadMessage,
  /** The peer sent a frame type this release does not know, and this side reset the channel. */
  UnknownFrameType,
  /** A write failed (ChannelSession::Send's TooLarge or Failed), and the session closed. */
  WriteFailed,
  /** The link under the channel dropped. */
  LinkDropped,
  /** The channel's mux went away. */
  MuxDestroyed,
  /** A reason this release does not name. */
  Other,
};

/**
 * How a channel ended: what ChannelSession's closed callback is told (v8; a `const char*` reason until then). Branch on
 * `reason`; log `text`.
 */
struct ChannelEnd {
  ChannelEndReason reason = ChannelEndReason::Other;
  /** PeerReset: the RESET code, when the reason carries one Amp can read. */
  std::optional<uint32_t> reset_code;
  /**
   * The end's log name, as Amp has always written it ("close", "peer_reset: code 7", "link-dropped" …): never null, a
   * string that lives as long as the process (a callback may keep it). A program branches on `reason`, not on this.
   */
  const char* text = "";
};

/**
 * The ChannelEnd a reason's text names (a log name, as ChannelEnd::text holds it): `text` is the reason itself. Null or
 * unknown reasons are Other.
 */
ChannelEnd DescribeChannelEnd(const char* reason);

} // namespace pp::amp
