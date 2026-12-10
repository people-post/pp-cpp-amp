// Testing (docs/HOST_API.md § The headers): for tests only — a host's production code never calls these. They make a
// link or a channel fail the way the network or a peer makes it fail, which no supported call does on purpose.
#pragma once

#include "amp/link/LinkIdentity.h"
#include "common/Error.h"

#include <cstdint>

namespace pp::amp {

class MeshRuntime;
/** As link/AmpRuntime.h names it (the class keeps its old name until v8). */
using AmpRuntime = MeshRuntime;

namespace testing {

/** How LoseAssociation ends a link's association. */
enum class AssociationLoss : uint8_t {
  /** As a local close: the peer is sent a Close and drops its end at once. */
  TellPeer,
  /**
   * Without a word (a NAT rebind, a crash, a path that died): the peer keeps its end until its liveness window ends or
   * something it sends finds nothing here — a stale link on the peer's side.
   */
  Silent,
};

/**
 * The association under `link` ends below the link plane, as a NAT rebind, an eviction or a dead path ends it — not as
 * the host asks (AmpRuntime::RequestDropLink): the runtime learns of it as it learns of a real loss (the link drops,
 * reason ConnectionClosed, at the next turn). False when the link is gone, already lost its association, or is
 * carrier-backed (it has none of its own: lose the carrier's). Takes the io lock: any thread, waiting for the turn off
 * the lane.
 */
bool LoseAssociation(AmpRuntime& runtime, LinkHandle link, AssociationLoss how = AssociationLoss::TellPeer);

/**
 * The channel `channel_id` on `link` is closed from below — by its mux, with no ChannelSession on this side asked or
 * told: the peer is sent a CLOSE (its session ends, PeerClosed), and this side's channel is Closing until the peer's
 * answer. What a peer whose session went away without a word, or a test of the far end's handling, needs. An error
 * when the link is gone or has no such channel. Takes the io lock: any thread, waiting for the turn off the lane.
 */
Roe<void> CloseChannelFromBelow(AmpRuntime& runtime, LinkHandle link, uint32_t channel_id);

} // namespace testing
} // namespace pp::amp
