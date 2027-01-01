#pragma once

#include "amp/link/LinkIdentity.h"
#include "amp/link/Types.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace pp::amp {

/**
 * The link plane's state as the io lane last published it (AmpRuntime::PublishLinkState): what GetLinkSnapshot,
 * IsConnected, ConnectedLinkFor, IsConnectedToPeerId, IsReachable and CountLinks answered at that walk, read on any
 * thread with no io lock. A thread that must not wait for the lane (the UI, inside a platform callback) reads this,
 * and redraws when the lane says it changed (AmpRuntime::AddLinkStateListener). Immutable once published.
 *
 * At most a housekeeping interval old while the lane is active; a backoff ends on time (it is kept as a deadline).
 */
struct LinkStateView {
  /** One dial key's GetLinkSnapshot, with its backoff as a deadline. */
  struct KeyState {
    PeerLinkPhase phase = PeerLinkPhase::Unavailable;
    std::chrono::steady_clock::time_point backoff_until{};
    std::string detail;
    bool has_endpoint = false;
    bool carrier_backed = false;
    std::string multiaddr;
    /** ConnectedLinkFor's link when Connected (v7.7.1); invalid otherwise. */
    LinkHandle connected_link;
    /** PeerLinkSnapshot::has_own_endpoint (v10.3). */
    bool has_own_endpoint = false;
    bool operator==(const KeyState&) const = default;
  };
  /** One peer's IsConnectedToPeerId and IsReachable, and its connected link by GetSnapshotByPeerId per transport. */
  struct PeerState {
    bool connected_adp = false;
    bool reachable = false;
    /** GetSnapshotByPeerId(peer, Adp): its link is ADP and Connected (presence prefers ADP). */
    bool snapshot_adp_connected = false;
    /** GetSnapshotByPeerId(peer, Carrier): its link is a relay carrier's and Connected. */
    bool snapshot_carrier_connected = false;
    bool operator==(const PeerState&) const = default;
  };

  /**
   * The dial book's part, each booked key as it stands with no link: shared by every publish until the book changes
   * (a key booked or gone, an active address, a backoff of the host's own dials, a last error), so a publish for a
   * link event costs the links, not the book.
   */
  struct BookPart {
    std::unordered_map<DialKey, KeyState> keys;
    /** PreferredMultiaddr for every key it answers for (a dial key, or a peer id in the dial book). */
    std::unordered_map<std::string, std::string> preferred_multiaddrs;
    /** HeldMultiaddr for every key it answers for (v10.3). */
    std::unordered_map<std::string, std::string> held_multiaddrs;
    /** The booked keys whose record names each peer id: a link to that peer can speak for them. */
    std::unordered_map<std::string, std::vector<DialKey>> keys_by_peer_id;
    bool operator==(const BookPart&) const = default;
  };

  /** Rises by one with each publish whose state differs from the one before. 0: nothing published yet. */
  uint64_t generation = 0;
  /** CountLinks: links in the table, in any phase. */
  size_t link_count = 0;
  /**
   * The keys a link speaks for, ahead of `book`: the table's dial keys, linked peers' ids, and the booked keys whose
   * record names a peer with a link. Any other key a snapshot can say more than Unavailable for is in `book`.
   */
  std::unordered_map<DialKey, KeyState> keys;
  /** Every peer with a link in the table. */
  std::unordered_map<std::string, PeerState> peers;
  /** The dial book's part (never null). */
  std::shared_ptr<const BookPart> book = std::make_shared<const BookPart>();

  /** A key's state: what a link says for it, else the book's; null when neither has it (Unavailable). */
  const KeyState* FindKey(const DialKey& key) const {
    if (const auto it = keys.find(key); it != keys.end()) {
      return &it->second;
    }
    if (const auto it = book->keys.find(key); it != book->keys.end()) {
      return &it->second;
    }
    return nullptr;
  }

  /** AmpRuntime::GetLinkSnapshot as published, its backoff counted from `now`. */
  PeerLinkSnapshot GetLinkSnapshot(const DialKey& key,
                                   std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) const {
    PeerLinkSnapshot snap;
    const KeyState* found = FindKey(key);
    if (!found) {
      return snap; // Unavailable
    }
    const KeyState& state = *found;
    snap.phase = state.phase;
    snap.detail = state.detail;
    snap.has_endpoint = state.has_endpoint;
    snap.has_own_endpoint = state.has_own_endpoint;
    snap.carrier_backed = state.carrier_backed;
    snap.multiaddr = state.multiaddr;
    if (state.phase == PeerLinkPhase::Backoff) {
      if (state.backoff_until > now) {
        snap.backoff_remaining = std::chrono::duration_cast<std::chrono::milliseconds>(state.backoff_until - now);
      } else {
        snap.phase = PeerLinkPhase::Idle; // the backoff ran out since: the lane would now say Idle
      }
    }
    return snap;
  }
  bool IsConnected(const DialKey& key) const {
    const KeyState* state = FindKey(key);
    return state && state->phase == PeerLinkPhase::Connected;
  }
  /** AmpRuntime::ConnectedLinkFor as published (v7.7.1). */
  std::optional<LinkHandle> ConnectedLinkFor(const DialKey& key) const {
    const KeyState* state = FindKey(key);
    if (!state || state->phase != PeerLinkPhase::Connected) {
      return std::nullopt;
    }
    return state->connected_link;
  }
  bool IsConnectedToPeerId(const std::string& peer_id) const {
    const auto it = peers.find(peer_id);
    return it != peers.end() && it->second.connected_adp;
  }
  bool IsReachable(const std::string& peer_id) const {
    const auto it = peers.find(peer_id);
    return it != peers.end() && it->second.reachable;
  }
  /** AmpRuntime::PreferredMultiaddr as published. */
  std::optional<std::string> PreferredMultiaddr(const std::string& peer) const {
    const auto it = book->preferred_multiaddrs.find(peer);
    if (it == book->preferred_multiaddrs.end()) {
      return std::nullopt;
    }
    return it->second;
  }
  /** AmpRuntime::HeldMultiaddr as published (v10.3). */
  std::optional<std::string> HeldMultiaddr(const std::string& peer) const {
    const auto it = book->held_multiaddrs.find(peer);
    if (it == book->held_multiaddrs.end()) {
      return std::nullopt;
    }
    return it->second;
  }
  /** GetSnapshotByPeerId(peer, Adp) shows a Connected ADP link. */
  bool SnapshotAdpConnected(const std::string& peer) const {
    const auto it = peers.find(peer);
    return it != peers.end() && it->second.snapshot_adp_connected;
  }
  /** GetSnapshotByPeerId(peer, Carrier) shows a Connected carrier link. */
  bool SnapshotCarrierConnected(const std::string& peer) const {
    const auto it = peers.find(peer);
    return it != peers.end() && it->second.snapshot_carrier_connected;
  }
  /** The same state, whatever the generations. */
  bool SameStateAs(const LinkStateView& other) const {
    return link_count == other.link_count && keys == other.keys && peers == other.peers &&
           (book == other.book || *book == *other.book);
  }
};

} // namespace pp::amp
