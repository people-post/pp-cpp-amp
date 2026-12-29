#pragma once

#include "common/Error.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace pp::adp {

using pp::Error;
using pp::Roe;

/**
 * Wire v2 (A029 H1). A packet's first byte is the version (high nibble) and the type (low nibble); then the
 * association id. Data packets are sealed by the session (version/type, id, packet number in the clear, the rest
 * under an AEAD whose tag ends the datagram); handshake and control packets carry a sequence number and a timestamp,
 * and an HMAC ends them.
 */
inline constexpr uint8_t kWireVersion = 2;
/** The MSH handshake's version this build speaks (the session layer above ADP; a host reports it beside kWireVersion). */
inline constexpr uint8_t kMshWireVersion = 1;
/**
 * Version negotiation: the first-byte high nibble reserved for it in every wire version, never a wire version.
 * A node that receives a datagram of a version it does not speak answers with
 *   [0xF0][the first kVersionNegotiationEchoBytes of that datagram, zero padded][count u8][versions u8...]
 * so the dialer stops at once instead of timing out. Fixed across all wire versions: a dialer of any version finds its
 * own association id in the echo. Unauthenticated, so it only ever means "stop dialing".
 */
inline constexpr uint8_t kVersionNegotiationNibble = 0xF;
inline constexpr size_t kVersionNegotiationEchoBytes = 16;
/** At most this many negotiation replies a second from one endpoint (they answer unauthenticated datagrams). */
inline constexpr int kVersionNegotiationPerSecond = 16;
inline constexpr size_t kAssocIdBytes = 8;
inline constexpr size_t kHmacBytes = 16;
inline constexpr size_t kKeyBytes = 32;
/** Version/type, association id, seq, timestamp: an HMAC packet's header, before its payload and HMAC. */
inline constexpr size_t kHeaderBytes = 1 + kAssocIdBytes + 4 + 4;
/** Version/type, association id, packet number: a sealed packet's clear header (its associated data). */
inline constexpr size_t kSealedHeaderBytes = 1 + kAssocIdBytes + 4;
/**
 * The largest datagram: IPv6's smallest MTU (1280) less IPv6 and UDP headers, so a packet crosses any path whole.
 * The limit is on the datagram; what headers do not take is payload.
 */
inline constexpr size_t kMaxDatagramBytes = 1232;
/** The largest payload a packet carries (an HMAC packet's: its header and tag are the larger). */
inline constexpr uint16_t kMaxPayload = static_cast<uint16_t>(kMaxDatagramBytes - kHeaderBytes - kHmacBytes);
inline constexpr int64_t kDefaultSkewMs = 60'000;

inline constexpr size_t kDefaultReliableWindow = 128;
/** Must cover the reliable send window (see ValidatePeerLinkConfig). */
inline constexpr size_t kDefaultReplayWindow = kDefaultReliableWindow;
inline constexpr int64_t kDefaultRtxIntervalMs = 50;
/**
 * The reliable send window's congestion limit (v9.10), in packets, under reliable_window: a new association starts
 * with kInitialReliableCwnd in flight and adds one per ack until its first loss (slow start), then one per window
 * (congestion avoidance); a loss halves it, once per window of data, never below kMinReliableCwnd. Without it the
 * first window went out at line rate into a receiver's socket (a device's default 208 KiB holds ~90 full datagrams),
 * every later window too, and the losses' doubling timeouts stalled a 3 MiB transfer that 8 MiB took 13 ms for.
 */
inline constexpr size_t kInitialReliableCwnd = 32;
inline constexpr size_t kMinReliableCwnd = 4;
/**
 * Fast retransmit (v9.10): a reliable packet still unacked when one sent this many after it was acked is resent at
 * once, not after its timeout (acks are per packet: the gap is plain).
 */
inline constexpr uint32_t kFastRetransmitAfter = 3;
/**
 * An ack that comes this long after its packet's resend was due, with no resend sent, measured this side stalled: the
 * resend timer could not fire either (the IO lane was busy elsewhere, or the process was suspended). Its round trip is
 * no path's and is not counted (v9.11). One such sample, an 8 s stall, held a path's rate at its floor for good.
 */
inline constexpr int64_t kStalledAckSlackMs = 250;
inline constexpr int kDefaultMaxRtx = 20;
/**
 * An authenticated association resends a Reliable packet after its own round trip (RFC 6298: SRTT +
 * 4 × RTTVAR, at least kRtoGranularityMs over SRTT), never sooner than rtx_interval_ms (a LAN keeps
 * its quick resend; also the wait before the first round trip is measured), doubling for each resend
 * of the same packet up to kMaxRtoMs. A fixed rtx_interval_ms on a 200 ms phone path resent every
 * packet four times, and the copies filled the uplink until nothing got through. A new packet starts
 * from the most any resend backed off since the last clean round trip (RFC 6298 §5.7): with only
 * rtx_interval_ms before the first one, a path slower than that resent every packet before its ack,
 * so Karn's rule never let one through as a sample and the link never learned its round trip.
 */
inline constexpr int64_t kRtoGranularityMs = 10;
inline constexpr int64_t kMaxRtoMs = 2000;
/**
 * Reliable retransmit cap before the association authenticates (UpgradeBinder). A forged
 * ClientHello from a spoofed source gets our Reliable ServerHello resent this many extra times
 * toward the victim address before we give up — kDefaultMaxRtx would be a ~21x reflection
 * amplification; this keeps it small while still tolerating a lost packet or two during a real
 * handshake.
 */
inline constexpr int kPreAuthMaxRtx = 2;
/**
 * A dialer's own handshake before it authenticates (OpenParams::dialer_backoff): resent this many
 * times, the interval doubling from rtx_interval_ms (50 ms up to 3.2 s, ~6.3 s in all), like TCP's SYN
 * retries. A node whose handshake backlog is full drops a hello silently; the dialer's later resend
 * gets in once there is room. Not a reflection vector: it is the dialer's own packet, to the address
 * it chose to dial.
 */
inline constexpr int kPreAuthDialMaxRtx = 6;
/** Liveness window for a connection with no keepalive cadence on either side (cold). */
inline constexpr int64_t kAliveTimeoutMs = 5'000;
/** Keepalive payload: u32 BE sender keepalive interval ms (0 = stopped) + u8 flags. */
inline constexpr size_t kKeepalivePayloadBytes = 5;
/** Receiver replies at once with a keepalive (flags 0) — RX for the sender, NAT both ways. */
inline constexpr uint8_t kKeepaliveFlagEchoRequest = 0x01;
/** Liveness window = max(kAliveTimeoutMs, interval × 5 / 2): ~2 keepalives may be lost. */
inline constexpr int64_t kKeepaliveLivenessNumerator = 5;
inline constexpr int64_t kKeepaliveLivenessDenominator = 2;
/**
 * Cap on a peer-announced keepalive interval. LivenessWindowMs scales with it, so an
 * unbounded peer claim (up to 0xFFFFFFFF ms) would let a peer stretch how long it looks
 * "alive" after going silent, well past any real keepalive config.
 */
inline constexpr uint32_t kMaxPeerKeepaliveIntervalMs = 600'000; // 10 minutes

/**
 * ADP transport policy a deployment may tune (see docs/ops/TUNING.md). Defaults are
 * the k* constants above; wire-format sizes are not tunable.
 */
struct AdpTuning {
  /** Unacked Reliable packets in flight per connection (send window). */
  size_t reliable_window = kDefaultReliableWindow;
  /** Reliable replay window; must be >= reliable_window. */
  size_t replay_window = kDefaultReplayWindow;
  int64_t rtx_interval_ms = kDefaultRtxIntervalMs;
  int max_rtx = kDefaultMaxRtx;
  /** Accepted |peer clock - local clock| for packet timestamps. */
  int64_t skew_ms = kDefaultSkewMs;
  /** A cold (no keepalive) connection silent this long is dead. */
  int64_t alive_timeout_ms = kAliveTimeoutMs;
};
/**
 * Pre-session budget (A-ADV-01, docs/HOST_API.md "Budgets"): what an Endpoint takes from senders it has no keys for,
 * before the handshake's ML-KEM work. Anyone can make a pre-session packet (its HMAC key is public), so these are the
 * limits on strangers. Zero is no limit: a bare one is off; a node's (PeerLinkConfig::budgets) is on by default (v8).
 */
struct PreSessionBudget {
  /**
   * Datagrams naming no association that one source may send per window (each may start one). A source is an IPv4
   * address, or an IPv6 /64 (one host holds a whole /64); its ports do not count. 0: no limit.
   */
  uint32_t per_source = 0;
  /** Sources counted in one window; datagrams from any further source wait for the next window. */
  size_t max_sources = 4096;
  int64_t window_ms = 1000;
  /**
   * Plain (pre-key) datagrams one association takes before it has keys. A handshake's need grows with the RTT (its
   * chunks are resent and acked plain until it is done): ~64 at 100 ms, ~128 at 2 s (docs/ops/TUNING.md). Beyond the
   * budget its datagrams are dropped unread and the handshake ends at its deadline. 0: no limit.
   */
  uint32_t per_association = 0;
};

/** Endpoint::Pump's default per-call datagram budget — see its doc comment. */
inline constexpr size_t kDefaultPumpBudget = 256;

enum class QosClass : uint8_t {
  BestEffort = 0,
  Reliable = 1,
};

enum class PacketType : uint8_t {
  /** Sealed data (the session's keys, a nonce from the packet number): an association's traffic once it has keys. */
  DataBestEffort = 0,
  DataReliable = 1,
  Ack = 2,
  Close = 3,
  /** Sender interval + flags (kKeepalivePayloadBytes); liveness + NAT maintenance (docs/architecture/KEEPALIVE.md). */
  Keepalive = 4,
  /** HMAC'd plain data: the handshake, before the association has session keys. */
  PlainBestEffort = 5,
  PlainReliable = 6,
};
inline constexpr uint8_t kMaxPacketType = static_cast<uint8_t>(PacketType::PlainReliable);

/**
 * Why an association was closed: the first byte of a Close packet's payload (STACK.md § Release compatibility). A
 * v6.0.0 node sends its Close with no payload and ignores the payload of a Close it receives, so a reason is additive
 * in both directions: an empty payload reads as Unspecified. Fields after the reason byte append (readers ignore bytes
 * past the ones they know), and a reason byte this release does not know reads as a refusal without a reason.
 */
enum class CloseReason : uint8_t {
  /** No reason given: an empty payload (every v6.0.0 Close, or a close no reason below fits). */
  Unspecified = 0,
  /** The closer's link table is full (it refused the newcomer, or evicted this idle link to make room). */
  TableFull = 1,
  /** The closer's admission policy refused the association before any handshake. */
  Admission = 2,
  /** The handshake failed on the closer's side. */
  HandshakeFailed = 3,
  /** The closer does not speak the hello's MSH version: `[count u8][version u8 …]`, the ones it does, follow. */
  UnsupportedMshVersion = 4,
  /** The closer is shutting down. */
  Shutdown = 5,
};

/** "table-full", "admission", …; "unspecified"; "unknown" for a byte this release does not know. */
const char* CloseReasonName(CloseReason reason);
/** Whether `reason` is one of the values above (a Close from a later release may carry a byte past them). */
bool IsKnownCloseReason(CloseReason reason);

/** A Close packet's payload, decoded (WireCodec::DecodeClosePayload). */
struct ClosePayload {
  /** As sent: may hold a value past Shutdown (a later release's reason). */
  CloseReason reason = CloseReason::Unspecified;
  /** UnsupportedMshVersion: the MSH versions the closer speaks. */
  std::vector<uint8_t> versions;
};

/** Sealed by the session (no HMAC, no timestamp; the number is the packet number). */
inline constexpr bool IsSealed(PacketType type) {
  return type == PacketType::DataBestEffort || type == PacketType::DataReliable;
}
inline constexpr bool IsReliableData(PacketType type) {
  return type == PacketType::DataReliable || type == PacketType::PlainReliable;
}
inline constexpr bool IsBestEffortData(PacketType type) {
  return type == PacketType::DataBestEffort || type == PacketType::PlainBestEffort;
}

struct AssocId {
  std::array<uint8_t, kAssocIdBytes> bytes{};

  bool operator==(const AssocId& o) const { return bytes == o.bytes; }
  bool operator!=(const AssocId& o) const { return !(*this == o); }
};

struct AssocIdHash {
  size_t operator()(const AssocId& id) const noexcept {
    // FNV-1a in uint64_t so 32-bit Android size_t does not truncate the constants.
    uint64_t h = 14695981039346656037ull;
    for (uint8_t b : id.bytes) {
      h ^= b;
      h *= 1099511628211ull;
    }
    return static_cast<size_t>(h);
  }
};

struct PeerKey {
  std::array<uint8_t, kKeyBytes> bytes{};
};

/** Portable UDP endpoint (no Asio). IPv4 mapped into first 4 bytes when V4. */
struct IpEndpoint {
  enum class Family : uint8_t { V4 = 4, V6 = 6 };

  Family family = Family::V4;
  std::array<uint8_t, 16> addr{};
  uint16_t port = 0;
  /** IPv6 interface scope (sin6_scope_id). Meaningful for fe80::/10; 0 otherwise (A3). */
  uint32_t scope_id = 0;

  static IpEndpoint V4(uint8_t a, uint8_t b, uint8_t c, uint8_t d, uint16_t port) {
    IpEndpoint e;
    e.family = Family::V4;
    e.addr[0] = a;
    e.addr[1] = b;
    e.addr[2] = c;
    e.addr[3] = d;
    e.port = port;
    return e;
  }

  static IpEndpoint V6(const std::array<uint8_t, 16>& bytes, uint16_t port, uint32_t scope_id = 0) {
    IpEndpoint e;
    e.family = Family::V6;
    e.addr = bytes;
    e.port = port;
    e.scope_id = scope_id;
    return e;
  }

  bool operator==(const IpEndpoint& o) const {
    if (family != o.family || port != o.port) {
      return false;
    }
    if (family == Family::V6 && scope_id != o.scope_id) {
      return false;
    }
    const size_t n = family == Family::V4 ? 4 : 16;
    return std::memcmp(addr.data(), o.addr.data(), n) == 0;
  }
  bool operator!=(const IpEndpoint& o) const { return !(*this == o); }
};

struct IpEndpointHash {
  size_t operator()(const IpEndpoint& e) const noexcept {
    size_t h = static_cast<size_t>(e.port) * 1315423911u;
    h ^= static_cast<size_t>(e.scope_id);
    h *= 16777619u;
    const size_t n = e.family == IpEndpoint::Family::V4 ? 4 : 16;
    for (size_t i = 0; i < n; ++i) {
      h ^= e.addr[i];
      h *= 16777619u;
    }
    return h;
  }
};

/** One packet, decoded: for a sealed one, `seq` is its packet number, `payload` the opened plaintext, no timestamp. */
struct WirePacket {
  uint8_t version = kWireVersion;
  PacketType type = PacketType::PlainBestEffort;
  AssocId assoc{};
  uint32_t seq = 0;
  uint32_t timestamp_ms = 0;
  std::vector<uint8_t> payload;
};

struct Message {
  AssocId assoc{};
  uint32_t seq = 0;
  QosClass qos = QosClass::BestEffort;
  /** It came sealed by the session (data), not HMAC'd plain (the handshake). */
  bool sealed = false;
  std::vector<uint8_t> payload;
};

using MessageHandler = std::function<void(const Message&)>;
using PathChangeHandler = std::function<void(const IpEndpoint& from, const IpEndpoint& to)>;

/**
 * Traffic totals for one Endpoint since it was made (all its associations; no per-peer split).
 * Read from any thread with `Endpoint::Stats()`, or a host's `AmpRuntime::DatagramStats()` (docs/HOST_API.md).
 */
struct EndpointStats {
  uint64_t tx_datagrams = 0;
  uint64_t tx_bytes = 0;
  uint64_t rx_datagrams = 0;
  uint64_t rx_bytes = 0;
  /** Received datagrams dropped before any association took them (bad HMAC / decode, unknown). */
  uint64_t rx_rejected = 0;
  /** Reliable data packets sent (first sends only). */
  uint64_t reliable_sent = 0;
  uint64_t retransmits = 0;
  /** Reliable packets given up after the retransmit cap (never acked). */
  uint64_t reliable_lost = 0;
  /** Round trips measured (Ack of a never-retransmitted Reliable packet — Karn) and their sum. */
  uint64_t rtt_samples = 0;
  uint64_t rtt_sum_ms = 0;
  /**
   * Receives that failed with an error other than "nothing ready" (the socket's, or the IO's own: no socket, a
   * socket the poll saw hung up). Each is also handed to the receive error observer (SetReceiveErrorObserver).
   */
  uint64_t rx_errors = 0;
  /** Datagrams dropped by the pre-session budget (PreSessionBudget): over a source's, or over an association's. */
  uint64_t rx_over_source_budget = 0;
  uint64_t rx_over_association_budget = 0;
};

/**
 * One association's Reliable traffic figures (the per-link slice of `EndpointStats`):
 * AmpRuntime::PublishedConnectionStats, LinkStatsView. In L1/Connection.h until v7.8.
 */
struct ConnectionStats {
  uint64_t reliable_sent = 0;
  uint64_t retransmits = 0;
  uint64_t reliable_lost = 0;
  /** Round trips measured (Karn: acks of never-retransmitted packets) and their sum. */
  uint64_t rtt_samples = 0;
  uint64_t rtt_sum_ms = 0;
  /** Smoothed round trip (RFC 6298 SRTT, α = 1/8); -1 before the first sample. */
  int64_t srtt_ms = -1;
  /** Round-trip variation (RFC 6298 RTTVAR, β = 1/4); -1 before the first sample. */
  int64_t rttvar_ms = -1;
  /**
   * The peer's receiver reports on our best-effort packets (v8.2; pp-specs traffic-classes phase 2): reports read,
   * packets they said arrived, and packets between those they did not list (lost, or reordered past the report).
   */
  uint64_t reports_received = 0;
  uint64_t reported_arrived = 0;
  uint64_t reported_lost = 0;
  /**
   * The path's congestion controller (v8.4): the limit it set, bytes per second (0: none — no congestion seen), and the
   * queueing delay it reads (ms over the path's base; -1: not known yet).
   */
  uint64_t path_limit_bytes_per_s = 0;
  int64_t queue_delay_ms = -1;
  /** Its loss on best-effort packets, smoothed (‰), and what arrived as the reports show (bytes/s; 0: not known). */
  uint32_t path_loss_permille = 0;
  uint64_t delivered_bytes_per_s = 0;
  /** The reliable window's congestion limit now (packets; kInitialReliableCwnd …) and the resends a gap made (v9.10). */
  uint32_t reliable_cwnd = static_cast<uint32_t>(kInitialReliableCwnd);
  uint64_t fast_retransmits = 0;
  /** Round trips not counted: their ack was read past its packet's due resend, this side stalled (v9.11). */
  uint64_t stalled_rtt_samples = 0;
};

} // namespace pp::adp
