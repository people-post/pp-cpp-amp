#pragma once

// Supported, and stands alone (v7.8): it includes no internal header (L1/Connection.h until then).
#include "amp/L1/Types.h"
#include "amp/link/LinkIdentity.h"

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace pp::amp {

/**
 * Each link's connection stats and snapshot as the io lane last published them (AmpRuntime::PublishLinkState turns it
 * on): for a thread that reads them often and must not wait for the lane — a call's counters and hop health after every
 * task of its owner (pp-browser #816). Rebuilt at each link walk, without a change check or listeners (the stats move
 * all the time), so at most a housekeeping interval old while the lane is active. Immutable once published.
 */
struct LinkStatsView {
  struct Link {
    LinkHandle handle;
    /** PeerLinkManager::LinkConnectionStats: the link's own connection, or for a nested link the one carrying it. */
    std::optional<adp::ConnectionStats> stats;
    /** The link's snapshot (AmpRuntime::SnapshotOf, v7.8). */
    LinkSnapshotEx snapshot;
  };

  /** Rises by one with each publish. 0: nothing published yet. */
  uint64_t generation = 0;
  /** Every link in the table, by LinkId. */
  std::unordered_map<uint64_t, Link> links;
  /** Every dial key bound to a link (its own and its aliases): the link's handle. */
  std::unordered_map<DialKey, LinkHandle> by_dial_key;
  /**
   * GetSnapshotByDialKey for every key that finds a link or is in the dial book (v7.7.1; AmpRuntime::SnapshotByDialKey
   * off the lane). A snapshot's last_rx_age_ms is as old as the view.
   */
  std::unordered_map<DialKey, LinkSnapshotEx> snapshots;
  /** One linked peer's snapshots (v7.7.1). */
  struct Peer {
    /** GetSnapshotByPeerId(peer, Adp) and (peer, Carrier). */
    LinkSnapshotEx adp;
    LinkSnapshotEx carrier;
    /** LinksOfPeer(peer): its Connected links. */
    std::vector<LinkSnapshotEx> connected;
  };
  /** Every peer with a link in the table. */
  std::unordered_map<std::string, Peer> peers;

  /** LinkConnectionStats(handle) as published: nullopt when that link (that generation of it) is not in the table. */
  std::optional<adp::ConnectionStats> StatsOf(LinkHandle handle) const {
    const auto it = links.find(handle.id.value);
    if (it == links.end() || it->second.handle != handle) {
      return std::nullopt;
    }
    return it->second.stats;
  }
  /** AmpRuntime::SnapshotOf(handle) as published: nullopt when that link (that generation of it) is not in the table. */
  std::optional<LinkSnapshotEx> SnapshotOf(LinkHandle handle) const {
    const auto it = links.find(handle.id.value);
    if (it == links.end() || it->second.handle != handle) {
      return std::nullopt;
    }
    return it->second.snapshot;
  }
  /** GetSnapshotByDialKey(key) as published: Unavailable for a key it holds nothing for. */
  LinkSnapshotEx SnapshotByDialKey(const DialKey& key) const {
    if (const auto it = snapshots.find(key); it != snapshots.end()) {
      return it->second;
    }
    LinkSnapshotEx none;
    none.dial_key = key;
    return none;
  }
  /** GetSnapshotByPeerId(peer_id, prefer) as published. */
  LinkSnapshotEx SnapshotByPeerId(const std::string& peer_id, const TransportClass prefer) const {
    if (const auto it = peers.find(peer_id); it != peers.end()) {
      return prefer == TransportClass::Carrier ? it->second.carrier : it->second.adp;
    }
    LinkSnapshotEx none;
    none.peer_id = peer_id;
    return none;
  }
  /** LinksOfPeer(peer_id) as published. */
  std::vector<LinkSnapshotEx> LinksOfPeer(const std::string& peer_id) const {
    if (const auto it = peers.find(peer_id); it != peers.end()) {
      return it->second.connected;
    }
    return {};
  }
  /** The link bound to `key`, as WithLiveLinkByDialKey finds it. */
  std::optional<LinkHandle> LinkByDialKey(const DialKey& key) const {
    const auto it = by_dial_key.find(key);
    if (it == by_dial_key.end()) {
      return std::nullopt;
    }
    return it->second;
  }
};

} // namespace pp::amp
