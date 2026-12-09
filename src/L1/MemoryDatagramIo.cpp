#include "amp/L1/MemoryDatagramIo.h"

#include <algorithm>
#include <cstddef>
#include <utility>

namespace pp::adp {

std::shared_ptr<MemoryDatagramHub> MemoryDatagramIo::MakeHub() {
  return std::make_shared<MemoryDatagramHub>();
}

MemoryDatagramIo::MemoryDatagramIo(std::shared_ptr<MemoryDatagramHub> hub, IpEndpoint local)
    : hub_(std::move(hub)), local_(local) {
  hub_->Register(local_, this);
}

MemoryDatagramIo::~MemoryDatagramIo() {
  if (hub_) {
    FlushReorder();
    hub_->Unregister(local_);
  }
}

void MemoryDatagramIo::Rebind(IpEndpoint new_local) {
  FlushReorder();
  hub_->Unregister(local_);
  local_ = new_local;
  hub_->Register(local_, this);
}

void MemoryDatagramIo::FlushReorder() {
  while (!pending_reorder_.empty()) {
    auto front = std::move(pending_reorder_.front());
    pending_reorder_.pop_front();
    (void)hub_->Deliver(local_, front.first, std::move(front.second));
  }
}

void MemoryDatagramIo::SetUnreachable(const IpEndpoint& peer, const bool unreachable) {
  std::erase(unreachable_, peer);
  if (unreachable) {
    unreachable_.push_back(peer);
  }
}

Roe<void> MemoryDatagramIo::SendWithTtl(const IpEndpoint& peer, std::span<const uint8_t> /*datagram*/, const int ttl) {
  primed_.emplace_back(peer, ttl);
  return {};
}

Roe<void> MemoryDatagramIo::SendTo(const IpEndpoint& peer, std::span<const uint8_t> datagram) {
  if (std::find(unreachable_.begin(), unreachable_.end(), peer) != unreachable_.end()) {
    return Error(kDatagramSendUnreachable, "memory datagram io: peer unreachable");
  }
  if (fail_next_ > 0) {
    --fail_next_;
    return Error(0, "memory datagram io: simulated transient send failure");
  }
  if (drop_next_ > 0) {
    --drop_next_;
    return {};
  }
  std::uniform_real_distribution<double> dist(0.0, 1.0);
  if (drop_rate_ > 0 && dist(rng_) < drop_rate_) {
    return {};
  }
  std::vector<uint8_t> copy(datagram.begin(), datagram.end());
  auto deliver = [&](std::vector<uint8_t> buf) {
    if (reorder_window_ > 0) {
      pending_reorder_.emplace_back(peer, std::move(buf));
      if (pending_reorder_.size() > reorder_window_) {
        std::uniform_int_distribution<size_t> pick(0, pending_reorder_.size() - 1);
        const size_t idx = pick(rng_);
        auto chosen = std::move(pending_reorder_[idx]);
        pending_reorder_.erase(pending_reorder_.begin() + static_cast<std::ptrdiff_t>(idx));
        (void)hub_->Deliver(local_, chosen.first, std::move(chosen.second));
      }
      return;
    }
    (void)hub_->Deliver(local_, peer, std::move(buf));
  };
  deliver(copy);
  if (dup_rate_ > 0 && dist(rng_) < dup_rate_) {
    deliver(std::vector<uint8_t>(datagram.begin(), datagram.end()));
  }
  return {};
}

Roe<std::optional<std::pair<IpEndpoint, std::vector<uint8_t>>>> MemoryDatagramIo::RecvFrom() {
  // Flush any held reorder buffer occasionally when idle sends stopped — tests call FlushReorder.
  return hub_->Pop(local_);
}

void MemoryDatagramHub::Register(const IpEndpoint& local, MemoryDatagramIo* io) {
  std::lock_guard lock(mu_);
  ios_[local] = io;
}

void MemoryDatagramHub::Unregister(const IpEndpoint& local) {
  std::lock_guard lock(mu_);
  ios_.erase(local);
  queues_.erase(local);
}

Roe<void> MemoryDatagramHub::Deliver(const IpEndpoint& from, const IpEndpoint& to, std::vector<uint8_t> datagram) {
  Enqueue(to, from, std::move(datagram));
  return {};
}

void MemoryDatagramHub::Enqueue(const IpEndpoint& to, IpEndpoint from, std::vector<uint8_t> datagram) {
  std::lock_guard lock(mu_);
  queues_[to].emplace_back(std::move(from), std::move(datagram));
}

Roe<std::optional<std::pair<IpEndpoint, std::vector<uint8_t>>>> MemoryDatagramHub::Pop(const IpEndpoint& local) {
  std::lock_guard lock(mu_);
  auto it = queues_.find(local);
  if (it == queues_.end() || it->second.empty()) {
    return std::optional<std::pair<IpEndpoint, std::vector<uint8_t>>>{};
  }
  auto pkt = std::move(it->second.front());
  it->second.pop_front();
  return std::optional<std::pair<IpEndpoint, std::vector<uint8_t>>>{std::move(pkt)};
}

} // namespace pp::adp
