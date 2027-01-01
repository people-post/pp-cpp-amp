#include "amp/link/AmpGuest.h"

#include "amp/link/AmpRuntime.h"

#include <type_traits>

namespace pp::amp {

const std::string& AmpGuest::LocalPeerId() const {
  return runtime_->LocalPeerId();
}

std::shared_ptr<ProtocolPort> AmpGuest::Port(const std::string& protocol_id, ChannelPolicy policy) const {
  return runtime_->Port(protocol_id, std::move(policy));
}

std::shared_ptr<ProtocolPort> AmpGuest::Port(const std::string& protocol_id, PortPolicies policies) const {
  return runtime_->Port(protocol_id, std::move(policies));
}

void AmpGuest::PostToIo(IoTask task) const {
  runtime_->PostToIo(std::move(task));
}

void AmpGuest::PostToIo(IoTask task, const TrafficTier tier) const {
  runtime_->PostToIo(std::move(task), tier);
}

void AmpGuest::PostDeferred(IoTask task) const {
  runtime_->PostDeferred(std::move(task));
}

AmpGuest::TimerId AmpGuest::PostAfter(const std::chrono::milliseconds delay, IoTask task) const {
  return runtime_->PostAfter(delay, std::move(task));
}

void AmpGuest::CancelTimer(const TimerId id) const {
  runtime_->CancelTimer(id);
}

std::shared_ptr<SerialExecutor> AmpGuest::IoExecutor() const {
  return runtime_->IoExecutor();
}

int64_t AmpGuest::NowMs() const {
  return runtime_->NowMs();
}

static_assert(AmpGuest::kIoTickIdle == AmpRuntime::kIoTickIdle, "a guest's tick is the runtime's");
static_assert(std::is_same_v<AmpGuest::IoTickId, AmpRuntime::IoTickId>);

AmpGuest::IoTickId AmpGuest::AddIoDueTick(IoDueTick tick) const {
  return runtime_->AddIoDueTick(std::move(tick));
}

void AmpGuest::RemoveIoTick(const IoTickId id) const {
  runtime_->RemoveIoTick(id); // under the io lock: one running finishes first
}

LinkEventListenerId AmpGuest::AddLinkEventListener(LinkEventListener listener) const {
  return runtime_->AddLinkEventListener(std::move(listener));
}

void AmpGuest::RemoveLinkEventListener(const LinkEventListenerId id) const {
  runtime_->RemoveLinkEventListener(id); // under the io lock: one running finishes first, one posted skips it
}

bool AmpGuest::TryRunOnLane(const std::function<void()>& fn) const {
  if (!runtime_->OnDriverThread()) {
    return false; // never an off-lane lock
  }
  runtime_->WithIoLock(fn); // on the lane's thread: the lock is the lane's own
  return true;
}

Roe<void> AmpGuest::RegisterEndpoint(const DialKey& peer_key, const std::string& multiaddr,
                                     const AddressProof proof) const {
  return runtime_->RegisterEndpoint(peer_key, multiaddr, proof);
}

Roe<void> AmpGuest::RegisterEndpoints(const DialKey& peer_key, const std::vector<std::string>& multiaddrs,
                                      const AddressProof proof) const {
  return runtime_->RegisterEndpoints(peer_key, multiaddrs, proof);
}

void AmpGuest::UnregisterEndpoint(const DialKey& peer_key) const {
  runtime_->UnregisterEndpoint(peer_key);
}

size_t AmpGuest::CountLinks() const {
  return runtime_->CountLinks();
}

bool AmpGuest::IsConnected(const DialKey& peer_key) const {
  return runtime_->IsConnected(peer_key);
}

LinkSnapshotEx AmpGuest::SnapshotByDialKey(const DialKey& key) const {
  return runtime_->SnapshotByDialKey(key);
}

bool AmpGuest::IsReachable(const std::string& peer_id) const {
  return runtime_->IsReachable(peer_id);
}

std::optional<std::string> AmpGuest::PreferredMultiaddr(const std::string& peer_id) const {
  return runtime_->PreferredMultiaddr(peer_id);
}

std::optional<std::string> AmpGuest::HeldMultiaddr(const std::string& peer_id) const {
  return runtime_->HeldMultiaddr(peer_id);
}

PeerLinkSnapshot AmpGuest::GetLinkSnapshot(const DialKey& peer_key) const {
  return runtime_->GetLinkSnapshot(peer_key);
}

LinkSnapshotEx AmpGuest::SnapshotByPeerId(const std::string& peer_id, const TransportClass prefer) const {
  return runtime_->SnapshotByPeerId(peer_id, prefer);
}

std::vector<LinkSnapshotEx> AmpGuest::LinksOfPeer(const std::string& peer_id) const {
  return runtime_->LinksOfPeer(peer_id);
}

std::optional<LinkSnapshotEx> AmpGuest::SnapshotOf(const LinkHandle handle) const {
  return runtime_->SnapshotOf(handle);
}

adp::EndpointStats AmpGuest::DatagramStats() const {
  return runtime_->DatagramStats();
}

PeerLinkBudgetStats AmpGuest::BudgetStats() const {
  return runtime_->BudgetStats();
}

PeerLinkCapStats AmpGuest::CapStats() const {
  return runtime_->CapStats();
}

TrafficStats AmpGuest::TrafficByClass() const {
  return runtime_->TrafficByClass();
}

TrafficBudget AmpGuest::TransferBudget(const TrafficClass cls) const {
  return runtime_->TransferBudget(cls);
}

std::optional<LinkSendBudget> AmpGuest::SendBudget(const LinkHandle handle) const {
  return runtime_->SendBudget(handle);
}

std::optional<adp::ConnectionStats> AmpGuest::PublishedConnectionStats(const LinkHandle handle) const {
  return runtime_->PublishedConnectionStats(handle);
}

} // namespace pp::amp
