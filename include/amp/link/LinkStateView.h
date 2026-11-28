#pragma once

#include "amp/link/LinkIdentity.h"
#include "amp/link/Types.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>

namespace pp::amp {

/**
 * The link plane's state as the io lane last published it (MeshRuntime::PublishLinkState): what GetLinkSnapshot,
 * IsConnected, IsConnectedToPeerId, IsReachable and CountLinks answered at that walk, read on any thread with no io
 * lock. A thread that must not wait for the lane (the UI, inside a platform callback: pp-browser #816) reads this,
 * and redraws when the lane says it changed (MeshRuntime::AddLinkStateListener). Immutable once published.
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
    bool operator==(const KeyState&) const = default;
  };
  /** One peer's IsConnectedToPeerId and IsReachable. */
  struct PeerState {
    bool connected_adp = false;
    bool reachable = false;
    bool operator==(const PeerState&) const = default;
  };

  /** Rises by one with each publish whose state differs from the one before. 0: nothing published yet. */
  uint64_t generation = 0;
  /** CountLinks: links in the table, in any phase. */
  size_t link_count = 0;
  /** Every key a snapshot can say more than Unavailable for: the dial book's, the table's, connected peers' ids. */
  std::unordered_map<DialKey, KeyState> keys;
  /** Every peer with a link in the table. */
  std::unordered_map<std::string, PeerState> peers;

  /** PeerLinkManager::GetLinkSnapshot as published, its backoff counted from `now`. */
  PeerLinkSnapshot GetLinkSnapshot(const DialKey& key,
                                   std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) const {
    PeerLinkSnapshot snap;
    const auto it = keys.find(key);
    if (it == keys.end()) {
      return snap; // Unavailable
    }
    const KeyState& state = it->second;
    snap.phase = state.phase;
    snap.detail = state.detail;
    snap.has_endpoint = state.has_endpoint;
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
    const auto it = keys.find(key);
    return it != keys.end() && it->second.phase == PeerLinkPhase::Connected;
  }
  bool IsConnectedToPeerId(const std::string& peer_id) const {
    const auto it = peers.find(peer_id);
    return it != peers.end() && it->second.connected_adp;
  }
  bool IsReachable(const std::string& peer_id) const {
    const auto it = peers.find(peer_id);
    return it != peers.end() && it->second.reachable;
  }
  /** The same state, whatever the generations. */
  bool SameStateAs(const LinkStateView& other) const {
    return link_count == other.link_count && keys == other.keys && peers == other.peers;
  }
};

} // namespace pp::amp
