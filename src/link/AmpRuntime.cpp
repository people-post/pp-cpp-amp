#include "amp/link/AmpRuntime.h"

#include "amp/link/RuntimeCore.h"

#include <algorithm>
#include <utility>

// AmpRuntime is the host's view; RuntimeCore (internal) does the work. Each call forwards (v8's pimpl).

namespace pp::amp {

AmpRuntime::AmpRuntime(std::unique_ptr<RuntimeCore> core) : core_(std::move(core)) {}

AmpRuntime::~AmpRuntime() {
  // What the core destroys (a queued task, a link's callback) may still call this runtime: core_ keeps pointing at the
  // core while it goes, on every standard library (libc++'s ~unique_ptr nulls it first), and the core drops new posts.
  delete core_.get();
  (void)core_.release();
}

const std::string& AmpRuntime::LocalPeerId() const {
  return core_->LocalPeerId();
}

IoLaneMutex& AmpRuntime::IoMutex() const {
  return core_->IoMutex();
}

bool AmpRuntime::ClaimPortProtocol(const std::string& protocol_id) {
  return core_->ClaimPortProtocol(protocol_id);
}

void AmpRuntime::ReleasePortProtocol(const std::string& protocol_id) {
  core_->ReleasePortProtocol(protocol_id);
}

AmpGuest AmpRuntime::Guest() {
  return AmpGuest(*this);
}

std::shared_ptr<ProtocolPort> AmpRuntime::Port(const std::string& protocol_id, ChannelPolicy policy) {
  return std::shared_ptr<ProtocolPort>(new ProtocolPort(*this, protocol_id, PortPolicies{std::move(policy)}));
}

std::shared_ptr<ProtocolPort> AmpRuntime::Port(const std::string& protocol_id, PortPolicies policies) {
  if (policies.empty()) {
    return nullptr;
  }
  for (size_t i = 0; i < policies.size(); ++i) {
    for (size_t j = i + 1; j < policies.size(); ++j) {
      if (policies[i].cls == policies[j].cls) {
        return nullptr; // one policy per class
      }
    }
  }
  return std::shared_ptr<ProtocolPort>(new ProtocolPort(*this, protocol_id, std::move(policies)));
}

void AmpRuntime::Start() {
  core_->Start();
}

void AmpRuntime::Stop() {
  core_->Stop();
}

bool AmpRuntime::IsStarted() const {
  return core_->IsStarted();
}

bool AmpRuntime::IsDriving() const {
  return core_->IsDriving();
}

void AmpRuntime::ClaimDriver() {
  core_->ClaimDriver();
}

void AmpRuntime::ReleaseDriver() {
  core_->ReleaseDriver();
}

bool AmpRuntime::OnDriverThread() const {
  return core_->OnDriverThread();
}

uint64_t AmpRuntime::RefusedDrives() const {
  return core_->RefusedDrives();
}

void AmpRuntime::Pump() {
  core_->Pump();
}

void AmpRuntime::Tick() {
  core_->Tick();
}

DriveResult AmpRuntime::Drive() {
  return core_->Drive();
}

std::chrono::milliseconds AmpRuntime::NextDueIn() const {
  return core_->NextDueIn();
}

void AmpRuntime::SetWakeHandler(std::function<void()> wake) {
  core_->SetWakeHandler(std::move(wake));
}

void AmpRuntime::SetSlowTurnReporter(std::chrono::milliseconds threshold, std::function<void(const SlowTurn&)> report) {
  core_->SetSlowTurnReporter(threshold, std::move(report));
}

void AmpRuntime::SetTurnBudget(std::chrono::microseconds budget) {
  core_->SetTurnBudget(budget);
}

uint64_t AmpRuntime::TurnsOverBudget() const {
  return core_->TurnsOverBudget();
}

void AmpRuntime::PostToIo(IoTask task) {
  core_->PostToIo(std::move(task));
}

void AmpRuntime::PostToIo(IoTask task, const TrafficTier tier) {
  core_->PostToIo(std::move(task), tier);
}

void AmpRuntime::SetTrafficPolicy(const TrafficPolicy& policy) {
  core_->SetTrafficPolicy(policy);
}

TrafficPolicy AmpRuntime::TrafficPolicyNow() const {
  return core_->TrafficPolicyNow();
}

void AmpRuntime::SetUplinkRate(const uint64_t bytes_per_s) {
  core_->SetUplinkRate(bytes_per_s);
}

std::shared_ptr<SerialExecutor> AmpRuntime::IoExecutor() const {
  return core_->IoExecutor();
}

void AmpRuntime::PostDeferred(IoTask task) {
  core_->PostDeferred(std::move(task));
}

AmpRuntime::TimerId AmpRuntime::PostAfter(std::chrono::milliseconds delay, IoTask task) {
  return core_->PostAfter(delay, std::move(task));
}

AmpRuntime::TimerId AmpRuntime::PostAt(int64_t deadline_ms_abs, IoTask task) {
  return core_->PostAt(deadline_ms_abs, std::move(task));
}

void AmpRuntime::CancelTimer(TimerId id) {
  core_->CancelTimer(id);
}

AmpRuntime::IoTickId AmpRuntime::AddIoTick(IoTask tick) {
  return core_->AddIoTick(std::move(tick));
}

AmpRuntime::IoTickId AmpRuntime::AddIoDueTick(IoDueTick tick) {
  return core_->AddIoDueTick(std::move(tick));
}

void AmpRuntime::SetHousekeepingInterval(std::chrono::milliseconds interval) {
  core_->SetHousekeepingInterval(interval);
}

void AmpRuntime::RemoveIoTick(IoTickId id) {
  core_->RemoveIoTick(id);
}

LinkEventListenerId AmpRuntime::AddLinkEventListener(LinkEventListener listener) {
  return core_->AddLinkEventListener(std::move(listener));
}

PeerConnectedListenerId AmpRuntime::AddPeerConnectedListener(PeerConnectedListener listener) {
  return core_->AddPeerConnectedListener(std::move(listener));
}

void AmpRuntime::RemovePeerConnectedListener(PeerConnectedListenerId id) {
  core_->RemovePeerConnectedListener(id);
}

void AmpRuntime::RemoveLinkEventListener(LinkEventListenerId id) {
  core_->RemoveLinkEventListener(id);
}

ChannelOpenListenerId AmpRuntime::AddChannelOpenListener(ChannelOpenListener listener) {
  return core_->AddChannelOpenListener(std::move(listener));
}

void AmpRuntime::RemoveChannelOpenListener(ChannelOpenListenerId id) {
  core_->RemoveChannelOpenListener(id);
}

void AmpRuntime::PublishLinkState() {
  core_->PublishLinkState();
}

std::shared_ptr<const LinkStateView> AmpRuntime::LinkState() const {
  return core_->LinkState();
}

AmpRuntime::LinkStateListenerId AmpRuntime::AddLinkStateListener(LinkStateListener listener) {
  return core_->AddLinkStateListener(std::move(listener));
}

void AmpRuntime::RemoveLinkStateListener(LinkStateListenerId id) {
  core_->RemoveLinkStateListener(id);
}

std::shared_ptr<const LinkStatsView> AmpRuntime::LinkStats() const {
  return core_->LinkStats();
}

std::optional<adp::ConnectionStats> AmpRuntime::PublishedConnectionStats(LinkHandle handle) {
  return core_->PublishedConnectionStats(handle);
}

std::optional<LinkSendBudget> AmpRuntime::SendBudget(const LinkHandle handle) {
  const auto stats = core_->PublishedConnectionStats(handle);
  if (!stats) {
    return std::nullopt;
  }
  LinkSendBudget budget;
  const uint64_t uplink = core_->UplinkRate();
  const uint64_t path = stats->path_limit_bytes_per_s;
  budget.bytes_per_s = path == 0 ? uplink : (uplink == 0 ? path : std::min(path, uplink));
  budget.congested = path > 0;
  budget.queue_delay_ms = stats->queue_delay_ms;
  budget.loss_permille = stats->path_loss_permille;
  budget.delivered_bytes_per_s = stats->delivered_bytes_per_s;
  return budget;
}

std::optional<LinkHandle> AmpRuntime::PublishedLinkByDialKey(const DialKey& key) {
  return core_->PublishedLinkByDialKey(key);
}

size_t AmpRuntime::RequestDropLink(const DialKey& peer_key) {
  return core_->RequestDropLink(peer_key);
}

void AmpRuntime::EnsureAssociation(const DialKey& peer_key, LinkCb on_complete) {
  core_->EnsureAssociation(peer_key, std::move(on_complete));
}

void AmpRuntime::EnsureAssociation(const DialKey& peer_key, const LinkWork work, LinkCb on_complete) {
  core_->EnsureAssociation(peer_key, work, std::move(on_complete));
}

void AmpRuntime::OpenChannel(const DialKey& peer_key, const std::string& protocol_id, ChannelPolicy policy,
                             ChannelCb on_complete) {
  core_->OpenChannel(peer_key, protocol_id, std::move(policy), std::move(on_complete));
}

void AmpRuntime::OpenChannel(LinkHandle link, const std::string& protocol_id, ChannelPolicy policy,
                             ChannelCb on_complete) {
  core_->OpenChannel(link, protocol_id, std::move(policy), std::move(on_complete));
}

void AmpRuntime::AwaitChannelOpen(const DialKey& peer_key, uint32_t channel_id, std::chrono::milliseconds remaining,
                                  ChannelOpenCb done) {
  core_->AwaitChannelOpen(peer_key, channel_id, remaining, std::move(done));
}

void AmpRuntime::AwaitChannelOpen(LinkHandle link, uint32_t channel_id, std::chrono::milliseconds remaining,
                                  ChannelOpenCb done) {
  core_->AwaitChannelOpen(link, channel_id, remaining, std::move(done));
}

std::shared_ptr<ChannelSession> AmpRuntime::BindChannel(const DialKey& peer_key, uint32_t channel_id,
                                                        ChannelPolicy policy, ChannelSession::FrameHandler on_frame,
                                                        ChannelSession::ClosedCallback on_closed) {
  return core_->BindChannel(peer_key, channel_id, std::move(policy), std::move(on_frame), std::move(on_closed));
}

std::shared_ptr<ChannelSession> AmpRuntime::BindChannel(LinkHandle link, uint32_t channel_id, ChannelPolicy policy,
                                                        ChannelSession::FrameHandler on_frame,
                                                        ChannelSession::ClosedCallback on_closed) {
  return core_->BindChannel(link, channel_id, std::move(policy), std::move(on_frame), std::move(on_closed));
}

std::optional<ChannelState> AmpRuntime::GetChannelState(LinkHandle link, uint32_t channel_id) {
  return core_->GetChannelState(link, channel_id);
}

pp::crypto::ByteVector AmpRuntime::RemoteIdentity(LinkHandle link) {
  return core_->RemoteIdentity(link);
}

void AmpRuntime::SetInboundAdmission(std::function<bool()> admit) {
  core_->SetInboundAdmission(std::move(admit));
}

uint64_t AmpRuntime::InboundRefusedByAdmission() const {
  return core_->InboundRefusedByAdmission();
}

PeerLinkBudgetStats AmpRuntime::BudgetStats() const {
  return core_->BudgetStats();
}

PeerLinkCapStats AmpRuntime::CapStats() const {
  return core_->CapStats();
}

size_t AmpRuntime::CountLinks() const {
  return core_->CountLinks();
}

void AmpRuntime::SetListenAddrDisclosure(ListenAddrDisclosure disclosure) {
  core_->SetListenAddrDisclosure(std::move(disclosure));
}

void AmpRuntime::SetAcceptInbound(bool accept) {
  core_->SetAcceptInbound(accept);
}

TrafficStats AmpRuntime::TrafficByClass() const {
  return core_->TrafficStatsSnapshot();
}

TrafficBudget AmpRuntime::TransferBudget(const TrafficClass cls) const {
  TrafficBudget budget = TrafficBudgetFor(cls, core_->TrafficStatsSnapshot(), NowMs());
  const TrafficTier tier = TrafficPreset(cls).tier;
  if (tier == TrafficTier::Leftover && core_->UplinkLeftoverHeld()) {
    budget.paused = true; // a path's delay is rising: tier 3 stands back (the scavenger)
  }
  if (core_->TrafficPolicyNow().Holds(cls)) {
    budget.paused = true; // the device's policy holds the class (TC013: metered, low power, in the background)
  }
  if (tier != TrafficTier::Immediate) {
    budget.bytes_per_s = core_->UplinkRate(); // what the uplink allows now (0: no limit)
  }
  return budget;
}

adp::EndpointStats AmpRuntime::DatagramStats() const {
  return core_->DatagramStats();
}

LinkSnapshotEx AmpRuntime::SnapshotByDialKey(const DialKey& key) const {
  return core_->SnapshotByDialKey(key);
}

LinkSnapshotEx AmpRuntime::SnapshotByPeerId(const std::string& peer_id, TransportClass prefer) const {
  return core_->SnapshotByPeerId(peer_id, prefer);
}

std::optional<LinkSnapshotEx> AmpRuntime::SnapshotOf(LinkHandle handle) const {
  return core_->SnapshotOf(handle);
}

std::unordered_map<std::string, size_t> AmpRuntime::CountOpenChannelsByProtocol() {
  return core_->CountOpenChannelsByProtocol();
}

std::vector<LinkSnapshotEx> AmpRuntime::LinksOfPeer(const std::string& peer_id) const {
  return core_->LinksOfPeer(peer_id);
}

void AmpRuntime::VerifyLink(const DialKey& peer_key, std::chrono::milliseconds heard_within,
                            std::function<void(bool alive)> done) {
  core_->VerifyLink(peer_key, heard_within, std::move(done));
}

void AmpRuntime::SetRttObserver(std::function<void(int64_t rtt_ms)> observer) {
  core_->SetRttObserver(std::move(observer));
}

Roe<void> AmpRuntime::SendPrimer(const adp::IpEndpoint& peer, int ttl) {
  return core_->SendPrimer(peer, ttl);
}

int64_t AmpRuntime::NowMs() const {
  return core_->NowMs();
}

std::optional<LinkHandle> AmpRuntime::ConnectedLinkFor(const DialKey& peer_key) const {
  return core_->ConnectedLinkFor(peer_key);
}

PeerLinkSnapshot AmpRuntime::GetLinkSnapshot(const DialKey& peer_key) const {
  return core_->GetLinkSnapshot(peer_key);
}

bool AmpRuntime::IsConnected(const DialKey& peer_key) const {
  return core_->IsConnected(peer_key);
}

bool AmpRuntime::IsConnectedToPeerId(const std::string& peer_id) const {
  return core_->IsConnectedToPeerId(peer_id);
}

bool AmpRuntime::IsReachable(const std::string& peer_id) const {
  return core_->IsReachable(peer_id);
}

Roe<void> AmpRuntime::RegisterEndpoint(const DialKey& peer_key, const std::string& multiaddr,
                                       const AddressProof proof) {
  return core_->RegisterEndpoint(peer_key, multiaddr, proof);
}

Roe<void> AmpRuntime::RegisterEndpoints(const DialKey& peer_key, const std::vector<std::string>& multiaddrs,
                                        const AddressProof proof) {
  return core_->RegisterEndpoints(peer_key, multiaddrs, proof);
}

Roe<bool> AmpRuntime::AppendEndpoint(const DialKey& peer_key, const std::string& multiaddr) {
  return core_->AppendEndpoint(peer_key, multiaddr);
}

bool AmpRuntime::RemoveEndpoint(const DialKey& peer_key, const std::string& multiaddr) {
  return core_->RemoveEndpoint(peer_key, multiaddr);
}

bool AmpRuntime::KeepEndpoint(const DialKey& peer_key, const std::string& multiaddr) {
  return core_->KeepEndpoint(peer_key, multiaddr);
}

Roe<void> AmpRuntime::SetAttachedNetworks(const std::vector<std::string>& cidrs) {
  return core_->SetAttachedNetworks(cidrs);
}

void AmpRuntime::UnregisterEndpoint(const DialKey& peer_key) {
  core_->UnregisterEndpoint(peer_key);
}

std::optional<std::string> AmpRuntime::PreferredMultiaddr(const std::string& peer_id) const {
  return core_->PreferredMultiaddr(peer_id);
}

std::optional<std::string> AmpRuntime::HeldMultiaddr(const std::string& peer_id) const {
  return core_->HeldMultiaddr(peer_id);
}

void AmpRuntime::SetProtocolHandler(const std::string& protocol_id, ProtocolHandler handler) {
  core_->SetProtocolHandler(protocol_id, std::move(handler));
}

void AmpRuntime::SetRefuseUnhandledOpens(bool refuse) {
  core_->SetRefuseUnhandledOpens(refuse);
}

void AmpRuntime::RemoveProtocolHandler(const std::string& protocol_id) {
  core_->RemoveProtocolHandler(protocol_id);
}

void AmpRuntime::SetCapabilityHandler(CapabilityHandler handler) {
  core_->SetCapabilityHandler(std::move(handler));
}

void AmpRuntime::SetLocalListenMultiaddrs(std::vector<std::string> multiaddrs) {
  core_->SetLocalListenMultiaddrs(std::move(multiaddrs));
}

void AmpRuntime::SetAdvertisedProtocols(std::vector<std::string> protocols) {
  core_->SetAdvertisedProtocols(std::move(protocols));
}

void AmpRuntime::SetAdvertisedNodeInfo(std::string node_version, std::vector<std::string> features) {
  core_->SetAdvertisedNodeInfo(std::move(node_version), std::move(features));
}

std::optional<CapabilityPayload> AmpRuntime::RemoteCapability(const std::string& peer_id) const {
  return core_->RemoteCapability(peer_id);
}

std::optional<UnreadableCapabilityOffer> AmpRuntime::UnreadableCapability(const std::string& peer_id) const {
  return core_->UnreadableCapability(peer_id);
}

CapabilityPayload AmpRuntime::LocalCapability() const {
  return core_->LocalCapability();
}

void AmpRuntime::MarkWarm(const DialKey& peer_key) {
  core_->MarkWarm(peer_key);
}

void AmpRuntime::MarkHot(const DialKey& peer_key) {
  core_->MarkHot(peer_key);
}

void AmpRuntime::ClearWarm(const DialKey& peer_key) {
  core_->ClearWarm(peer_key);
}

void AmpRuntime::ClearDialBackoff(const DialKey& peer_key) {
  core_->ClearDialBackoff(peer_key);
}

void AmpRuntime::NotifyNetworkChanged() {
  core_->NotifyNetworkChanged();
}

void AmpRuntime::CheckSocket(SocketCheckReason reason) {
  core_->CheckSocket(reason);
}

void AmpRuntime::SetSocketCheckObserver(std::function<void(const SocketCheck&)> observer) {
  core_->SetSocketCheckObserver(std::move(observer));
}

void AmpRuntime::AbortInflightDial(const DialKey& peer_key) {
  core_->AbortInflightDial(peer_key);
}

void AmpRuntime::BurstDial(const std::vector<std::string>& multiaddrs, std::chrono::milliseconds window,
                           BurstDialCb on_done, BurstDialOptions options) {
  core_->BurstDial(multiaddrs, window, std::move(on_done), std::move(options));
}

void AmpRuntime::EstablishNestedOverCarrier(const DialKey& peer_key, std::shared_ptr<ChannelSession> carrier,
                                            bool initiator, LinkCb on_complete) {
  core_->EstablishNestedOverCarrier(peer_key, std::move(carrier), initiator, std::move(on_complete));
}

LinkRoe AmpRuntime::AddNestedCarrier(const DialKey& peer_key, const TrafficTier tier,
                                     std::shared_ptr<ChannelSession> carrier) {
  return core_->AddNestedCarrier(peer_key, tier, std::move(carrier));
}

std::optional<bool> AmpRuntime::NestedPeerTakesCarrierTiers(const DialKey& peer_key) {
  return core_->NestedPeerTakesCarrierTiers(peer_key);
}

void AmpRuntime::EnableNestedCarrierAccept(bool enable, std::string protocol_id) {
  core_->EnableNestedCarrierAccept(enable, std::move(protocol_id));
}
} // namespace pp::amp
