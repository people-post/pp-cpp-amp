// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md): not installed, and not on a consumer's
// include path (v8). A host uses AmpStack and AmpRuntime instead.
#pragma once

#include "amp/L1/Endpoint.h"
#include "amp/L3/Capability.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "amp/L3/TrafficCounters.h"
#include "amp/L3/UplinkPacer.h"
#include "amp/L2/Types.h"
#include "amp/link/CodedFailure.h"
#include "amp/link/DialBook.h"
#include "amp/link/IoLaneMutex.h"
#include "amp/link/LinkEvents.h"
#include "amp/link/LinkIdentity.h"
#include "amp/link/LinkStateView.h"
#include "amp/link/LinkStatsView.h"
#include "amp/link/LinkTable.h"
#include "amp/link/PeerLink.h"
#include "amp/link/Types.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pp::amp {

/**
 * Dial + warm policy over ADP/AMP (façade over DialBook / LinkTable / association).
 * Strand-affine: constructed with AmpRuntime::io_mu_ or owned test mutex.
 * Product should prefer AmpRuntime APIs; FindLink is Amp-internal / tests only.
 */
class PeerLinkManager {
public:
  /**
   * The most attempts one dial makes, however many lists are registered while it is out: a list holds at most
   * DialBook::kMaxCandidatesPerKey addresses, and a dial goes to each at most once, so a dial over one list never
   * meets this bound; lists registered again and again with new addresses end at it, as a full miss.
   */
  static constexpr size_t kMaxAttemptsPerDial = DialBook::kMaxCandidatesPerKey;
  /** An inbound link silent this long, with no open channel and not warm, may be evicted for a newcomer. */
  static constexpr int64_t kMinIdleForEvictionMs = 1000;

  /** Queue association/channel completions off the establish stack (AmpRuntime::PostToIo). */
  using CompletionPoster = std::function<void(std::function<void()>)>;

  PeerLinkManager(adp::Endpoint& endpoint, MshIdentity local_identity, std::string local_peer_id,
                  PeerLinkConfig config = {});
  PeerLinkManager(adp::Endpoint& endpoint, MshIdentity local_identity, std::string local_peer_id, PeerLinkConfig config,
                  IoLaneMutex& strand_mu);
  ~PeerLinkManager();

  PeerLinkManager(const PeerLinkManager&) = delete;
  PeerLinkManager& operator=(const PeerLinkManager&) = delete;

  /** Wire AmpRuntime::PostToIo so FinishDial waiters never run under association mutation. */
  void SetCompletionPoster(CompletionPoster poster);

  /**
   * Resolves a `/dns*` candidate's hostname off the strand; `done` must run on the io lane
   * (AmpRuntime wires a HostResolver). Without one, a hostname candidate fails like a dial.
   */
  using HostResolveFn = std::function<void(const std::string& host, HostFamily family, uint16_t port,
                                           std::function<void(Roe<adp::IpEndpoint>)> done)>;
  void SetHostResolver(HostResolveFn resolve);
  PeerConnectedListenerId AddPeerConnectedListener(PeerConnectedListener listener);
  void RemovePeerConnectedListener(PeerConnectedListenerId id);
  void SetPeerConnectedListener(PeerConnectedListener listener);
  void ClearPeerConnectedListeners();
  void ClearPeerConnectedListener() { ClearPeerConnectedListeners(); }
  /**
   * Link lifecycle events (Connected / Dropped+reason / PathChanged), posted like PeerConnected. A removed listener is
   * not told again, not even of an event posted before its removal (v9.14).
   */
  LinkEventListenerId AddLinkEventListener(LinkEventListener listener);
  void RemoveLinkEventListener(LinkEventListenerId id);
  ChannelOpenListenerId AddChannelOpenListener(ChannelOpenListener listener);
  void RemoveChannelOpenListener(ChannelOpenListenerId id);

  adp::Endpoint& GetEndpoint() { return endpoint_; }
  const std::string& LocalPeerId() const { return local_peer_id_; }
  LinkTable& Table() { return table_; }
  const LinkTable& Table() const { return table_; }
  DialBook& Book() { return book_; }
  const DialBook& Book() const { return book_; }

  void SetLocalListenMultiaddrs(std::vector<std::string> multiaddrs);
  void SetAdvertisedProtocols(std::vector<std::string> protocols);
  /** What the capability offer tells each peer it runs: the node's version and features; amp adds its wire. */
  void SetAdvertisedNodeInfo(std::string node_version, std::vector<std::string> features);
  /** A connected peer's capability offer, or nullopt (not connected, or its offer not arrived yet). */
  std::optional<CapabilityPayload> RemoteCapability(const std::string& peer_id) const;
  /**
   * A connected peer's offer that did not decode (most likely a newer release's), or nullopt. This side
   * answered it with its own offer all the same; RemoteCapability stays nullopt for that peer.
   */
  std::optional<UnreadableCapabilityOffer> UnreadableCapability(const std::string& peer_id) const;
  /** Test hook: what this side sends as a dialer's offer on channel 0 instead of its own (a later release's). */
  void SetCapabilityOfferBytesForTest(std::vector<uint8_t> raw) { capability_offer_bytes_for_test_ = std::move(raw); }
  void SetCapabilityHandler(CapabilityHandler handler);
  CapabilityPayload LocalCapability() const;
  /**
   * Which remote peers may receive our listen multiaddrs in the ch0 capability (an application's
   * address-disclosure policy). Called on the io strand with the remote PeerId (empty when not
   * known); must be cheap and thread-safe. Unset = every peer (the default).
   */
  void SetListenAddrDisclosure(ListenAddrDisclosure disclosure);

  std::optional<std::string> PreferredMultiaddr(const std::string& peer_id) const;
  /** AmpRuntime::HeldMultiaddr: PreferredMultiaddr's rule over the addresses each record holds as its own. */
  std::optional<std::string> HeldMultiaddr(const std::string& peer_id) const;
  Roe<void> RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr,
                             AddressProof proof = AddressProof::Proved);
  /** Best-first candidate list. Preferred = first entry. */
  Roe<void> RegisterEndpoints(const std::string& peer_key, const std::vector<std::string>& multiaddrs,
                              AddressProof proof = AddressProof::Proved);
  /** AmpRuntime::AppendEndpoint: a new key in a full book is refused, taking no other key's place. */
  Roe<bool> AppendEndpoint(const std::string& peer_key, const std::string& multiaddr);
  /** AmpRuntime::RemoveEndpoint: the key's only address goes as UnregisterEndpoint (backoff, last error, dial). */
  bool RemoveEndpoint(const std::string& peer_key, const std::string& multiaddr);
  /** AmpRuntime::KeepEndpoint. */
  bool KeepEndpoint(const std::string& peer_key, const std::string& multiaddr);
  /**
   * Register `multiaddr` under `key`, proved only when it is already proved for `peer_key`, the peer's own key
   * (DialBook::IsProvedAddress); unproven otherwise. Read and registered under one lock.
   */
  Roe<void> RegisterEndpointProvedAsFor(const std::string& key, const std::string& multiaddr,
                                        const std::string& peer_key);
  /**
   * AmpRuntime::UnregisterEndpoint: forget a dial key's own addresses (DialBook::ForgetOwn), as for one registered for
   * one job (probe, punch, bridge target). With none appended, the key goes with its backoff; else what AppendEndpoint
   * added stays, with the backoff. A dial in flight under the key completes; a live link stays up.
   */
  void UnregisterEndpoint(const std::string& peer_key);

  /** EnsureAssociation for the host's own work (LinkWork::Own). */
  void EnsureAssociation(const std::string& peer_key, LinkCb on_complete);
  /**
   * A Connected link for `peer_key`, dialing if there is none. For the host's own work it claims the link, or the
   * dial in flight, for the host (LinkWork); a yielding dial starts only with headroom (kYieldingDialHeadroom) and
   * fails Yielded otherwise.
   */
  void EnsureAssociation(const std::string& peer_key, LinkWork work, LinkCb on_complete);
  void OpenChannel(const std::string& peer_key, const std::string& protocol_id, ChannelPolicy policy,
                   ChannelCb on_complete);
  void OpenChannelOnLink(PeerLink& link, const std::string& protocol_id, ChannelPolicy policy, ChannelCb on_complete);
  /** OpenChannelOnLink on the link `link` names: LinkNotFound when it is gone, AssociationNotReady when not connected. */
  void OpenChannelOnLink(LinkHandle link, const std::string& protocol_id, ChannelPolicy policy, ChannelCb on_complete);

  void EstablishNestedOverCarrier(const std::string& peer_key, std::shared_ptr<ChannelSession> carrier, bool initiator,
                                  LinkCb on_complete);

  void EnableNestedCarrierAccept(bool enable, std::string protocol_id = kAmpCircuitCarrierProtocolId);
  /** PeerLink::AddTierCarrier on the nested link under `peer_key` (the dialing end). */
  LinkRoe AddTierCarrier(const std::string& peer_key, TrafficTier tier, std::shared_ptr<ChannelSession> carrier);
  /** Whether the nested link's peer takes carriers per tier; nullopt: no such link, or its offer has not come yet. */
  std::optional<bool> NestedPeerTakesCarrierTiers(const std::string& peer_key);

  void SetProtocolHandler(const std::string& protocol_id, ProtocolHandler handler);
  /**
   * Refuse inbound channel opens for protocols with no registered handler (OpenAck
   * kOpenAckNoHandler; the opener's WhenChannelOpen fails at once instead of at its deadline).
   * Off by default — enable when this manager's protocol table is the node's whole service surface
   * (a product host), not when callers bind data handlers by channel id after the open.
   */
  void SetRefuseUnhandledOpens(bool refuse);
  void RemoveProtocolHandler(const std::string& protocol_id);
  void ClearProtocolHandlers();

  PeerLinkSnapshot GetLinkSnapshot(const std::string& peer_key) const;
  /**
   * On the lane: the state GetLinkSnapshot, IsConnected, IsConnectedToPeerId, IsReachable and CountLinks answer now,
   * as one copy any thread can read (AmpRuntime::PublishLinkState). `generation` is left 0 for the publisher.
   */
  LinkStateView BuildLinkStateView() const;
  /**
   * On the lane: every link's LinkConnectionStats, what WithLiveLinkByDialKey finds, and the snapshots
   * (GetSnapshotByDialKey, GetSnapshotByPeerId, LinksOfPeer), as one copy.
   */
  LinkStatsView BuildLinkStatsView();
  /** On the lane: whether the dial book changed or a link event went out since the last call (then cleared). */
  bool TakeLinkStateChanged() { return std::exchange(link_state_changed_, false); }
  LinkSnapshotEx GetSnapshotByDialKey(const DialKey& key) const;
  /** The snapshot of the link `handle` names (its own dial key); nullopt when that link is gone. */
  std::optional<LinkSnapshotEx> GetSnapshotByHandle(LinkHandle handle) const;
  LinkSnapshotEx GetSnapshotByPeerId(const std::string& peer_id, TransportClass prefer = TransportClass::Adp) const;
  bool IsConnected(const std::string& peer_key) const;
  bool IsConnectedToPeerId(const std::string& peer_id) const;
  bool IsReachable(const std::string& peer_id) const;

  /** Run fn with live PeerLink while holding the strand — fn must not escape the reference. */
  template <typename Fn>
  bool WithLiveLink(LinkHandle handle, Fn&& fn) {
    std::lock_guard lock(strand_mu_);
    auto* link = table_.FindLive(handle);
    if (!link) {
      return false;
    }
    std::forward<Fn>(fn)(*link);
    return true;
  }
  template <typename Fn>
  bool WithLiveLinkByDialKey(const DialKey& key, Fn&& fn) {
    std::lock_guard lock(strand_mu_);
    auto* link = FindLink(key);
    if (!link) {
      return false;
    }
    std::forward<Fn>(fn)(*link);
    return true;
  }

  /**
   * Poll until mux channel is open or Amp-clock deadline; invokes done via completion poster.
   * `deadline_ms` is absolute `Endpoint::GetClock().NowMs()` — prefer WhenChannelOpenIn.
   */
  void WhenChannelOpen(const DialKey& peer_key, uint32_t channel_id, int64_t deadline_ms,
                       std::function<void(bool ok)> done);
  /** Remaining duration from Amp clock now → absolute deadline for WhenChannelOpen. */
  void WhenChannelOpenIn(const DialKey& peer_key, uint32_t channel_id, std::chrono::milliseconds remaining,
                         std::function<void(bool ok)> done);
  /**
   * WhenChannelOpen for a channel opened on one link (OpenChannelOnLink): polls that link's mux,
   * not whichever link a key resolves to, and fails at once if the link is dropped.
   */
  void WhenChannelOpenOnLink(LinkHandle link, uint32_t channel_id, int64_t deadline_ms,
                             std::function<void(bool ok)> done);
  /**
   * WhenChannelOpenIn with a coded result: the channel's id once it is open, or why not — the peer refused it, the link
   * it was opened on is gone, or `remaining` ran out (ChannelOpenErr). The bool forms leave at v8.
   */
  void AwaitChannelOpen(const DialKey& peer_key, uint32_t channel_id, std::chrono::milliseconds remaining,
                        ChannelOpenCb done);
  /** WhenChannelOpenOnLink with a coded result (AwaitChannelOpen). */
  void AwaitChannelOpenOnLink(LinkHandle link, uint32_t channel_id, std::chrono::milliseconds remaining,
                              ChannelOpenCb done);
  /**
   * Bind ChannelSession under strand lock; returns empty if link/mux missing.
   * `peer_key` may be a dial alias or authenticated PeerId.
   */
  std::shared_ptr<ChannelSession> BindChannel(const DialKey& peer_key, uint32_t channel_id, ChannelPolicy policy,
                                              ChannelSession::FrameHandler on_frame,
                                              ChannelSession::ClosedCallback on_closed = {});
  /**
   * Bind a channel on the one link `link` names — what an inbound-channel handler must use: a channel
   * is numbered per link, and two links to the same peer (direct and relayed) can carry the same number.
   * Empty when that link is gone or has no mux.
   */
  std::shared_ptr<ChannelSession> BindChannelOnLink(LinkHandle link, uint32_t channel_id, ChannelPolicy policy,
                                                    ChannelSession::FrameHandler on_frame,
                                                    ChannelSession::ClosedCallback on_closed = {});

  /** Tier applies now, or when a link for `peer_key` (dial key or PeerId) next connects. */
  void MarkWarm(const std::string& peer_key);
  void MarkHot(const std::string& peer_key);
  void ClearWarm(const std::string& peer_key);

  void ClearDialBackoff(const std::string& peer_key);

  /**
   * The local network changed (interface / address / default route): every Connected ADP link may
   * be dead, or reachable only from our new address. Probe each at once — the probe from the new
   * address also moves the peer's path to it — and evict those with no authenticated RX within
   * `PeerLinkConfig::network_change_grace` (`LinkDropReason::NetworkChanged`) instead of waiting
   * out their liveness window. Dial backoffs are cleared: a peer that failed may be reachable now.
   * Nested links follow their carrier. @return number of links probed.
   */
  size_t OnNetworkChanged();
  /**
   * Whether the Connected ADP link to `peer_key` (dial key or PeerId) is alive. Answers true at
   * once when it was heard from within `heard_within`; else probes it as after a network change
   * and answers true when an authenticated packet arrives, false when it is evicted for silence
   * (`LinkDropReason::Unresponsive`, within `network_change_grace`) or goes for any other reason.
   * No Connected link: false. A carrier-backed link: true (its carrier lane judges it). `done` runs
   * off this call's stack, on the IO strand.
   */
  void VerifyLink(const std::string& peer_key, std::chrono::milliseconds heard_within,
                  std::function<void(bool alive)> done);
  void AbortInflightDial(const std::string& peer_key);
  /**
   * Drop the ADP link(s) behind `peer_key` (dial key and/or PeerId) on the next Tick, closing the
   * association (peer is told). For links the product knows are stale although they still read
   * Connected — the next dial uses fresh DialBook candidates. Carrier links are left alone.
   * @return number of links scheduled.
   */
  size_t RequestDropLink(const std::string& peer_key);
  /**
   * Shutdown: drop every link now (reason `LocalShutdown`), sending each ADP peer a Close so it
   * frees our slot at once — otherwise it holds a dead link until its alive timeout, and a peer
   * whose table fills with those (`max_links`) silently refuses new peers. Nested links go first,
   * while their carriers' muxes still exist. Inline, unlike RequestDropLink: call from the owner
   * (AmpRuntime::Stop does), never from a link or channel callback.
   * @return number of links dropped.
   */
  size_t CloseAllLinks();
  /**
   * Ends every channel-open wait (AwaitChannelOpen, WhenChannelOpen) with no answer: the list is emptied, then their
   * callbacks are destroyed before it returns. AmpRuntime::Stop calls it while it drops its queues, so what a callback
   * posts as it goes is dropped too.
   */
  void DropChannelOpenWaiters();

  /**
   * Amp-internal / tests — prefer WithLiveLink / snapshots for product.
   * Resolves dial alias first, then Connected PeerId presence (inbound handlers pass PeerId).
   */
  PeerLink* FindLink(const std::string& peer_key);
  const PeerLink* FindLink(const std::string& peer_key) const;
  PeerLink* FindLinkByPeerId(const std::string& peer_id);
  const PeerLink* FindLinkByPeerId(const std::string& peer_id) const;
  /**
   * The Connected link to `peer_id` of exactly `transport` (ADP or carrier) — no fallback to the
   * other class. An ADP and a nested link to one peer coexist (A024); callers moving traffic between
   * them (call-path migration) need the one they asked for.
   */
  PeerLink* FindConnectedLinkByPeerId(const std::string& peer_id, TransportClass transport);
  PeerLink* FindConnectedInboundLink();
  /**
   * Peer lookup, as opposed to dial state: the link traffic "to `peer_key`" should use — Amp's one
   * rule for a key (v8; the port's since v7.5). The key's own link when Connected, unless it is
   * relayed (carrier-backed) while a direct (ADP) link to the same peer is up: then the direct one
   * (a channel open on the relayed link stays there; a new one goes direct). Else the best Connected
   * link to the key's peer (ADP, then carrier) — a dial in flight or backing off under the key does
   * not hide a live link. Null when nothing to that peer is Connected. OpenChannel,
   * AwaitChannelOpen, BindChannel, ConnectedLinkFor, IsConnected, VerifyLink and GetLinkSnapshot
   * resolve through this; dial state (EnsureAssociation, DropLink, backoff) stays on the key's own link.
   */
  PeerLink* ResolveConnectedLink(const std::string& peer_key);
  const PeerLink* ResolveConnectedLink(const std::string& peer_key) const;
  /** ResolveConnectedLink's link, as a handle (under the strand). */
  std::optional<LinkHandle> ConnectedLinkFor(const std::string& peer_key) const;

  size_t CountConnectedLinksForPeerId(const std::string& peer_id) const;
  /** AmpRuntime::BurstDial with options: `peer_ids` are being punched (`on`) or no longer (counted per burst). */
  void NotePunching(const std::vector<std::string>& peer_ids, bool on);
  /** The Connected links to `peer_id`, ADP and carrier-backed. */
  std::vector<LinkSnapshotEx> LinksOfPeer(const std::string& peer_id) const;
  /** Links in the table, in any phase. Any thread, without the io lock (v7.7.1). */
  size_t CountLinks() const;
  /**
   * A gate on new inbound associations, asked before any handshake work (the MSH signature and its checks): when it
   * says no, the newcomer is refused at once (a Close its dialer takes as a refusal, like a TCP reset). A host whose
   * pump is saturated keeps its CPU for the links it has — parked phones' keepalives and renewals — instead of
   * spending it on newcomers it would refuse anyway (a stress lab: clients that ignore "full"). Empty: every
   * newcomer goes on to the handshake. Any thread; the gate runs on the io lane.
   */
  void SetInboundAdmission(std::function<bool()> admit);
  /** Inbound associations the admission gate refused, since start. Any thread. */
  uint64_t InboundRefusedByAdmission() const { return inbound_refused_by_admission_.load(std::memory_order_relaxed); }
  /** What the budgets (PeerLinkConfig::budgets) turned away, since start. Any thread. */
  PeerLinkBudgetStats BudgetStats() const;
  /** What the link caps turned away, and what yielding work gave up, since start. Any thread. */
  PeerLinkCapStats CapStats() const;
  /** Every link's sends by traffic class since start (pp-specs traffic-classes TC012). Any thread. */
  TrafficStats TrafficStatsSnapshot() const { return traffic_counters_->Snapshot(); }
  /** The uplink's rate, bytes per second (0: none). Io lane. */
  void SetUplinkRate(uint64_t bytes_per_s);
  /** The device's traffic policy (TC013): held classes wait on every link; one let go goes now. */
  void SetTrafficPolicy(const TrafficPolicy& policy);
  /** The policy now, any thread. */
  TrafficPolicy PublishedTrafficPolicy() const {
    std::lock_guard lock(published_policy_mu_);
    return published_policy_;
  }
  uint64_t UplinkRate() const { return uplink_.Rate(); }
  /** The uplink as the lane last set it, for any thread: its rate (0: none) and whether tier 3 stands back. */
  uint64_t PublishedUplinkRate() const { return published_uplink_rate_.load(std::memory_order_relaxed); }
  bool PublishedLeftoverHeld() const { return published_leftover_held_.load(std::memory_order_relaxed); }
  /** Open L3 channels across every link, by protocol id (aggregate; io-thread or under the io lock). */
  std::unordered_map<std::string, size_t> CountOpenChannelsByProtocol() const;
  /**
   * Reliable traffic figures of the UDP association `handle` rides: its own ADP connection, or for
   * a carrier-backed link the connection of the link carrying it (followed down nested carriers).
   * nullopt when the link is gone or no connection is found.
   */
  std::optional<adp::ConnectionStats> LinkConnectionStats(LinkHandle handle);

  static bool IsAssociationNotReady(const LinkFailure& failure) {
    return failure.GetCode() == LinkErr::AssociationNotReady;
  }

  /**
   * Housekeeping. Queued work (drops, retries, alias adoption, channel-open waiters) every call; with `sweep` also
   * the walk over every link — handshake timeouts and refusals, keepalives, liveness eviction, FRAG sweeps — whose
   * deadlines are seconds long. AmpRuntime sweeps on a cadence, not every round: a walk per round made a busy
   * node's cost grow with its links times its datagram rate.
   */
  void Tick(bool sweep = true);
  /**
   * Amp-clock ms by which the walk must run again (kNotDue: nothing on any link waits on time), as the last walk
   * found it: the earliest handshake timeout, keepalive, liveness window end, network-change probe or grace,
   * FRAG / read timeout, nested-carrier resend. What happens after that walk (a datagram, a dial, a channel) is the
   * caller's to notice: AmpRuntime walks again at its cadence after any activity. Io lane.
   */
  int64_t SweepDueMs() const { return sweep_due_ms_; }
  /**
   * Amp-clock ms by which Tick must run again for the work it does every call: queued drops, retries and alias
   * adoption (now), channel-open waiters' deadlines. kNotDue: none. Requires the strand.
   */
  int64_t EveryTickDueMsLocked(int64_t now) const;
  static constexpr int64_t kNotDue = std::numeric_limits<int64_t>::max();

  /** Project manager capabilities into PeerLink's host ports (composition root). */
  PeerLinkHostPorts MakeHostPorts();

private:
  /** Tick's walk over every link (requires strand_mu_). */
  void SweepLinksLocked(int64_t now);
  /** After the walk: the earliest time-bound step any link waits for (requires strand_mu_). */
  /** How long a link's sends may go unanswered before it is probed; 0: never (PeerLinkConfig). */
  int64_t UnansweredSendWindowMsLocked() const;
  int64_t ComputeSweepDueLocked(int64_t now);
  /** The handshake budget of a dialing / handshaking link (the walk's timeout). */
  int64_t HandshakeBudgetMsLocked(const PeerLink& link) const;
  /** Tick's channel-open waiters (requires strand_mu_). */
  void TickChannelOpenWaitersLocked(int64_t now);
  void InstallAcceptHandler();
  void OnInboundConnection(std::shared_ptr<adp::Connection> connection);
  bool OnLinkEstablished(PeerLink& link);
  /** The config's tuning, budgets and accept cap, onto the endpoint (both constructors). */
  void ApplyConfigToEndpoint();
  /**
   * Drop, at the next Tick, the link that occupies `peer_key` now. Deferred drops are held by
   * handle: a replacement inserted under the same key before Tick is never hit.
   */
  /**
   * The link table is full: close the inbound link idle longest (connected, not warm, no open
   * channel, quiet for kMinIdleForEvictionMs: nothing received and not let go, Connection::QuietSinceMs) to make room.
   * False when none is.
   */
  bool EvictIdleInboundLocked();
  void ScheduleDropLink(std::string peer_key, LinkDropReason reason);
  void ScheduleDropLink(LinkHandle link, LinkDropReason reason);
  void ApplyProtocolHandlers(PeerLink& link);
  void StartCapabilityExchange(PeerLink& link);
  void OnCapabilityData(const std::string& peer_key, std::vector<uint8_t> payload);
  void OnCh0Data(const std::string& peer_key, std::vector<uint8_t> payload);
  void IngestRemoteCapabilityAddrs(PeerLink& link, const CapabilityPayload& remote);
  /** The responder's one reply on channel 0: its own offer, whether or not the dialer's decoded. */
  void ReplyCapabilityOnce(PeerLink& link);
  /** DropLinkNow's Close to the peer, carrying the reason the drop gives it. */
  static void CloseWithReason(adp::Connection& conn, const PeerLink& link, LinkDropReason reason);
  /** Once per link, on an open channel 0 (the mux queues only one message while it opens). */
  void FinishDial(const std::string& peer_key, LinkHandle handle, LinkRoe result);
  /**
   * A dial starts for `peer_key`: it is marked for its work (yielding unless `own`) and must pass DialRefusalLocked.
   * Refused: the mark goes, `on_complete` hears the refusal, and false. Locked.
   */
  bool AdmitDialLocked(const std::string& peer_key, bool own, LinkCb& on_complete);
  /** Start outbound dial for `peer_key`; waiters must already be queued. Strand-locked. */
  /** How an attempt begins: a new one (the dial's rules pick its candidate), or a name going on after its own lookup. */
  enum class AttemptBegin : uint8_t { Next, AfterItsLookup };
  void BeginOutboundDialLocked(const std::string& peer_key, AttemptBegin begin = AttemptBegin::Next);
  /**
   * The active candidate is a hostname without a fresh address: resolve it, then dial. The resolution holds a place
   * among the dials in flight (max_concurrent_dials) until it is answered or runs past dial_timeout. Locked.
   */
  void StartResolutionLocked(const std::string& peer_key);
  /**
   * io lane: `multiaddr` of `peer_key` resolved (or not); dial it, or try the next candidate. An answer to a resolution
   * that ran out of time (`token` no longer `peer_key`'s) only keeps the address.
   */
  void OnHostResolved(const std::string& peer_key, const std::string& multiaddr, uint64_t token,
                      Roe<adp::IpEndpoint> result);
  /** `peer_key`'s resolution is over: it leaves resolving_ and gives back its place among the dials. Locked. */
  void EndResolutionLocked(const std::string& peer_key);
  /** Each resolution past dial_timeout ends, its dial failing that candidate as a dial that timed out would. */
  void TimeOutResolutionsLocked(int64_t now);
  /** A candidate failed before any link (its hostname did not resolve): next one, or fail waiters. Locked. */
  void FailCandidateLocked(const std::string& peer_key, const std::string& message);
  /** `peer_key`'s dial ends with no candidate left to try: backoff armed, its waiters told `message`. */
  void EndCandidatesMissedLocked(const std::string& peer_key, const std::string& message);
  /** Runs inside the nested link's establish_cb_ — `provisional_key` by value (caller's capture dies with the link). */
  void FinishNestedCarrier(std::string provisional_key, LinkHandle handle, LinkRoe result);
  void HandleInboundCarrierChannel(PeerLink& via_link, uint32_t channel_id);
  /** A nested link's ch0: the two ends trade Amp's own features (NestedCapability), nothing of the node. */
  void StartNestedFeatureExchange(PeerLink& link);
  CapabilityPayload NestedCapability();
  /** An inbound carrier's first frame: a Join goes to the link it names, anything else starts a nested link. */
  void OnFirstCarrierFrame(LinkHandle via, uint32_t channel_id, ChannelSession* raw, std::span<const uint8_t> frame);
  /** The pending carrier `raw`, out of the list (nullptr when it is not there). */
  std::shared_ptr<ChannelSession> ForgetPendingCarrier(const ChannelSession* raw);
  /** Close pending carriers that said nothing within kPendingCarrierMs, and forget closed ones. */
  void SweepPendingCarriersLocked(int64_t now_ms);
  std::string DeriveRemotePeerId(const ByteVector& identity_public_key) const;
  bool AdoptInboundOrDropDuplicate(PeerLink& inbound);
  /** Rebind dial alias for a live LinkId (index-only; replaces map-key RekeyLink). */
  void BindDialAlias(LinkId id, DialKey to_key);
  /**
   * The ADP (resp. carrier-backed) link dialed under `key`, whether or not the key index names it:
   * under A024 an ADP dial and a nested link to the same peer share the key, and neither waits on
   * the other's handshake.
   */
  PeerLink* FindAdpLinkForKey(const DialKey& key);
  PeerLink* FindNestedLinkForKey(const DialKey& key);
  PeerLink* FindConnectedLinkForPeerId(const std::string& peer_id);
  /** The PeerId behind a dial key: its link's authenticated peer, the book's /p2p id, or the key. */
  std::string PeerIdForKeyLocked(const std::string& peer_key) const;
  /** GetLinkSnapshot's answer for `peer_key`, its backoff as a deadline. */
  LinkStateView::KeyState KeyStateLocked(const std::string& peer_key, std::chrono::steady_clock::time_point now) const;
  /** ResolveConnectedLink, else the key's own link (a dial in flight) — for channel waits / binds. */
  PeerLink* ResolveLinkLocked(const std::string& peer_key);
  PeerLink* ElectDualDialWinner(PeerLink& existing, PeerLink& candidate) const;
  /** `max_links` reached, not counting links whose peer already closed (Tick evicts those). */
  bool AtLinkCapacityLocked() const;
  /** Links holding a slot: the table, less links whose peer already closed. */
  size_t LinksHeldLocked() const;
  /** The host's own dials in flight: every dial less the yielding ones counted. */
  size_t OwnDialsLocked() const;
  /** A yielding dial has room: kYieldingDialHeadroom under the dial cap, more than kYieldingLinkHeadroom slots free. */
  bool YieldingDialFitsLocked() const;
  /**
   * Why a dial for `peer_key` may not start now, counted (PeerLinkCapStats), or nullopt. A yielding key's: no
   * headroom (Yielded). The host's own: the dial cap, or a full table with no yielding link to take.
   */
  std::optional<LinkFailure> DialRefusalLocked(const std::string& peer_key);
  /** Which yielding links a full table may take (TakeYieldingLinkLocked). */
  enum class YieldingTake {
    Any,      ///< the host's own dial: idle, else a dial in flight, else one carrying only yielding work
    IdleOnly, ///< a peer dialing in (ADP or over a carrier): idle only (no channel besides capability, quiet
              ///< kMinIdleForEvictionMs: Connection::QuietSinceMs)
  };
  /**
   * The table is full and the host's own work needs a slot: close a link only yielding work holds, to make room now.
   * An idle yielding link first (the one quiet longest), else (Any only) a yielding dial in flight (its
   * waiters fail Yielded), else (Any only) a yielding link whose open channels are all yielding work (they end with
   * it). False when none is.
   */
  bool TakeYieldingLinkLocked(YieldingTake which);
  /** The host's own work wants `peer_key`'s link or dial: it is the host's from now on (LinkWork). */
  void ClaimLocked(const std::string& peer_key, PeerLink* link);
  void DropLink(const std::string& peer_key, LinkDropReason reason);
  /** Drop exactly `link` if it is still live — also when another link now holds its dial key. */
  void DropLinkByHandle(LinkHandle link, LinkDropReason reason);
  void DropLinkNow(PeerLink& link, LinkDropReason reason);
  /** Copy listeners under the strand and post `event` off-stack. */
  void EmitLinkEvent(LinkEvent event);
  LinkEvent MakeLinkEvent(LinkEvent::Kind kind, PeerLink& link) const;
  void WatchPathChanges(PeerLink& link);
  /** At the next Tick, bind `dial_alias` to the Connected link to `remote_peer_id` of kind `transport`, if any. */
  void ScheduleAdoptDialAlias(std::string remote_peer_id, std::string dial_alias, TransportClass transport);
  void MaybeSendKeepalives(int64_t now_ms);
  /** Each link's carried tier: the highest of the Connected nested links riding its mux. */
  void UpdateCarriedKeepaliveTiersLocked();
  void ApplyPendingKeepaliveTier(PeerLink& link);
  void PostCompletion(std::function<void()> fn);
  void AssignLinkIdentity(PeerLink& link);
  void RefreshPresence(PeerLink& link);
  /** Carriers riding carrier links, followed at most this deep (LinkSnapshotEx::carrier_remote). */
  static constexpr int kMaxCarrierDepth = 4;
  /** A snapshot of `link` under `dial_key`, whose dial-book record is `ep` (none: not booked). */
  LinkSnapshotEx SnapshotOf(const PeerLink* link, const DialKey& dial_key, const DialBook::EndpointRecord* ep) const;
  /** PeerLinkSnapshot::has_own_endpoint for a key whose record is `rec` (none: not booked). */
  static bool HasOwnEndpoint(const DialBook::EndpointRecord* rec);

  static LinkFailure WrapPeerLinkFailure(const PeerLink::Failure& child);
  static LinkDropReason DropReasonFor(const LinkFailure& failure);
  static LinkPathKind PathKindOf(const PeerLink& link);
  /** A BurstDial (punch) toward `peer_id` is registered right now. */
  bool HasBurstDialFor(const std::string& peer_id) const;
  static LinkRoe WrapPeerLinkResult(const PeerLink::LinkRoe& child);

  adp::Endpoint& endpoint_;
  MshIdentity local_identity_;
  std::string local_peer_id_;
  DialBook book_;
  /** The device's uplink every link's mux shares (declared before the links: it outlives their muxes). */
  UplinkPacer uplink_;
  std::atomic<uint64_t> published_uplink_rate_{0};
  mutable std::mutex published_policy_mu_;
  TrafficPolicy published_policy_;
  std::atomic<bool> published_leftover_held_{false};
  /** Step each path's congestion controller; the device's estimate and tier 3's hold from them (each walk). */
  void UpdateUplinkEstimateLocked(int64_t now);
  LinkTable table_;
  std::vector<std::string> local_listen_multiaddrs_;
  std::vector<std::string> advertised_protocols_;
  std::string advertised_node_version_;
  std::vector<std::string> advertised_features_;
  CapabilityHandler capability_handler_;
  std::optional<std::vector<uint8_t>> capability_offer_bytes_for_test_;
  ListenAddrDisclosure listen_addr_disclosure_;
  /** LocalCapability for `link`: listen multiaddrs only when the disclosure policy allows its peer. */
  CapabilityPayload CapabilityFor(const PeerLink& link) const;
  CompletionPoster completion_poster_;
  std::unordered_map<PeerConnectedListenerId, PeerConnectedListener> peer_connected_listeners_;
  std::atomic<PeerConnectedListenerId> next_peer_connected_listener_id_{1};
  /** A listener and whether it is still registered: a delivery already posted skips one removed since (v9.14). */
  struct LinkEventEntry {
    LinkEventListener fn;
    std::atomic<bool> registered{true};
  };
  /** By id, so a delivery tells them in the order they were added. */
  std::map<LinkEventListenerId, std::shared_ptr<LinkEventEntry>> link_event_listeners_;
  std::atomic<LinkEventListenerId> next_link_event_listener_id_{1};
  std::unordered_map<ChannelOpenListenerId, ChannelOpenListener> channel_open_listeners_;
  std::atomic<ChannelOpenListenerId> next_channel_open_listener_id_{1};
  /** Tell the channel-open listeners, off the caller's stack (as EmitLinkEvent). */
  void EmitChannelOpen(ChannelOpenEvent event);
  /** Links that reached Connected (LinkEvent::was_connected); erased on DropLink. */
  std::unordered_set<LinkId> connected_link_ids_;
  /** MarkWarm / MarkHot requested before a link for the key existed. */
  std::unordered_map<std::string, KeepaliveTier> pending_keepalive_tiers_;
  /** Some link holds a carried tier from the last sweep (UpdateCarriedKeepaliveTiersLocked clears them once). */
  bool carried_tiers_set_ = false;
  bool nested_carrier_accept_ = false;
  /** Inbound carriers until their first frame (HandleInboundCarrierChannel): a Join or a nested handshake. */
  struct PendingCarrier {
    std::shared_ptr<ChannelSession> session;
    int64_t since_ms = 0;
  };
  std::vector<PendingCarrier> pending_carriers_;
  static constexpr size_t kMaxPendingCarriers = 64;
  static constexpr int64_t kPendingCarrierMs = 30'000;
  std::string nested_carrier_protocol_id_;

  std::unordered_map<std::string, ProtocolHandler> protocol_handlers_;
  bool refuse_unhandled_opens_ = false;
  /** EnsureAssociation waiters, per dial key: completed by the ADP dial under that key. */
  std::unordered_map<std::string, std::vector<LinkCb>> inflight_associations_;
  /** EstablishNestedOverCarrier waiters, per nested link: completed by that link's handshake. */
  std::unordered_map<LinkId, std::vector<LinkCb>> nested_waiters_;
  /** VerifyLink callers waiting on a link's probe verdict. */
  std::unordered_map<LinkId, std::vector<std::function<void(bool)>>> verify_waiters_;
  /** Answer and forget the verify waiters of `id` (strand held). */
  void AnswerVerifyWaiters(LinkId id, bool alive);
  std::unordered_map<std::string, LinkFailure> last_error_;
  /** Rises with each change to last_error_: a published view's book part shows it (LinkStateView::BookPart). */
  uint64_t last_error_generation_ = 0;
  void SetLastErrorLocked(const std::string& peer_key, LinkFailure failure) {
    last_error_[peer_key] = std::move(failure);
    ++last_error_generation_;
  }
  void EraseLastErrorLocked(const std::string& peer_key) {
    if (last_error_.erase(peer_key) > 0) {
      ++last_error_generation_;
    }
  }
  /** The book part last built, and the generations (book, last errors) it was built at: reused while both stand. */
  mutable std::shared_ptr<const LinkStateView::BookPart> book_part_;
  mutable uint64_t book_part_book_generation_ = 0;
  mutable uint64_t book_part_error_generation_ = 0;
  /** The book part as the book and last errors stand now: the one built before while neither changed. */
  std::shared_ptr<const LinkStateView::BookPart> BookPartLocked(std::chrono::steady_clock::time_point now) const;
  /** TakeLinkStateChanged's: set by a dial-book change or a link event, on the lane. */
  bool link_state_changed_ = false;
  std::unordered_set<std::string> suppress_dial_backoff_;
  /** Inbound links started and maybe still handshaking (pruned on each new one; their quota's count). */
  std::vector<LinkHandle> pending_inbound_;
  std::function<bool()> inbound_admission_;
  std::atomic<uint64_t> inbound_refused_by_admission_{0};
  /** Peers a burst with options is punching, and by how many bursts (NotePunching; strand_mu_). */
  std::unordered_map<std::string, int> punching_;
  std::atomic<uint64_t> opens_over_budget_{0};
  /** Dial keys whose dial (resolving, in flight or between candidates) is for yielding work only. */
  std::unordered_set<std::string> yielding_keys_;
  /** Of those, the keys whose attempt in flight is counted as a yielding dial (IncConcurrentDials to FinishDial). */
  std::unordered_set<std::string> yielding_counted_;
  /** One attempt of a dial, as it was when it started: its link, its address, and whether that was proved. */
  struct DialAttempt {
    LinkHandle handle;
    std::string address;
    bool proved = false;
    adp::IpEndpoint::Family family = adp::IpEndpoint::Family::V4;
  };
  /**
   * A dial's facts for its DialFailed, from its begin (the first waiter) to its end (EndDialLocked): when it began
   * (Amp clock), the attempt in flight, and the proved addresses its failed attempts went to, each with its family.
   */
  struct FailedAttempt {
    LinkEvent event;
    LinkRoe result;
  };
  struct DialFacts {
    int64_t started_ms = 0;
    std::optional<DialAttempt> attempt;
    std::vector<std::string> proved_tried;
    std::vector<adp::IpEndpoint::Family> families;
    /** LinkEvent::proved_answer: the last failed attempt at a proved address that ended on the peer's word. */
    std::optional<DialAnswer> proved_answer;
    /**
     * Every address this dial's attempts went to, each once, as each attempt began: a failed attempt goes on to the
     * first candidate none of them names (DialBook::AdvanceDialCandidate). It goes with the facts, at the dial's end.
     */
    std::vector<std::string> tried;
    /** An attempt's failure, with its next attempt due at Tick: the dial's end if that attempt cannot begin. */
    std::optional<FailedAttempt> failed;
  };
  /** `peer_key`'s DialFailed for its attempt on `handle`, read while that link is live. */
  LinkEvent DialFailedEventLocked(const std::string& peer_key, LinkHandle handle, LinkDropReason reason) const;
  /** `peer_key`'s dial ends on an attempt's failure: its backoff armed; `event`, its DialFailed, returned to fire. */
  LinkEvent EndDialOnFailureLocked(const std::string& peer_key, LinkEvent event);
  /** `peer_key`'s dial has no candidate to begin: it ends on its last attempt's failure, or with no DialFailed. */
  void EndDialMissedLocked(const std::string& peer_key);
  /** Make `peer_key`'s next untried candidate the active one; false when none is left or the dial is at its most. */
  bool AdvanceDialLocked(const std::string& peer_key);
  /** A candidate of `peer_key`'s that `tried` does not name is left, and the dial is not at its most attempts. */
  bool UntriedLeftLocked(const std::string& peer_key, const std::vector<std::string>& tried) const;
  /** No dial of `peer_key`'s is out (no facts): a candidate follows the active one. */
  bool HasCandidateAfterActiveLocked(const std::string& peer_key) const;
  /** When the dial `facts` are of ends its attempts that nobody answers (Amp clock ms). */
  int64_t DialEndsMsLocked(const DialFacts& facts) const;
  std::unordered_map<std::string, DialFacts> dial_facts_;
  /** `on_complete` waits for `peer_key`'s dial; the first waiter begins it, and its facts start then. */
  void JoinDialLocked(const std::string& peer_key, LinkCb on_complete);
  /** `peer_key`'s dial ends: its waiters, taken out, and its facts go. Every end of a dial comes here. */
  std::vector<LinkCb> EndDialLocked(const std::string& peer_key);
  /** `peer_key` has no record: its dial in flight, if any, ends and its waiters hear EndpointNotRegistered. */
  void EndDialNotRegisteredLocked(const std::string& peer_key);
  /**
   * `peer_key`'s dial ended because another link to its peer is connected (its own link dropped mid-handshake): its
   * waiters hear success, its place among the dials is given back; its address is neither promoted nor proved.
   */
  void EndDialForAnotherLinkLocked(const std::string& peer_key);
  /**
   * The attempt on `handle` failed for `reason`: note its address in the dial's facts when it was proved as it started,
   * and what the peer said when the failure was the peer's word (LinkEvent::proved_answer).
   */
  void NoteDialAttemptFailed(const std::string& peer_key, LinkHandle handle, LinkDropReason reason);
  /**
   * The address the attempt on `handle` went to (its DialAttempt), or else the active candidate: a registration during
   * the attempt may have replaced the candidates.
   */
  std::string DialledAddressLocked(const std::string& peer_key, LinkHandle handle) const;
  /** LinkEvent::heard_outside for a dial with `facts` that ends at `now_ms`. */
  bool HeardOutsideDuring(const DialFacts& facts, int64_t now_ms) const;
  std::atomic<uint64_t> dials_refused_at_cap_{0};
  std::atomic<uint64_t> dials_refused_table_full_{0};
  std::atomic<uint64_t> inbound_refused_table_full_{0};
  std::atomic<uint64_t> yielding_dials_refused_{0};
  std::atomic<uint64_t> yielding_links_taken_{0};
  std::atomic<uint64_t> dial_keys_let_go_{0};
  std::atomic<uint64_t> dial_keys_refused_{0};
  /** A dial key the book must keep: a dial in flight under it, its name being asked for, or a Connected link. */
  bool HoldsKeyLocked(const DialKey& peer_key) const;
  /**
   * Room in the dial book for `peer_key`: booked already, or the book under its cap (DialBook::KeyCap), or the least
   * recently used key it need not keep goes (ForgetKeyLocked). Refused "amp link: dial book full" when it must keep
   * every key.
   */
  Roe<void> MakeRoomForKeyLocked(const DialKey& peer_key);
  /** `peer_key` leaves the book: its record, backoff, resolved address and last error. */
  void ForgetKeyLocked(const DialKey& peer_key);
  /** Every link's sends by traffic class (TrafficStats), outliving the links. */
  std::shared_ptr<TrafficCounters> traffic_counters_ = std::make_shared<TrafficCounters>();
  std::atomic<uint64_t> rekeys_held_{0};
  std::atomic<uint64_t> rekey_acks_ignored_{0};
  std::vector<std::pair<LinkHandle, LinkDropReason>> pending_drops_;
  /** After a failed dial, try next DialBook candidate once the link is dropped (Tick). */
  std::vector<std::string> pending_candidate_retry_;
  HostResolveFn host_resolver_;
  /** A hostname being resolved for a dial: which ask it is, and when it runs out of time (Amp clock). */
  struct Resolving {
    uint64_t token = 0;
    int64_t deadline_ms = 0;
  };
  /** Dial keys whose active candidate's hostname is being resolved (waiters queue meanwhile). */
  std::unordered_map<std::string, Resolving> resolving_;
  uint64_t last_resolution_token_ = 0;
  /** A dual dial's lost outbound link: its alias goes to the peer's Connected link of its kind (Tick). */
  struct AliasAdopt {
    std::string remote_peer_id;
    std::string dial_alias;
    TransportClass transport = TransportClass::Adp;
  };
  std::vector<AliasAdopt> pending_alias_adopt_;
  struct ChannelOpenWaiter {
    /** Resolved like ResolveConnectedLink (else the key's dial) — unless `link` is set. */
    DialKey key;
    /** Bound to this link: its drop fails the wait (the channel lives on its mux only). */
    LinkHandle link;
    uint32_t channel_id = 0;
    int64_t deadline_ms = 0;
    /** Told how the wait ended (Ok: the channel is open). */
    std::function<void(ChannelOpenErr)> done;
    /** AwaitChannelOpen's: a channel still opening at the deadline is reset (the bool forms leave it). */
    bool reset_on_timeout = false;
  };
  /** The key's live link now (pinned: re-resolving each tick could poll another link's mux), or none. */
  LinkHandle PinChannelOpenLinkLocked(const DialKey& peer_key);
  /** A ChannelOpenCb as a waiter's `done`. */
  static std::function<void(ChannelOpenErr)> CodedChannelOpenDone(uint32_t channel_id, ChannelOpenCb done);
  /** A bool callback as a waiter's `done` (the forms that leave at v8). */
  static std::function<void(ChannelOpenErr)> BoolChannelOpenDone(std::function<void(bool)> done);
  std::vector<ChannelOpenWaiter> channel_open_waiters_;
  /** SweepDueMs: what the last walk found. */
  int64_t sweep_due_ms_ = kNotDue;

  IoLaneMutex owned_mu_;
  IoLaneMutex& strand_mu_;
};

} // namespace pp::amp
