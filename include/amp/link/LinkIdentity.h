#pragma once

#include "amp/L3/ChannelPolicy.h"
#include "amp/link/Types.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace pp::amp {

/** Opaque stable id for one PeerLink instance (primary LinkTable key). */
struct LinkId {
  uint64_t value = 0;

  bool valid() const { return value != 0; }
  friend bool operator==(LinkId a, LinkId b) { return a.value == b.value; }
  friend bool operator!=(LinkId a, LinkId b) { return !(a == b); }
};

/** Generation-bumping handle — invalid after DropLink of that generation. */
struct LinkHandle {
  LinkId id;
  uint32_t generation = 0;

  bool valid() const { return id.valid() && generation != 0; }
  friend bool operator==(LinkHandle a, LinkHandle b) { return a.id == b.id && a.generation == b.generation; }
  friend bool operator!=(LinkHandle a, LinkHandle b) { return !(a == b); }
};

enum class TransportClass : uint8_t {
  Adp = 0,
  Carrier = 1,
};

/** A024/A026: at most one Connected ADP + one Connected carrier per PeerId. */
struct PeerPresence {
  std::optional<LinkId> adp;
  std::optional<LinkId> carrier;
};

/** Product association key for RegisterEndpoint / EnsureAssociation. */
using DialKey = std::string;

/**
 * How a link reaches its peer — the truth for product path labels: a dialed ADP association, one
 * that came up through a punch (AmpRuntime::BurstDial, either side), or a nested link over a relay
 * carrier.
 */
enum class LinkPathKind : uint8_t { Direct, Punched, Carrier };

/** Expanded snapshot for off-strand queries (no live PeerLink*). */
struct LinkSnapshotEx {
  PeerLinkSnapshot base;
  LinkHandle handle;
  DialKey dial_key;
  std::string peer_id;
  TransportClass transport = TransportClass::Adp;
  LinkPathKind path_kind = LinkPathKind::Direct;
  /** Current ADP remote endpoint (follows path migration); empty for carrier links / no link. */
  std::optional<adp::IpEndpoint> remote;
  /**
   * A carrier link's (path_kind Carrier): the remote endpoint of the direct link it rides on, followed down through
   * carriers that ride carrier links (v9.18). What a host can key a carried peer's network by: the far side of a link
   * it holds, which a PeerId the peer chose cannot change. Empty for other links, and once a link it rode is gone.
   */
  std::optional<adp::IpEndpoint> carrier_remote;
  /** Milliseconds since the last authenticated RX on the association; -1 when unknown. */
  int64_t last_rx_age_ms = -1;
  /**
   * The keepalive tier the link keeps now (v7.8): the highest of the host's mark (MarkWarm / MarkHot), its open
   * channels' ChannelPolicy::keepalive and, for a link carrying nested ones, theirs. None with no link.
   */
  KeepaliveTier keepalive_tier = KeepaliveTier::None;
  /** Dialed for yielding work (LinkWork::Yielding) and not claimed by the host's own since (v9.19). */
  bool yielding = false;
};

} // namespace pp::amp

namespace std {
template <>
struct hash<pp::amp::LinkId> {
  size_t operator()(pp::amp::LinkId id) const noexcept { return std::hash<uint64_t>{}(id.value); }
};
} // namespace std
