#include "amp/link/PeerLinkManager.h"

#include "amp/L3/ChannelSessionAccess.h"
#include "amp/link/CodedFailure.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "amp/L3/Types.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/DualDialElector.h"
#include "amp/L2/SessionControl.h"
#include "amp/link/Types.h"

#include <algorithm>
#include <iterator>
#include <limits>
#include <utility>

namespace pp::amp {

namespace {
constexpr const char* kNoCandidateLeft =
    "amp link: the dial has no candidate left (each one tried, its most attempts, or its end)";
} // namespace

LinkFailure PeerLinkManager::WrapPeerLinkFailure(const PeerLink::Failure& child) {
  switch (child.GetCode()) {
    case PeerLink::Err::DialTimeout:
      return LinkFailure::Of(LinkErr::DialTimeout,
                             detail::AppendFrom("amp link manager: dial timeout", "link", child.message));
    case PeerLink::Err::DualDialLost:
      return LinkFailure::Of(LinkErr::DualDialLost,
                             detail::AppendFrom("amp link manager: dual-dial lost", "link", child.message));
    case PeerLink::Err::VersionMismatch:
      return LinkFailure::Of(LinkErr::VersionMismatch,
                             detail::AppendFrom("amp link manager: version mismatch", "link", child.message));
    case PeerLink::Err::HandshakeFailed:
      return LinkFailure::Of(LinkErr::HandshakeFailed,
                             detail::AppendFrom("amp link manager: handshake failed", "link", child.message));
    case PeerLink::Err::TransportUnavailable:
      return LinkFailure::Of(LinkErr::TransportFailed,
                             detail::AppendFrom("amp link manager: transport unavailable", "link", child.message));
    case PeerLink::Err::TransportFailed:
    case PeerLink::Err::NoConnection:
    case PeerLink::Err::CarrierClosed:
    case PeerLink::Err::CarrierEnqueueFailed:
      return LinkFailure::Of(LinkErr::TransportFailed,
                             detail::AppendFrom("amp link manager: transport failed", "link", child.message));
    case PeerLink::Err::NotConnected:
      return LinkFailure::Of(LinkErr::AssociationNotReady,
                             detail::AppendFrom("amp link manager: association not ready", "link", child.message));
    default:
      return LinkFailure::Of(LinkErr::Generic,
                             detail::AppendFrom("amp link manager: link error", "link", child.message));
  }
}

LinkRoe PeerLinkManager::WrapPeerLinkResult(const PeerLink::LinkRoe& child) {
  if (child.isOk()) {
    return LinkRoe();
  }
  return LinkRoe::error(WrapPeerLinkFailure(child.error()));
}

PeerLinkManager::PeerLinkManager(adp::Endpoint& endpoint, MshIdentity local_identity, std::string local_peer_id,
                                 PeerLinkConfig config)
    : endpoint_(endpoint),
      local_identity_(std::move(local_identity)),
      local_peer_id_(std::move(local_peer_id)),
      book_(std::move(config)),
      strand_mu_(owned_mu_) {
  uplink_.SetRate(book_.Config().uplink_bytes_per_s, endpoint_.GetClock().NowMs());
  uplink_.SetForwardedShare(book_.Config().forwarded_share, endpoint_.GetClock().NowMs());
  ApplyConfigToEndpoint();
  InstallAcceptHandler();
}

PeerLinkManager::PeerLinkManager(adp::Endpoint& endpoint, MshIdentity local_identity, std::string local_peer_id,
                                 PeerLinkConfig config, IoLaneMutex& strand_mu)
    : endpoint_(endpoint),
      local_identity_(std::move(local_identity)),
      local_peer_id_(std::move(local_peer_id)),
      book_(std::move(config)),
      strand_mu_(strand_mu) {
  uplink_.SetRate(book_.Config().uplink_bytes_per_s, endpoint_.GetClock().NowMs());
  uplink_.SetForwardedShare(book_.Config().forwarded_share, endpoint_.GetClock().NowMs());
  ApplyConfigToEndpoint();
  InstallAcceptHandler();
}

void PeerLinkManager::ApplyConfigToEndpoint() {
  const auto& config = book_.Config();
  endpoint_.SetTuning(config.adp);
  endpoint_.SetPreSessionBudget(config.budgets.pre_session);
  endpoint_.SetAcceptKey(PreSessionPeerKey());
  // The endpoint's backstop on accepted associations: at least the table and its backlog (a host no longer sets it).
  endpoint_.SetMaxAcceptedConnections(
      std::max(adp::Endpoint::kDefaultMaxAcceptedConnections, config.max_links + config.max_pending_inbound));
}

PeerLinkManager::~PeerLinkManager() {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(strand_mu_);
  // Nested carriers Bind to an outer link's Mux ([A024]). Unbind while every Mux still
  // exists — LinkTable Clear order is arbitrary and ~ChannelSession would UAF.
  table_.ForEach([](PeerLink& link) {
    link.ReleaseCarrierHandlers();
    // Endpoint may outlive us holding the Connection — drop the `this` capture.
    if (auto* conn = link.ConnectionOrNull()) {
      conn->OnPathChange({});
    }
  });
  for (auto& pending : pending_carriers_) {
    if (pending.session) {
      pending.session->SetClosedCallback({});
      pending.session->ReleaseHandlers(); // their handlers call into this manager
    }
  }
  pending_carriers_.clear();
  table_.Clear();
}

void PeerLinkManager::SetLocalListenMultiaddrs(std::vector<std::string> multiaddrs) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(strand_mu_);
  local_listen_multiaddrs_ = std::move(multiaddrs);
}

void PeerLinkManager::SetAdvertisedProtocols(std::vector<std::string> protocols) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(strand_mu_);
  advertised_protocols_ = std::move(protocols);
}

void PeerLinkManager::SetCapabilityHandler(CapabilityHandler handler) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(strand_mu_);
  capability_handler_ = std::move(handler);
}

void PeerLinkManager::SetAdvertisedNodeInfo(std::string node_version, std::vector<std::string> features) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(strand_mu_);
  advertised_node_version_ = std::move(node_version);
  advertised_features_ = std::move(features);
}

std::optional<CapabilityPayload> PeerLinkManager::RemoteCapability(const std::string& peer_id) const {
  std::lock_guard lock(strand_mu_);
  const PeerLink* link = table_.FindByPeerId(peer_id);
  if (!link || link->Phase() != PeerLinkPhase::Connected || !link->RemoteCapability()) {
    return std::nullopt;
  }
  return *link->RemoteCapability();
}

std::optional<UnreadableCapabilityOffer> PeerLinkManager::UnreadableCapability(const std::string& peer_id) const {
  std::lock_guard lock(strand_mu_);
  const PeerLink* link = table_.FindByPeerId(peer_id);
  if (!link || link->Phase() != PeerLinkPhase::Connected || !link->UnreadableCapability()) {
    return std::nullopt;
  }
  return *link->UnreadableCapability();
}

CapabilityPayload PeerLinkManager::LocalCapability() const {
  std::lock_guard lock(strand_mu_);
  CapabilityPayload payload;
  payload.local_peer_id = local_peer_id_;
  payload.listen_multiaddrs = local_listen_multiaddrs_;
  payload.protocols = advertised_protocols_;
  payload.amp_wire = adp::kWireVersion;
  payload.node_version = advertised_node_version_;
  payload.features = advertised_features_;
  // This side reads receiver reports (v8.2) and takes carriers per tier on its nested links (v9.2).
  payload.amp_features = {adp::kReceiverReportsFeature, kCarrierTiersFeature};
  return payload;
}

void PeerLinkManager::SetListenAddrDisclosure(ListenAddrDisclosure disclosure) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(strand_mu_);
  listen_addr_disclosure_ = std::move(disclosure);
}

CapabilityPayload PeerLinkManager::CapabilityFor(const PeerLink& link) const {
  CapabilityPayload payload = LocalCapability();
  std::lock_guard lock(strand_mu_);
  if (listen_addr_disclosure_ && !listen_addr_disclosure_(link.RemotePeerId())) {
    payload.listen_multiaddrs.clear();
  }
  return payload;
}

std::optional<std::string> PeerLinkManager::PreferredMultiaddr(const std::string& peer_id) const {
  std::lock_guard lock(strand_mu_);
  if (peer_id.empty()) {
    return std::nullopt;
  }
  if (const auto it = book_.Endpoints().find(peer_id); it != book_.Endpoints().end()) {
    return it->second.multiaddr;
  }
  for (const auto& [_, rec] : book_.Endpoints()) {
    if (rec.peer_id == peer_id && !rec.multiaddr.empty()) {
      return rec.multiaddr;
    }
  }
  return std::nullopt;
}

std::optional<std::string> PeerLinkManager::HeldMultiaddr(const std::string& peer_id) const {
  std::lock_guard lock(strand_mu_);
  if (peer_id.empty()) {
    return std::nullopt;
  }
  if (const auto it = book_.Endpoints().find(peer_id); it != book_.Endpoints().end()) {
    if (auto held = DialBook::HeldAddress(it->second)) {
      return held;
    }
  }
  for (const auto& [_, rec] : book_.Endpoints()) {
    if (rec.peer_id == peer_id) {
      if (auto held = DialBook::HeldAddress(rec)) {
        return held;
      }
    }
  }
  return std::nullopt;
}

void PeerLinkManager::InstallAcceptHandler() {
  endpoint_.SetAcceptHandler([this](std::shared_ptr<adp::Connection> connection) {
    std::lock_guard lock(strand_mu_);
    OnInboundConnection(std::move(connection));
  });
}

Roe<void> PeerLinkManager::RegisterEndpoint(const std::string& peer_key, const std::string& multiaddr,
                                            const AddressProof proof) {
  std::lock_guard lock(strand_mu_);
  if (auto checked = DialBook::CheckEndpoint(multiaddr); !checked) {
    return checked;
  }
  if (auto room = MakeRoomForKeyLocked(peer_key); !room) {
    return room;
  }
  link_state_changed_ = true;
  return book_.RegisterEndpoint(peer_key, multiaddr, proof);
}

bool PeerLinkManager::HoldsKeyLocked(const DialKey& peer_key) const {
  if (inflight_associations_.contains(peer_key) || resolving_.contains(peer_key)) {
    return true; // a dial in flight, or its name being asked for
  }
  const auto* occupant = table_.FindByDialKey(peer_key);
  return occupant && occupant->Phase() == PeerLinkPhase::Connected;
}

Roe<void> PeerLinkManager::MakeRoomForKeyLocked(const DialKey& peer_key) {
  if (book_.Contains(peer_key) || book_.Size() < book_.KeyCap()) {
    return {};
  }
  const auto oldest = book_.LeastRecentlyUsed([this](const DialKey& key) { return HoldsKeyLocked(key); });
  if (!oldest) {
    dial_keys_refused_.fetch_add(1, std::memory_order_relaxed);
    return Error("amp link: dial book full");
  }
  ForgetKeyLocked(*oldest);
  dial_keys_let_go_.fetch_add(1, std::memory_order_relaxed);
  return {};
}

void PeerLinkManager::ForgetKeyLocked(const DialKey& peer_key) {
  link_state_changed_ = true;
  book_.UnregisterEndpoint(peer_key); // its record, backoff and resolved address
  EraseLastErrorLocked(peer_key);
}

Roe<void> PeerLinkManager::RegisterEndpointProvedAsFor(const std::string& key, const std::string& multiaddr,
                                                       const std::string& peer_key) {
  std::lock_guard lock(strand_mu_);
  const AddressProof proof =
      !peer_key.empty() && book_.IsProvedAddress(peer_key, multiaddr) ? AddressProof::Proved : AddressProof::Unproven;
  if (auto checked = DialBook::CheckEndpoint(multiaddr); !checked) {
    return checked;
  }
  if (auto room = MakeRoomForKeyLocked(key); !room) {
    return room;
  }
  link_state_changed_ = true;
  return book_.RegisterEndpoint(key, multiaddr, proof);
}

Roe<void> PeerLinkManager::RegisterEndpoints(const std::string& peer_key, const std::vector<std::string>& multiaddrs,
                                             const AddressProof proof) {
  std::lock_guard lock(strand_mu_);
  if (auto checked = DialBook::CheckEndpoints(multiaddrs); !checked) {
    return checked;
  }
  if (auto room = MakeRoomForKeyLocked(peer_key); !room) {
    return room;
  }
  link_state_changed_ = true;
  return book_.RegisterEndpoints(peer_key, multiaddrs, proof);
}

Roe<bool> PeerLinkManager::AppendEndpoint(const std::string& peer_key, const std::string& multiaddr) {
  std::lock_guard lock(strand_mu_);
  if (!peer_key.empty() && !book_.Contains(peer_key) && book_.Size() >= book_.KeyCap()) {
    dial_keys_refused_.fetch_add(1, std::memory_order_relaxed);
    return Error("amp link: dial book full"); // another peer's word takes no key's place
  }
  auto added = book_.AppendEndpoint(peer_key, multiaddr);
  if (added && *added) {
    link_state_changed_ = true;
  }
  return added;
}

bool PeerLinkManager::RemoveEndpoint(const std::string& peer_key, const std::string& multiaddr) {
  std::lock_guard lock(strand_mu_);
  if (!book_.RemoveEndpoint(peer_key, multiaddr)) {
    return false;
  }
  link_state_changed_ = true;
  if (!book_.Contains(peer_key)) { // its only address: as UnregisterEndpoint
    EraseLastErrorLocked(peer_key);
    if (resolving_.contains(peer_key)) {
      EndDialNotRegisteredLocked(peer_key);
    }
  }
  return true;
}

bool PeerLinkManager::KeepEndpoint(const std::string& peer_key, const std::string& multiaddr) {
  std::lock_guard lock(strand_mu_);
  if (!book_.KeepEndpoint(peer_key, multiaddr)) {
    return false;
  }
  link_state_changed_ = true;
  return true;
}

void PeerLinkManager::UnregisterEndpoint(const std::string& peer_key) {
  std::lock_guard lock(strand_mu_);
  // The key's own addresses go; an address an append holds stays, with the backoff (DialBook::ForgetOwn).
  link_state_changed_ = true;
  const bool stays = book_.ForgetOwn(peer_key);
  EraseLastErrorLocked(peer_key);
  if (!resolving_.contains(peer_key)) {
    return;
  }
  if (stays) {
    // A dial waiting on its name's address goes on at once to the address an append holds, dialled next now; the
    // name's answer, when it comes, is only kept (OnHostResolved finds no resolution under way).
    EndResolutionLocked(peer_key);
    if (const auto waiting = inflight_associations_.find(peer_key);
        waiting != inflight_associations_.end() && !waiting->second.empty()) {
      BeginOutboundDialLocked(peer_key);
    }
    return;
  }
  // A dial waiting on its name's address ends now: no link answers it, and the answer finds no record. The key stays
  // resolving, so a dial after a new registration joins that answer rather than asking again.
  EndDialNotRegisteredLocked(peer_key);
}

void PeerLinkManager::EndDialNotRegisteredLocked(const std::string& peer_key) {
  yielding_keys_.erase(peer_key);
  auto waiters = EndDialLocked(peer_key);
  if (waiters.empty()) {
    return;
  }
  PostCompletion([waiters = std::move(waiters)]() mutable {
    for (auto& waiter : waiters) {
      if (waiter) {
        waiter(
            LinkRoe::error(LinkFailure::Of(LinkErr::EndpointNotRegistered, "amp link: peer endpoint not registered")));
      }
    }
  });
}

PeerLink* PeerLinkManager::FindLink(const std::string& peer_key) {
  std::lock_guard lock(strand_mu_);
  if (auto* by_dial = table_.FindByDialKey(peer_key)) {
    return by_dial;
  }
  // Inbound protocol handlers / BindChannel often pass authenticated PeerId, not dial alias.
  return table_.FindByPeerId(peer_key);
}

const PeerLink* PeerLinkManager::FindLink(const std::string& peer_key) const {
  std::lock_guard lock(strand_mu_);
  if (const auto* by_dial = table_.FindByDialKey(peer_key)) {
    return by_dial;
  }
  return table_.FindByPeerId(peer_key);
}

PeerLink* PeerLinkManager::FindAdpLinkForKey(const DialKey& key) {
  if (auto* occupant = table_.FindByDialKey(key); occupant && !occupant->IsCarrierBacked()) {
    return occupant;
  }
  PeerLink* found = nullptr;
  table_.ForEach([&](PeerLink& link) {
    if (!found && !link.IsCarrierBacked() && link.PeerKey() == key) {
      found = &link;
    }
  });
  return found;
}

PeerLink* PeerLinkManager::FindNestedLinkForKey(const DialKey& key) {
  if (auto* occupant = table_.FindByDialKey(key); occupant && occupant->IsCarrierBacked()) {
    return occupant;
  }
  PeerLink* found = nullptr;
  table_.ForEach([&](PeerLink& link) {
    if (!found && link.IsCarrierBacked() && link.PeerKey() == key) {
      found = &link;
    }
  });
  return found;
}

PeerLink* PeerLinkManager::FindLinkByPeerId(const std::string& peer_id) {
  std::lock_guard lock(strand_mu_);
  return table_.FindByPeerId(peer_id);
}

PeerLink* PeerLinkManager::FindConnectedLinkByPeerId(const std::string& peer_id, const TransportClass transport) {
  std::lock_guard lock(strand_mu_);
  if (peer_id.empty()) {
    return nullptr;
  }
  PeerLink* found = nullptr;
  table_.ForEach([&](PeerLink& link) {
    if (!found && link.Phase() == PeerLinkPhase::Connected && link.Transport() == transport &&
        link.RemotePeerId() == peer_id) {
      found = &link;
    }
  });
  return found;
}

std::string PeerLinkManager::PeerIdForKeyLocked(const std::string& peer_key) const {
  if (const auto* occupant = table_.FindByDialKey(peer_key); occupant && !occupant->RemotePeerId().empty()) {
    return occupant->RemotePeerId();
  }
  if (const auto* ep = book_.Find(peer_key); ep && !ep->peer_id.empty()) {
    return ep->peer_id;
  }
  return peer_key;
}

const PeerLink* PeerLinkManager::ResolveConnectedLink(const std::string& peer_key) const {
  std::lock_guard lock(strand_mu_);
  if (peer_key.empty()) {
    return nullptr;
  }
  if (const auto* occupant = table_.FindByDialKey(peer_key);
      occupant && occupant->Phase() == PeerLinkPhase::Connected) {
    if (!occupant->IsCarrierBacked()) {
      return occupant;
    }
    // Relayed under the key: a direct link to the same peer that has since come up (a punch, a dial) takes new
    // traffic (a host's lab). One rule for every open, bind and read by key (v8; the port's since v7.5).
    const PeerLink* direct = nullptr;
    table_.ForEach([&](const PeerLink& link) {
      if (!direct && link.Phase() == PeerLinkPhase::Connected && !link.IsCarrierBacked() &&
          !occupant->RemotePeerId().empty() && link.RemotePeerId() == occupant->RemotePeerId()) {
        direct = &link;
      }
    });
    return direct ? direct : occupant;
  }
  const std::string peer_id = PeerIdForKeyLocked(peer_key);
  const PeerLink* adp = nullptr;
  const PeerLink* carrier = nullptr;
  table_.ForEach([&](const PeerLink& link) {
    if (link.Phase() != PeerLinkPhase::Connected || link.RemotePeerId() != peer_id) {
      return;
    }
    const PeerLink*& slot = link.IsCarrierBacked() ? carrier : adp;
    if (!slot) {
      slot = &link;
    }
  });
  return adp ? adp : carrier;
}

PeerLink* PeerLinkManager::ResolveConnectedLink(const std::string& peer_key) {
  return const_cast<PeerLink*>(std::as_const(*this).ResolveConnectedLink(peer_key));
}

PeerLink* PeerLinkManager::ResolveLinkLocked(const std::string& peer_key) {
  if (auto* live = ResolveConnectedLink(peer_key)) {
    return live;
  }
  return FindLink(peer_key);
}

const PeerLink* PeerLinkManager::FindLinkByPeerId(const std::string& peer_id) const {
  std::lock_guard lock(strand_mu_);
  return const_cast<PeerLinkManager*>(this)->FindLinkByPeerId(peer_id);
}

PeerLink* PeerLinkManager::FindConnectedLinkForPeerId(const std::string& peer_id) {
  std::lock_guard lock(strand_mu_);
  auto* link = table_.FindByPeerId(peer_id);
  if (link && link->Phase() == PeerLinkPhase::Connected) {
    return link;
  }
  return nullptr;
}

PeerLink* PeerLinkManager::ElectDualDialWinner(PeerLink& existing, PeerLink& candidate) const {
  std::lock_guard lock(strand_mu_);
  return DualDialElector::Elect(existing, candidate, local_peer_id_, endpoint_.GetClock().NowMs());
}

void PeerLinkManager::DropLink(const std::string& peer_key, const LinkDropReason reason) {
  std::lock_guard lock(strand_mu_);
  if (auto* link = table_.FindByDialKey(peer_key)) {
    DropLinkNow(*link, reason);
  }
}

void PeerLinkManager::DropLinkNow(PeerLink& live, const LinkDropReason reason) {
  PeerLink* link = &live;
  // A dial under way on this link ends with it, now: its waiters told, its place among the dials given back, with no
  // backoff and no next candidate. Dropped because a direct link to the same peer is connected (a dual dial's, or one
  // taking its key), the dial succeeds on that link and proves nothing about its own address. A relayed link never
  // stands for a direct dial, as for EnsureAssociation's lookup by PeerId: with no direct link, the dial fails.
  if (link->IsOutbound() && !link->IsCarrierBacked() && link->DialUnderWay()) {
    const bool for_another = (reason == LinkDropReason::DualDialLost || reason == LinkDropReason::Displaced) &&
                             FindConnectedLinkByPeerId(link->RemotePeerId(), TransportClass::Adp) != nullptr;
    if (for_another) {
      if (link->StopDialUntold()) {
        EndDialForAnotherLinkLocked(link->PeerKey());
      }
    } else {
      suppress_dial_backoff_.insert(link->PeerKey()); // FinishDial takes it
      link->EndDialWithDrop(LinkDropReasonName(reason));
    }
  }
  const LinkId id = link->Id();
  LinkEvent dropped = MakeLinkEvent(LinkEvent::Kind::Dropped, *link);
  dropped.reason = reason;
  if (reason == LinkDropReason::VersionMismatch) {
    dropped.version_mismatch = link->LastVersionMismatch();
  }
  dropped.was_connected = connected_link_ids_.erase(link->Id()) > 0;
  if (auto* conn = link->ConnectionOrNull(); conn && !link->IsCarrierBacked()) {
    if (conn->LastAuthRxMs() > 0) {
      const int64_t now_ms = endpoint_.GetClock().NowMs();
      dropped.last_rx_age_ms = now_ms - conn->LastAuthRxMs();
      if (dropped.was_connected) {
        // Heard from outside after this link last heard its peer: this link's own last packet is that moment, so it
        // never counts itself.
        const int64_t heard = endpoint_.LastHeardOutsideMs(adp::EffectiveFamily(conn->PeerEndpoint()));
        dropped.heard_outside = heard > conn->LastAuthRxMs() && heard <= now_ms;
      }
    }
    dropped.keepalive_interval_ms = std::max(conn->LocalKeepaliveIntervalMs(), conn->PeerKeepaliveIntervalMs());
    dropped.peer_close_reason = conn->PeerClose().reason;
    conn->OnPathChange({});
  }
  // Tell the peer to evict too — silent local-only drop left the far side holding a zombie
  // inbound that rejected redial as "ESTABLISH rejected (duplicate)" (on a LAN).
  // Clear OnMessage before Close/erase so Endpoint/Pump cannot UAF into a dying PeerLink
  // (Windows SEH 0xc0000005 in punch blackhole / dial-timeout teardown).
  if (!link->IsCarrierBacked()) {
    if (auto* conn = link->ConnectionOrNull()) {
      conn->OnMessage({});
      if (!conn->IsClosed()) {
        CloseWithReason(*conn, *link, reason);
      }
    }
  }
  // Nested link: unbind from outer Mux while that Mux is still alive.
  link->ReleaseCarrierHandlers();
  ChannelMux* dying_mux = link->Mux();
  if (dying_mux) {
    // Other nested carriers may still point at this Mux — orphan before it dies.
    table_.ForEach([&](PeerLink& other) {
      if (&other == link) {
        return;
      }
      other.OrphanCarriersOn(dying_mux);
    });
    for (auto& pending : pending_carriers_) {
      if (pending.session && ChannelSessionAccess::Mux(*pending.session) == dying_mux) {
        ChannelSessionAccess::OrphanFromMux(*pending.session);
      }
    }
    dying_mux->ClearProtocolHandlers();
  }
  // Channel sessions on the dying mux learn the channel ended — and drop their mux pointer —
  // only after the link is erased, so a closed-callback that redials this peer cannot have its
  // new link erased underneath it.
  std::vector<std::function<void()>> channel_notices;
  if (dying_mux) {
    channel_notices = dying_mux->DetachAllChannels();
  }
  table_.EraseById(id); // its key index only if it still names this link (A024 sharing)
  for (auto& notice : channel_notices) {
    notice();
  }
  // A nested link dropped before its handshake finished (carrier closed, shutdown) never reaches
  // FinishNestedCarrier: fail its waiters rather than strand them.
  if (auto it = nested_waiters_.find(id); it != nested_waiters_.end()) {
    auto waiters = std::move(it->second);
    nested_waiters_.erase(it);
    PostCompletion([waiters = std::move(waiters)]() mutable {
      for (auto& waiter : waiters) {
        if (waiter) {
          waiter(LinkRoe::error(LinkFailure::Of(LinkErr::TransportFailed, "amp link: nested link dropped")));
        }
      }
    });
  }
  // After the Dropped event (both are posted in order): a VerifyLink caller hearing `false` finds
  // the drop already seen by link-event listeners (e.g. a reach record marking the peer down).
  EmitLinkEvent(std::move(dropped));
  AnswerVerifyWaiters(id, false);
}

void PeerLinkManager::EndDialForAnotherLinkLocked(const std::string& peer_key) {
  // As FinishDial's success, less what only a link that completed its own handshake may do: no promotion or proof of
  // the address it tried (PromoteDialWinner), no ClearBackoff, no presence for the link going.
  book_.DecConcurrentDials();
  yielding_counted_.erase(peer_key);
  yielding_keys_.erase(peer_key); // the dial is over; the connected link says whose it is
  EraseLastErrorLocked(peer_key);
  book_.MarkUsed(peer_key);
  book_.ResetDialIndex(peer_key); // the next dial starts at the first candidate, in the order they were
  std::vector<LinkCb> waiters = EndDialLocked(peer_key);
  if (!waiters.empty()) {
    PostCompletion([waiters = std::move(waiters)]() mutable {
      for (auto& waiter : waiters) {
        if (waiter) {
          waiter(LinkRoe());
        }
      }
    });
  }
}

void PeerLinkManager::ScheduleDropLink(std::string peer_key, const LinkDropReason reason) {
  std::lock_guard lock(strand_mu_);
  if (auto* link = table_.FindByDialKey(peer_key)) {
    pending_drops_.emplace_back(link->Handle(), reason);
  }
}

void PeerLinkManager::ScheduleDropLink(const LinkHandle link, const LinkDropReason reason) {
  std::lock_guard lock(strand_mu_);
  pending_drops_.emplace_back(link, reason);
}

void PeerLinkManager::DropLinkByHandle(const LinkHandle handle, const LinkDropReason reason) {
  std::lock_guard lock(strand_mu_);
  if (auto* link = table_.FindLive(handle)) {
    DropLinkNow(*link, reason); // whether or not it still holds its dial key
  }
}

void PeerLinkManager::ScheduleAdoptDialAlias(std::string remote_peer_id, std::string dial_alias,
                                             const TransportClass transport) {
  std::lock_guard lock(strand_mu_);
  if (remote_peer_id.empty() || dial_alias.empty()) {
    return;
  }
  pending_alias_adopt_.push_back({std::move(remote_peer_id), std::move(dial_alias), transport});
}

size_t PeerLinkManager::CountConnectedLinksForPeerId(const std::string& peer_id) const {
  std::lock_guard lock(strand_mu_);
  if (peer_id.empty()) {
    return 0;
  }
  size_t n = 0;
  table_.ForEach([&](const PeerLink& link) {
    if (link.Phase() == PeerLinkPhase::Connected && link.RemotePeerId() == peer_id) {
      ++n;
    }
  });
  return n;
}

PeerLinkCapStats PeerLinkManager::CapStats() const {
  PeerLinkCapStats stats;
  stats.dials_refused_at_cap = dials_refused_at_cap_.load(std::memory_order_relaxed);
  stats.dials_refused_table_full = dials_refused_table_full_.load(std::memory_order_relaxed);
  stats.inbound_refused_table_full = inbound_refused_table_full_.load(std::memory_order_relaxed);
  stats.yielding_dials_refused = yielding_dials_refused_.load(std::memory_order_relaxed);
  stats.yielding_links_taken = yielding_links_taken_.load(std::memory_order_relaxed);
  stats.dial_keys_let_go = dial_keys_let_go_.load(std::memory_order_relaxed);
  stats.dial_keys_refused = dial_keys_refused_.load(std::memory_order_relaxed);
  return stats;
}

PeerLinkBudgetStats PeerLinkManager::BudgetStats() const {
  const auto datagrams = endpoint_.Stats();
  PeerLinkBudgetStats stats;
  stats.over_source = datagrams.rx_over_source_budget;
  stats.over_association = datagrams.rx_over_association_budget;
  stats.opens_refused = opens_over_budget_.load(std::memory_order_relaxed);
  stats.rekeys_held = rekeys_held_.load(std::memory_order_relaxed);
  stats.rekey_acks_ignored = rekey_acks_ignored_.load(std::memory_order_relaxed);
  return stats;
}

std::optional<LinkHandle> PeerLinkManager::ConnectedLinkFor(const std::string& peer_key) const {
  std::lock_guard lock(strand_mu_);
  if (const auto* link = ResolveConnectedLink(peer_key)) {
    return link->Handle();
  }
  return std::nullopt;
}

std::vector<LinkSnapshotEx> PeerLinkManager::LinksOfPeer(const std::string& peer_id) const {
  std::lock_guard lock(strand_mu_);
  std::vector<LinkSnapshotEx> links;
  if (peer_id.empty()) {
    return links;
  }
  table_.ForEach([&](const PeerLink& link) {
    if (link.Phase() == PeerLinkPhase::Connected && link.RemotePeerId() == peer_id) {
      const auto* ep = book_.Find(link.PeerKey());
      links.push_back(SnapshotOf(&link, link.PeerKey(), ep));
    }
  });
  return links;
}

bool PeerLinkManager::OnLinkEstablished(PeerLink& link) {
  const auto& budgets = book_.Config().budgets;
  if (auto* mux = link.Mux()) {
    mux->SetTuning(book_.Config().mux);
    mux->SetTrafficCounters(traffic_counters_);
    mux->SetUplink(&uplink_);
    mux->SetOpenBudget(budgets.opens, [this] { opens_over_budget_.fetch_add(1, std::memory_order_relaxed); });
  }
  if (auto* conn = link.ConnectionOrNull()) {
    conn->SetCongestionControl(book_.Config().congestion_control);
  }
  link.SetRekeyBudget(
      budgets.min_rekey_interval.count(), [this] { rekeys_held_.fetch_add(1, std::memory_order_relaxed); },
      [this] { rekey_acks_ignored_.fetch_add(1, std::memory_order_relaxed); });
  std::lock_guard lock(strand_mu_);
  // Punched: our burst dial won (ephemeral burst key), the peer's punch reached us while we were bursting toward it
  // (simultaneous open), or any link to a peer we are punching (BurstDial's options: primed, maybe holding) — the
  // way through the NATs is the punch's whichever dial took it. Read before adopt may rekey the link.
  if (!link.IsCarrierBacked() &&
      (IsEphemeralDialKey(link.PeerKey()) || (!link.IsOutbound() && HasBurstDialFor(link.RemotePeerId())) ||
       punching_.contains(link.RemotePeerId()))) {
    link.MarkPunched();
  }
  if (!AdoptInboundOrDropDuplicate(link)) {
    if (link.Mux()) {
      link.Mux()->ClearProtocolHandlers();
    }
    return false;
  }
  ApplyProtocolHandlers(link);
  RefreshPresence(link);
  connected_link_ids_.insert(link.Id());
  ApplyPendingKeepaliveTier(link);
  WatchPathChanges(link);
  EmitLinkEvent(MakeLinkEvent(LinkEvent::Kind::Connected, link));
  // Nested carrier links skip the full ch0 exchange — reachability is already established over the outer link; they
  // trade Amp's own features only (carriers per tier, v9.2).
  if (!link.IsCarrierBacked()) {
    StartCapabilityExchange(link);
  } else {
    StartNestedFeatureExchange(link);
  }
  const std::string peer_id = link.RemotePeerId();
  if (!peer_id.empty()) {
    std::vector<PeerConnectedListener> listeners;
    {
      // Copy under lock — already hold strand_mu_.
      listeners.reserve(peer_connected_listeners_.size());
      for (const auto& [_, fn] : peer_connected_listeners_) {
        if (fn) {
          listeners.push_back(fn);
        }
      }
    }
    if (!listeners.empty()) {
      // Off establish stack — L4 waiters must not run under association mutation.
      PostCompletion([listeners = std::move(listeners), peer_id]() {
        for (const auto& fn : listeners) {
          fn(peer_id);
        }
      });
    }
  }
  return true;
}

bool PeerLinkManager::AdoptInboundOrDropDuplicate(PeerLink& candidate) {
  std::lock_guard lock(strand_mu_);
  if (candidate.RemotePeerId().empty()) {
    return true;
  }
  const std::string remote = candidate.RemotePeerId();

  // The election is between the candidate and the other Connected link to the same PeerId of its own kind (carried or
  // not), whatever order the table walks in. A link of the other kind never stands in for it: an ADP session and a
  // nested carrier session to the same PeerId coexist ([A024]).
  PeerLink* existing = nullptr;
  bool other_kind_connected = false;
  table_.ForEach([&](PeerLink& link) {
    if (existing || &link == &candidate || link.Phase() != PeerLinkPhase::Connected || link.RemotePeerId() != remote) {
      return;
    }
    if (link.IsCarrierBacked() == candidate.IsCarrierBacked()) {
      existing = &link;
    } else {
      other_kind_connected = true;
    }
  });

  if (!existing && other_kind_connected) {
    return true; // [A024]: beside a link of the other kind, with none of its own
  }
  if (!existing) {
    if (!candidate.IsOutbound()) {
      for (const auto& [alias, rec] : book_.Endpoints()) {
        // Skip BurstDial leftovers: an aborted punch's amp:burst:* record once named a relay
        // carrier link (dogfooding, 2026-09-24).
        if (rec.peer_id == remote && !IsEphemeralDialKey(alias) && !table_.ContainsDialKey(alias)) {
          BindDialAlias(candidate.Id(), alias);
          return true;
        }
      }
    }
    return true;
  }

  // Dual-dial ([A026]): elect one Session per PeerId and kind — reject keep-both.
  PeerLink* winner = ElectDualDialWinner(*existing, candidate);
  PeerLink* loser = (winner == existing) ? &candidate : existing;

  if (loser == &candidate) {
    // Do not erase `candidate` here — PeerLink is still on the stack ([A026]).
    return false;
  }

  // Existing link loses: never DropLink here — may be mid-pump or still referenced by L4
  // ChannelSession mux pointers ([A026]/A027]/OWNERSHIP). Clear handlers, demote, erase on Tick.
  if (loser->Mux()) {
    loser->Mux()->ClearProtocolHandlers();
  }
  loser->DemoteForScheduledDrop();
  ScheduleDropLink(loser->PeerKey(), LinkDropReason::DualDialLost);
  // Winner is the new candidate — prefer dial alias when free.
  if (!candidate.IsOutbound()) {
    for (const auto& [alias, rec] : book_.Endpoints()) {
      if (rec.peer_id == remote && !IsEphemeralDialKey(alias) && !table_.ContainsDialKey(alias) &&
          candidate.PeerKey() != alias) {
        BindDialAlias(candidate.Id(), alias);
        return true;
      }
    }
  }
  return true;
}

std::string PeerLinkManager::DeriveRemotePeerId(const ByteVector& identity_public_key) const {
  std::lock_guard lock(strand_mu_);
  if (book_.Config().peer_id_from_identity) {
    return book_.Config().peer_id_from_identity(identity_public_key);
  }
  return IdentityPublicKeyFingerprint(identity_public_key);
}

PeerLink* PeerLinkManager::FindConnectedInboundLink() {
  std::lock_guard lock(strand_mu_);
  PeerLink* found = nullptr;
  table_.ForEach([&](PeerLink& link) {
    if (found) {
      return;
    }
    if (!link.IsOutbound() && link.Phase() == PeerLinkPhase::Connected) {
      found = &link;
    }
  });
  return found;
}

bool PeerLinkManager::IsConnected(const std::string& peer_key) const {
  // A dial still in flight (or backing off) can hold the key while another link to the same
  // peer — e.g. an accepted relay carrier — is already Connected: that peer is connected.
  return ResolveConnectedLink(peer_key) != nullptr;
}

PeerLinkSnapshot PeerLinkManager::GetLinkSnapshot(const std::string& peer_key) const {
  std::lock_guard lock(strand_mu_);
  const auto now = std::chrono::steady_clock::now();
  const LinkStateView::KeyState state = KeyStateLocked(peer_key, now);
  PeerLinkSnapshot snap;
  snap.phase = state.phase;
  snap.detail = state.detail;
  snap.has_endpoint = state.has_endpoint;
  snap.has_own_endpoint = state.has_own_endpoint;
  snap.carrier_backed = state.carrier_backed;
  snap.multiaddr = state.multiaddr;
  if (state.phase == PeerLinkPhase::Backoff) {
    snap.backoff_remaining = std::chrono::duration_cast<std::chrono::milliseconds>(state.backoff_until - now);
  }
  return snap;
}

LinkStateView::KeyState PeerLinkManager::KeyStateLocked(const std::string& peer_key,
                                                        const std::chrono::steady_clock::time_point now) const {
  LinkStateView::KeyState state;
  state.has_endpoint = book_.Contains(peer_key);
  state.has_own_endpoint = HasOwnEndpoint(book_.Find(peer_key));
  if (const auto* link = ResolveConnectedLink(peer_key)) {
    state.phase = PeerLinkPhase::Connected;
    state.connected_link = link->Handle();
    state.carrier_backed = link->IsCarrierBacked();
    if (state.has_endpoint) {
      state.multiaddr = book_.Endpoints().at(peer_key).multiaddr;
    }
    return state;
  }
  if (!state.has_endpoint) {
    state.phase = PeerLinkPhase::Unavailable;
    return state;
  }
  state.multiaddr = book_.Endpoints().at(peer_key).multiaddr;
  if (const auto* link = FindLink(peer_key)) {
    state.phase = link->Phase();
  } else if (const auto until = book_.BackoffUntil(peer_key, now)) {
    state.phase = PeerLinkPhase::Backoff;
    state.backoff_until = *until;
  } else {
    state.phase = PeerLinkPhase::Idle;
  }
  if (const auto err = last_error_.find(peer_key); err != last_error_.end()) {
    state.detail = err->second.message;
  }
  return state;
}

std::shared_ptr<const LinkStateView::BookPart> PeerLinkManager::BookPartLocked(
    const std::chrono::steady_clock::time_point now) const {
  if (book_part_ && book_part_book_generation_ == book_.Generation() &&
      book_part_error_generation_ == last_error_generation_) {
    return book_part_;
  }
  auto part = std::make_shared<LinkStateView::BookPart>();
  part->keys.reserve(book_.Endpoints().size());
  for (const auto& [key, rec] : book_.Endpoints()) {
    // As KeyStateLocked says for a key no link speaks for: booked, its address, backing off or idle.
    LinkStateView::KeyState state;
    state.has_endpoint = true;
    state.has_own_endpoint = HasOwnEndpoint(&rec);
    state.multiaddr = rec.multiaddr;
    if (const auto until = book_.BackoffUntil(key, now)) {
      state.phase = PeerLinkPhase::Backoff;
      state.backoff_until = *until;
    } else {
      state.phase = PeerLinkPhase::Idle;
    }
    if (const auto err = last_error_.find(key); err != last_error_.end()) {
      state.detail = err->second.message;
    }
    part->keys.emplace(key, std::move(state));
    if (!rec.peer_id.empty()) {
      part->keys_by_peer_id[rec.peer_id].push_back(key);
    }
  }
  // PreferredMultiaddr's rule in one pass: a peer id answers with the first record (in the book's order) that names it
  // and has an address; a dial key with its own record, whatever that holds (it is looked up first).
  for (const auto& [key, rec] : book_.Endpoints()) {
    if (!rec.peer_id.empty() && !rec.multiaddr.empty()) {
      part->preferred_multiaddrs.try_emplace(rec.peer_id, rec.multiaddr);
    }
  }
  for (const auto& [key, rec] : book_.Endpoints()) {
    part->preferred_multiaddrs.insert_or_assign(key, rec.multiaddr);
  }
  // HeldMultiaddr's the same way, over the addresses each record holds as its own: a dial key whose record has none
  // answers as a peer id.
  for (const auto& [key, rec] : book_.Endpoints()) {
    if (!rec.peer_id.empty()) {
      if (auto held = DialBook::HeldAddress(rec)) {
        part->held_multiaddrs.try_emplace(rec.peer_id, std::move(*held));
      }
    }
  }
  for (const auto& [key, rec] : book_.Endpoints()) {
    if (auto held = DialBook::HeldAddress(rec)) {
      part->held_multiaddrs.insert_or_assign(key, std::move(*held));
    }
  }
  book_part_ = std::move(part);
  book_part_book_generation_ = book_.Generation();
  book_part_error_generation_ = last_error_generation_;
  return book_part_;
}

LinkStateView PeerLinkManager::BuildLinkStateView() const {
  std::lock_guard lock(strand_mu_);
  const auto now = std::chrono::steady_clock::now();
  LinkStateView view;
  view.link_count = table_.size();
  view.book = BookPartLocked(now);
  // What a link can change: the state of a key bound to it, of its peer's id, and of each booked key whose record names
  // a peer with a link (ResolveConnectedLink, or the phase of the key's own link). Every other booked key reads from
  // the book part; any other key is Unavailable: not booked and bound to no link, so it names a peer only as itself,
  // and no connected link has that peer id.
  auto add = [&](const std::string& key) {
    if (!key.empty() && !view.keys.contains(key)) {
      view.keys.emplace(key, KeyStateLocked(key, now));
    }
  };
  table_.ForEachDialKey([&](const DialKey& key, const PeerLink&) { add(key); });
  table_.ForEach([&](const PeerLink& link) {
    const std::string& peer_id = link.RemotePeerId();
    if (peer_id.empty() || view.peers.contains(peer_id)) {
      return;
    }
    add(peer_id);
    if (const auto booked = view.book->keys_by_peer_id.find(peer_id); booked != view.book->keys_by_peer_id.end()) {
      for (const DialKey& key : booked->second) {
        add(key);
      }
    }
    const LinkSnapshotEx adp = GetSnapshotByPeerId(peer_id, TransportClass::Adp);
    const LinkSnapshotEx carrier = GetSnapshotByPeerId(peer_id, TransportClass::Carrier);
    view.peers.emplace(peer_id, LinkStateView::PeerState{
                                    .connected_adp = IsConnectedToPeerId(peer_id),
                                    .reachable = IsReachable(peer_id),
                                    .snapshot_adp_connected = adp.transport == TransportClass::Adp &&
                                                              adp.base.phase == PeerLinkPhase::Connected,
                                    .snapshot_carrier_connected = carrier.transport == TransportClass::Carrier &&
                                                                  carrier.base.phase == PeerLinkPhase::Connected});
  });
  return view;
}

void PeerLinkManager::EnsureAssociation(const std::string& peer_key, LinkCb on_complete) {
  EnsureAssociation(peer_key, LinkWork::Own, std::move(on_complete));
}

void PeerLinkManager::EnsureAssociation(const std::string& peer_key, const LinkWork work, LinkCb on_complete) {
  std::lock_guard lock(strand_mu_);
  const bool own = work == LinkWork::Own;
  if (auto* connected = table_.FindByDialKey(peer_key); connected && connected->Phase() == PeerLinkPhase::Connected) {
    if (own) {
      ClaimLocked(peer_key, connected);
    }
    if (on_complete) {
      on_complete(LinkRoe());
    }
    return;
  }

  const auto ep_it = book_.Endpoints().find(peer_key);
  if (ep_it != book_.Endpoints().end()) {
    // Prefer Connected ADP for this PeerId ([A024]/[A026]); carriers must not satisfy ADP dials.
    if (auto* existing = table_.FindByPeerId(ep_it->second.peer_id, TransportClass::Adp);
        existing && existing->Phase() == PeerLinkPhase::Connected && !existing->IsCarrierBacked()) {
      if (existing->PeerKey() != peer_key) {
        BindDialAlias(existing->Id(), peer_key);
      }
      if (own) {
        ClaimLocked(existing->PeerKey(), existing);
      }
      if (on_complete) {
        on_complete(LinkRoe());
      }
      return;
    }
  }

  // A hostname being resolved for this key: its dial follows (OnHostResolved).
  if (resolving_.contains(peer_key)) {
    const auto waiting = inflight_associations_.find(peer_key);
    if (waiting == inflight_associations_.end() || waiting->second.empty()) {
      // Its dial ended while the name is still asked for (an unregister, an abort): this one starts the dial again, for
      // its own work and under the dial caps, as a fresh dial does. The name's resolution holds a place among the
      // dials, and the dial takes that place: it is checked with the place free, and the place is counted for its work.
      const bool counted_yielding = yielding_counted_.erase(peer_key) > 0;
      book_.DecConcurrentDials();
      const bool admitted = AdmitDialLocked(peer_key, own, on_complete);
      book_.IncConcurrentDials();
      if (admitted ? yielding_keys_.contains(peer_key) : counted_yielding) {
        yielding_counted_.insert(peer_key);
      }
      if (!admitted) {
        return;
      }
    }
    if (own) {
      ClaimLocked(peer_key, nullptr);
    }
    JoinDialLocked(peer_key, std::move(on_complete));
    return;
  }

  // Join an ADP dial in flight; a nested handshake under the same key is a different link (A024).
  if (auto* existing = FindAdpLinkForKey(peer_key)) {
    if (existing->Phase() == PeerLinkPhase::Handshaking || existing->Phase() == PeerLinkPhase::Dialing) {
      if (own) {
        ClaimLocked(peer_key, existing);
      }
      JoinDialLocked(peer_key, std::move(on_complete));
      return;
    }
    // Stale Backoff/Idle occupant blocks a fresh dial; drop and continue.
    if (existing->Phase() != PeerLinkPhase::Connected) {
      DropLinkNow(*existing, LinkDropReason::Displaced);
    }
  }

  if (ep_it == book_.Endpoints().end()) {
    if (on_complete) {
      on_complete(
          LinkRoe::error(LinkFailure::Of(LinkErr::EndpointNotRegistered, "amp link: peer endpoint not registered")));
    }
    return;
  }

  const auto now = std::chrono::steady_clock::now();
  if (book_.InBackoff(peer_key, now, own ? LinkWork::Own : LinkWork::Yielding)) {
    if (on_complete) {
      on_complete(LinkRoe::error(LinkFailure::Of(LinkErr::DialInBackoff, "amp link: dial in backoff")));
    }
    return;
  }
  book_.EraseExpiredBackoff(peer_key, now);

  if (!AdmitDialLocked(peer_key, own, on_complete)) {
    return;
  }

  book_.ResetDialIndex(peer_key);
  JoinDialLocked(peer_key, std::move(on_complete));
  BeginOutboundDialLocked(peer_key);
}

bool PeerLinkManager::AdmitDialLocked(const std::string& peer_key, const bool own, LinkCb& on_complete) {
  if (own) {
    yielding_keys_.erase(peer_key);
  } else {
    yielding_keys_.insert(peer_key);
  }
  if (auto refused = DialRefusalLocked(peer_key)) {
    yielding_keys_.erase(peer_key);
    if (on_complete) {
      on_complete(LinkRoe::error(std::move(*refused)));
    }
    return false;
  }
  return true;
}

void PeerLinkManager::BeginOutboundDialLocked(const std::string& peer_key, const AttemptBegin begin) {
  // Never dial over a Connected occupant. A candidate retry queued before another link (e.g. a
  // relay carrier, A024) connected under this key would otherwise take the key from it (Insert
  // re-points the index) and, when that dial failed too, erase it — leaving the live link
  // unfindable by key, so every later OpenChannel re-dialed the stale candidates.
  if (const auto* occupant = table_.FindByDialKey(peer_key);
      occupant && occupant->Phase() == PeerLinkPhase::Connected) {
    book_.ResetDialIndex(peer_key);
    auto waiters = EndDialLocked(peer_key);
    PostCompletion([waiters = std::move(waiters)]() mutable {
      for (auto& waiter : waiters) {
        if (waiter) {
          waiter(LinkRoe());
        }
      }
    });
    return;
  }
  const auto ep_it = book_.Endpoints().find(peer_key);
  if (ep_it == book_.Endpoints().end()) {
    auto waiters = EndDialLocked(peer_key);
    PostCompletion([waiters = std::move(waiters)]() mutable {
      for (auto& waiter : waiters) {
        if (waiter) {
          waiter(LinkRoe::error(
              LinkFailure::Of(LinkErr::EndpointNotRegistered, "amp link: peer endpoint not registered")));
        }
      }
    });
    return;
  }

  // Every new attempt of a dial begins here: at the active candidate when the dial has not tried it and is under its
  // most attempts and before its end, else at the first untried candidate, or none (the dial ends). A name going on
  // after its own lookup is the attempt that lookup began.
  if (const auto facts = dial_facts_.find(peer_key); facts != dial_facts_.end() && begin == AttemptBegin::Next) {
    const auto& tried = facts->second.tried;
    const std::string& active = ep_it->second.multiaddr;
    const bool fits =
        tried.size() < kMaxAttemptsPerDial && endpoint_.GetClock().NowMs() < DialEndsMsLocked(facts->second) &&
        std::none_of(
            tried.begin(), tried.end(), [&](const std::string& t) { return DialBook::SameAddress(t, active); });
    if (!fits && !AdvanceDialLocked(peer_key)) {
      EndDialMissedLocked(peer_key);
      return;
    }
  }

  if (auto refused = DialRefusalLocked(peer_key)) {
    yielding_keys_.erase(peer_key);
    auto waiters = EndDialLocked(peer_key);
    PostCompletion([waiters = std::move(waiters), refused = std::move(*refused)]() mutable {
      for (auto& waiter : waiters) {
        if (waiter) {
          waiter(LinkRoe::error(refused));
        }
      }
    });
    return;
  }

  if (const auto facts = dial_facts_.find(peer_key); facts != dial_facts_.end()) {
    auto& tried = facts->second.tried; // an attempt at the active candidate begins (its name resolved first, if one)
    const std::string& address = ep_it->second.multiaddr;
    if (std::none_of(tried.begin(), tried.end(),
                     [&](const std::string& t) { return DialBook::SameAddress(t, address); })) {
      tried.push_back(address);
    }
    facts->second.failed.reset(); // an attempt begins: an earlier one's failure is not the dial's end
  }
  if (book_.NeedsResolution(peer_key)) {
    StartResolutionLocked(peer_key);
    return;
  }

  adp::OpenParams params;
  params.ApplyTuning(book_.Config().adp);
  params.key = PreSessionPeerKey();
  params.mint_id = true;
  params.peer = ep_it->second.endpoint;
  params.reduce_rtx_until_authenticated = true;
  params.dialer_backoff = true; // our own hello: resent like SYNs; the peer's Close is a refusal
  auto opened = endpoint_.Open(params);
  // Same-ms mint collision (pre-seq fix) or rare id clash — remint once.
  if (!opened && opened.error().message.find("assoc already open") != std::string::npos) {
    params.id = {};
    params.mint_id = true;
    opened = endpoint_.Open(params);
  }
  if (!opened) {
    auto waiters = EndDialLocked(peer_key); // the dial ends here, with no DialFailed
    PostCompletion([waiters = std::move(waiters), msg = opened.error().message]() mutable {
      for (auto& waiter : waiters) {
        if (waiter) {
          waiter(LinkRoe::error(LinkFailure::Of(LinkErr::TransportFailed, msg)));
        }
      }
    });
    return;
  }

  book_.IncConcurrentDials();
  const bool yielding = yielding_keys_.contains(peer_key);
  if (yielding) {
    yielding_counted_.insert(peer_key);
  }

  auto link =
      std::make_unique<PeerLink>(peer_key, ep_it->second.peer_id, true, *opened, local_identity_, MakeHostPorts());
  AssignLinkIdentity(*link);
  link->SetYielding(yielding);
  // Insert before StartOutboundHandshake: Start may FailAssociation synchronously (send
  // failure), and FinishDial must FindLink / ScheduleDropLink against a table occupant.
  // Inserting after Start left a zombie link and raced DropLink on Windows (SEH 0xc0000005).
  PeerLink* raw = link.get();
  const LinkHandle handle = raw->Handle();
  if (const auto facts = dial_facts_.find(peer_key); facts != dial_facts_.end()) {
    const auto& rec = ep_it->second; // as it is now: a later registration may move the dial's active candidate
    facts->second.attempt =
        DialAttempt{handle, rec.multiaddr, book_.IsProved(peer_key, rec.multiaddr), adp::EffectiveFamily(rec.endpoint)};
  }
  table_.Insert(std::move(link));
  raw->StartOutboundHandshake(
      [this, peer_key, handle](PeerLink::LinkRoe result) { FinishDial(peer_key, handle, WrapPeerLinkResult(result)); });
}

void PeerLinkManager::SetHostResolver(HostResolveFn resolve) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(strand_mu_);
  host_resolver_ = std::move(resolve);
}

void PeerLinkManager::StartResolutionLocked(const std::string& peer_key) {
  const auto* rec = book_.Find(peer_key);
  if (!rec) {
    FailCandidateLocked(peer_key, "amp link: peer endpoint not registered");
    return;
  }
  if (!host_resolver_) {
    FailCandidateLocked(peer_key, "amp link: no host resolver for " + rec->hostname);
    return;
  }
  // A dial in flight from here: it counts against the caps as the link it becomes will (FinishDial gives it back).
  const uint64_t token = ++last_resolution_token_;
  int64_t deadline_ms = endpoint_.GetClock().NowMs() + static_cast<int64_t>(book_.Config().dial_timeout.count());
  if (const auto facts = dial_facts_.find(peer_key); facts != dial_facts_.end()) {
    deadline_ms = std::min(deadline_ms, DialEndsMsLocked(facts->second)); // a lookup shares its dial's time
  }
  resolving_[peer_key] = Resolving{token, deadline_ms};
  book_.IncConcurrentDials();
  if (yielding_keys_.contains(peer_key)) {
    yielding_counted_.insert(peer_key);
  }
  host_resolver_(rec->hostname, rec->host_family, rec->endpoint.port,
                 [this, peer_key, multiaddr = rec->multiaddr, token](Roe<adp::IpEndpoint> result) {
                   OnHostResolved(peer_key, multiaddr, token, std::move(result));
                 });
}

void PeerLinkManager::EndResolutionLocked(const std::string& peer_key) {
  resolving_.erase(peer_key);
  book_.DecConcurrentDials();
  yielding_counted_.erase(peer_key);
}

void PeerLinkManager::TimeOutResolutionsLocked(const int64_t now) {
  std::vector<std::string> late;
  for (const auto& [key, resolving] : resolving_) {
    if (now >= resolving.deadline_ms) {
      late.push_back(key);
    }
  }
  for (const auto& key : late) {
    EndResolutionLocked(key);
    if (const auto waiting = inflight_associations_.find(key);
        waiting != inflight_associations_.end() && !waiting->second.empty()) {
      FailCandidateLocked(key, "amp link: host name not resolved in time");
    }
  }
}

void PeerLinkManager::OnHostResolved(const std::string& peer_key, const std::string& multiaddr, const uint64_t token,
                                     Roe<adp::IpEndpoint> result) {
  std::lock_guard lock(strand_mu_);
  if (result) {
    book_.SetResolution(multiaddr, *result); // other keys dialing the same name take it too
  }
  if (const auto it = resolving_.find(peer_key); it == resolving_.end() || it->second.token != token) {
    return; // it ran out of time: its dial went on without it, and a later one takes the address
  }
  EndResolutionLocked(peer_key);
  const auto* rec = book_.Find(peer_key);
  const auto waiting = inflight_associations_.find(peer_key);
  if (waiting == inflight_associations_.end() || waiting->second.empty()) {
    return; // the dial was aborted or ended: only the address is kept
  }
  if (!rec) {
    EndDialNotRegisteredLocked(peer_key); // never returns with waiters left: the key was unregistered meanwhile
    return;
  }
  if (rec->multiaddr != multiaddr) {
    BeginOutboundDialLocked(peer_key); // the candidates changed meanwhile: dial the active one
    return;
  }
  if (!result) {
    FailCandidateLocked(peer_key, result.error().message);
    return;
  }
  BeginOutboundDialLocked(peer_key, AttemptBegin::AfterItsLookup);
}

void PeerLinkManager::FailCandidateLocked(const std::string& peer_key, const std::string& message) {
  SetLastErrorLocked(peer_key, LinkFailure::Of(LinkErr::TransportFailed, message));
  if (AdvanceDialLocked(peer_key)) { // the active candidate, the one that failed, is among those tried
    BeginOutboundDialLocked(peer_key);
    return;
  }
  EndCandidatesMissedLocked(peer_key, message);
}

void PeerLinkManager::EndCandidatesMissedLocked(const std::string& peer_key, const std::string& message) {
  book_.ResetDialIndex(peer_key);
  book_.ArmBackoff(peer_key, yielding_keys_.erase(peer_key) > 0 ? LinkWork::Yielding : LinkWork::Own);
  auto waiters = EndDialLocked(peer_key);
  PostCompletion([waiters = std::move(waiters), message]() mutable {
    for (auto& waiter : waiters) {
      if (waiter) {
        waiter(LinkRoe::error(LinkFailure::Of(LinkErr::TransportFailed, message)));
      }
    }
  });
}

void PeerLinkManager::OpenChannelOnLink(PeerLink& link, const std::string& protocol_id, ChannelPolicy policy,
                                        ChannelCb on_complete) {
  std::lock_guard lock(strand_mu_);
  if (link.Phase() != PeerLinkPhase::Connected || !link.Mux()) {
    if (on_complete) {
      on_complete(ChannelRoe::error(LinkFailure::Of(LinkErr::AssociationNotReady, "amp link: association not ready")));
    }
    return;
  }
  if (!policy.yielding) {
    link.SetYielding(false); // the host's own open claims the link
  }
  auto channel_id = link.Mux()->OpenOutbound(protocol_id, policy);
  if (channel_id) {
    EmitChannelOpen(ChannelOpenEvent{link.Handle(), link.RemotePeerId(), protocol_id, /*outbound=*/true});
  }
  if (on_complete) {
    if (!channel_id) {
      on_complete(ChannelRoe::error(LinkFailure::Of(LinkErr::ChannelOpenFailed, channel_id.error().message)));
    } else {
      on_complete(*channel_id);
    }
  }
}

void PeerLinkManager::OpenChannelOnLink(const LinkHandle link, const std::string& protocol_id, ChannelPolicy policy,
                                        ChannelCb on_complete) {
  std::lock_guard lock(strand_mu_);
  auto* live = table_.FindLive(link);
  if (!live) {
    if (on_complete) {
      on_complete(ChannelRoe::error(LinkFailure::Of(LinkErr::LinkNotFound, "amp link: the link is gone")));
    }
    return;
  }
  OpenChannelOnLink(*live, protocol_id, std::move(policy), std::move(on_complete));
}

void PeerLinkManager::OpenChannel(const std::string& peer_key, const std::string& protocol_id, ChannelPolicy policy,
                                  ChannelCb on_complete) {
  std::lock_guard lock(strand_mu_);
  // Any Connected link to the peer carries the channel, by Amp's one rule for a key (ResolveConnectedLink: a direct
  // link over a relayed one); only with none up do we dial.
  if (auto* live = ResolveConnectedLink(peer_key)) {
    OpenChannelOnLink(*live, protocol_id, std::move(policy), std::move(on_complete));
    return;
  }
  const LinkWork work = policy.yielding ? LinkWork::Yielding : LinkWork::Own;
  EnsureAssociation(peer_key, work,
                    [this, peer_key, protocol_id, policy = std::move(policy),
                     on_complete = std::move(on_complete)](LinkRoe assoc) mutable {
                      if (!assoc) {
                        if (on_complete) {
                          on_complete(ChannelRoe::error(assoc.error()));
                        }
                        return;
                      }
                      auto* link = ResolveConnectedLink(peer_key);
                      if (!link) {
                        if (on_complete) {
                          on_complete(ChannelRoe::error(
                              LinkFailure::Of(LinkErr::AssociationNotReady, "amp link: association not ready")));
                        }
                        return;
                      }
                      OpenChannelOnLink(*link, protocol_id, policy, std::move(on_complete));
                    });
}

void PeerLinkManager::SetProtocolHandler(const std::string& protocol_id, ProtocolHandler handler) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(strand_mu_);
  protocol_handlers_[protocol_id] = std::move(handler);
  table_.ForEach([&](PeerLink& link) { ApplyProtocolHandlers(link); });
}

void PeerLinkManager::SetRefuseUnhandledOpens(const bool refuse) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(strand_mu_);
  refuse_unhandled_opens_ = refuse;
  table_.ForEach([&](PeerLink& link) {
    if (link.Mux()) {
      link.Mux()->SetRefuseUnhandledOpens(refuse);
    }
  });
}

void PeerLinkManager::RemoveProtocolHandler(const std::string& protocol_id) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(strand_mu_);
  protocol_handlers_.erase(protocol_id);
  table_.ForEach([&](PeerLink& link) {
    if (link.Mux()) {
      link.Mux()->SetProtocolHandler(protocol_id, {});
    }
  });
}

void PeerLinkManager::ClearProtocolHandlers() {
  std::lock_guard lock(strand_mu_);
  protocol_handlers_.clear();
  table_.ForEach([&](PeerLink& link) {
    if (link.Mux()) {
      link.Mux()->ClearProtocolHandlers();
    }
  });
}

void PeerLinkManager::ApplyProtocolHandlers(PeerLink& link) {
  std::lock_guard lock(strand_mu_);
  if (!link.Mux()) {
    return;
  }
  if (!link.Id().valid()) {
    AssignLinkIdentity(link);
  }
  const auto handle = link.Handle();
  const std::string remote = link.RemotePeerId();
  link.Mux()->SetRefuseUnhandledOpens(refuse_unhandled_opens_);
  link.Mux()->ClearProtocolHandlers();
  for (const auto& [protocol_id, handler] : protocol_handlers_) {
    link.Mux()->SetProtocolHandler(
        protocol_id, [this, handle, remote, handler](const uint32_t channel_id, const std::string& opened) {
          if (!handler) {
            return;
          }
          if (table_.FindLive(handle)) {
            EmitChannelOpen(ChannelOpenEvent{handle, remote, opened, /*outbound=*/false});
            handler(handle, remote, channel_id);
          }
        });
  }
}

void PeerLinkManager::JoinDialLocked(const std::string& peer_key, LinkCb on_complete) {
  auto& waiting = inflight_associations_[peer_key];
  if (waiting.empty()) {
    dial_facts_[peer_key] =
        DialFacts{endpoint_.GetClock().NowMs(), {}, {}, {}, {}, {}, {}}; // the first waiter: it begins
  }
  waiting.push_back(std::move(on_complete));
}

std::vector<LinkCb> PeerLinkManager::EndDialLocked(const std::string& peer_key) {
  std::vector<LinkCb> waiters;
  if (auto it = inflight_associations_.find(peer_key); it != inflight_associations_.end()) {
    waiters = std::move(it->second);
    inflight_associations_.erase(it);
  }
  dial_facts_.erase(peer_key);
  return waiters;
}

bool PeerLinkManager::AdvanceDialLocked(const std::string& peer_key) {
  const auto facts = dial_facts_.find(peer_key);
  if (facts == dial_facts_.end()) {
    return false; // no dial of this key's is out
  }
  const auto& tried = facts->second.tried;
  if (tried.size() >= kMaxAttemptsPerDial || endpoint_.GetClock().NowMs() >= DialEndsMsLocked(facts->second)) {
    return false; // at its most attempts, or at its end: no candidate begins
  }
  return book_.AdvanceDialCandidate(peer_key, tried);
}

std::string PeerLinkManager::DialledAddressLocked(const std::string& peer_key, const LinkHandle handle) const {
  if (const auto facts = dial_facts_.find(peer_key);
      facts != dial_facts_.end() && facts->second.attempt && facts->second.attempt->handle == handle) {
    return facts->second.attempt->address;
  }
  const auto* rec = book_.Find(peer_key);
  return rec ? rec->multiaddr : std::string{};
}

void PeerLinkManager::NoteDialAttemptFailed(const std::string& peer_key, const LinkHandle handle,
                                            const LinkDropReason reason) {
  const auto facts = dial_facts_.find(peer_key);
  if (facts == dial_facts_.end() || !facts->second.attempt || facts->second.attempt->handle != handle) {
    return; // not this dial's attempt
  }
  const DialAttempt attempt = std::move(*facts->second.attempt);
  facts->second.attempt.reset();
  if (const auto* link = table_.FindLive(handle); attempt.proved && link) {
    const auto* conn = link->ConnectionOrNull();
    const auto& word = link->FailedOnPeersWord();
    // The peer's word, from the address this attempt went to: every packet its association took came from there.
    if (word && conn && !link->IsCarrierBacked() && conn->TookOnlyFromOpenedAddress()) {
      DialAnswer answer;
      answer.address = attempt.address;
      answer.kind = *word;
      answer.reason = reason;
      if (*word == DialAnswerKind::Close) {
        const adp::CloseReason said = conn->PeerClose().reason;
        if (adp::IsKnownCloseReason(said)) {
          answer.peer_close_reason = said;
        } else {
          answer.unknown_close_reason = static_cast<uint8_t>(said);
        }
      }
      answer.version_mismatch = link->LastVersionMismatch();
      facts->second.proved_answer = std::move(answer); // the last one
    }
  }
  auto& tried = facts->second.proved_tried;
  if (!attempt.proved || std::find(tried.begin(), tried.end(), attempt.address) != tried.end()) {
    return;
  }
  tried.push_back(attempt.address);
  facts->second.families.push_back(attempt.family);
}

bool PeerLinkManager::HeardOutsideDuring(const DialFacts& facts, const int64_t now_ms) const {
  bool any = false;
  for (const auto family : {adp::IpEndpoint::Family::V4, adp::IpEndpoint::Family::V6}) {
    if (std::find(facts.families.begin(), facts.families.end(), family) == facts.families.end()) {
      continue;
    }
    any = true;
    const int64_t heard = endpoint_.LastHeardOutsideMs(family);
    if (heard == 0 || heard < facts.started_ms || heard > now_ms) {
      return false; // never, before the dial, or ahead of now (a clock stepped back): not heard
    }
  }
  return any;
}

void PeerLinkManager::FinishDial(const std::string& peer_key, const LinkHandle handle, LinkRoe result) {
  std::vector<LinkCb> waiters;
  std::optional<LinkEvent> dial_failed;
  {
    std::lock_guard lock(strand_mu_);
    book_.DecConcurrentDials();
    yielding_counted_.erase(peer_key);
    const bool suppress_backoff = suppress_dial_backoff_.erase(peer_key) > 0;
    if (!result) {
      SetLastErrorLocked(peer_key, result.error());
      const LinkDropReason reason = suppress_backoff ? LinkDropReason::DialAborted : DropReasonFor(result.error());
      NoteDialAttemptFailed(peer_key, handle, reason);
      book_.ForgetResolution(peer_key); // a hostname's address may be stale: resolve it again
      // Defer DropLink + redial to Tick — destroying the PeerLink inside its handshake cb segfaults.
      if (suppress_backoff) {
        book_.ResetDialIndex(peer_key);
        yielding_keys_.erase(peer_key); // it is over
        ScheduleDropLink(handle, reason);
        waiters = EndDialLocked(peer_key);
      } else {
        LinkEvent event = DialFailedEventLocked(peer_key, handle, reason); // read now: the link is dropped at Tick
        ScheduleDropLink(handle, reason);
        if (AdvanceDialLocked(peer_key)) {
          // The next candidate begins at Tick, through BeginOutboundDialLocked's rules; if it cannot, this failure
          // is the dial's end.
          dial_facts_.at(peer_key).failed = FailedAttempt{std::move(event), result};
          pending_candidate_retry_.push_back(peer_key);
        } else {
          dial_failed = EndDialOnFailureLocked(peer_key, std::move(event));
          waiters = EndDialLocked(peer_key);
        }
      }
    } else {
      EraseLastErrorLocked(peer_key);
      yielding_keys_.erase(peer_key); // the dial is over; its link says whose it is
      book_.ClearBackoff(peer_key);   // the failures in a row end: the next backoff starts small again
      book_.MarkUsed(peer_key);
      if (auto* rec = book_.Find(peer_key)) {
        book_.PromoteDialWinner(peer_key, rec->multiaddr);
      } else {
        book_.ResetDialIndex(peer_key);
      }
      if (auto* link = table_.FindLive(handle)) {
        RefreshPresence(*link);
      }
      waiters = EndDialLocked(peer_key);
    }
  }
  if (dial_failed) {
    EmitLinkEvent(std::move(*dial_failed));
  }
  if (!waiters.empty()) {
    PostCompletion([waiters = std::move(waiters), result]() mutable {
      for (auto& waiter : waiters) {
        if (waiter) {
          waiter(result);
        }
      }
    });
  }
}

LinkEvent PeerLinkManager::DialFailedEventLocked(const std::string& peer_key, const LinkHandle handle,
                                                 const LinkDropReason reason) const {
  LinkEvent event;
  event.kind = LinkEvent::Kind::DialFailed;
  event.handle = handle;
  event.dial_key = peer_key;
  if (const auto* rec = book_.Find(peer_key)) {
    event.peer_id = rec->peer_id;
  }
  event.outbound = true;
  event.reason = reason;
  if (const auto facts = dial_facts_.find(peer_key); facts != dial_facts_.end()) {
    event.proved_addresses_tried = facts->second.proved_tried;
    event.heard_outside = HeardOutsideDuring(facts->second, endpoint_.GetClock().NowMs());
    event.proved_answer = facts->second.proved_answer;
  }
  if (const auto* link = table_.FindLive(handle)) {
    if (reason == LinkDropReason::VersionMismatch) {
      event.version_mismatch = link->LastVersionMismatch();
    }
    if (const auto* conn = link->ConnectionOrNull(); conn && !link->IsCarrierBacked()) {
      event.peer_close_reason = conn->PeerClose().reason;
    }
  }
  return event;
}

LinkEvent PeerLinkManager::EndDialOnFailureLocked(const std::string& peer_key, LinkEvent event) {
  book_.ResetDialIndex(peer_key);
  const LinkWork work = yielding_keys_.erase(peer_key) > 0 ? LinkWork::Yielding : LinkWork::Own; // it is over
  book_.ArmBackoff(peer_key, work); // a yielding dial's failure never holds back the host's own dial
  event.yielding = work == LinkWork::Yielding;
  return event;
}

void PeerLinkManager::EndDialMissedLocked(const std::string& peer_key) {
  if (const auto facts = dial_facts_.find(peer_key); facts != dial_facts_.end() && facts->second.failed) {
    FailedAttempt failed = std::move(*facts->second.failed); // the last attempt's failure is the dial's end
    LinkEvent event = EndDialOnFailureLocked(peer_key, std::move(failed.event));
    auto waiters = EndDialLocked(peer_key);
    EmitLinkEvent(std::move(event));
    PostCompletion([waiters = std::move(waiters), result = std::move(failed.result)]() mutable {
      for (auto& waiter : waiters) {
        if (waiter) {
          waiter(result);
        }
      }
    });
    return;
  }
  SetLastErrorLocked(peer_key, LinkFailure::Of(LinkErr::TransportFailed, kNoCandidateLeft));
  EndCandidatesMissedLocked(peer_key, kNoCandidateLeft);
}

size_t PeerLinkManager::RequestDropLink(const std::string& peer_key) {
  std::lock_guard lock(strand_mu_);
  std::vector<std::string> keys;
  for (PeerLink* link : {FindLink(peer_key), FindLinkByPeerId(peer_key)}) {
    if (!link || link->IsCarrierBacked()) {
      continue;
    }
    if (std::find(keys.begin(), keys.end(), link->PeerKey()) == keys.end()) {
      keys.push_back(link->PeerKey());
    }
  }
  // Scheduled (Tick), never inline: callers may sit on a link / channel callback stack.
  for (auto& key : keys) {
    ScheduleDropLink(std::move(key), LinkDropReason::Requested);
  }
  return keys.size();
}

bool PeerLinkManager::AtLinkCapacityLocked() const {
  if (table_.size() < book_.Config().max_links) {
    return false; // the walk below only matters at the limit (it ran per new handshake)
  }
  return LinksHeldLocked() >= book_.Config().max_links;
}

size_t PeerLinkManager::LinksHeldLocked() const {
  // A link whose peer already closed is gone in all but bookkeeping — Tick evicts it — so it holds
  // no slot: a Close and a new peer's handshake landing in one Pump must not refuse the newcomer.
  size_t closed = 0;
  table_.ForEach([&](const PeerLink& link) {
    const auto* conn = link.ConnectionOrNull();
    if (conn && !link.IsCarrierBacked() && conn->IsClosed()) {
      ++closed;
    }
  });
  return table_.size() - closed;
}

size_t PeerLinkManager::OwnDialsLocked() const {
  const size_t all = book_.ConcurrentDials();
  return all > yielding_counted_.size() ? all - yielding_counted_.size() : 0;
}

bool PeerLinkManager::YieldingDialFitsLocked() const {
  const PeerLinkConfig& config = book_.Config();
  return book_.ConcurrentDials() + kYieldingDialHeadroom < config.max_concurrent_dials &&
         LinksHeldLocked() + kYieldingLinkHeadroom < config.max_links;
}

std::optional<LinkFailure> PeerLinkManager::DialRefusalLocked(const std::string& peer_key) {
  if (yielding_keys_.contains(peer_key)) {
    if (!YieldingDialFitsLocked()) {
      yielding_dials_refused_.fetch_add(1, std::memory_order_relaxed);
      return LinkFailure::Of(LinkErr::Yielded, "amp link: yielding dial without headroom");
    }
    return std::nullopt;
  }
  if (OwnDialsLocked() >= book_.Config().max_concurrent_dials) {
    dials_refused_at_cap_.fetch_add(1, std::memory_order_relaxed);
    return LinkFailure::Of(LinkErr::TooManyConcurrentDials, "amp link: too many concurrent dials");
  }
  if (AtLinkCapacityLocked() && !TakeYieldingLinkLocked(YieldingTake::Any)) {
    dials_refused_table_full_.fetch_add(1, std::memory_order_relaxed);
    return LinkFailure::Of(LinkErr::MaxLinksReached, "amp link: max links reached");
  }
  return std::nullopt;
}

bool PeerLinkManager::TakeYieldingLinkLocked(const YieldingTake which) {
  const bool idle_only = which == YieldingTake::IdleOnly;
  const int64_t now = idle_only ? endpoint_.GetClock().NowMs() : 0;
  PeerLink* idle = nullptr;
  int64_t idle_rx = 0;
  PeerLink* dialing = nullptr;
  PeerLink* busy = nullptr;
  int64_t busy_rx = 0;
  table_.ForEach([&](PeerLink& link) {
    auto* conn = link.ConnectionOrNull();
    if (!link.IsYielding() || link.IsCarrierBacked() || !conn || conn->IsClosed()) {
      return;
    }
    if (link.Phase() == PeerLinkPhase::Handshaking || link.Phase() == PeerLinkPhase::Dialing) {
      if (!idle_only) {
        dialing = dialing ? dialing : &link;
      }
      return;
    }
    if (link.Phase() != PeerLinkPhase::Connected) {
      return;
    }
    const ChannelMux* mux = link.Mux();
    const int64_t rx = conn->QuietSinceMs();
    if (idle_only && now - rx < kMinIdleForEvictionMs) {
      return; // as an idle inbound link: a newcomer takes only what has been quiet a while (not just let go)
    }
    if (!mux || !mux->HasOpenChannelsBesidesCapability()) {
      if (!idle || rx < idle_rx) {
        idle = &link;
        idle_rx = rx;
      }
    } else if (!idle_only && mux->CarriesOnlyYieldingWork() && (!busy || rx < busy_rx)) {
      busy = &link;
      busy_rx = rx;
    }
  });
  PeerLink* taken = idle ? idle : dialing ? dialing : busy;
  if (!taken) {
    return false;
  }
  yielding_links_taken_.fetch_add(1, std::memory_order_relaxed);
  adp::Connection* conn = taken->ConnectionOrNull();
  if (taken == dialing) {
    // As AbortInflightDial: its waiters are told now, and the handshake's own end (FinishDial, at once) arms no
    // backoff; closing its connection frees its slot now (Tick removes the link).
    const std::string key = taken->PeerKey();
    std::vector<LinkCb> waiters = EndDialLocked(key);
    pending_candidate_retry_.erase(std::remove(pending_candidate_retry_.begin(), pending_candidate_retry_.end(), key),
                                   pending_candidate_retry_.end());
    suppress_dial_backoff_.insert(key);
    taken->FailHandshakeTimeout();
    EraseLastErrorLocked(key);
    conn->Close(adp::CloseReason::TableFull);
    const auto yielded =
        LinkRoe::error(LinkFailure::Of(LinkErr::Yielded, "amp link: yielding dial gave way to the host's own"));
    PostCompletion([waiters = std::move(waiters), yielded]() mutable {
      for (auto& waiter : waiters) {
        if (waiter) {
          waiter(yielded);
        }
      }
    });
    return true;
  }
  // Closed now (its peer is told), so it holds no slot; Tick removes it, and its channels end with it. Its drop is
  // queued first, so the close's own (ConnectionClosed) does not name it.
  ScheduleDropLink(taken->Handle(), LinkDropReason::Yielded);
  conn->Close(adp::CloseReason::TableFull);
  return true;
}

void PeerLinkManager::ClaimLocked(const std::string& peer_key, PeerLink* link) {
  yielding_keys_.erase(peer_key);
  yielding_counted_.erase(peer_key); // a dial in flight counts as the host's own from now on
  if (!link) {
    link = FindAdpLinkForKey(peer_key);
  }
  if (link) {
    link->SetYielding(false);
  }
}

bool PeerLinkManager::EvictIdleInboundLocked() {
  const int64_t now = endpoint_.GetClock().NowMs();
  PeerLink* oldest = nullptr;
  int64_t oldest_rx = 0;
  table_.ForEach([&](PeerLink& link) {
    auto* conn = link.ConnectionOrNull();
    if (link.IsOutbound() || link.IsCarrierBacked() || link.Phase() != PeerLinkPhase::Connected || !conn ||
        conn->IsClosed() || link.IsWarm()) {
      return; // our own dials, warm (kept-alive) links and links still forming are never idle
    }
    if (const auto* mux = link.Mux(); mux && mux->HasOpenChannelsBesidesCapability()) {
      return; // a channel in use (the capability channel stays open on every link)
    }
    const int64_t rx = conn->QuietSinceMs();
    if (now - rx < kMinIdleForEvictionMs) {
      return; // heard from or let go a moment ago: an answer may still be on its way out
    }
    if (!oldest || rx < oldest_rx) {
      oldest = &link;
      oldest_rx = rx;
    }
  });
  if (!oldest) {
    return false;
  }
  // Closed now (its peer is told), so it holds no slot; Tick removes it. Its drop is queued first, so the close's own
  // (ConnectionClosed) does not name it.
  ScheduleDropLink(oldest->Handle(), LinkDropReason::IdleEvicted);
  oldest->ConnectionOrNull()->Close(adp::CloseReason::TableFull);
  return true;
}

size_t PeerLinkManager::CloseAllLinks() {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(strand_mu_);
  std::vector<LinkHandle> nested;
  std::vector<LinkHandle> adp;
  table_.ForEach([&](PeerLink& link) { (link.IsCarrierBacked() ? nested : adp).push_back(link.Handle()); });
  pending_drops_.clear(); // superseded: everything goes now
  size_t dropped = 0;
  for (const auto* handles : {&nested, &adp}) {
    for (const LinkHandle handle : *handles) {
      // A drop can take others with it (orphaned nested links); skip handles no longer live.
      if (auto* link = table_.FindLive(handle)) {
        DropLinkNow(*link, LinkDropReason::LocalShutdown);
        ++dropped;
      }
    }
  }
  return dropped;
}

void PeerLinkManager::DropChannelOpenWaiters() {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::vector<ChannelOpenWaiter> dropped;
  {
    std::lock_guard lock(strand_mu_);
    dropped.swap(channel_open_waiters_);
  }
  // Destroyed here, the list already empty: a callback's captures may post or begin a wait as they go.
}

void PeerLinkManager::ClearDialBackoff(const std::string& peer_key) {
  std::lock_guard lock(strand_mu_);
  book_.ClearBackoff(peer_key);
}

size_t PeerLinkManager::OnNetworkChanged() {
  std::lock_guard lock(strand_mu_);
  const int64_t now = endpoint_.GetClock().NowMs();
  book_.ClearAllBackoff();
  size_t probed = 0;
  table_.ForEach([&](PeerLink& link) {
    if (link.Phase() != PeerLinkPhase::Connected || link.IsCarrierBacked() || !link.ConnectionOrNull()) {
      return;
    }
    link.MarkSuspect(now);
    (void)link.SendProbe(now);
    ++probed;
  });
  return probed;
}

void PeerLinkManager::VerifyLink(const std::string& peer_key, const std::chrono::milliseconds heard_within,
                                 std::function<void(bool alive)> done) {
  if (!done) {
    return;
  }
  std::lock_guard lock(strand_mu_);
  PeerLink* link = ResolveConnectedLink(peer_key);
  if (!link) {
    PostCompletion([done = std::move(done)]() { done(false); });
    return;
  }
  auto* conn = link->ConnectionOrNull();
  if (link->IsCarrierBacked() || !conn) {
    PostCompletion([done = std::move(done)]() { done(true); });
    return;
  }
  const int64_t now = endpoint_.GetClock().NowMs();
  if (conn->LastAuthRxMs() > 0 && now - conn->LastAuthRxMs() <= heard_within.count()) {
    PostCompletion([done = std::move(done)]() { done(true); });
    return;
  }
  verify_waiters_[link->Id()].push_back(std::move(done));
  if (link->SuspectSinceMs() == 0) {
    link->MarkVerifying(now);
    (void)link->SendProbe(now);
  }
}

void PeerLinkManager::AnswerVerifyWaiters(const LinkId id, const bool alive) {
  auto it = verify_waiters_.find(id);
  if (it == verify_waiters_.end()) {
    return;
  }
  std::vector<std::function<void(bool)>> waiters = std::move(it->second);
  verify_waiters_.erase(it);
  PostCompletion([waiters = std::move(waiters), alive]() {
    for (const auto& waiter : waiters) {
      waiter(alive);
    }
  });
}

void PeerLinkManager::AbortInflightDial(const std::string& peer_key) {
  std::lock_guard lock(strand_mu_);
  book_.ClearBackoff(peer_key);
  EraseLastErrorLocked(peer_key);
  pending_candidate_retry_.erase(
      std::remove(pending_candidate_retry_.begin(), pending_candidate_retry_.end(), peer_key),
      pending_candidate_retry_.end());

  std::vector<LinkCb> waiters = EndDialLocked(peer_key);
  suppress_dial_backoff_.insert(peer_key);

  // FailAssociation → establish_cb → FinishDial (ScheduleDropLink, no backoff). Do not
  // DropLink/ScheduleDrop here: destroying a Handshaking PeerLink races the handshake path.
  if (auto* link = FindAdpLinkForKey(peer_key)) {
    const auto phase = link->Phase();
    if (link->IsOutbound() && (phase == PeerLinkPhase::Handshaking || phase == PeerLinkPhase::Dialing)) {
      link->FailHandshakeTimeout();
    } else if (phase != PeerLinkPhase::Connected) {
      ScheduleDropLink(link->Handle(), LinkDropReason::DialAborted);
      suppress_dial_backoff_.erase(peer_key);
    } else {
      suppress_dial_backoff_.erase(peer_key);
    }
  } else {
    suppress_dial_backoff_.erase(peer_key);
  }

  const auto aborted = LinkRoe::error(LinkFailure::Of(LinkErr::Generic, "amp link: dial aborted"));
  PostCompletion([waiters = std::move(waiters), aborted]() mutable {
    for (auto& waiter : waiters) {
      if (waiter) {
        waiter(aborted);
      }
    }
  });
}

void PeerLinkManager::OnInboundConnection(std::shared_ptr<adp::Connection> connection) {
  std::lock_guard lock(strand_mu_);
  if (inbound_admission_ && !inbound_admission_()) {
    inbound_refused_by_admission_.fetch_add(1, std::memory_order_relaxed);
    connection->Close(adp::CloseReason::Admission); // before the handshake: no signature made or checked for it
    return;
  }
  // A full table first makes room by taking an idle yielding link (nothing uses it), then by evicting its longest-idle
  // inbound link; failing both, the newcomer is refused at once (a Close its dialer takes as a refusal), like a TCP
  // reset.
  if (AtLinkCapacityLocked() && !TakeYieldingLinkLocked(YieldingTake::IdleOnly) && !EvictIdleInboundLocked()) {
    inbound_refused_table_full_.fetch_add(1, std::memory_order_relaxed);
    connection->Close(adp::CloseReason::TableFull);
    return;
  }
  // Pending (Handshaking) inbound links have their own quota, separate from max_links: a flood
  // of cheap forged-source connection attempts must not fill the whole table before any of them
  // authenticates, starving outbound dials and already-Connected links of a slot.
  // The inbound links still handshaking, from the short list of those started (a walk over every link here, per
  // new connection, was a busy node's largest cost: a stress lab, 2026-11-07).
  std::erase_if(pending_inbound_, [this](const LinkHandle handle) {
    const PeerLink* link = table_.FindLive(handle);
    return !link || link->Phase() != PeerLinkPhase::Handshaking;
  });
  const size_t pending_inbound = pending_inbound_.size();
  if (pending_inbound >= book_.Config().max_pending_inbound) {
    // The handshake backlog is full: drop the hello silently, like a full listen backlog drops a SYN.
    // The dialer resends it on a doubling interval and gets in once handshakes finish.
    connection->Abandon();
    return;
  }
  static constexpr char kHex[] = "0123456789abcdef";
  std::string peer_key = "inbound:";
  for (const uint8_t byte : connection->Id().bytes) {
    peer_key.push_back(kHex[byte >> 4]);
    peer_key.push_back(kHex[byte & 0x0f]);
  }
  if (table_.ContainsDialKey(peer_key)) {
    connection->Close();
    return;
  }
  auto link = std::make_unique<PeerLink>(peer_key, std::string{}, false, std::move(connection), local_identity_,
                                         MakeHostPorts());
  AssignLinkIdentity(*link);
  PeerLink* raw = link.get();
  table_.Insert(std::move(link));
  pending_inbound_.push_back(raw->Handle());
  // A failed inbound handshake leaves the link in Backoff under its `inbound:` key, which nothing
  // else evicts: drop it (deferred to Tick — this runs inside the link's own callback).
  raw->StartInboundHandshake([this, handle = raw->Handle()](PeerLink::LinkRoe result) {
    if (!result) {
      ScheduleDropLink(handle, DropReasonFor(WrapPeerLinkFailure(result.error())));
    }
  });
}

void PeerLinkManager::BindDialAlias(LinkId id, DialKey to_key) {
  std::lock_guard lock(strand_mu_);
  auto* link = table_.FindById(id);
  if (!link) {
    return;
  }
  const DialKey from_key = link->PeerKey();
  if (from_key == to_key) {
    return;
  }
  if (table_.ContainsDialKey(to_key)) {
    auto* occupant = table_.FindByDialKey(to_key);
    // Dual-dial losers stay until Tick; displace non-Connected corpses so inbound can adopt alias.
    if (occupant && occupant->Phase() != PeerLinkPhase::Connected && occupant->Id() != id) {
      DropLink(to_key, LinkDropReason::Displaced);
    } else if (occupant && occupant->Id() != id) {
      return;
    }
  }
  if (!table_.BindDialKey(id, to_key)) {
    return;
  }
  // Protocol handlers capture dial key via HostPorts; refresh after rebind.
  ApplyProtocolHandlers(*link);
}

void PeerLinkManager::StartCapabilityExchange(PeerLink& link) {
  std::lock_guard lock(strand_mu_);
  if (!link.Mux()) {
    return;
  }
  const std::string peer_key = link.PeerKey();
  link.Mux()->SetDataHandler(kCapabilityChannelId, [this, peer_key](uint32_t, std::vector<uint8_t> payload) {
    OnCh0Data(peer_key, std::move(payload));
  });

  if (link.CapabilityExchangeStarted()) {
    return;
  }
  link.MarkCapabilityExchangeStarted();

  // Responder completes MSH first; dialer opens ch0 after that so the inbound handler is armed.
  if (!link.IsOutbound()) {
    return;
  }
  link.MarkCapabilityOfferSent();
  if (capability_offer_bytes_for_test_) {
    (void)ChannelMux::SendCapabilityOfferBytes(*link.Mux(), *capability_offer_bytes_for_test_);
    return;
  }
  (void)ChannelMux::SendCapabilityOffer(*link.Mux(), CapabilityFor(link));
}

void PeerLinkManager::OnCh0Data(const std::string& peer_key, std::vector<uint8_t> payload) {
  std::lock_guard lock(strand_mu_);
  if (SessionControlCodec::LooksLike(payload)) {
    if (auto* link = FindLink(peer_key)) {
      link->HandleSessionControl(payload);
    }
    return;
  }
  if (adp::ReceiverReportCodec::LooksLike(payload)) {
    if (auto* link = FindLink(peer_key)) {
      link->HandleReceiverReport(payload);
    }
    return;
  }
  OnCapabilityData(peer_key, std::move(payload));
}

void PeerLinkManager::OnCapabilityData(const std::string& peer_key, std::vector<uint8_t> payload) {
  std::lock_guard lock(strand_mu_);
  auto* link = FindLink(peer_key);
  if (!link || !link->Mux()) {
    return;
  }
  auto decoded = CapabilityCodec::Decode(payload);
  if (!decoded) {
    // Most likely a later release's offer: note what it was, and still answer with ours, so the peer learns
    // what this side runs (before, neither side learned anything).
    if (!link->RemoteCapability()) {
      link->NoteUnreadableCapability(
          UnreadableCapabilityOffer{payload.empty() ? uint8_t{0} : payload[0], decoded.error().message});
    }
    ReplyCapabilityOnce(*link);
    return;
  }

  const bool first = link->RemoteCapability() == nullptr;
  link->ApplyRemoteCapability(*decoded);

  // Inbound peer replies once with local caps on the same ch0.
  ReplyCapabilityOnce(*link);
  if (first) {
    IngestRemoteCapabilityAddrs(*link, *decoded);
    if (capability_handler_) {
      if (const auto* remote = link->RemoteCapability()) {
        capability_handler_(link->Handle(), link->RemotePeerId(), *remote);
      }
    }
  }
}

CapabilityPayload PeerLinkManager::NestedCapability() {
  CapabilityPayload payload; // Amp's features only: nothing of the node (addresses, roles) goes to the far end
  payload.amp_features = LocalCapability().amp_features;
  return payload;
}

void PeerLinkManager::StartNestedFeatureExchange(PeerLink& link) {
  if (!link.Mux() || link.CapabilityExchangeStarted()) {
    return;
  }
  link.MarkCapabilityExchangeStarted();
  const LinkHandle handle = link.Handle();
  // By handle: a nested link may share its dial key with a direct link to the same peer (A024).
  link.Mux()->SetDataHandler(kCapabilityChannelId, [this, handle](uint32_t, std::vector<uint8_t> payload) {
    std::lock_guard lock(strand_mu_);
    auto* nested = table_.FindLive(handle);
    if (!nested || !nested->Mux() || SessionControlCodec::LooksLike(payload) ||
        adp::ReceiverReportCodec::LooksLike(payload)) {
      return; // a nested link reads its peer's features only (as before v9.2: nothing on its ch0)
    }
    auto decoded = CapabilityCodec::Decode(payload);
    if (!decoded) {
      return;
    }
    nested->ApplyRemoteCapability(*decoded);
    if (!nested->CapabilityOfferSent()) {
      nested->MarkCapabilityOfferSent();
      if (auto encoded = CapabilityCodec::Encode(NestedCapability());
          encoded && nested->Mux()->State(kCapabilityChannelId) == ChannelState::Open) {
        (void)nested->Mux()->SendData(kCapabilityChannelId, std::move(*encoded));
      }
    }
  });
  // The dialing end offers; an older peer reads no ch0 on a nested link and never answers (its tier stays unknown).
  if (link.IsOutbound()) {
    link.MarkCapabilityOfferSent();
    (void)ChannelMux::SendCapabilityOffer(*link.Mux(), NestedCapability());
  }
}

void PeerLinkManager::ReplyCapabilityOnce(PeerLink& link) {
  if (link.CapabilityOfferSent() || !link.Mux()) {
    return;
  }
  link.MarkCapabilityOfferSent();
  auto encoded = CapabilityCodec::Encode(CapabilityFor(link));
  if (encoded && link.Mux()->State(kCapabilityChannelId) == ChannelState::Open) {
    (void)link.Mux()->SendData(kCapabilityChannelId, std::move(*encoded));
  }
}

void PeerLinkManager::IngestRemoteCapabilityAddrs(PeerLink& link, const CapabilityPayload& remote) {
  std::lock_guard lock(strand_mu_);
  const std::string peer_id = !link.RemotePeerId().empty() ? link.RemotePeerId() : remote.local_peer_id;
  if (peer_id.empty()) {
    return;
  }
  book_.IngestRemoteAddrs(peer_id, remote.listen_multiaddrs);
}

void PeerLinkManager::MarkWarm(const std::string& peer_key) {
  std::lock_guard lock(strand_mu_);
  ClaimLocked(peer_key, FindLink(peer_key)); // the host keeps it: its own
  if (auto* link = FindLink(peer_key)) {
    link->MarkWarm();
    return;
  }
  // No link yet (product warms before EnsureAssociation): apply when it connects.
  auto& pending = pending_keepalive_tiers_[peer_key];
  if (pending != KeepaliveTier::Hot) {
    pending = KeepaliveTier::Warm;
  }
}

void PeerLinkManager::MarkHot(const std::string& peer_key) {
  std::lock_guard lock(strand_mu_);
  ClaimLocked(peer_key, FindLink(peer_key)); // the host keeps it: its own
  if (auto* link = FindLink(peer_key)) {
    link->MarkHot();
    return;
  }
  pending_keepalive_tiers_[peer_key] = KeepaliveTier::Hot;
}

void PeerLinkManager::ClearWarm(const std::string& peer_key) {
  std::lock_guard lock(strand_mu_);
  pending_keepalive_tiers_.erase(peer_key);
  if (auto* link = FindLink(peer_key)) {
    link->ClearWarm();
  }
}

void PeerLinkManager::ApplyPendingKeepaliveTier(PeerLink& link) {
  KeepaliveTier tier = KeepaliveTier::None;
  for (const std::string& key : {link.PeerKey(), link.RemotePeerId()}) {
    if (key.empty()) {
      continue;
    }
    if (auto it = pending_keepalive_tiers_.find(key); it != pending_keepalive_tiers_.end()) {
      tier = std::max(tier, it->second);
      pending_keepalive_tiers_.erase(it);
    }
  }
  if (tier == KeepaliveTier::Hot) {
    link.MarkHot();
  } else if (tier == KeepaliveTier::Warm && link.GetKeepaliveTier() == KeepaliveTier::None) {
    link.MarkWarm();
  }
}

void PeerLinkManager::UpdateCarriedKeepaliveTiersLocked() {
  // Nested links send no keepalives: the link whose mux carries one keeps the cadence it wants (a chat peer
  // reached through a relay stays warm, a call's path through it hot). Without it the relay link fell to the
  // cold window once the call's media stopped and took the carrier with it.
  std::unordered_map<const ChannelMux*, KeepaliveTier> carried;
  table_.ForEach([&](PeerLink& link) {
    if (!link.IsCarrierBacked() || link.Phase() != PeerLinkPhase::Connected || !link.Carrier()) {
      return;
    }
    const auto tier = link.GetKeepaliveTier();
    if (const ChannelMux* below = ChannelSessionAccess::Mux(*link.Carrier()); below && tier != KeepaliveTier::None) {
      auto& slot = carried[below];
      slot = std::max(slot, tier);
    }
  });
  if (carried.empty() && !carried_tiers_set_) {
    return; // the usual case on a node: no walk for links nothing rides
  }
  carried_tiers_set_ = !carried.empty();
  table_.ForEach([&](PeerLink& link) {
    const auto it = link.Mux() ? carried.find(link.Mux()) : carried.end();
    link.SetCarriedKeepaliveTier(it == carried.end() ? KeepaliveTier::None : it->second);
  });
}

void PeerLinkManager::MaybeSendKeepalives(const int64_t now_ms) {
  std::lock_guard lock(strand_mu_);
  UpdateCarriedKeepaliveTiersLocked();
  table_.ForEach([&](PeerLink& link) {
    // Any warm/hot ADP link keeps its own cadence (inbound too): the tier widens its liveness window
    // only once announced, and the echo keeps the NAT open in both directions.
    if (link.Phase() != PeerLinkPhase::Connected || link.IsCarrierBacked()) {
      return;
    }
    const auto tier = link.GetKeepaliveTier();
    if (tier == KeepaliveTier::None) {
      link.StopKeepaliveIfUnheld(); // the last channel keeping it up closed
      return;
    }
    const int64_t interval_ms = tier == KeepaliveTier::Hot ? book_.Config().keepalive_hot_interval.count()
                                                           : book_.Config().keepalive_warm_interval.count();
    if (interval_ms <= 0) {
      return;
    }
    if (link.LastKeepaliveTxMs() != 0 && now_ms - link.LastKeepaliveTxMs() < interval_ms) {
      return;
    }
    (void)link.SendKeepalive(now_ms, static_cast<uint32_t>(interval_ms));
  });
}

void PeerLinkManager::UpdateUplinkEstimateLocked(const int64_t now) {
  uint64_t total = 0;
  bool limited = false;
  bool held = false;
  if (book_.Config().congestion_control) {
    table_.ForEach([&](PeerLink& link) {
      auto* conn = link.ConnectionOrNull();
      if (!conn || link.IsCarrierBacked() || link.Phase() != PeerLinkPhase::Connected) {
        return;
      }
      conn->UpdatePathRate(now);
      if (!conn->PathActive(now)) {
        return;
      }
      const adp::PathEstimate e = conn->PathEstimateNow(now);
      held = held || e.leftover_held;
      if (e.bytes_per_s > 0) {
        limited = true;
        total += e.bytes_per_s;
      } else {
        // A clear path beside a congested one: what it sends, with room to grow (the device has one bucket).
        total +=
            std::max<uint64_t>(e.sent_bytes_per_s + e.sent_bytes_per_s / 2, 4 * adp::PathRateController::kMinBytesPerS);
      }
    });
  }
  const bool was_held = uplink_.LeftoverHeld();
  uplink_.SetEstimate(limited ? total : 0, now); // no path congested: no limit from the estimate
  uplink_.SetLeftoverHeld(held);
  published_uplink_rate_.store(uplink_.Rate(), std::memory_order_relaxed);
  published_leftover_held_.store(held, std::memory_order_relaxed);
  if (was_held && !held) {
    (void)uplink_.Release(now); // tier 3 may go again
  }
}

void PeerLinkManager::SetUplinkRate(const uint64_t bytes_per_s) {
  std::lock_guard lock(strand_mu_);
  const int64_t now = endpoint_.GetClock().NowMs();
  uplink_.SetRate(bytes_per_s, now);
  published_uplink_rate_.store(uplink_.Rate(), std::memory_order_relaxed);
  // Lifted or raised: what waited goes now (a mux whose limit is gone flushes on its next send or tick).
  (void)uplink_.Release(now);
}

void PeerLinkManager::SetTrafficPolicy(const TrafficPolicy& policy) {
  std::lock_guard lock(strand_mu_);
  uplink_.SetPolicy(policy);
  {
    std::lock_guard published(published_policy_mu_);
    published_policy_ = policy;
  }
  // A class let go: what it held goes now, not at the next tick (each mux flushes, the uplink releases its waiters).
  const int64_t now = endpoint_.GetClock().NowMs();
  table_.ForEach([now](PeerLink& link) {
    if (auto* mux = link.Mux()) {
      mux->Tick(now);
    }
  });
  (void)uplink_.Release(now);
}

void PeerLinkManager::Tick(const bool sweep) {
  std::lock_guard lock(strand_mu_);
  (void)uplink_.Release(endpoint_.GetClock().NowMs()); // the uplink's bucket refilled since the last turn
  if (!pending_drops_.empty()) {
    auto pending = std::move(pending_drops_);
    pending_drops_.clear();
    for (const auto& [handle, reason] : pending) {
      DropLinkByHandle(handle, reason);
    }
  }
  if (!pending_candidate_retry_.empty()) {
    auto retries = std::move(pending_candidate_retry_);
    pending_candidate_retry_.clear();
    for (const auto& key : retries) {
      if (inflight_associations_.contains(key)) {
        BeginOutboundDialLocked(key);
      }
    }
  }
  if (!pending_alias_adopt_.empty()) {
    auto pending = std::move(pending_alias_adopt_);
    pending_alias_adopt_.clear();
    // The lost link's alias goes to the winner of its election: the peer's Connected link of its own kind. With none,
    // the alias stays free: a key no link holds resolves by its PeerId (ResolveConnectedLink), and a direct dial under
    // it is not answered by a relayed link.
    for (const auto& adopt : pending) {
      if (auto* winner = FindConnectedLinkByPeerId(adopt.remote_peer_id, adopt.transport)) {
        if (winner->PeerKey() != adopt.dial_alias) {
          BindDialAlias(winner->Id(), adopt.dial_alias);
        }
      }
    }
  }

  const int64_t now = endpoint_.GetClock().NowMs();
  if (sweep) {
    TimeOutResolutionsLocked(now);
    SweepLinksLocked(now);
    UpdateUplinkEstimateLocked(now);
  }
  TickChannelOpenWaitersLocked(now);
}

int64_t PeerLinkManager::HandshakeBudgetMsLocked(const PeerLink& link) const {
  // The short per-candidate budget skips an address that does not answer. One that answers is the
  // peer, only slow (a distant node, a VPN, a post-quantum handshake): it keeps the full budget
  // rather than giving way to a fallback that may never answer at all.
  const int64_t dial_attempt_ms = book_.Config().dial_attempt_timeout.count();
  int64_t budget = book_.Config().dial_timeout.count();
  const auto* conn = link.ConnectionOrNull();
  const bool heard = conn && conn->LastAuthRxMs() > 0;
  // A nested handshake is not one of the record's address candidates: it keeps the full budget even when the
  // peer's record has untried addresses (its key is the peer's id, so book_.Find hits). On two long legs through
  // a relay the short budget ran out before the first answer (a US <-> China call).
  if (link.IsCarrierBacked() || heard) {
    return budget;
  }
  const auto facts = dial_facts_.find(link.PeerKey());
  if (dial_attempt_ms > 0) {
    // A yielding dial gives up an address that has not answered at the short budget even as its last candidate: an
    // address that does not answer would hold its slot (and the work waiting on it) for the whole dial_timeout, while
    // the host's own dials keep it. One that answers is heard and keeps dial_timeout, as above.
    const bool dials_next = facts != dial_facts_.end() ? UntriedLeftLocked(link.PeerKey(), facts->second.tried)
                                                       : HasCandidateAfterActiveLocked(link.PeerKey());
    if (link.IsYielding() || dials_next) {
      budget = std::min(budget, dial_attempt_ms);
    }
  }
  if (facts != dial_facts_.end()) {
    budget = std::min(budget, std::max<int64_t>(0, DialEndsMsLocked(facts->second) - link.HandshakeStartedMs()));
  }
  return budget;
}

int64_t PeerLinkManager::DialEndsMsLocked(const DialFacts& facts) const {
  // However many lists come while it is out, a dial's attempts that nobody answers end by the time one list of the
  // most candidates a key holds takes when none answers: the short budget for each but the last and the full one for
  // that, or with the short budget off (0) the full one for each.
  static_assert(DialBook::kMaxCandidatesPerKey == 16,
                "Types.h (dial_attempt_timeout) and docs/architecture/STACK.md write this end with 16 and 15");
  constexpr int64_t kLatest = std::numeric_limits<int64_t>::max();
  const auto times = [](const int64_t n, const int64_t ms) { return ms > kLatest / n ? kLatest : n * ms; };
  const auto plus = [](const int64_t a, const int64_t b) { return b > kLatest - a ? kLatest : a + b; };
  const int64_t full_ms = std::max<int64_t>(0, book_.Config().dial_timeout.count());
  const int64_t short_ms = std::max<int64_t>(0, book_.Config().dial_attempt_timeout.count());
  const auto most = static_cast<int64_t>(DialBook::kMaxCandidatesPerKey);
  const int64_t takes = short_ms > 0 ? plus(full_ms, times(most - 1, short_ms)) : times(most, full_ms);
  return plus(facts.started_ms, takes);
}

bool PeerLinkManager::UntriedLeftLocked(const std::string& peer_key, const std::vector<std::string>& tried) const {
  const auto* rec = book_.Find(peer_key);
  if (!rec || tried.size() >= kMaxAttemptsPerDial) {
    return false;
  }
  return std::any_of(rec->candidates.begin(), rec->candidates.end(), [&](const std::string& candidate) {
    return std::none_of(tried.begin(), tried.end(),
                        [&](const std::string& t) { return DialBook::SameAddress(candidate, t); });
  });
}

bool PeerLinkManager::HasCandidateAfterActiveLocked(const std::string& peer_key) const {
  const auto* rec = book_.Find(peer_key);
  return rec && rec->dial_index + 1 < rec->candidates.size();
}

void PeerLinkManager::SweepLinksLocked(const int64_t now) {
  std::vector<LinkHandle> timed_out;
  table_.ForEach([&](PeerLink& link) {
    // Nested (carrier-backed) handshakes share this same budget: previously excluded
    // entirely, so a stalled nested handshake (peer never finishes MSH) never timed out.
    // book_.Find below just misses for a carrier's provisional key, leaving the full
    // dial_timeout budget, which is what a nested handshake should get anyway.
    const auto phase = link.Phase();
    if (phase != PeerLinkPhase::Handshaking && phase != PeerLinkPhase::Dialing) {
      return;
    }
    if (link.HandshakeStartedMs() <= 0) {
      return;
    }
    if (now - link.HandshakeStartedMs() > HandshakeBudgetMsLocked(link)) {
      timed_out.push_back(link.Handle());
    }
  });
  // A dialer the peer refused fails now, not at the dial timeout — like a TCP reset — for the reason its Close gives.
  std::vector<LinkHandle> refused;
  table_.ForEach([&](PeerLink& link) {
    const auto phase = link.Phase();
    const auto* conn = link.ConnectionOrNull();
    if (link.IsOutbound() && conn && conn->PeerClosed() &&
        (phase == PeerLinkPhase::Handshaking || phase == PeerLinkPhase::Dialing)) {
      refused.push_back(link.Handle());
    }
  });
  for (const auto& handle : refused) {
    if (auto* link = table_.FindLive(handle)) {
      link->FailRefused(link->ConnectionOrNull() ? link->ConnectionOrNull()->PeerClose() : adp::ClosePayload{});
      // → establish_cb → FinishDial
    }
  }
  // A dialer whose handshake found no route fails now (a send queued in a corked round, Endpoint::FlushSends,
  // reports it on the connection): otherwise the walk below evicted the handshaking link without finishing its dial,
  // its slot leaked and its waiters were never told — after a few network changes every dial was "too many
  // concurrent dials" (an app lab: a group call on the road, 2026-11-11). Before corking the send failed in
  // the handshake's own call.
  std::vector<LinkHandle> unreachable;
  table_.ForEach([&](PeerLink& link) {
    const auto phase = link.Phase();
    const auto* conn = link.ConnectionOrNull();
    if (link.IsOutbound() && conn && conn->PeerUnreachable() &&
        (phase == PeerLinkPhase::Handshaking || phase == PeerLinkPhase::Dialing)) {
      unreachable.push_back(link.Handle());
    }
  });
  for (const auto& handle : unreachable) {
    if (auto* link = table_.FindLive(handle)) {
      link->FailUnreachable(); // → establish_cb → FinishDial
    }
  }
  // A dialer whose peer speaks another wire version fails now too (its version negotiation reply).
  std::vector<std::pair<LinkHandle, std::vector<uint8_t>>> mismatched;
  table_.ForEach([&](PeerLink& link) {
    const auto phase = link.Phase();
    const auto* conn = link.ConnectionOrNull();
    if (link.IsOutbound() && conn && conn->PeerVersionMismatch() &&
        (phase == PeerLinkPhase::Handshaking || phase == PeerLinkPhase::Dialing)) {
      mismatched.emplace_back(link.Handle(), conn->PeerWireVersions());
    }
  });
  for (const auto& [handle, versions] : mismatched) {
    if (auto* link = table_.FindLive(handle)) {
      link->FailVersionMismatch(versions); // → establish_cb → FinishDial
    }
  }
  for (const auto& handle : timed_out) {
    if (auto* link = table_.FindLive(handle)) {
      // FailHandshakeTimeout → establish_cb → FinishDial for outbound; do not FinishDial twice.
      link->FailHandshakeTimeout();
      if (!link->IsOutbound()) {
        ScheduleDropLink(handle, LinkDropReason::HandshakeTimeout);
      }
    }
  }

  // Before eviction: a freshly warmed link announces its cadence (widening its liveness window)
  // before it is judged against the cold 5 s window.
  MaybeSendKeepalives(now);
  SweepPendingCarriersLocked(now);

  std::vector<std::pair<LinkHandle, LinkDropReason>> evict;
  table_.ForEach([&](PeerLink& link) {
    link.TickHeldRekey(now);
    link.MaybeSendReceiverReport(now);
    if (auto* mux = link.Mux()) {
      // Sweeps stale FRAG partial-assembly state (Adv08 / N12) — production code never called
      // this before, so partials only ever left via a completed assembly.
      mux->Tick(now);
    }
    if (link.IsCarrierBacked()) {
      // A closed carrier ends the nested link whatever phase its close left it in: a Connected
      // link's closed callback drops it to Backoff, which nothing else evicts (it lingered
      // forever). A handshake in progress has its own deferred drop (FinishNestedCarrier).
      const auto phase = link.Phase();
      if (link.Carrier() && link.Carrier()->IsClosed() && phase != PeerLinkPhase::Handshaking &&
          phase != PeerLinkPhase::Dialing) {
        evict.emplace_back(link.Handle(), LinkDropReason::CarrierClosed);
        return;
      }
      link.TickCarrierHandshake(now);
      link.TickCarrierLane(now);
      if (phase == PeerLinkPhase::Connected && link.CarrierLaneFailed()) {
        // A reliable frame went unacked through every resend: the end-to-end path is dead.
        evict.emplace_back(link.Handle(), LinkDropReason::ConnectionDead);
      }
      return;
    }
    auto* conn = link.ConnectionOrNull();
    if (conn && link.Phase() == PeerLinkPhase::Connected && link.SuspectSinceMs() == 0 && !conn->IsClosed() &&
        UnansweredSendWindowMsLocked() > 0 && conn->UnansweredSinceMs() != 0 &&
        now - conn->UnansweredSinceMs() >= UnansweredSendWindowMsLocked()) {
      // Sending and hearing nothing back for the window, whatever its tier: probed (docs/architecture/KEEPALIVE.md).
      link.MarkVerifying(now);
    }
    if (conn && link.Phase() == PeerLinkPhase::Connected && link.SuspectSinceMs() != 0 && !conn->IsClosed()) {
      const int64_t grace = book_.Config().network_change_grace.count();
      if (link.HeardSinceSuspect()) {
        link.ClearSuspect(); // answered since the network changed (or since asked to verify)
        AnswerVerifyWaiters(link.Id(), true);
      } else if (now - link.SuspectSinceMs() >= grace) {
        evict.emplace_back(link.Handle(),
                           link.SuspectFromVerify() ? LinkDropReason::Unresponsive : LinkDropReason::NetworkChanged);
        return;
      } else if (now - link.LastProbeMs() >= std::max<int64_t>(grace / 4, 1)) {
        (void)link.SendProbe(now);
      }
    }
    // Closed, or silent past its liveness window. Warm/hot links are no longer exempt: their
    // keepalives request an echo and widen the window to 5/2 × cadence, so silence past it
    // means the peer / path is dead (dead-peer detection, docs/architecture/KEEPALIVE.md).
    if (conn && link.Phase() == PeerLinkPhase::Connected && (conn->IsClosed() || !conn->LooksAlive(now))) {
      evict.emplace_back(link.Handle(),
                         conn->IsClosed() ? LinkDropReason::ConnectionClosed : LinkDropReason::ConnectionDead);
    } else if (conn && conn->PeerUnreachable()) {
      // The OS said there is no route to this peer (host / network unreachable or down): drop now
      // rather than after the liveness window. A redial picks the next path.
      evict.emplace_back(link.Handle(), LinkDropReason::TransportFailed);
    }
  });
  for (const auto& [handle, reason] : evict) {
    // DropLink (not raw erase) so Mux/handlers/peer_id maps stay consistent — raw erase after a
    // concurrent dial left AmpRuntime Io racing a half-dead hop (dirty-book StartBridge SIGSEGV).
    // By handle: the link judged dead, even if another link now holds its dial key (A024).
    DropLinkByHandle(handle, reason);
  }
  sweep_due_ms_ = ComputeSweepDueLocked(now);
}

int64_t PeerLinkManager::UnansweredSendWindowMsLocked() const {
  const auto& config = book_.Config();
  return config.probe_unanswered_sends ? config.unanswered_send_window.count() : 0;
}

int64_t PeerLinkManager::ComputeSweepDueLocked(const int64_t now) {
  // Each check of the walk above, as the time it next has something to do. A link whose state the walk acts on
  // at once (refused, unreachable, closed, a failed lane) is due now: the next walk (at AmpRuntime's cadence)
  // takes it. Time-bound steps only: what a datagram or a call changes, the runtime walks again for anyway.
  int64_t due = kNotDue;
  const auto note = [&due](const int64_t at) { due = std::min(due, at); };
  const int64_t grace = book_.Config().network_change_grace.count();
  table_.ForEach([&](PeerLink& link) {
    const auto phase = link.Phase();
    const auto* conn = link.ConnectionOrNull();
    if (phase == PeerLinkPhase::Handshaking || phase == PeerLinkPhase::Dialing) {
      if (link.HandshakeStartedMs() > 0) {
        note(link.HandshakeStartedMs() + HandshakeBudgetMsLocked(link) + 1);
      }
      if (link.IsOutbound() && conn && (conn->PeerClosed() || conn->PeerUnreachable() || conn->PeerVersionMismatch())) {
        note(now);
      }
    }
    if (const auto* mux = link.Mux()) {
      if (const auto mux_due = mux->NextTickDueMs(now)) {
        note(*mux_due);
      }
    }
    if (const auto report = link.ReceiverReportDueMs()) {
      note(*report);
    }
    if (const auto held = link.HeldRekeyDueMs()) {
      note(*held);
    }
    if (link.IsCarrierBacked()) {
      if (link.Carrier() && link.Carrier()->IsClosed() && phase != PeerLinkPhase::Handshaking &&
          phase != PeerLinkPhase::Dialing) {
        note(now);
      }
      if (const auto resend = link.CarrierResendDueMs()) {
        note(*resend);
      }
      if (phase == PeerLinkPhase::Connected && link.CarrierLaneFailed()) {
        note(now);
      }
      return;
    }
    if (!conn || phase != PeerLinkPhase::Connected) {
      if (conn && conn->PeerUnreachable()) {
        note(now);
      }
      return;
    }
    if (conn->IsClosed() || conn->PeerUnreachable()) {
      note(now);
      return;
    }
    note(conn->AliveUntilMs() + 1); // LooksAlive ends
    if (UnansweredSendWindowMsLocked() > 0 && link.SuspectSinceMs() == 0 && conn->UnansweredSinceMs() != 0) {
      note(conn->UnansweredSinceMs() + UnansweredSendWindowMsLocked()); // its sends unanswered for the window
    }
    if (link.SuspectSinceMs() != 0) {
      note(link.SuspectSinceMs() + grace);
      note(link.LastProbeMs() + std::max<int64_t>(grace / 4, 1));
    }
    const auto tier = link.GetKeepaliveTier();
    if (tier == KeepaliveTier::None) {
      if (conn->LocalKeepaliveIntervalMs() != 0) {
        note(now); // StopKeepaliveIfUnheld
      }
      return;
    }
    const int64_t interval_ms = tier == KeepaliveTier::Hot ? book_.Config().keepalive_hot_interval.count()
                                                           : book_.Config().keepalive_warm_interval.count();
    if (interval_ms > 0) {
      note(link.LastKeepaliveTxMs() == 0 ? now : link.LastKeepaliveTxMs() + interval_ms);
    }
  });
  return due;
}

int64_t PeerLinkManager::EveryTickDueMsLocked(const int64_t now) const {
  if (!pending_drops_.empty() || !pending_candidate_retry_.empty() || !pending_alias_adopt_.empty()) {
    return now;
  }
  int64_t due = kNotDue;
  if (const auto paced = uplink_.NextDueMs(now)) {
    due = *paced;
  }
  for (const auto& waiter : channel_open_waiters_) {
    if (waiter.deadline_ms > 0) {
      due = std::min(due, waiter.deadline_ms);
    }
  }
  return due;
}

void PeerLinkManager::TickChannelOpenWaitersLocked(const int64_t now) {
  // WhenChannelOpen waiters (product H1/H2 replacement).
  if (!channel_open_waiters_.empty()) {
    std::vector<ChannelOpenWaiter> remaining;
    std::vector<std::function<void()>> completions;
    for (auto& waiter : channel_open_waiters_) {
      PeerLink* link = nullptr;
      if (waiter.link.valid()) {
        link = table_.FindLive(waiter.link);
      } else {
        link = ResolveLinkLocked(waiter.key);
      }
      const uint32_t ch = waiter.channel_id;
      bool open = false;
      const bool link_gone = waiter.link.valid() && !link; // the bound link is gone; its channel went with it
      bool refused = false;
      bool opening = false;
      if (link && link->Mux() && link->Phase() == PeerLinkPhase::Connected && ch != 0) {
        const auto state = link->Mux()->State(ch);
        opening = state == ChannelState::Opening;
        open = state == ChannelState::Open;
        // Closed on a connected link: the peer refused the open (no handler) or it already ended —
        // it will not open, so fail now instead of at the deadline.
        refused = state == ChannelState::Closed;
      }
      std::optional<ChannelOpenErr> outcome;
      if (open) {
        outcome = ChannelOpenErr::Ok;
      } else if (link_gone) {
        outcome = ChannelOpenErr::LinkGone;
      } else if (refused) {
        outcome = link->Mux()->WasRefusedNoHandler(ch) ? ChannelOpenErr::RefusedNoHandler : ChannelOpenErr::Refused;
      } else if (waiter.deadline_ms > 0 && now >= waiter.deadline_ms) {
        outcome = ChannelOpenErr::Timeout;
        if (waiter.reset_on_timeout && opening) {
          (void)link->Mux()->ResetChannel(ch); // the peer drops its end; nothing here waits on it any more
        }
      }
      if (outcome) {
        if (waiter.done) {
          completions.push_back([done = std::move(waiter.done), how = *outcome]() mutable { done(how); });
        }
      } else {
        remaining.push_back(std::move(waiter));
      }
    }
    channel_open_waiters_ = std::move(remaining);
    for (auto& c : completions) {
      PostCompletion(std::move(c));
    }
  }
}

void PeerLinkManager::EnableNestedCarrierAccept(const bool enable, std::string protocol_id) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(strand_mu_);
  if (!nested_carrier_protocol_id_.empty()) {
    RemoveProtocolHandler(nested_carrier_protocol_id_);
  }
  nested_carrier_accept_ = enable;
  if (enable) {
    if (protocol_id.empty()) {
      protocol_id = kAmpCircuitCarrierProtocolId;
    }
    nested_carrier_protocol_id_ = std::move(protocol_id);
    SetProtocolHandler(nested_carrier_protocol_id_, [this](LinkHandle handle, const std::string& /*remote*/,
                                                           const uint32_t channel_id) {
      WithLiveLink(handle, [this, channel_id](PeerLink& link) { HandleInboundCarrierChannel(link, channel_id); });
    });
  } else {
    nested_carrier_protocol_id_.clear();
  }
}

void PeerLinkManager::EstablishNestedOverCarrier(const std::string& peer_key, std::shared_ptr<ChannelSession> carrier,
                                                 const bool initiator, LinkCb on_complete) {
  std::lock_guard lock(strand_mu_);
  if (peer_key.empty() || !carrier) {
    if (on_complete) {
      on_complete(
          LinkRoe::error(LinkFailure::Of(LinkErr::NestedCarrierIncomplete, "amp link: nested carrier incomplete")));
    }
    return;
  }
  // Already nested and Connected under this key. An ADP link under the same key does not count
  // (A024: they coexist — the caller built a carrier because it wants the nested one).
  if (auto* existing = FindNestedLinkForKey(peer_key); existing && existing->Phase() == PeerLinkPhase::Connected) {
    if (on_complete) {
      on_complete(LinkRoe());
    }
    return;
  }
  // Join a nested handshake to this key in flight — never an ADP dial sharing it (A024): a cold
  // ADP dial to a NAT'd peer runs its full dial timeout while the carrier path answers at once.
  if (auto* existing = FindNestedLinkForKey(peer_key); existing && existing->Phase() == PeerLinkPhase::Handshaking) {
    nested_waiters_[existing->Id()].push_back(std::move(on_complete));
    return;
  }

  // At a full table the host's own nested dial (the initiator) takes a yielding link as its ADP dials do; a peer
  // dialing in over a carrier (the far side) takes an idle one only, as an inbound ADP association does.
  if (AtLinkCapacityLocked() && !TakeYieldingLinkLocked(initiator ? YieldingTake::Any : YieldingTake::IdleOnly)) {
    if (initiator) {
      dials_refused_table_full_.fetch_add(1, std::memory_order_relaxed);
    }
    if (on_complete) {
      on_complete(LinkRoe::error(LinkFailure::Of(LinkErr::MaxLinksReached, "amp link: max links reached")));
    }
    return;
  }

  // The link the carrier channel is on: found once here, so a snapshot follows it without a search.
  LinkHandle carried_on{};
  if (const ChannelMux* mux = ChannelSessionAccess::Mux(std::as_const(*carrier))) {
    table_.ForEach([&](const PeerLink& under) {
      if (under.Mux() == mux) {
        carried_on = under.Handle();
      }
    });
  }
  auto link =
      std::make_unique<PeerLink>(peer_key, peer_key, initiator, std::move(carrier), local_identity_, MakeHostPorts());
  link->SetCarriedOn(carried_on);
  AssignLinkIdentity(*link);
  PeerLink* raw = link.get();
  const LinkHandle handle = raw->Handle();
  nested_waiters_[handle.id].push_back(std::move(on_complete));
  // May take the key from an ADP link to the same peer (A024 — ADP and carrier coexist); that link
  // stays live by id. Drops below target this link by handle, never "whatever holds the key".
  table_.Insert(std::move(link));
  if (initiator) {
    raw->StartOutboundHandshake([this, peer_key, handle](PeerLink::LinkRoe result) {
      FinishNestedCarrier(peer_key, handle, WrapPeerLinkResult(result));
    });
  } else {
    raw->StartInboundHandshake([this, peer_key, handle](PeerLink::LinkRoe result) {
      FinishNestedCarrier(peer_key, handle, WrapPeerLinkResult(result));
    });
  }
}

void PeerLinkManager::FinishNestedCarrier(std::string provisional_key, const LinkHandle handle, LinkRoe result) {
  std::lock_guard lock(strand_mu_);
  auto* link = table_.FindLive(handle);
  if (result && link && !link->RemotePeerId().empty() && link->RemotePeerId() != provisional_key) {
    PeerLink* adp = nullptr;
    const std::string remote = link->RemotePeerId();
    table_.ForEach([&](PeerLink& other) {
      if (adp || &other == link || other.Phase() != PeerLinkPhase::Connected) {
        return;
      }
      if (other.RemotePeerId() == remote && !other.IsCarrierBacked()) {
        adp = &other;
      }
    });
    // Prefer authenticated PeerId as the stable dial alias when unused; keep provisional when ADP
    // already owns that PeerId key ([A024]).
    if (!adp && !table_.ContainsDialKey(remote)) {
      BindDialAlias(link->Id(), remote);
    }
  }

  std::vector<LinkCb> waiters;
  if (auto it = nested_waiters_.find(handle.id); it != nested_waiters_.end()) {
    waiters = std::move(it->second);
    nested_waiters_.erase(it);
  }
  if (!result) {
    SetLastErrorLocked(provisional_key, result.error());
    // Nested links fail mostly because the carrier closed; keep that visible in the event.
    LinkDropReason reason = DropReasonFor(result.error());
    if (reason == LinkDropReason::TransportFailed) {
      reason = LinkDropReason::CarrierClosed;
    }
    // Defer DropLink (mux/handler/orphan cleanup, never raw erase — [A027]) to Tick: we are inside
    // the dying link's establish_cb_ (often via its carrier's closed callback), so a synchronous
    // drop frees the running lambda, the PeerLink and the carrier handler (dogfood SIGSEGV).
    ScheduleDropLink(handle, reason); // this nested link — the key may name an ADP link too (A024)
  }
  for (auto& cb : waiters) {
    if (cb) {
      cb(result);
    }
  }
}

void PeerLinkManager::HandleInboundCarrierChannel(PeerLink& via_link, const uint32_t channel_id) {
  std::lock_guard lock(strand_mu_);
  if (!nested_carrier_accept_ || !via_link.Mux()) {
    return;
  }
  auto carrier = std::make_shared<ChannelSession>();
  const LinkHandle via = via_link.Handle();
  ChannelSession* raw = carrier.get();
  // Its first frame says what it is: a Join (another tier's carrier of a nested link here) or a nested handshake.
  ChannelSessionAccess::Bind(*carrier, *via_link.Mux(), channel_id, CircuitCarrierChannelPolicy(),
                             [this, via, channel_id, raw](Roe<std::vector<uint8_t>> frame) {
                               if (!frame) {
                                 return false;
                               }
                               OnFirstCarrierFrame(via, channel_id, raw, *frame);
                               return true;
                             });
  if (pending_carriers_.size() >= kMaxPendingCarriers) {
    carrier->Close(); // a hop opening carriers that say nothing
    return;
  }
  carrier->SetClosedCallback([this, raw](const ChannelEnd&) { ForgetPendingCarrier(raw); });
  pending_carriers_.push_back(PendingCarrier{std::move(carrier), endpoint_.GetClock().NowMs()});
}

std::shared_ptr<ChannelSession> PeerLinkManager::ForgetPendingCarrier(const ChannelSession* raw) {
  const auto it = std::find_if(pending_carriers_.begin(), pending_carriers_.end(),
                               [raw](const PendingCarrier& p) { return p.session.get() == raw; });
  if (it == pending_carriers_.end()) {
    return nullptr;
  }
  auto session = std::move(it->session);
  pending_carriers_.erase(it);
  return session;
}

void PeerLinkManager::OnFirstCarrierFrame(const LinkHandle via, const uint32_t channel_id, ChannelSession* raw,
                                          const std::span<const uint8_t> frame) {
  std::lock_guard lock(strand_mu_);
  std::shared_ptr<ChannelSession> carrier = ForgetPendingCarrier(raw);
  if (!carrier) {
    return;
  }
  carrier->SetClosedCallback({});
  if (const auto kind = AmpAdpCarrier::DecodeKind(frame); kind && *kind == AmpAdpPayloadKind::Join) {
    bool taken = false;
    table_.ForEach([&](PeerLink& link) {
      if (!taken && link.Phase() == PeerLinkPhase::Connected && link.AcceptTierCarrier(carrier, frame)) {
        taken = true;
      }
    });
    if (!taken) {
      carrier->Close(); // no link here it joins
    }
    return;
  }
  auto* via_link = table_.FindLive(via);
  if (!via_link) {
    carrier->Close();
    return;
  }
  // Provisional key until nested MSH authenticates the far peer.
  std::string provisional = "carrier:";
  provisional += via_link->RemotePeerId().empty() ? via_link->PeerKey() : via_link->RemotePeerId();
  provisional.push_back(':');
  provisional += std::to_string(channel_id);
  if (table_.ContainsDialKey(provisional)) {
    provisional += ":";
    provisional += std::to_string(table_.size());
  }

  EstablishNestedOverCarrier(provisional, carrier, false, {});
  // The link takes over the carrier's handlers; the frame that came first is its handshake's.
  if (auto* link = FindNestedLinkForKey(provisional);
      link && link->Phase() == PeerLinkPhase::Handshaking && link->Carrier() == carrier.get()) {
    link->HandleFirstCarrierFrame(frame);
  }
}

void PeerLinkManager::SweepPendingCarriersLocked(const int64_t now_ms) {
  for (auto it = pending_carriers_.begin(); it != pending_carriers_.end();) {
    if (it->session && !it->session->IsClosed() && now_ms - it->since_ms < kPendingCarrierMs) {
      ++it;
      continue;
    }
    auto session = std::move(it->session);
    it = pending_carriers_.erase(it);
    if (session && !session->IsClosed()) {
      session->SetClosedCallback({});
      session->Close(); // said nothing in time
    }
  }
}

LinkRoe PeerLinkManager::AddTierCarrier(const std::string& peer_key, const TrafficTier tier,
                                        std::shared_ptr<ChannelSession> carrier) {
  std::lock_guard lock(strand_mu_);
  auto* link = FindNestedLinkForKey(peer_key);
  if (!link) {
    return LinkRoe::error(LinkFailure::Of(LinkErr::LinkNotFound, "amp link: no nested link for the tier carrier"));
  }
  if (auto added = link->AddTierCarrier(tier, std::move(carrier)); !added) {
    return LinkRoe::error(LinkFailure::Of(
        added.error().GetCode() == PeerLink::Err::NotConnected ? LinkErr::AssociationNotReady : LinkErr::Generic,
        added.error().message));
  }
  return LinkRoe();
}

std::optional<bool> PeerLinkManager::NestedPeerTakesCarrierTiers(const std::string& peer_key) {
  std::lock_guard lock(strand_mu_);
  const auto* link = FindNestedLinkForKey(peer_key);
  if (!link || !link->RemoteCapability()) {
    return std::nullopt;
  }
  return link->PeerTakesCarrierTiers();
}

void PeerLinkManager::SetInboundAdmission(std::function<bool()> admit) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(strand_mu_);
  inbound_admission_ = std::move(admit);
}

size_t PeerLinkManager::CountLinks() const {
  return table_.SizeAnyThread(); // no io lock: any thread, never a wait for the lane (v7.7.1)
}

std::unordered_map<std::string, size_t> PeerLinkManager::CountOpenChannelsByProtocol() const {
  std::lock_guard lock(strand_mu_);
  std::unordered_map<std::string, size_t> by_protocol;
  table_.ForEach([&](const PeerLink& link) {
    if (const ChannelMux* mux = link.Mux()) {
      mux->CountOpenChannels(by_protocol);
    }
  });
  return by_protocol;
}

std::optional<adp::ConnectionStats> PeerLinkManager::LinkConnectionStats(const LinkHandle handle) {
  std::lock_guard lock(strand_mu_);
  PeerLink* link = table_.FindLive(handle);
  // A carrier rides a channel of another link's mux: walk down to the one with a UDP association.
  for (int depth = 0; link && depth < 4; ++depth) {
    if (const adp::Connection* connection = link->ConnectionOrNull()) {
      return connection->Stats();
    }
    ChannelSession* carrier = link->Carrier();
    const ChannelMux* carrier_mux = carrier ? ChannelSessionAccess::Mux(*carrier) : nullptr;
    PeerLink* below = nullptr;
    if (carrier_mux) {
      table_.ForEach([&](PeerLink& candidate) {
        if (!below && &candidate != link && candidate.Mux() == carrier_mux) {
          below = &candidate;
        }
      });
    }
    link = below;
  }
  return std::nullopt;
}

LinkStatsView PeerLinkManager::BuildLinkStatsView() {
  std::lock_guard lock(strand_mu_);
  LinkStatsView view;
  std::vector<LinkHandle> handles;
  table_.ForEach([&](PeerLink& link) { handles.push_back(link.Handle()); });
  for (const LinkHandle handle : handles) {
    LinkStatsView::Link entry{handle, LinkConnectionStats(handle), {}};
    if (auto snapshot = GetSnapshotByHandle(handle)) {
      entry.snapshot = std::move(*snapshot);
    }
    view.links.emplace(handle.id.value, std::move(entry));
  }
  // WithLiveLinkByDialKey's lookup (FindLink: a dial key, else a peer id) for every key it can find a link by.
  auto add = [&](const std::string& key) {
    if (key.empty() || view.by_dial_key.contains(key)) {
      return;
    }
    if (const PeerLink* link = FindLink(key)) {
      view.by_dial_key.emplace(key, link->Handle());
    }
  };
  table_.ForEachDialKey([&](const DialKey& key, const PeerLink&) { add(key); });
  table_.ForEach([&](const PeerLink& link) { add(link.RemotePeerId()); });
  // The snapshots (v7.7.1): GetSnapshotByDialKey for every key it finds a link by or the dial book holds — any other
  // key's is Unavailable — and per linked peer GetSnapshotByPeerId (each transport) and LinksOfPeer.
  auto snapshot = [&](const std::string& key) {
    if (!key.empty() && !view.snapshots.contains(key)) {
      view.snapshots.emplace(key, GetSnapshotByDialKey(key));
    }
  };
  for (const auto& [key, _] : book_.Endpoints()) {
    snapshot(key);
  }
  table_.ForEachDialKey([&](const DialKey& key, const PeerLink&) { snapshot(key); });
  table_.ForEach([&](const PeerLink& link) {
    const std::string& peer_id = link.RemotePeerId();
    if (peer_id.empty()) {
      return;
    }
    snapshot(peer_id);
    auto [it, first] = view.peers.try_emplace(peer_id);
    if (first) {
      it->second.adp = GetSnapshotByPeerId(peer_id, TransportClass::Adp);
      it->second.carrier = GetSnapshotByPeerId(peer_id, TransportClass::Carrier);
    }
    if (link.Phase() == PeerLinkPhase::Connected) { // LinksOfPeer's, in its order
      const auto* ep = book_.Find(link.PeerKey());
      it->second.connected.push_back(SnapshotOf(&link, link.PeerKey(), ep));
    }
  });
  return view;
}

PeerLinkHostPorts PeerLinkManager::MakeHostPorts() {
  return PeerLinkHostPorts{
      .now_ms = [this]() { return endpoint_.GetClock().NowMs(); },
      .derive_peer_id = [this](const ByteVector& pk) { return DeriveRemotePeerId(pk); },
      .on_established = [this](PeerLink& link) { return OnLinkEstablished(link); },
      // PeerLink only schedules its own drop when it loses dual-dial election.
      .schedule_drop = [this](LinkHandle link) { ScheduleDropLink(link, LinkDropReason::DualDialLost); },
      .schedule_drop_closed = [this](LinkHandle link) { ScheduleDropLink(link, LinkDropReason::ConnectionClosed); },
      .schedule_adopt_alias =
          [this](std::string remote, std::string alias, const TransportClass transport) {
            ScheduleAdoptDialAlias(std::move(remote), std::move(alias), transport);
          },
      .has_other_connected =
          [this](const std::string& remote, const TransportClass transport) {
            return FindConnectedLinkByPeerId(remote, transport) != nullptr;
          },
  };
}

void PeerLinkManager::SetCompletionPoster(CompletionPoster poster) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(strand_mu_);
  completion_poster_ = std::move(poster);
}

PeerConnectedListenerId PeerLinkManager::AddPeerConnectedListener(PeerConnectedListener listener) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(strand_mu_);
  const auto id = next_peer_connected_listener_id_.fetch_add(1, std::memory_order_relaxed);
  if (listener) {
    peer_connected_listeners_[id] = std::move(listener);
  }
  return id;
}

void PeerLinkManager::RemovePeerConnectedListener(const PeerConnectedListenerId id) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(strand_mu_);
  peer_connected_listeners_.erase(id);
}

void PeerLinkManager::SetPeerConnectedListener(PeerConnectedListener listener) {
  std::lock_guard lock(strand_mu_);
  peer_connected_listeners_.clear();
  if (listener) {
    const auto id = next_peer_connected_listener_id_.fetch_add(1, std::memory_order_relaxed);
    peer_connected_listeners_[id] = std::move(listener);
  }
}

void PeerLinkManager::ClearPeerConnectedListeners() {
  std::lock_guard lock(strand_mu_);
  peer_connected_listeners_.clear();
}

void PeerLinkManager::PostCompletion(std::function<void()> fn) {
  if (!fn) {
    return;
  }
  if (completion_poster_) {
    completion_poster_(std::move(fn));
    return;
  }
  // Standalone tests: run inline (still after release when caller unlocked).
  fn();
}

LinkEventListenerId PeerLinkManager::AddLinkEventListener(LinkEventListener listener) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(strand_mu_);
  const auto id = next_link_event_listener_id_.fetch_add(1, std::memory_order_relaxed);
  if (listener) {
    auto entry = std::make_shared<LinkEventEntry>();
    entry->fn = std::move(listener);
    link_event_listeners_[id] = std::move(entry);
  }
  return id;
}

void PeerLinkManager::RemoveLinkEventListener(const LinkEventListenerId id) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(strand_mu_);
  if (const auto it = link_event_listeners_.find(id); it != link_event_listeners_.end()) {
    it->second->registered.store(false, std::memory_order_release); // a delivery already posted skips it
    link_event_listeners_.erase(it);
  }
}

ChannelOpenListenerId PeerLinkManager::AddChannelOpenListener(ChannelOpenListener listener) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(strand_mu_);
  const auto id = next_channel_open_listener_id_.fetch_add(1, std::memory_order_relaxed);
  if (listener) {
    channel_open_listeners_[id] = std::move(listener);
  }
  return id;
}

void PeerLinkManager::RemoveChannelOpenListener(const ChannelOpenListenerId id) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(strand_mu_);
  channel_open_listeners_.erase(id);
}

void PeerLinkManager::EmitChannelOpen(ChannelOpenEvent event) {
  std::vector<ChannelOpenListener> listeners;
  {
    std::lock_guard lock(strand_mu_);
    if (channel_open_listeners_.empty()) {
      return;
    }
    listeners.reserve(channel_open_listeners_.size());
    for (const auto& [_, fn] : channel_open_listeners_) {
      listeners.push_back(fn);
    }
  }
  PostCompletion([listeners = std::move(listeners), event = std::move(event)]() {
    for (const auto& fn : listeners) {
      fn(event);
    }
  });
}

void PeerLinkManager::EmitLinkEvent(LinkEvent event) {
  std::vector<std::shared_ptr<LinkEventEntry>> listeners;
  {
    std::lock_guard lock(strand_mu_);
    link_state_changed_ = true; // a link connected, dropped, moved or failed to dial
    listeners.reserve(link_event_listeners_.size());
    for (const auto& [_, entry] : link_event_listeners_) {
      listeners.push_back(entry);
    }
  }
  if (listeners.empty()) {
    return;
  }
  // Off the link's callback stack — listeners may query/drop links (amp v2.1.9 re-entrancy class). One removed
  // since, by another listener of this event too, is not told.
  PostCompletion([listeners = std::move(listeners), event = std::move(event)]() {
    for (const auto& entry : listeners) {
      if (entry->registered.load(std::memory_order_acquire)) {
        entry->fn(event);
      }
    }
  });
}

LinkEvent PeerLinkManager::MakeLinkEvent(const LinkEvent::Kind kind, PeerLink& link) const {
  LinkEvent event;
  event.kind = kind;
  event.handle = link.Handle();
  event.dial_key = link.PeerKey();
  event.peer_id = link.RemotePeerId();
  event.transport = link.Transport();
  event.path_kind = PathKindOf(link);
  event.outbound = link.IsOutbound();
  event.yielding = link.IsYielding();
  if (auto* conn = link.ConnectionOrNull(); conn && !link.IsCarrierBacked()) {
    event.remote = conn->PeerEndpoint();
    event.unasked = !link.IsOutbound() && conn->UnaskedInbound();
  }
  return event;
}

void PeerLinkManager::WatchPathChanges(PeerLink& link) {
  auto* conn = link.ConnectionOrNull();
  if (!conn || link.IsCarrierBacked()) {
    return;
  }
  const LinkHandle handle = link.Handle();
  conn->OnPathChange([this, handle](const adp::IpEndpoint& from, const adp::IpEndpoint& to) {
    std::lock_guard lock(strand_mu_);
    auto* live = table_.FindLive(handle);
    if (!live) {
      return;
    }
    LinkEvent event = MakeLinkEvent(LinkEvent::Kind::PathChanged, *live);
    event.previous_remote = from;
    event.remote = to;
    EmitLinkEvent(std::move(event));
  });
}

LinkPathKind PeerLinkManager::PathKindOf(const PeerLink& link) {
  if (link.IsCarrierBacked()) {
    return LinkPathKind::Carrier;
  }
  return link.Punched() ? LinkPathKind::Punched : LinkPathKind::Direct;
}

void PeerLinkManager::NotePunching(const std::vector<std::string>& peer_ids, const bool on) {
  std::lock_guard lock(strand_mu_);
  for (const std::string& peer_id : peer_ids) {
    if (on) {
      ++punching_[peer_id];
    } else if (auto it = punching_.find(peer_id); it != punching_.end() && --it->second <= 0) {
      punching_.erase(it);
    }
  }
}

bool PeerLinkManager::HasBurstDialFor(const std::string& peer_id) const {
  if (peer_id.empty()) {
    return false;
  }
  for (const auto& [key, record] : book_.Endpoints()) {
    if (IsEphemeralDialKey(key) && record.peer_id == peer_id) {
      return true;
    }
  }
  return false;
}

void PeerLinkManager::CloseWithReason(adp::Connection& conn, const PeerLink& link, const LinkDropReason reason) {
  // The reason rides the Close's payload; a v6.0.0 peer ignores it and reads a plain Close.
  switch (reason) {
    case LinkDropReason::LocalShutdown:
      conn.Close(adp::CloseReason::Shutdown);
      return;
    case LinkDropReason::HandshakeFailed:
      conn.Close(adp::CloseReason::HandshakeFailed);
      return;
    case LinkDropReason::VersionMismatch:
      if (const auto& mismatch = link.LastVersionMismatch(); mismatch && mismatch->layer == VersionLayer::Msh) {
        const uint8_t ours[] = {kMshVersion};
        conn.Close(adp::CloseReason::UnsupportedMshVersion, ours);
        return;
      }
      break;
    default:
      break;
  }
  conn.Close();
}

LinkDropReason PeerLinkManager::DropReasonFor(const LinkFailure& failure) {
  switch (failure.GetCode()) {
    case LinkErr::DialTimeout:
      return LinkDropReason::HandshakeTimeout;
    case LinkErr::DualDialLost:
      return LinkDropReason::DualDialLost;
    case LinkErr::HandshakeFailed:
      return LinkDropReason::HandshakeFailed;
    case LinkErr::TransportFailed:
      return LinkDropReason::TransportFailed;
    case LinkErr::VersionMismatch:
      return LinkDropReason::VersionMismatch;
    default:
      return LinkDropReason::Unknown;
  }
}

void PeerLinkManager::AssignLinkIdentity(PeerLink& link) {
  if (!link.Id().valid()) {
    link.SetLinkIdentity(table_.AllocId(), table_.NextGeneration());
  }
}

void PeerLinkManager::RefreshPresence(PeerLink& link) {
  if (link.RemotePeerId().empty() || link.Phase() != PeerLinkPhase::Connected) {
    return;
  }
  if (!link.Id().valid()) {
    AssignLinkIdentity(link);
  }
  table_.SetPresence(link.RemotePeerId(), link.Transport(), link.Id());
}

bool PeerLinkManager::HasOwnEndpoint(const DialBook::EndpointRecord* rec) {
  return rec != nullptr && DialBook::HeldAddress(*rec).has_value();
}

LinkSnapshotEx PeerLinkManager::SnapshotOf(const PeerLink* link, const DialKey& dial_key,
                                           const DialBook::EndpointRecord* ep) const {
  LinkSnapshotEx out;
  out.dial_key = dial_key;
  out.base.has_endpoint = ep != nullptr;
  out.base.has_own_endpoint = HasOwnEndpoint(ep);
  out.base.multiaddr = ep ? ep->multiaddr : std::string{};
  if (!link) {
    out.base.phase = ep != nullptr ? PeerLinkPhase::Idle : PeerLinkPhase::Unavailable;
    return out;
  }
  out.handle = link->Handle();
  out.peer_id = link->RemotePeerId();
  out.transport = link->Transport();
  out.path_kind = PathKindOf(*link);
  out.base.phase = link->Phase();
  out.base.carrier_backed = link->IsCarrierBacked();
  out.keepalive_tier = link->GetKeepaliveTier();
  out.yielding = link->IsYielding();
  if (const auto* conn = link->ConnectionOrNull(); conn && !link->IsCarrierBacked()) {
    out.remote = conn->PeerEndpoint();
    if (conn->LastAuthRxMs() > 0) {
      out.last_rx_age_ms = endpoint_.GetClock().NowMs() - conn->LastAuthRxMs();
    }
  }
  // A carrier link: down the links it rides on to a direct one, whose far side is the network it came from.
  const PeerLink* under = link;
  for (int depth = 0; under && under->IsCarrierBacked() && depth < kMaxCarrierDepth; ++depth) {
    under = table_.FindLive(under->CarriedOn());
  }
  if (link->IsCarrierBacked() && under && !under->IsCarrierBacked()) {
    if (const auto* conn = under->ConnectionOrNull()) {
      out.carrier_remote = conn->PeerEndpoint();
    }
  }
  return out;
}

LinkSnapshotEx PeerLinkManager::GetSnapshotByDialKey(const DialKey& key) const {
  std::lock_guard lock(strand_mu_);
  const auto* ep = book_.Find(key);
  const auto* link = FindLink(key);
  return SnapshotOf(link, key, ep);
}

std::optional<LinkSnapshotEx> PeerLinkManager::GetSnapshotByHandle(const LinkHandle handle) const {
  std::lock_guard lock(strand_mu_);
  const PeerLink* link = table_.FindLive(handle);
  if (!link) {
    return std::nullopt;
  }
  const auto* ep = book_.Find(link->PeerKey());
  return SnapshotOf(link, link->PeerKey(), ep);
}

LinkSnapshotEx PeerLinkManager::GetSnapshotByPeerId(const std::string& peer_id, TransportClass prefer) const {
  std::lock_guard lock(strand_mu_);
  LinkSnapshotEx empty;
  empty.peer_id = peer_id;
  if (peer_id.empty()) {
    return empty;
  }
  const auto presence = table_.Presence(peer_id);
  LinkId id;
  if (prefer == TransportClass::Carrier && presence.carrier) {
    id = *presence.carrier;
  } else if (presence.adp) {
    id = *presence.adp;
  } else if (presence.carrier) {
    id = *presence.carrier;
  }
  if (!id.valid()) {
    if (auto* link = table_.FindByPeerId(peer_id)) {
      const auto* ep = book_.Find(link->PeerKey());
      return SnapshotOf(link, link->PeerKey(), ep);
    }
    return empty;
  }
  auto* link = table_.FindById(id);
  if (!link) {
    return empty;
  }
  const auto* ep = book_.Find(link->PeerKey());
  return SnapshotOf(link, link->PeerKey(), ep);
}

bool PeerLinkManager::IsConnectedToPeerId(const std::string& peer_id) const {
  std::lock_guard lock(strand_mu_);
  if (peer_id.empty()) {
    return false;
  }
  // ADP only — carrier presence must not satisfy EnsureAssociation / BurstDial wins (A024).
  const auto presence = table_.Presence(peer_id);
  if (!presence.adp) {
    return false;
  }
  auto* link = table_.FindById(*presence.adp);
  return link && link->Phase() == PeerLinkPhase::Connected && !link->IsCarrierBacked();
}

bool PeerLinkManager::IsReachable(const std::string& peer_id) const {
  std::lock_guard lock(strand_mu_);
  if (peer_id.empty()) {
    return false;
  }
  const auto presence = table_.Presence(peer_id);
  auto live = [&](const std::optional<LinkId>& id) {
    if (!id) {
      return false;
    }
    auto* link = table_.FindById(*id);
    return link && link->Phase() == PeerLinkPhase::Connected;
  };
  if (live(presence.adp) || live(presence.carrier)) {
    return true;
  }
  auto* link = table_.FindByPeerId(peer_id);
  return link && link->Phase() == PeerLinkPhase::Connected;
}

void PeerLinkManager::WhenChannelOpen(const DialKey& peer_key, uint32_t channel_id, int64_t deadline_ms,
                                      std::function<void(bool ok)> done) {
  std::lock_guard lock(strand_mu_);
  // deadline_ms is absolute Amp clock (Endpoint::GetClock().NowMs()). Prefer WhenChannelOpenIn
  // when converting from a steady_clock wall deadline — never pass steady epoch ms here.
  // Pin to the link the key resolves to now — the one OpenChannel just used. Re-resolving each
  // Tick could move to another link to the peer (a direct link landing) and poll the wrong mux.
  channel_open_waiters_.push_back(ChannelOpenWaiter{peer_key, PinChannelOpenLinkLocked(peer_key), channel_id,
                                                    deadline_ms, BoolChannelOpenDone(std::move(done))});
}

void PeerLinkManager::WhenChannelOpenOnLink(const LinkHandle link, const uint32_t channel_id, const int64_t deadline_ms,
                                            std::function<void(bool ok)> done) {
  std::lock_guard lock(strand_mu_);
  channel_open_waiters_.push_back(
      ChannelOpenWaiter{{}, link, channel_id, deadline_ms, BoolChannelOpenDone(std::move(done))});
}

void PeerLinkManager::AwaitChannelOpen(const DialKey& peer_key, const uint32_t channel_id,
                                       const std::chrono::milliseconds remaining, ChannelOpenCb done) {
  const int64_t deadline_ms = endpoint_.GetClock().NowMs() + std::max<int64_t>(remaining.count(), 0);
  std::lock_guard lock(strand_mu_);
  channel_open_waiters_.push_back(ChannelOpenWaiter{peer_key, PinChannelOpenLinkLocked(peer_key), channel_id,
                                                    deadline_ms, CodedChannelOpenDone(channel_id, std::move(done)),
                                                    /*reset_on_timeout=*/true});
}

void PeerLinkManager::AwaitChannelOpenOnLink(const LinkHandle link, const uint32_t channel_id,
                                             const std::chrono::milliseconds remaining, ChannelOpenCb done) {
  const int64_t deadline_ms = endpoint_.GetClock().NowMs() + std::max<int64_t>(remaining.count(), 0);
  std::lock_guard lock(strand_mu_);
  channel_open_waiters_.push_back(ChannelOpenWaiter{{},
                                                    link,
                                                    channel_id,
                                                    deadline_ms,
                                                    CodedChannelOpenDone(channel_id, std::move(done)),
                                                    /*reset_on_timeout=*/true});
}

LinkHandle PeerLinkManager::PinChannelOpenLinkLocked(const DialKey& peer_key) {
  if (const auto* live = ResolveConnectedLink(peer_key)) {
    return live->Handle();
  }
  return {};
}

std::function<void(ChannelOpenErr)> PeerLinkManager::CodedChannelOpenDone(const uint32_t channel_id,
                                                                          ChannelOpenCb done) {
  return [channel_id, done = std::move(done)](const ChannelOpenErr outcome) {
    if (!done) {
      return;
    }
    switch (outcome) {
      case ChannelOpenErr::Ok:
        done(ChannelOpenRoe(channel_id));
        return;
      case ChannelOpenErr::Refused:
        done(CodedFailure<ChannelOpenErr>::Of(outcome, "amp link manager: the peer refused the channel or ended it"));
        return;
      case ChannelOpenErr::RefusedNoHandler:
        done(CodedFailure<ChannelOpenErr>::Of(outcome, "amp link manager: the peer serves no such protocol"));
        return;
      case ChannelOpenErr::LinkGone:
        done(CodedFailure<ChannelOpenErr>::Of(outcome, "amp link manager: the channel's link is gone"));
        return;
      case ChannelOpenErr::Timeout:
        done(CodedFailure<ChannelOpenErr>::Of(outcome, "amp link manager: the channel did not open in time"));
        return;
    }
  };
}

std::function<void(ChannelOpenErr)> PeerLinkManager::BoolChannelOpenDone(std::function<void(bool)> done) {
  return [done = std::move(done)](const ChannelOpenErr outcome) {
    if (done) {
      done(outcome == ChannelOpenErr::Ok);
    }
  };
}

void PeerLinkManager::WhenChannelOpenIn(const DialKey& peer_key, uint32_t channel_id,
                                        std::chrono::milliseconds remaining, std::function<void(bool ok)> done) {
  const int64_t now = endpoint_.GetClock().NowMs();
  const int64_t rem = remaining.count() < 0 ? 0 : remaining.count();
  WhenChannelOpen(peer_key, channel_id, now + rem, std::move(done));
}

std::shared_ptr<ChannelSession> PeerLinkManager::BindChannel(const DialKey& peer_key, uint32_t channel_id,
                                                             ChannelPolicy policy,
                                                             ChannelSession::FrameHandler on_frame,
                                                             ChannelSession::ClosedCallback on_closed) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(strand_mu_);
  auto* link = ResolveConnectedLink(peer_key);
  if (!link || !link->Mux()) {
    return {};
  }
  auto session = std::make_shared<ChannelSession>();
  ChannelSessionAccess::Bind(*session, *link->Mux(), channel_id, std::move(policy), std::move(on_frame),
                             std::move(on_closed));
  return session;
}

std::shared_ptr<ChannelSession> PeerLinkManager::BindChannelOnLink(LinkHandle link_handle, uint32_t channel_id,
                                                                   ChannelPolicy policy,
                                                                   ChannelSession::FrameHandler on_frame,
                                                                   ChannelSession::ClosedCallback on_closed) {
  IoLaneMutex::SetupScope setup; // setup or teardown: may wait off the lane
  std::lock_guard lock(strand_mu_);
  auto* link = table_.FindLive(link_handle);
  if (!link || link->Phase() != PeerLinkPhase::Connected || !link->Mux()) {
    return {};
  }
  auto session = std::make_shared<ChannelSession>();
  ChannelSessionAccess::Bind(*session, *link->Mux(), channel_id, std::move(policy), std::move(on_frame),
                             std::move(on_closed));
  return session;
}

} // namespace pp::amp
