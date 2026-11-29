#pragma once

#include "amp/L1/Connection.h"
#include "amp/link/LinkIdentity.h"

#include <cstdint>
#include <optional>
#include <unordered_map>

namespace pp::amp {

/**
 * Each link's connection stats as the io lane last published them (MeshRuntime::PublishLinkState turns it on): for a
 * thread that reads them often and must not wait for the lane — a call's counters and hop health after every task of
 * its owner (pp-browser #816). Rebuilt at each link walk, without a change check or listeners (the stats move all the
 * time), so at most a housekeeping interval old while the lane is active. Immutable once published.
 */
struct LinkStatsView {
  struct Link {
    LinkHandle handle;
    /** PeerLinkManager::LinkConnectionStats: the link's own connection, or for a nested link the one carrying it. */
    std::optional<adp::ConnectionStats> stats;
  };

  /** Rises by one with each publish. 0: nothing published yet. */
  uint64_t generation = 0;
  /** Every link in the table, by LinkId. */
  std::unordered_map<uint64_t, Link> links;
  /** Every dial key bound to a link (its own and its aliases): the link's handle. */
  std::unordered_map<DialKey, LinkHandle> by_dial_key;

  /** LinkConnectionStats(handle) as published: nullopt when that link (that generation of it) is not in the table. */
  std::optional<adp::ConnectionStats> StatsOf(LinkHandle handle) const {
    const auto it = links.find(handle.id.value);
    if (it == links.end() || it->second.handle != handle) {
      return std::nullopt;
    }
    return it->second.stats;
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
