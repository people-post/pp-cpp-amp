#pragma once

#include "amp/L1/Types.h"
#include "amp/link/LinkIdentity.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace pp::amp {

/** Why Amp dropped a link. */
enum class LinkDropReason : uint8_t {
  Unknown = 0,
  /** ADP Connection closed (Close received or local close). */
  ConnectionClosed,
  /** Cold ADP link with no authenticated RX within kAliveTimeoutMs. */
  ConnectionDead,
  /** Nested link's carrier channel closed / orphaned. */
  CarrierClosed,
  DualDialLost,
  HandshakeFailed,
  HandshakeTimeout,
  TransportFailed,
  DialAborted,
  /** Non-Connected occupant displaced by a fresh dial or alias adoption. */
  Displaced,
  /** Product asked to drop it (RequestDropLink — e.g. stale link after the peer changed network). */
  Requested,
  /** Local network changed and the link did not answer a probe within the grace (OnNetworkChanged). */
  NetworkChanged,
  /** This side is shutting down (CloseAllLinks / AmpRuntime::Stop); each peer was told. */
  LocalShutdown,
  /** The link table was full: this idle inbound link made room for a new peer (its peer was told). */
  IdleEvicted,
  /** Asked to prove it is alive (VerifyLink), the link did not answer a probe within the grace. */
  Unresponsive,
  /** The dialed peer speaks another wire version (its version negotiation reply). */
  VersionMismatch,
  /** The link table was full: this link, held by yielding work only, made room for the host's own dial (v9.19). */
  Yielded,
};

inline const char* LinkDropReasonName(const LinkDropReason reason) {
  switch (reason) {
    case LinkDropReason::IdleEvicted:
      return "idle-evicted";
    case LinkDropReason::Unresponsive:
      return "unresponsive";
    case LinkDropReason::VersionMismatch:
      return "version-mismatch";
    case LinkDropReason::Yielded:
      return "yielded";
    case LinkDropReason::Unknown:
      return "unknown";
    case LinkDropReason::ConnectionClosed:
      return "connection-closed";
    case LinkDropReason::ConnectionDead:
      return "connection-dead";
    case LinkDropReason::CarrierClosed:
      return "carrier-closed";
    case LinkDropReason::DualDialLost:
      return "dual-dial-lost";
    case LinkDropReason::HandshakeFailed:
      return "handshake-failed";
    case LinkDropReason::HandshakeTimeout:
      return "handshake-timeout";
    case LinkDropReason::TransportFailed:
      return "transport-failed";
    case LinkDropReason::DialAborted:
      return "dial-aborted";
    case LinkDropReason::Displaced:
      return "displaced";
    case LinkDropReason::Requested:
      return "requested";
    case LinkDropReason::NetworkChanged:
      return "network-changed";
    case LinkDropReason::LocalShutdown:
      return "local-shutdown";
  }
  return "unknown";
}

/**
 * Which side of a version mismatch is older, so the product can say who must update (STACK.md § Release compatibility).
 */
enum class VersionSkew : uint8_t {
  /** Not known: the peer named no versions, or some above ours and some below. */
  Unknown = 0,
  /** Every version the peer speaks is below ours: the peer must update. */
  PeerOlder = 1,
  /** Every version the peer speaks is above ours: this side must update. */
  PeerNewer = 2,
};

inline const char* VersionSkewName(const VersionSkew skew) {
  switch (skew) {
    case VersionSkew::PeerOlder:
      return "peer-older";
    case VersionSkew::PeerNewer:
      return "peer-newer";
    case VersionSkew::Unknown:
      return "unknown";
  }
  return "unknown";
}

/** PeerNewer when every one of `theirs` is above `ours`, PeerOlder when every one is below, else Unknown. */
inline VersionSkew CompareVersions(const uint8_t ours, const std::vector<uint8_t>& theirs) {
  if (theirs.empty()) {
    return VersionSkew::Unknown;
  }
  bool all_above = true;
  bool all_below = true;
  for (const uint8_t v : theirs) {
    all_above = all_above && v > ours;
    all_below = all_below && v < ours;
  }
  return all_above ? VersionSkew::PeerNewer : all_below ? VersionSkew::PeerOlder : VersionSkew::Unknown;
}

/** The version a mismatch was found in. */
enum class VersionLayer : uint8_t {
  /** The L1 wire version (the packet's first nibble; the peer's version negotiation reply). */
  Wire = 0,
  /** The MSH handshake version (the hello's version byte; the responder's Close names its versions). */
  Msh = 1,
};

inline const char* VersionLayerName(const VersionLayer layer) {
  return layer == VersionLayer::Msh ? "msh" : "wire";
}

/** A version mismatch, as a link found it (LinkEvent::version_mismatch). */
struct VersionMismatchInfo {
  VersionLayer layer = VersionLayer::Wire;
  /** The version this side speaks. */
  uint8_t ours = 0;
  /** The versions the peer said it speaks (from its version negotiation, hello or Close). */
  std::vector<uint8_t> theirs;
  /** CompareVersions(ours, theirs): who must update. */
  VersionSkew skew = VersionSkew::Unknown;
};

/**
 * What the peer said that ended a dial's attempt (DialAnswer::kind). Each is a packet that came from the address the
 * attempt went to, on that attempt's own association.
 */
enum class DialAnswerKind : uint8_t {
  /**
   * A Close (LinkEvent::peer_close_reason, its reason byte; DialAnswer::unknown_close_reason). Not authenticated: a
   * Close during a dial is HMAC'd with the public pre-session key.
   */
  Close,
  /**
   * A reply naming versions we do not speak: the wire's version negotiation (no HMAC at all) or the peer's hello
   * naming another MSH version (HMAC'd with the public pre-session key). Not authenticated.
   */
  VersionReply,
  /**
   * A handshake message from the peer that failed: its hello, payload or Finished did not decode, its identity
   * signature did not verify, its payload's KEM key is not its hello's, its Finished does not match the transcript, it
   * is of an MSH message type this release does not know, or its pieces (MSH chunks) do not make a message. Not
   * authenticated: it is the message that failed to be.
   */
  HandshakeMessage,
  /** The handshake completed as another identity than the one dialed. Authenticated: its signature verified. */
  OtherIdentity,
};

inline const char* DialAnswerKindName(const DialAnswerKind kind) {
  switch (kind) {
    case DialAnswerKind::Close:
      return "close";
    case DialAnswerKind::VersionReply:
      return "version-reply";
    case DialAnswerKind::HandshakeMessage:
      return "handshake-message";
    case DialAnswerKind::OtherIdentity:
      return "other-identity";
  }
  return "unknown";
}

/** An attempt of a dial that went to an address proved for the peer and ended on the peer's word (LinkEvent). */
struct DialAnswer {
  /** The address the attempt went to, as dialed: proved for the peer when the attempt started. */
  std::string address;
  DialAnswerKind kind = DialAnswerKind::Close;
  /** That attempt's failure, as LinkEvent::reason reads one. */
  LinkDropReason reason = LinkDropReason::Unknown;
  /**
   * Close: the reason its Close gave, one of adp::CloseReason's values; Unspecified for no reason (an empty payload)
   * and for a reason byte this release does not know. Unspecified for the other kinds.
   */
  adp::CloseReason peer_close_reason = adp::CloseReason::Unspecified;
  /** Close: the reason byte as sent, when it is one this release does not know (adp::IsKnownCloseReason). */
  std::optional<uint8_t> unknown_close_reason;
  /** VersionReply, and a Close naming the MSH versions the peer speaks: which, and who must update. */
  std::optional<VersionMismatchInfo> version_mismatch;
};

/**
 * Link lifecycle event (ADR_LINK_PLANE: no PeerLink&). Delivered via the completion poster
 * (AmpRuntime::PostToIo) — never on the link's own callback stack.
 */
struct LinkEvent {
  enum class Kind : uint8_t {
    /** Link reached Connected and won dual-dial adoption. */
    Connected,
    /** Link removed from the table; `reason` set. */
    Dropped,
    /**
     * ADP remote endpoint migrated: a fresh packet from a new address once the association is authenticated (its
     * binder key upgraded). Before that an association sends where it was opened to (accepted: where its first
     * datagram came from), so a dial whose peer answers from another address is Connected at the address dialed, and
     * PathChanged follows at the first authenticated packet from the answering one.
     */
    PathChanged,
    /**
     * A dial ended without a link after every dial-book candidate was tried (not a dial this side
     * aborted). `dial_key`, `peer_id` (the dial book's, when known) and `reason` are set — what the
     * peer's reachability can be judged by; a per-candidate miss is only a `Dropped` attempt.
     */
    DialFailed,
  };

  Kind kind = Kind::Connected;
  LinkHandle handle;
  DialKey dial_key;
  /** Authenticated remote PeerId; empty if the link never finished MSH. */
  std::string peer_id;
  TransportClass transport = TransportClass::Adp;
  LinkPathKind path_kind = LinkPathKind::Direct;
  bool outbound = false;
  /**
   * An inbound ADP link (not outbound, not carrier-backed) whose first datagram came from an endpoint this host's socket
   * had sent nothing to in the last 10 minutes: no NAT state this host made let it in, so the remote reached it
   * unasked (v9.12). False otherwise; while the socket's memory of endpoints is over its cap, false too.
   */
  bool unasked = false;
  /** ADP remote endpoint (new endpoint for PathChanged). Empty for carrier links. */
  std::optional<adp::IpEndpoint> remote;
  /** PathChanged only: endpoint before the migration. */
  std::optional<adp::IpEndpoint> previous_remote;
  /** Dropped and DialFailed. */
  LinkDropReason reason = LinkDropReason::Unknown;
  /** Dropped only: link had reached Connected before (false = failed / aborted attempt). */
  bool was_connected = false;
  /** Dropped only, ADP: ms since last authenticated RX; -1 if none / carrier. */
  int64_t last_rx_age_ms = -1;
  /**
   * Dropped only, ADP: the keepalive cadence the link ran at (the larger of ours and the peer's),
   * 0 if neither side kept it alive. A `ConnectionDead` drop at 0 is an idle link timing out — not
   * evidence the peer is gone; above 0 its echo requests went unanswered.
   */
  uint32_t keepalive_interval_ms = 0;
  /**
   * Dropped and DialFailed with reason VersionMismatch: which version, ours and the peer's, and who must update.
   * Unset otherwise.
   */
  std::optional<VersionMismatchInfo> version_mismatch;
  /**
   * Dropped and DialFailed, ADP: why the peer closed the association, from its Close. Unspecified when it sent
   * none, gave no reason (a v6.0.0 peer), or this side closed it.
   */
  adp::CloseReason peer_close_reason = adp::CloseReason::Unspecified;
  /**
   * The link, or for DialFailed the dial, was yielding work's when this happened (LinkWork::Yielding, not claimed by
   * the host's own work; docs/architecture/YIELDING.md). A yielding dial gives up an address that has not answered
   * within dial_attempt_timeout, and a yielding link gives way to the host's own work, so such a failure or drop says
   * less about the peer than the host's own does (v9.21).
   */
  bool yielding = false;
  /**
   * DialFailed: the addresses this dial's attempts went to that were proved for the peer as each attempt started
   * (AddressProof: registered as proved, or where a dial of this host's completed), in the order tried. Empty: it
   * tried only addresses nobody had proved.
   */
  std::vector<std::string> proved_addresses_tried;
  /**
   * Whether this host took an authenticated packet from a peer outside its local networks (an address in none of the
   * fixed local ranges nor in the networks set by AmpRuntime::SetAttachedNetworks, which lists both):
   * - DialFailed: between the dial's start and its end, of the family of each address in `proved_addresses_tried`
   *   (false when that is empty);
   * - Dropped of a link that had connected: after this link last heard its peer, of this link's family.
   * False otherwise, and for carried links (a carrier's link, path_kind Carrier). A time read from the host's clock
   * that lies ahead of now counts as not heard.
   */
  bool heard_outside = false;
  /**
   * DialFailed: the last attempt of this dial that went to an address proved for the peer as it started (as in
   * `proved_addresses_tried`) and that ended on the peer's word: a packet from that address, on that attempt's own
   * association (every packet the association took came from there; adp::Connection::TookOnlyFromOpenedAddress says
   * how addresses compare), that was a Close, a reply naming versions we do not speak, a handshake message that failed
   * (one that did not decode or verify, of an MSH message type this release does not know, or pieces that do not make
   * a message), or a handshake completed as another identity (DialAnswerKind) — with what it said. A failure on this
   * side (its identity, its own key, message or secret), a timeout and a send with no route are not the peer's word.
   * Unset when no attempt of the dial ended so. A later attempt that ended otherwise (an unproven address, or silence)
   * leaves it as it was: `reason` is then the last attempt's, not this one's.
   */
  std::optional<DialAnswer> proved_answer;
};

inline const char* LinkEventKindName(const LinkEvent::Kind kind) {
  switch (kind) {
    case LinkEvent::Kind::Connected:
      return "connected";
    case LinkEvent::Kind::Dropped:
      return "dropped";
    case LinkEvent::Kind::PathChanged:
      return "path-changed";
    case LinkEvent::Kind::DialFailed:
      return "dial-failed";
  }
  return "unknown";
}

using LinkEventListener = std::function<void(const LinkEvent& event)>;
using LinkEventListenerId = uint64_t;

/**
 * A channel opened on a link (v9.12): one this host opened (`outbound`), or one a peer opened that a protocol handler
 * of this host's took. What a host's list of the parties it talks to reads "why" from. Not told: the capability
 * channel, and a peer's open no handler took.
 */
struct ChannelOpenEvent {
  LinkHandle handle;
  /** The link's authenticated remote PeerId; empty on a link that never finished MSH. */
  std::string peer_id;
  std::string protocol_id;
  bool outbound = false;
};
using ChannelOpenListener = std::function<void(const ChannelOpenEvent& event)>;
using ChannelOpenListenerId = uint64_t;

} // namespace pp::amp
