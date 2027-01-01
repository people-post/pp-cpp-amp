#pragma once

#include "amp/L1/Types.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/TrafficClass.h"
#include "amp/link/LinkEvents.h"
#include "amp/link/LinkIdentity.h"
#include "amp/link/ProtocolPort.h"
#include "amp/link/Types.h"
#include "common/SerialExecutor.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pp::amp {

class AmpRuntime;

/**
 * What a library hosted on another's Amp node uses (docs/HOST_API.md § The guest view): ports, the lane (posts,
 * timers, the executor), the Amp clock, dial registration, and counts and snapshots to read. Not the node's: the
 * driver, admission, advertising, listen addresses, the refuse-unhandled switch or stopping — those stay with the host
 * that runs the node. A library that runs its own node too (standalone) does the host's part itself, then takes its
 * own runtime's guest, so it has one way in either way.
 *
 * `AmpRuntime::Guest()` makes one; a value, cheap to copy, from any thread. The runtime must outlive it and every port
 * it made, as for `AmpRuntime::Port`: a host stops its guests before it stops the node, and a guest removes its ticks
 * and link-event listeners before it stops. A guest used after its runtime is gone touches freed memory: it cannot
 * tell, so the order is the host's and the guest's to keep.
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
  void PostToIo(IoTask task, TrafficTier tier) const;
  void PostDeferred(IoTask task) const;
  TimerId PostAfter(std::chrono::milliseconds delay, IoTask task) const;
  void CancelTimer(TimerId id) const;
  std::shared_ptr<SerialExecutor> IoExecutor() const;
  /** The Amp clock now (ms): every Amp deadline is on it. */
  int64_t NowMs() const;
  /**
   * Work on the lane at once (v9.14): on the lane's own thread (AmpRuntime::OnDriverThread), `fn` runs now under the io
   * lock and the answer is true; on any other thread it does not run, never waits, and the answer is false — post it
   * instead. A frame sender on the lane enqueues at once with it.
   */
  bool TryRunOnLane(const std::function<void()>& fn) const;

  /**
   * The lane's ticks and the link events (v9.14). What a guest adds it removes by its id before it stops, so a stopped
   * guest leaves nothing on the host's lane. A removal returns once what it removed can no longer run: on the lane at
   * once (a tick may remove itself or another); off the lane it waits for the lane's turn.
   *
   * `AddIoDueTick` (AmpRuntime::AddIoDueTick): `tick` runs on the lane when it asked to, its result how soon it runs
   * again (kIoTickIdle: not before the lane is active again), never more often than the host's housekeeping cadence.
   * `AddLinkEventListener` (AmpRuntime::AddLinkEventListener): link lifecycle events, on the lane, off the link's stack.
   */
  using IoDueTick = std::function<std::chrono::milliseconds()>;
  using IoTickId = uint64_t;
  static constexpr std::chrono::milliseconds kIoTickIdle = std::chrono::milliseconds::max();
  IoTickId AddIoDueTick(IoDueTick tick) const;
  void RemoveIoTick(IoTickId id) const;
  LinkEventListenerId AddLinkEventListener(LinkEventListener listener) const;
  void RemoveLinkEventListener(LinkEventListenerId id) const;

  /** Where to dial a key (AmpRuntime::RegisterEndpoint): a port's open by that key dials it. */
  Roe<void> RegisterEndpoint(const DialKey& peer_key, const std::string& multiaddr,
                             AddressProof proof = AddressProof::Proved) const;
  Roe<void> RegisterEndpoints(const DialKey& peer_key, const std::vector<std::string>& multiaddrs,
                              AddressProof proof = AddressProof::Proved) const;
  /** AmpRuntime::UnregisterEndpoint: the key's own addresses; an address AppendEndpoint holds stays (v10.4). */
  void UnregisterEndpoint(const DialKey& peer_key) const;

  /**
   * To read, any thread: the node's links, whether a key's link is up, its socket's traffic, what budgets refused.
   * CountLinks and the counts never take the io lock; the link-state reads (IsConnected, SnapshotByDialKey and v7.8's
   * IsReachable, PreferredMultiaddr, GetLinkSnapshot, SnapshotByPeerId, LinksOfPeer, SnapshotOf; v10.3's HeldMultiaddr)
   * off the lane answer as
   * the lane last published while the host publishes link state (AmpRuntime::PublishLinkState), else from the table
   * between the lane's turns — they wait for a turn only when nothing is published (AmpRuntime::SnapshotByDialKey,
   * v7.7.1).
   */
  size_t CountLinks() const;
  bool IsConnected(const DialKey& peer_key) const;
  LinkSnapshotEx SnapshotByDialKey(const DialKey& key) const;
  /** Whether a link to `peer_id` (ADP or carrier-backed) is Connected (AmpRuntime::IsReachable, v7.8). */
  bool IsReachable(const std::string& peer_id) const;
  /**
   * The address a dial of `peer_id` tries now, which may be one another peer stated (AmpRuntime::PreferredMultiaddr,
   * v7.8): HeldMultiaddr for an address the key holds as its own.
   */
  std::optional<std::string> PreferredMultiaddr(const std::string& peer_id) const;
  /** The address the dial book holds for `peer_id` as its own (AmpRuntime::HeldMultiaddr, v10.3). */
  std::optional<std::string> HeldMultiaddr(const std::string& peer_id) const;
  /** A key's link phase, backoff and address (AmpRuntime::GetLinkSnapshot, v7.8). */
  PeerLinkSnapshot GetLinkSnapshot(const DialKey& peer_key) const;
  /** The link to `peer_id`, of `prefer` when it has both (AmpRuntime::SnapshotByPeerId, v7.8). */
  LinkSnapshotEx SnapshotByPeerId(const std::string& peer_id, TransportClass prefer = TransportClass::Adp) const;
  /** Every Connected link to `peer_id` (AmpRuntime::LinksOfPeer, v7.8). */
  std::vector<LinkSnapshotEx> LinksOfPeer(const std::string& peer_id) const;
  /** The link `handle` names, or nullopt when it is gone (AmpRuntime::SnapshotOf, v7.8). */
  std::optional<LinkSnapshotEx> SnapshotOf(LinkHandle handle) const;
  adp::EndpointStats DatagramStats() const;
  PeerLinkBudgetStats BudgetStats() const;
  /** AmpRuntime::CapStats (v9.19): any thread. */
  PeerLinkCapStats CapStats() const;
  /** AmpRuntime::TrafficByClass and TransferBudget (v8.1): any thread. */
  TrafficStats TrafficByClass() const;
  TrafficBudget TransferBudget(TrafficClass cls) const;
  /** AmpRuntime::SendBudget (v8.5): any thread. */
  std::optional<LinkSendBudget> SendBudget(LinkHandle handle) const;
  /**
   * The connection stats of the link `handle` names (AmpRuntime::PublishedConnectionStats, v9.14), the read SendBudget
   * makes: off the lane the published stats, as the link-state reads above; on the lane the lane's own. nullopt when
   * that link is gone.
   */
  std::optional<adp::ConnectionStats> PublishedConnectionStats(LinkHandle handle) const;

private:
  friend class AmpRuntime;
  explicit AmpGuest(AmpRuntime& runtime) : runtime_(&runtime) {}

  AmpRuntime* runtime_;
};

} // namespace pp::amp
