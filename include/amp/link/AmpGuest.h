#pragma once

#include "amp/L1/Types.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/link/LinkIdentity.h"
#include "amp/link/ProtocolPort.h"
#include "amp/link/Types.h"
#include "common/SerialExecutor.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pp::amp {

class MeshRuntime;

/**
 * What a library hosted on another's Amp node uses (pp-dude capability-repos CR031, step 6; docs/HOST_API.md § The
 * guest view): ports, the lane (posts, timers, the executor), the Amp clock, dial registration, and counts and
 * snapshots to read. Not the node's: the driver, admission, advertising, listen addresses, the refuse-unhandled switch
 * or stopping — those stay with the host that runs the node. A library that runs its own node too (pp-ledger
 * standalone) does the host's part itself, then takes its own runtime's guest, so it has one way in either way.
 *
 * `AmpRuntime::Guest()` makes one; a value, cheap to copy, from any thread. The runtime must outlive it and every port
 * it made, as for `AmpRuntime::Port`: a host stops its guests before it stops the node.
 */
class AmpGuest {
public:
  using IoTask = std::function<void()>;
  using TimerId = uint64_t;

  /** This node's PeerId. */
  const std::string& LocalPeerId() const;

  /** A port for `protocol_id` (AmpRuntime::Port): serve it, open it on a peer's link, warm a peer. */
  std::shared_ptr<ProtocolPort> Port(const std::string& protocol_id, ChannelPolicy policy) const;
  /** A port with a policy per channel class (AmpRuntime::Port; null when empty or a class is named twice). */
  std::shared_ptr<ProtocolPort> Port(const std::string& protocol_id, PortPolicies policies) const;

  /** The lane (AmpRuntime::PostToIo, PostDeferred, PostAfter, CancelTimer, IoExecutor): any thread, never waits for a
   * drive turn but CancelTimer, which returns once the timer can no longer fire. */
  void PostToIo(IoTask task) const;
  void PostDeferred(IoTask task) const;
  TimerId PostAfter(std::chrono::milliseconds delay, IoTask task) const;
  void CancelTimer(TimerId id) const;
  std::shared_ptr<SerialExecutor> IoExecutor() const;
  /** The Amp clock now (ms): every Amp deadline is on it. */
  int64_t NowMs() const;

  /** Where to dial a key (AmpRuntime::RegisterEndpoint): a port's open by that key dials it. */
  Roe<void> RegisterEndpoint(const DialKey& peer_key, const std::string& multiaddr) const;
  Roe<void> RegisterEndpoints(const DialKey& peer_key, const std::vector<std::string>& multiaddrs) const;
  void UnregisterEndpoint(const DialKey& peer_key) const;

  /**
   * To read, any thread: the node's links, whether a key's link is up, its socket's traffic, what budgets refused.
   * CountLinks and the counts never take the io lock; IsConnected and SnapshotByDialKey off the lane answer as the lane
   * last published while the host publishes link state (AmpRuntime::PublishLinkState), else from the table between the
   * lane's turns — they wait for a turn only when nothing is published (AmpRuntime::SnapshotByDialKey, v7.7.1).
   */
  size_t CountLinks() const;
  bool IsConnected(const DialKey& peer_key) const;
  LinkSnapshotEx SnapshotByDialKey(const DialKey& key) const;
  adp::EndpointStats DatagramStats() const;
  PeerLinkBudgetStats BudgetStats() const;

private:
  friend class MeshRuntime;
  explicit AmpGuest(MeshRuntime& runtime) : runtime_(&runtime) {}

  MeshRuntime* runtime_;
};

} // namespace pp::amp
