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
  if (bottleneck_bytes_per_s_ > 0) {
    const auto arrival = BottleneckArrival(datagram.size());
    if (!arrival) {
      return {}; // the bottleneck's queue is full: tail drop
    }
    return hub_->Deliver(local_, peer, std::move(copy), *arrival);
  }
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

void MemoryDatagramIo::SetReceiveBuffer(const size_t bytes, const size_t per_datagram_overhead) {
  hub_->SetReceiveBuffer(*this, bytes, per_datagram_overhead);
}

size_t MemoryDatagramIo::ReceiveBufferDrops() const {
  return hub_->ReceiveBufferDrops(*this);
}

void MemoryDatagramIo::SetBottleneck(const uint64_t bytes_per_s, const size_t queue_bytes) {
  bottleneck_bytes_per_s_ = bytes_per_s;
  bottleneck_queue_bytes_ = queue_bytes;
  bottleneck_held_.clear();
  bottleneck_free_ms_ = 0;
}

std::optional<int64_t> MemoryDatagramIo::BottleneckArrival(const size_t bytes) {
  const int64_t now = hub_->NowMs();
  while (!bottleneck_held_.empty() && bottleneck_held_.front().first <= now) {
    bottleneck_held_.pop_front();
  }
  size_t backlog = 0;
  for (const auto& [_, held] : bottleneck_held_) {
    backlog += held;
  }
  if (backlog + bytes > bottleneck_queue_bytes_) {
    return std::nullopt;
  }
  const auto transfer_ms = static_cast<int64_t>((bytes * 1000 + bottleneck_bytes_per_s_ - 1) / bottleneck_bytes_per_s_);
  bottleneck_free_ms_ = std::max(bottleneck_free_ms_, now) + transfer_ms;
  bottleneck_held_.emplace_back(bottleneck_free_ms_, bytes);
  return bottleneck_free_ms_;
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

Roe<void> MemoryDatagramHub::Deliver(const IpEndpoint& from, const IpEndpoint& to, std::vector<uint8_t> datagram,
                                     const int64_t not_before_ms) {
  Enqueue(to, from, std::move(datagram), not_before_ms);
  return {};
}

void MemoryDatagramHub::Enqueue(const IpEndpoint& to, IpEndpoint from, std::vector<uint8_t> datagram,
                                const int64_t not_before_ms) {
  std::lock_guard lock(mu_);
  if (auto it = ios_.find(to); it != ios_.end() && it->second->rcvbuf_bytes_ > 0) {
    MemoryDatagramIo& io = *it->second;
    const size_t charge = datagram.size() + io.rcvbuf_overhead_;
    if (io.rcvbuf_held_ + charge > io.rcvbuf_bytes_) {
      ++io.rcvbuf_drops_; // the socket's buffer is full: dropped on arrival
      return;
    }
    io.rcvbuf_held_ += charge;
  }
  queues_[to].push_back(Held{std::move(from), std::move(datagram), not_before_ms});
}

void MemoryDatagramHub::SetReceiveBuffer(MemoryDatagramIo& io, const size_t bytes, const size_t overhead) {
  std::lock_guard lock(mu_);
  io.rcvbuf_bytes_ = bytes;
  io.rcvbuf_overhead_ = overhead;
}

size_t MemoryDatagramHub::ReceiveBufferDrops(const MemoryDatagramIo& io) const {
  std::lock_guard lock(mu_);
  return io.rcvbuf_drops_;
}

void MemoryDatagramHub::SetClock(std::shared_ptr<const Clock> clock) {
  std::lock_guard lock(mu_);
  clock_ = std::move(clock);
}

int64_t MemoryDatagramHub::NowMs() const {
  std::lock_guard lock(mu_);
  return clock_ ? clock_->NowMs() : 0;
}

Roe<std::optional<std::pair<IpEndpoint, std::vector<uint8_t>>>> MemoryDatagramHub::Pop(const IpEndpoint& local) {
  std::lock_guard lock(mu_);
  auto it = queues_.find(local);
  if (it == queues_.end() || it->second.empty()) {
    return std::optional<std::pair<IpEndpoint, std::vector<uint8_t>>>{};
  }
  if (clock_ && it->second.front().not_before_ms > clock_->NowMs()) {
    return std::optional<std::pair<IpEndpoint, std::vector<uint8_t>>>{}; // still on its way (a bottleneck's queue)
  }
  Held pkt = std::move(it->second.front());
  it->second.pop_front();
  if (auto io = ios_.find(local); io != ios_.end() && io->second->rcvbuf_bytes_ > 0) {
    const size_t charge = pkt.datagram.size() + io->second->rcvbuf_overhead_;
    io->second->rcvbuf_held_ -= std::min(io->second->rcvbuf_held_, charge);
  }
  return std::optional<std::pair<IpEndpoint, std::vector<uint8_t>>>{
      std::pair<IpEndpoint, std::vector<uint8_t>>{std::move(pkt.from), std::move(pkt.datagram)}};
}

} // namespace pp::adp
