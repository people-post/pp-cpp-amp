#include "amp/L3/SendScheduler.h"

#include <algorithm>
#include <utility>

namespace pp::amp {

double SendScheduler::BurstBytes(const TrafficAttributes& attrs) {
  // A tenth of a second's worth, and at least two full packets: a capped stream still sends a frame at a time.
  return std::max(static_cast<double>(attrs.rate_cap_bytes_per_s) / 10.0, 2.0 * kQuantumBytes);
}

void SendScheduler::Refill(Stream& s, const int64_t now_ms) const {
  if (s.attrs.rate_cap_bytes_per_s == 0) {
    return;
  }
  const double burst = BurstBytes(s.attrs);
  if (!s.bucket_started) {
    s.tokens = burst;
    s.refilled_ms = now_ms;
    s.bucket_started = true;
    return;
  }
  if (now_ms > s.refilled_ms) {
    s.tokens = std::min(burst, s.tokens + static_cast<double>(s.attrs.rate_cap_bytes_per_s) *
                                              static_cast<double>(now_ms - s.refilled_ms) / 1000.0);
    s.refilled_ms = now_ms;
  }
}

bool SendScheduler::Eligible(Stream& s, const int64_t now_ms) const {
  if (s.attrs.rate_cap_bytes_per_s == 0) {
    return true;
  }
  Refill(s, now_ms);
  return s.tokens > 0;
}

SendScheduler::Stream& SendScheduler::StreamFor(const uint32_t stream, const TrafficClass cls) {
  auto [it, inserted] = streams_.try_emplace(stream);
  if (inserted) {
    it->second.cls = cls;
    it->second.attrs = TrafficPreset(cls);
  } else if (it->second.cls != cls) {
    SetClass(stream, cls);
  }
  return it->second;
}

void SendScheduler::Activate(const uint32_t id, const Stream& s) {
  active_[TierIndex(s.attrs.tier)].push_back(id);
}

void SendScheduler::Deactivate(const uint32_t id, const TrafficTier tier) {
  auto& list = active_[TierIndex(tier)];
  list.erase(std::remove(list.begin(), list.end(), id), list.end());
}

void SendScheduler::Push(const uint32_t stream, const TrafficClass cls, std::vector<uint8_t> wire, const int64_t now_ms,
                         const bool lossy, const bool forwarded) {
  Stream& s = StreamFor(stream, cls);
  s.lossy = lossy;
  if (s.items.empty()) {
    s.deficit = 0;
    Activate(stream, s);
  }
  bytes_ += wire.size();
  ++frames_;
  s.items.push_back(Item{std::move(wire), now_ms, forwarded});
}

bool SendScheduler::Waiting(const uint32_t stream) const {
  const auto it = streams_.find(stream);
  return it != streams_.end() && !it->second.items.empty();
}

void SendScheduler::Charge(const uint32_t stream, const TrafficClass cls, const size_t bytes, const int64_t now_ms) {
  if (TrafficPreset(cls).rate_cap_bytes_per_s == 0 && !streams_.contains(stream)) {
    return;
  }
  Stream& s = StreamFor(stream, cls);
  Refill(s, now_ms);
  if (s.attrs.rate_cap_bytes_per_s != 0) {
    s.tokens -= static_cast<double>(bytes);
  }
  s.served += bytes;
}

void SendScheduler::SetClass(const uint32_t stream, const TrafficClass cls) {
  const auto it = streams_.find(stream);
  if (it == streams_.end() || it->second.cls == cls) {
    return;
  }
  Stream& s = it->second;
  const TrafficAttributes next = TrafficPreset(cls);
  if (!s.items.empty() && next.tier != s.attrs.tier) {
    Deactivate(stream, s.attrs.tier);
    active_[TierIndex(next.tier)].push_back(stream);
    s.deficit = 0;
  }
  if (next.rate_cap_bytes_per_s != s.attrs.rate_cap_bytes_per_s) {
    s.bucket_started = false; // a new cap starts with a full bucket
  }
  s.cls = cls;
  s.attrs = next;
}

size_t SendScheduler::Forget(const uint32_t stream) {
  const auto it = streams_.find(stream);
  if (it == streams_.end()) {
    return 0;
  }
  const size_t dropped = it->second.items.size();
  if (dropped > 0) {
    Deactivate(stream, it->second.attrs.tier);
    for (const Item& item : it->second.items) {
      bytes_ -= item.wire.size();
    }
    frames_ -= dropped;
  }
  streams_.erase(it);
  return dropped;
}

void SendScheduler::Clear() {
  streams_.clear();
  for (auto& list : active_) {
    list.clear();
  }
  frames_ = 0;
  bytes_ = 0;
}

void SendScheduler::Sweep(const int64_t now_ms) {
  for (auto it = streams_.begin(); it != streams_.end();) {
    Stream& s = it->second;
    if (s.items.empty()) {
      Refill(s, now_ms);
      if (s.attrs.rate_cap_bytes_per_s == 0 || !s.bucket_started || s.tokens >= BurstBytes(s.attrs)) {
        it = streams_.erase(it);
        continue;
      }
    }
    ++it;
  }
}

SendScheduler::Taken SendScheduler::TakeFrom(const uint32_t id, Stream& s) {
  Item item = std::move(s.items.front());
  s.items.pop_front();
  bytes_ -= item.wire.size();
  --frames_;
  if (s.attrs.rate_cap_bytes_per_s != 0) {
    s.tokens -= static_cast<double>(item.wire.size());
  }
  s.served += item.wire.size();
  Taken taken{id, s.cls, std::move(item.wire), item.queued_ms, s.lossy, item.forwarded};
  if (s.items.empty()) {
    s.deficit = 0;
    Deactivate(id, s.attrs.tier);
  }
  return taken;
}

std::optional<SendScheduler::Taken> SendScheduler::TakeEarliestDeadline(const int64_t now_ms) {
  uint32_t best_id = 0;
  Stream* best = nullptr;
  int64_t best_due = 0;
  for (const uint32_t id : active_[0]) {
    Stream& s = streams_.at(id);
    if (!MayGo(s) || !Eligible(s, now_ms)) {
      continue;
    }
    const int64_t due = s.items.front().queued_ms + s.attrs.deadline_ms;
    if (!best || due < best_due ||
        (due == best_due && (s.served < best->served || (s.served == best->served && id < best_id)))) {
      best = &s;
      best_id = id;
      best_due = due;
    }
  }
  if (!best) {
    return std::nullopt;
  }
  return TakeFrom(best_id, *best);
}

std::optional<SendScheduler::Taken> SendScheduler::TakeRoundRobin(const size_t tier, const int64_t now_ms) {
  auto& list = active_[tier];
  // Each visit either takes a frame or adds a quantum and moves on; a stream over its cap is passed over. After a
  // whole round of streams none could take from, nothing is ready.
  size_t passed_over = 0;
  while (!list.empty() && passed_over < list.size()) {
    const uint32_t id = list.front();
    Stream& s = streams_.at(id);
    if (!MayGo(s) || !Eligible(s, now_ms)) {
      list.pop_front();
      list.push_back(id);
      ++passed_over;
      continue;
    }
    const auto head = static_cast<int64_t>(s.items.front().wire.size());
    if (s.deficit >= head) {
      s.deficit -= head;
      return TakeFrom(id, s);
    }
    s.deficit += kQuantumBytes * std::max<int64_t>(1, s.attrs.weight);
    list.pop_front();
    list.push_back(id);
    passed_over = 0; // it gained credit: the round goes on
  }
  return std::nullopt;
}

void SendScheduler::DropExpired(const int64_t now_ms) {
  for (auto& list : active_) {
    for (auto it = list.begin(); it != list.end();) {
      Stream& s = streams_.at(*it);
      if (!s.lossy || s.attrs.deadline_ms <= 0) {
        ++it;
        continue;
      }
      while (!s.items.empty() && now_ms - s.items.front().queued_ms > s.attrs.deadline_ms) {
        bytes_ -= s.items.front().wire.size();
        --frames_;
        ++dropped_[static_cast<size_t>(s.cls)];
        s.items.pop_front();
      }
      if (s.items.empty()) {
        s.deficit = 0;
        it = list.erase(it);
      } else {
        ++it;
      }
    }
  }
}

std::array<uint64_t, kTrafficClassCount> SendScheduler::DrainDropped() {
  return std::exchange(dropped_, {});
}

std::optional<SendScheduler::Head> SendScheduler::Peek(const int64_t now_ms, const TierCredit credit,
                                                       const bool forwarded_ok) {
  if (frames_ == 0) {
    return std::nullopt;
  }
  credit_ = credit;
  forwarded_ok_ = forwarded_ok;
  DropExpired(now_ms);
  // Within caps first, then anything that may go (caps are work-conserving).
  for (const bool within_cap : {true, false}) {
    for (size_t tier = 0; tier < 3; ++tier) {
      std::optional<Head> best;
      for (const uint32_t id : active_[tier]) {
        Stream& s = streams_.at(id);
        if (!MayGo(s) || (within_cap && !Eligible(s, now_ms))) {
          continue;
        }
        const Item& head = s.items.front();
        const int64_t due = head.queued_ms + s.attrs.deadline_ms;
        if (!best || due < best->due_ms || (due == best->due_ms && head.queued_ms < best->queued_ms)) {
          best = Head{s.attrs.tier, due, head.queued_ms, head.forwarded};
        }
      }
      if (best) {
        return best;
      }
    }
  }
  return std::nullopt;
}

std::optional<SendScheduler::Taken> SendScheduler::Take(const int64_t now_ms, const TierCredit credit,
                                                        const bool forwarded_ok) {
  if (frames_ == 0) {
    return std::nullopt;
  }
  credit_ = credit;
  forwarded_ok_ = forwarded_ok;
  DropExpired(now_ms);
  if (frames_ == 0) {
    return std::nullopt;
  }
  if (auto taken = TakeEarliestDeadline(now_ms)) {
    return taken;
  }
  if (auto taken = TakeRoundRobin(1, now_ms)) {
    return taken;
  }
  if (auto taken = TakeRoundRobin(2, now_ms)) {
    return taken;
  }
  return TakeOverCap();
}

std::optional<SendScheduler::Taken> SendScheduler::TakeOverCap() {
  uint32_t best_id = 0;
  Stream* best = nullptr;
  for (const auto& list : active_) {
    for (const uint32_t id : list) {
      Stream& s = streams_.at(id);
      if (!MayGo(s)) {
        continue;
      }
      if (!best || s.items.front().queued_ms < best->items.front().queued_ms ||
          (s.items.front().queued_ms == best->items.front().queued_ms && s.attrs.tier < best->attrs.tier)) {
        best = &s;
        best_id = id;
      }
    }
  }
  if (!best) {
    return std::nullopt;
  }
  return TakeFrom(best_id, *best);
}

} // namespace pp::amp
