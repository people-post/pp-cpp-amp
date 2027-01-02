#pragma once

// Supported, and stands alone (v7.8): it includes no internal header (tests/supported_headers checks it).
#include "amp/L1/Types.h"
#include "amp/L3/Capability.h"
#include "amp/L3/Types.h"
#include "amp/link/CodedFailure.h"
#include "common/Error.h"
#include "crypto/Secret.h"
#include "crypto/Types.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pp::amp {

/** Bytes: keys, identities (pp-cpp-crypto's). In the internal L2/Types.h until v7.8, which still names it. */
using ByteVector = pp::crypto::ByteVector;

/**
 * What amp asks an MSH identity to sign, and nothing else (v9.16.0): the bytes of kMshIdentitySignPrefix, then exactly
 * one ML-KEM-768 public key (kMshIdentitySignKemKeyBytes), this side's ephemeral key for one handshake. The prefix is
 * part of what each peer verifies and does not change. A host's own signer can check the shape with
 * IsMshIdentitySignMessage and refuse any other bytes.
 */
inline constexpr std::string_view kMshIdentitySignPrefix = "noise-libp2p-static-key:";
inline constexpr size_t kMshIdentitySignKemKeyBytes = 1184;
inline constexpr size_t kMshIdentitySignMessageBytes = kMshIdentitySignPrefix.size() + kMshIdentitySignKemKeyBytes;
/** An ML-DSA-65 signature: what a signer gives back. */
inline constexpr size_t kMshIdentitySignatureBytes = 3309;

/** True when `message` is kMshIdentitySignPrefix followed by exactly kMshIdentitySignKemKeyBytes bytes. */
bool IsMshIdentitySignMessage(std::span<const uint8_t> message);

/**
 * Signs amp's identity message (above) with the identity's ML-DSA-65 key; gives back the signature
 * (kMshIdentitySignatureBytes). amp calls it synchronously, once per handshake on each side, from its own threads
 * (several links may call it at once), so it is safe to call from any thread and returns promptly: the handshake
 * waits on it. A signer's error text stays with the host: amp fails the handshake with its own text.
 * It does not throw and does not call into amp: amp calls it from inside the handshake's own message handling, so a
 * signer that closed a link or made any other amp call could destroy that handshake under the call.
 */
using MshIdentitySigner = std::function<Roe<ByteVector>(std::span<const uint8_t> message)>;

/**
 * This node's MSH identity: the ML-DSA-65 key pair it proves in each handshake (AmpStack::Create, AmpRuntime). In the
 * internal L2/Types.h until v7.8, which still names it.
 *
 * Give it a signer (`sign`, for instance FromSecretKey) so amp never holds the private key. A handshake is refused
 * before anything is sent when the public key is not ML-DSA-65 size, or when there is no signer and no secret key of
 * that size; since v9.17.0 AmpStack::Create refuses such an identity at start.
 */
struct MshIdentity {
  /**
   * Deprecated since v9.16.0: set `sign` (FromSecretKey holds the key once, wiped). Goes at amp's next major
   * (docs/NEXT_MAJOR.md). Not read when `sign` is set.
   */
  ByteVector ml_dsa_secret_key;
  ByteVector ml_dsa_public_key;
  /** Used for every handshake when set, in place of ml_dsa_secret_key. Copies of the identity share it. */
  MshIdentitySigner sign;

  /**
   * An identity whose signer holds `secret_key` in one place, shared by every copy and wiped when the last copy goes.
   * The signer signs amp's identity message only and refuses any other bytes, so a copy of the identity is no way to
   * have other bytes signed with the key. Refused unless both keys are ML-DSA-65 size.
   */
  static Roe<MshIdentity> FromSecretKey(crypto::SecretBytes secret_key, ByteVector public_key);
};

/** In link/LinkIdentity.h (which includes this header). */
struct LinkHandle;

/** DialKey prefix of AmpRuntime::BurstDial's per-candidate ephemeral dials. */
inline constexpr std::string_view kBurstDialKeyPrefix = "amp:burst:";

/** Ephemeral dial keys never become a link's durable alias (inbound adopt, alias moves). */
inline bool IsEphemeralDialKey(std::string_view key) {
  return key.substr(0, kBurstDialKeyPrefix.size()) == kBurstDialKeyPrefix;
}

inline constexpr const char* kAdpMultiaddrProtocol = "adp";

/**
 * Amp-owned outer circuit carrier for nested A↔B Session ([A024]).
 * Products should use this default via EnableNestedCarrierAccept(true) — do not mint
 * product-namespace aliases.
 */
inline constexpr const char* kAmpCircuitCarrierProtocolId = "/pp-amp/circuit-carrier/1.0.0";

/** Pre-MSH ADP HMAC key (documented constant; upgraded to K_assoc after handshake). */
adp::PeerKey PreSessionPeerKey();

/** Reserved assoc id for MSH handshake before K_assoc is derived. */
adp::AssocId PreSessionAssocId();

/** Stable hex fingerprint for an ML-DSA identity public key (link indexing). */
std::string IdentityPublicKeyFingerprint(const ByteVector& identity_public_key);

enum class PeerLinkPhase {
  Unavailable,
  Idle,
  Dialing,
  Handshaking,
  Connected,
  Backoff,
};

struct PeerLinkSnapshot {
  PeerLinkPhase phase = PeerLinkPhase::Unavailable;
  std::chrono::milliseconds backoff_remaining{0};
  std::string detail;
  bool has_endpoint = false;
  /** True when the connected PeerLink is nested over a circuit/media carrier ([A024]). */
  bool carrier_backed = false;
  std::string multiaddr;
  /**
   * The key's own dial-book record holds an address that is not there by AppendEndpoint alone (v10.3): an append
   * changes nothing this answers. With no appended address, as has_endpoint. Unlike HeldMultiaddr, only the key's own
   * record counts. False by default, the safe side: a reader that finds none finds or registers an address again, and
   * never skips doing so.
   */
  bool has_own_endpoint = false;
};

/**
 * What a stranger or a peer may make this node do (docs/HOST_API.md "Budgets"; docs/ops/TUNING.md). On by default since v8,
 * at a desktop's preset: a host overrides them (by its role — a phone, a serving node), and 0 turns one off (Off()
 * turns them all off). What each refused is in AmpRuntime::BudgetStats. (The layers' own PreSessionBudget and
 * OpenBudget are off when made bare; these are what a node gets.)
 */
struct PeerLinkBudgets {
  /** A-ADV-01: strangers' datagrams before any handshake, per source and per association. */
  adp::PreSessionBudget pre_session{.per_source = 64, .max_sources = 4096, .window_ms = 1000, .per_association = 256};
  /** A-ADV-05: a peer's channel opens. */
  OpenBudget opens{.per_window = 64, .window_ms = 1000};
  /**
   * A-ADV-07: a peer's rekey requests are answered at most once per this long; one sooner waits until then (its
   * asker's rekey completes late, never fails). With it on, a rekey ack nobody here asked for is ignored. 0: no limit.
   */
  std::chrono::milliseconds min_rekey_interval{10'000};

  /** Every limit off (v7.x's default): a test, or a host that budgets elsewhere. */
  static PeerLinkBudgets Off() {
    PeerLinkBudgets off;
    off.pre_session.per_source = 0;
    off.pre_session.per_association = 0;
    off.opens.per_window = 0;
    off.min_rekey_interval = std::chrono::milliseconds{0};
    return off;
  }
};

/** What the budgets (PeerLinkBudgets) turned away, since start. */
struct PeerLinkBudgetStats {
  /** Datagrams over a source's pre-session budget, or over an association's. */
  uint64_t over_source = 0;
  uint64_t over_association = 0;
  /** Channel opens refused over a peer's open budget. */
  uint64_t opens_refused = 0;
  /** Peer rekey requests held for the rekey interval, and rekey acks nobody asked for. */
  uint64_t rekeys_held = 0;
  uint64_t rekey_acks_ignored = 0;
};

/**
 * Whose work a dial or a link is for (docs/architecture/YIELDING.md). `Own`: the host's. `Yielding`: work the host
 * does for others, which gives way to its own: its dials start only with room to spare and never keep one of the
 * host's own dials from starting, and at a full table the host's own dial may take a link only yielding work holds.
 */
enum class LinkWork : uint8_t { Own, Yielding };

/**
 * What a registered address stands on (RegisterEndpoint). `Proved`, the default: the host's user vouches for it (its
 * own configuration, an address it knows). `Unproven`: an address nobody has proved for the peer, such as one another
 * peer named. An address is proved once a dial of this host's to it completes; an `Unproven` registration never takes
 * that back. A failed dial says which proved addresses it tried (LinkEvent::proved_addresses_tried) and what the last
 * one that answered said (LinkEvent::proved_answer).
 */
enum class AddressProof : uint8_t { Proved, Unproven };

/**
 * A yielding dial starts only while the dials in flight, the host's own and yielding ones together, are fewer than
 * `max_concurrent_dials` less this, and more than kYieldingLinkHeadroom of the table's `max_links` slots are free.
 * So with `max_concurrent_dials` of 2 or less, or `max_links` of 4 or less, no yielding dial ever starts.
 */
inline constexpr size_t kYieldingDialHeadroom = 2;
inline constexpr size_t kYieldingLinkHeadroom = 4;

/** What the link caps turned away, and what yielding work gave up, since start (docs/architecture/YIELDING.md). */
struct PeerLinkCapStats {
  /** The host's own dials refused at `max_concurrent_dials` (TooManyConcurrentDials). */
  uint64_t dials_refused_at_cap = 0;
  /** The host's own dials refused at a full table with no yielding link to take (MaxLinksReached). */
  uint64_t dials_refused_table_full = 0;
  /**
   * Inbound associations refused at a full table with no idle link to take (CloseReason::TableFull): each
   * hello refused, so a dialer that resent its hello before it heard the refusal counts more than once.
   */
  uint64_t inbound_refused_table_full = 0;
  /** Yielding dials refused for want of headroom (LinkErr::Yielded). */
  uint64_t yielding_dials_refused = 0;
  /**
   * Yielding links (or yielding dials in flight) taken at a full table: by the host's own dials, or (idle links only)
   * by peers dialing in, directly or over a carrier.
   */
  uint64_t yielding_links_taken = 0;
  /** Dial keys a full book let go for a new key (PeerLinkConfig::dial_book_room). */
  uint64_t dial_keys_let_go = 0;
  /** Registrations of a new key refused at a full book that had to keep every key ("amp link: dial book full"). */
  uint64_t dial_keys_refused = 0;
};

/** Why a dial, an association or a channel's open failed (the code of LinkRoe / ChannelRoe). */
enum class LinkErr : int32_t {
  Ok = 0,
  EndpointNotRegistered,
  DialInBackoff,
  TooManyConcurrentDials,
  MaxLinksReached,
  AssociationNotReady,
  LinkNotFound,
  NestedCarrierIncomplete,
  DialTimeout,
  HandshakeFailed,
  TransportFailed,
  DualDialLost,
  ChannelOpenFailed,
  /** The peer speaks another wire version (its version negotiation reply). */
  VersionMismatch,
  Generic,
  /**
   * Yielding work gave way (v9.19): a yielding dial with no headroom to start, or one in flight, or a yielding link,
   * that the host's own dial took at a full table.
   */
  Yielded,
};
using LinkFailure = CodedFailure<LinkErr>;
/** A dial's or an association's result. */
using LinkRoe = CodedRoe<void, LinkErr>;
/** An open's result: the channel's id (open on the wire; AwaitChannelOpen says when the peer took it). */
using ChannelRoe = CodedRoe<uint32_t, LinkErr>;
using LinkCb = std::function<void(LinkRoe)>;
using ChannelCb = std::function<void(ChannelRoe)>;
/**
 * A peer opened a channel of a protocol this node serves (AmpRuntime::SetProtocolHandler): the link it came on (bind
 * it there: AmpRuntime::BindChannel(LinkHandle, …)), the peer's PeerId and the channel's id. On the io lane. No
 * PeerLink& (ADR_LINK_PLANE).
 */
using ProtocolHandler = std::function<void(LinkHandle handle, const std::string& remote_peer_id, uint32_t channel_id)>;
/**
 * A peer's capability offer arrived (AmpRuntime::SetCapabilityHandler). On the io lane.
 */
using CapabilityHandler =
    std::function<void(LinkHandle handle, const std::string& remote_peer_id, const CapabilityPayload& remote)>;
/**
 * Which remote peers are told this node's listen addresses in the capability offer
 * (AmpRuntime::SetListenAddrDisclosure): asked on the io lane with the remote PeerId (empty when not known); must be
 * cheap and thread-safe. Empty: every peer.
 */
using ListenAddrDisclosure = std::function<bool(const std::string& remote_peer_id)>;
/** Told the PeerId of a link that became Connected (AmpRuntime::AddPeerConnectedListener). */
using PeerConnectedListener = std::function<void(const std::string& remote_peer_id)>;
using PeerConnectedListenerId = uint64_t;

struct PeerLinkConfig {
  /**
   * Links in the table at once, dialed and inbound. At it, the host's own dial takes a link only yielding work holds
   * (LinkWork) or fails MaxLinksReached; an inbound association evicts the inbound link idle longest or is refused.
   */
  size_t max_links = 48;
  /**
   * Cap on inbound links still Handshaking, separate from and smaller than max_links: a flood of
   * cheap forged-source inbound attempts must not fill the whole table and starve outbound dials
   * or already-Connected links of a slot.
   */
  size_t max_pending_inbound = 16;
  /**
   * The host's own dials in flight at once; past it a dial fails TooManyConcurrentDials. Yielding dials
   * (LinkWork::Yielding) are not counted against it: they start only below it less kYieldingDialHeadroom, all dials
   * counted, so the dials in flight together stay under twice it less that headroom. A dial whose candidate is a host
   * name is in flight from the moment its name is asked for.
   */
  size_t max_concurrent_dials = 6;
  /**
   * The dial book's room past the keys its links and dials can keep. The book holds at most max_links + 2 x
   * max_concurrent_dials + dial_book_room keys (RegisterEndpoint, RegisterEndpoints; a sum that stops at the type's
   * most): with links and dials at their caps, this many more; with fewer links up, more of the book is idle keys. A
   * new key in a full book takes the place of the key used least recently (registered, or connected by a dial) that the
   * book need not keep, one with no proved address before one with: the book keeps a key with a Connected link under it
   * (a link holds one key), a dial in flight, or its name being asked for. A key that leaves takes its addresses,
   * backoff and last error with it: a dial to it is refused EndpointNotRegistered until it is registered again. When
   * the book must keep every key, the new one is refused ("amp link: dial book full"). The links and dials under their
   * caps leave room, so that is only in short windows until the next Tick, where a key is kept past the caps: an ADP
   * link whose peer closed it keeps its key though it no longer counts against max_links, and a dial between a failed
   * candidate and its next keeps its key though it no longer counts among the dials. More than 0
   * (ValidatePeerLinkConfig). A host that books more idle keys than the book holds (every contact or relay it might
   * dial) sees the ones it used least go, and registers a key again before it dials it.
   */
  size_t dial_book_room = 1024;
  /**
   * A dial's handshake budget. A host name's resolution has the same, within the dial's end (dial_attempt_timeout): a
   * name not resolved in it fails its candidate, and the answer, when it comes, is kept for the next dial. More than 0
   * and at most 1 hour (ValidatePeerLinkConfig).
   */
  std::chrono::milliseconds dial_timeout{8000};
  /**
   * Per-candidate handshake budget while a candidate the dial has not tried is left, as long as this one has not
   * answered; one that answers keeps dial_timeout. A yielding dial (LinkWork::Yielding) has it at its last candidate
   * too. However many candidate lists are registered while a dial is out, its attempts that nobody answers end by
   * what one list of the most candidates a key holds (16) takes when none answers: dial_timeout + 15 x
   * dial_attempt_timeout from its start, or at 0 (no short budget, every candidate has dial_timeout) 16 x dial_timeout
   * (docs/architecture/STACK.md). Candidates that name a host share that time: a lookup ends at the dial's end at the
   * latest, and no candidate begins at or after it, so names whose lookups take the time leave none to the candidates
   * after them.
   */
  std::chrono::milliseconds dial_attempt_timeout{800};
  /**
   * A key's dial failed: no new dial before the backoff. It starts at dial_failure_backoff_initial
   * and doubles with each failure in a row up to dial_failure_backoff, with ±20 % jitter so a herd
   * refused together does not come back together; cleared by a fresh address or a success.
   */
  std::chrono::milliseconds dial_failure_backoff{30000};
  std::chrono::milliseconds dial_failure_backoff_initial{1000};
  /** How long a hostname candidate's resolved address is dialed before it is resolved again. */
  std::chrono::milliseconds host_resolution_ttl{60000};
  /** Outbound keepalive interval for MarkHot links (NAT refresh). */
  std::chrono::milliseconds keepalive_hot_interval{20000};
  /** Outbound keepalive interval for MarkWarm links. */
  std::chrono::milliseconds keepalive_warm_interval{60000};
  /**
   * After OnNetworkChanged: a Connected ADP link with no authenticated RX within this long is
   * evicted (reason network-changed); it is re-probed every quarter of it meanwhile.
   */
  std::chrono::milliseconds network_change_grace{2000};
  /**
   * A Connected ADP link that has sent data and heard nothing authenticated back for unanswered_send_window, whatever
   * its keepalive tier, is probed as VerifyLink does and evicted (`unresponsive`) if the probe goes unanswered within
   * network_change_grace: a peer that vanished while a link sends to it is let go in ~17 s, not after a hot link's
   * 50 s window. A peer that only receives answers the probe. Off: probe_unanswered_sends false (or a window of 0).
   */
  bool probe_unanswered_sends = true;
  /**
   * How long a link's sends may go unanswered before it is probed (v9.7). Both ends of a link must be as patient: an end
   * that let go discards the other's later packets without a word, so the other learns only from its own window. 15 s
   * rides through a short outage of the sender's own network (a tunnel, a slow handover) and frees a vanished peer in
   * ~17 s; shorter frees faster and turns a longer outage into a redial (docs/architecture/KEEPALIVE.md).
   */
  std::chrono::milliseconds unanswered_send_window{15000};
  /** When set, derives remote PeerId string from authenticated MSH identity key. */
  std::function<std::string(const ByteVector& identity_public_key)> peer_id_from_identity;

  /** ADP transport tuning for every link's connection (docs/ops/TUNING.md). */
  adp::AdpTuning adp;
  /** Channel-mux tuning for every link (docs/ops/TUNING.md). */
  MuxTuning mux;
  /** Limits on strangers and peers (A-ADV-01/05/07); all off by default in v7.x. */
  PeerLinkBudgets budgets;
  /**
   * The device's uplink, bytes per second, shared by every link (pp-specs traffic-classes, phase 2): past it frames
   * wait and go by class across links, and best-effort ones past their deadline are dropped. 0 (the default): no
   * limit. AmpRuntime::SetUplinkRate changes it while running.
   */
  uint64_t uplink_bytes_per_s = 0;
  /**
   * Each path's delay-based congestion controller sets the uplink's rate while it sees congestion (v8.4; pp-specs
   * traffic-classes TC006): it acts only then, and tier 3 stands back as delay starts to rise. Off: only
   * uplink_bytes_per_s limits.
   */
  bool congestion_control = true;
  /**
   * The share of the uplink's rate (0–1) what this side relays for others may take while the uplink is limited
   * (pp-specs traffic-classes TC008, v9.1): relayed frames keep their class and go after this side's own of their
   * tier. 1 (the default): no bound. A user's device sets a bounded share; a relaying node its service's.
   */
  double forwarded_share = 1.0;
};

/**
 * Check a config's tunables for values that cannot work together (e.g. a replay
 * window smaller than the send window stalls delivery after a loss). AmpStack::Create
 * refuses an invalid config; a host may call it first to say why.
 */
Roe<void> ValidatePeerLinkConfig(const PeerLinkConfig& config);

/** Why waiting for a channel to open ended without it (AmpRuntime::AwaitChannelOpen; docs/HOST_API.md). */
enum class ChannelOpenErr : int32_t {
  Ok = 0,
  /** The peer refused the open (another refusal than RefusedNoHandler) or the channel ended before it opened. */
  Refused,
  /** The link the channel was opened on is gone, and the channel with it. */
  LinkGone,
  /** The time ran out before the channel opened; AwaitChannelOpen then resets it (no half-open channel is left). */
  Timeout,
  /** The peer serves no such protocol (v7.2; Refused before). */
  RefusedNoHandler,
};
/** The channel's id once it is open, or why it did not open. */
using ChannelOpenRoe = CodedRoe<uint32_t, ChannelOpenErr>;
using ChannelOpenCb = std::function<void(ChannelOpenRoe)>;

} // namespace pp::amp
