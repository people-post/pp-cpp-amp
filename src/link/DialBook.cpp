#include "amp/link/DialBook.h"

#include "amp/L1/IpNetworks.h"

#include <random>

#include <algorithm>
#include <cctype>
#include <iterator>
#include <limits>

namespace pp::amp {

namespace {

constexpr const char* kNoParseableMultiaddrs = "amp dial book: no parseable multiaddrs";

/** `a` and `b` name the same address (DialBook::IsProvedAddress). */
bool SameAddress(const std::string& a, const std::string& b) {
  if (a == b) {
    return true;
  }
  const auto pa = ParseAdpMultiaddr(a);
  const auto pb = ParseAdpMultiaddr(b);
  if (!pa || !pb || pa->peer_id != pb->peer_id || pa->IsHostname() != pb->IsHostname()) {
    return false;
  }
  if (!pa->IsHostname()) {
    return adp::Unmapped(pa->endpoint) == adp::Unmapped(pb->endpoint);
  }
  const auto lower = [](unsigned char c) { return static_cast<char>(std::tolower(c)); };
  return pa->host_family == pb->host_family && pa->endpoint.port == pb->endpoint.port &&
         std::equal(pa->hostname.begin(), pa->hostname.end(), pb->hostname.begin(), pb->hostname.end(),
                    [&](const char x, const char y) { return lower(x) == lower(y); });
}

/**
 * `ma` first; any candidate naming the same address in another form goes, so a list names each address once. The room
 * is the caller's (DialBook::CutToRoom).
 */
void InsertCandidateFront(std::vector<std::string>& candidates, const std::string& ma) {
  candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
                                  [&](const std::string& candidate) { return SameAddress(candidate, ma); }),
                   candidates.end());
  candidates.insert(candidates.begin(), ma);
}

} // namespace

void DialBook::ApplyAddress(EndpointRecord& rec, const std::string& multiaddr, const ParsedAdpMultiaddr& parsed) {
  rec.multiaddr = multiaddr;
  rec.hostname = parsed.hostname;
  rec.host_family = parsed.host_family;
  rec.endpoint = parsed.endpoint;
  rec.resolved = !parsed.IsHostname();
  if (parsed.IsHostname()) {
    if (const auto it = resolutions_.find(multiaddr);
        it != resolutions_.end() && std::chrono::steady_clock::now() - it->second.at < config_.host_resolution_ttl) {
      rec.endpoint = it->second.endpoint;
      rec.resolved = true;
    }
  }
}

bool DialBook::NeedsResolution(const DialKey& peer_key) const {
  const auto* rec = Find(peer_key);
  if (!rec || rec->hostname.empty()) {
    return false;
  }
  const auto it = resolutions_.find(rec->multiaddr);
  return !rec->resolved || it == resolutions_.end() ||
         std::chrono::steady_clock::now() - it->second.at >= config_.host_resolution_ttl;
}

void DialBook::SetResolution(const std::string& multiaddr, const adp::IpEndpoint& endpoint) {
  const auto now = std::chrono::steady_clock::now();
  for (auto it = resolutions_.begin(); it != resolutions_.end();) { // expired ones are resolved again anyway
    it = now - it->second.at >= config_.host_resolution_ttl ? resolutions_.erase(it) : std::next(it);
  }
  resolutions_[multiaddr] = Resolution{endpoint, now};
  for (auto& [key, rec] : endpoints_) {
    if (rec.multiaddr == multiaddr) {
      rec.endpoint = endpoint;
      rec.resolved = true;
    }
  }
}

void DialBook::ForgetResolution(const DialKey& peer_key) {
  auto* rec = FindMutable(peer_key);
  if (!rec || rec->hostname.empty()) {
    return;
  }
  resolutions_.erase(rec->multiaddr);
  rec->resolved = false;
}

bool DialBook::ApplyParsed(EndpointRecord& rec, const std::string& multiaddr, const DialKey& peer_key) {
  auto parsed = ParseAdpMultiaddr(multiaddr);
  if (!parsed) {
    return false;
  }
  ApplyAddress(rec, multiaddr, *parsed);
  rec.peer_id = parsed->peer_id.empty() ? peer_key : parsed->peer_id;
  return true;
}

void DialBook::SyncActiveFromIndex(EndpointRecord& rec) {
  if (rec.candidates.empty()) {
    return;
  }
  if (rec.dial_index >= rec.candidates.size()) {
    rec.dial_index = 0;
  }
  auto parsed = ParseAdpMultiaddr(rec.candidates[rec.dial_index]);
  if (!parsed) {
    return;
  }
  ApplyAddress(rec, rec.candidates[rec.dial_index], *parsed);
  if (!parsed->peer_id.empty()) {
    rec.peer_id = parsed->peer_id;
  }
}

void DialBook::SyncActiveNotingChange(EndpointRecord& rec) {
  const std::string before = rec.multiaddr;
  SyncActiveFromIndex(rec);
  if (rec.multiaddr != before) {
    ++generation_;
  }
}

Roe<void> DialBook::CheckEndpoint(const std::string& multiaddr) {
  auto parsed = ParseAdpMultiaddr(multiaddr);
  if (!parsed) {
    return parsed.error();
  }
  return {};
}

Roe<void> DialBook::CheckEndpoints(const std::vector<std::string>& multiaddrs) {
  for (const std::string& ma : multiaddrs) {
    if (ParseAdpMultiaddr(ma)) {
      return {};
    }
  }
  return Error(kNoParseableMultiaddrs);
}

namespace {

bool HoldsAddress(const std::vector<std::string>& list, const std::string& multiaddr) {
  return std::any_of(list.begin(), list.end(), [&](const std::string& held) { return SameAddress(held, multiaddr); });
}

void DropAddress(std::vector<std::string>& list, const std::string& multiaddr) {
  std::erase_if(list, [&](const std::string& held) { return SameAddress(held, multiaddr); });
}

} // namespace

void DialBook::MarkProved(EndpointRecord& rec, const std::string& multiaddr) {
  if (multiaddr.empty()) {
    return;
  }
  DropMark(rec, multiaddr); // proved: no longer only another peer's word
  if (std::find(rec.proved.begin(), rec.proved.end(), multiaddr) != rec.proved.end()) {
    return;
  }
  rec.proved.push_back(multiaddr);
  if (rec.proved.size() > kMaxCandidatesPerKey) {
    rec.proved.erase(rec.proved.begin());
  }
}

bool DialBook::DropMark(EndpointRecord& rec, const std::string& multiaddr) {
  const size_t before = rec.appended.size();
  DropAddress(rec.appended, multiaddr);
  if (rec.appended.size() == before) {
    return false;
  }
  ++generation_; // the address is the key's own now: HeldMultiaddr may answer it
  return true;
}

void DialBook::CutToRoom(EndpointRecord& rec) {
  while (rec.candidates.size() > kMaxCandidatesPerKey) {
    auto cut = std::prev(rec.candidates.end());
    for (auto it = rec.candidates.rbegin(); it != rec.candidates.rend(); ++it) {
      if (HoldsAddress(rec.appended, *it)) {
        cut = std::prev(it.base()); // the last held only goes first: the key's own come first
        break;
      }
    }
    rec.candidates.erase(cut);
  }
  const auto gone = [&](const std::string& mark) { return !HoldsAddress(rec.candidates, mark); };
  std::erase_if(rec.holds, gone);
  std::erase_if(rec.appended, gone);
}

bool DialBook::IsProved(const DialKey& peer_key, const std::string& multiaddr) const {
  const auto* rec = Find(peer_key);
  return rec != nullptr && std::find(rec->proved.begin(), rec->proved.end(), multiaddr) != rec->proved.end();
}

bool DialBook::IsProvedAddress(const DialKey& peer_key, const std::string& multiaddr) const {
  const auto* rec = Find(peer_key);
  if (rec == nullptr) {
    return false;
  }
  return std::any_of(rec->proved.begin(), rec->proved.end(),
                     [&](const std::string& proved) { return SameAddress(proved, multiaddr); });
}

Roe<void> DialBook::RegisterEndpoint(const DialKey& peer_key, const std::string& multiaddr, const AddressProof proof) {
  if (auto checked = CheckEndpoint(multiaddr); !checked) {
    return checked;
  }
  auto parsed = ParseAdpMultiaddr(multiaddr);
  EndpointRecord* existing = FindMutable(peer_key);
  const bool existed = existing != nullptr;
  const std::string prev_preferred = existing ? existing->multiaddr : std::string{};
  const std::string prev_peer_id = existing ? existing->peer_id : std::string{};
  if (!existing) {
    EndpointRecord rec;
    rec.peer_id = parsed->peer_id.empty() ? peer_key : parsed->peer_id;
    rec.candidates.push_back(multiaddr);
    rec.dial_index = 0;
    SyncActiveFromIndex(rec);
    if (proof == AddressProof::Proved) {
      MarkProved(rec, multiaddr);
    }
    endpoints_[peer_key] = std::move(rec);
  } else {
    if (existing->peer_id.empty() && !parsed->peer_id.empty()) {
      existing->peer_id = parsed->peer_id;
    }
    InsertCandidateFront(existing->candidates, multiaddr);
    DropMark(*existing, multiaddr); // registered: the key's owner's word now (a hold on it stays)
    CutToRoom(*existing);
    existing->dial_index = 0;
    SyncActiveFromIndex(*existing);
    if (proof == AddressProof::Proved) {
      MarkProved(*existing, multiaddr);
    }
  }
  // Fresh dial target must not stay blocked by a prior miss on a stale address.
  if (prev_preferred != multiaddr) {
    ClearBackoff(peer_key);
  }
  NoteRegistered(existed, prev_preferred, prev_peer_id, endpoints_.at(peer_key));
  return {};
}

Roe<bool> DialBook::AppendEndpoint(const DialKey& peer_key, const std::string& multiaddr) {
  if (peer_key.empty()) {
    return Error("amp dial book: no key");
  }
  auto parsed = ParseAdpMultiaddr(multiaddr);
  if (!parsed) {
    return parsed.error();
  }
  EndpointRecord* existing = FindMutable(peer_key);
  if (!existing) {
    if (peer_key != parsed->peer_id) {
      return Error("amp dial book: a key the book has not is taken only as the PeerId its address names");
    }
    EndpointRecord rec;
    rec.peer_id = parsed->peer_id;
    rec.candidates.push_back(multiaddr);
    rec.holds.push_back(multiaddr);
    rec.appended.push_back(multiaddr);
    rec.dial_index = 0;
    SyncActiveFromIndex(rec);
    endpoints_[peer_key] = std::move(rec);
    NoteRegistered(false, {}, {}, endpoints_.at(peer_key));
    return true;
  }
  if (existing->peer_id != parsed->peer_id) {
    return Error("amp dial book: the address names another peer than the key's");
  }
  const auto held = std::find_if(existing->candidates.begin(), existing->candidates.end(),
                                 [&](const std::string& candidate) { return SameAddress(candidate, multiaddr); });
  if (held != existing->candidates.end()) {
    if (HoldsAddress(existing->holds, multiaddr)) {
      return false; // an append holds it already
    }
    existing->holds.push_back(*held); // the key's own, held too: where it stands, as it is
    return true;
  }
  if (existing->candidates.size() >= kMaxCandidatesPerKey) {
    return Error("amp dial book: the key's candidates are full");
  }
  existing->candidates.push_back(multiaddr); // behind: the dial index and the address dialled stay
  existing->holds.push_back(multiaddr);
  existing->appended.push_back(multiaddr); // a record always holds a candidate: the one dialled next stays
  return true;
}

bool DialBook::RemoveEndpoint(const DialKey& peer_key, const std::string& multiaddr) {
  EndpointRecord* rec = FindMutable(peer_key);
  if (!rec || multiaddr.empty() || !HoldsAddress(rec->holds, multiaddr)) {
    return false; // only what an append holds
  }
  DropAddress(rec->holds, multiaddr);
  if (!HoldsAddress(rec->appended, multiaddr)) {
    return true; // the key's own: it stays where it is
  }
  const auto it = std::find_if(rec->candidates.begin(), rec->candidates.end(),
                               [&](const std::string& candidate) { return SameAddress(candidate, multiaddr); });
  if (it == rec->candidates.end()) {
    DropAddress(rec->appended, multiaddr); // the marks name only candidates (CutToRoom): not reached
    return true;
  }
  if (rec->candidates.size() == 1) {
    UnregisterEndpoint(peer_key); // the key goes, with its backoff
    return true;
  }
  const auto position = static_cast<size_t>(it - rec->candidates.begin());
  rec->candidates.erase(it);
  DropAddress(rec->appended, multiaddr);
  if (rec->dial_index == position) {
    rec->dial_index = 0; // it was dialled next: the first is again
  } else if (rec->dial_index > position) {
    --rec->dial_index;
  }
  SyncActiveNotingChange(*rec);
  return true;
}

bool DialBook::KeepEndpoint(const DialKey& peer_key, const std::string& multiaddr) {
  EndpointRecord* rec = FindMutable(peer_key);
  if (!rec || multiaddr.empty() || !HoldsAddress(rec->holds, multiaddr)) {
    return false;
  }
  DropAddress(rec->holds, multiaddr);
  (void)DropMark(*rec, multiaddr); // the key's own now, if it was not
  return true;
}

std::optional<std::string> DialBook::HeldAddress(const EndpointRecord& rec) {
  if (!rec.multiaddr.empty() && !HoldsAddress(rec.appended, rec.multiaddr)) {
    return rec.multiaddr;
  }
  for (const std::string& candidate : rec.candidates) {
    if (!HoldsAddress(rec.appended, candidate)) {
      return candidate;
    }
  }
  return std::nullopt;
}

bool DialBook::ForgetOwn(const DialKey& peer_key) {
  EndpointRecord* rec = FindMutable(peer_key);
  if (!rec) {
    return false;
  }
  std::vector<std::string> held;
  for (const std::string& candidate : rec->candidates) {
    if (HoldsAddress(rec->holds, candidate)) {
      held.push_back(candidate);
    }
  }
  if (held.empty()) {
    UnregisterEndpoint(peer_key);
    return false;
  }
  ForgetResolution(peer_key);
  rec->candidates = held;
  rec->holds = held;
  rec->appended = std::move(held); // held only now
  rec->proved.clear();
  rec->dial_index = 0;
  SyncActiveFromIndex(*rec);
  ++generation_; // the key's own addresses went
  return true;
}

void DialBook::UnregisterEndpoint(const DialKey& peer_key) {
  ForgetResolution(peer_key);
  if (endpoints_.erase(peer_key) > 0) {
    ++generation_;
  }
  ClearBackoff(peer_key);
}

Roe<void> DialBook::RegisterEndpoints(const DialKey& peer_key, const std::vector<std::string>& multiaddrs,
                                      const AddressProof proof) {
  EndpointRecord rec;
  rec.peer_id = peer_key;
  std::string prev_preferred;
  std::string prev_peer_id;
  const auto* existing = Find(peer_key);
  if (existing) {
    prev_preferred = existing->multiaddr;
    prev_peer_id = existing->peer_id;
    rec.proved = existing->proved; // a fact about each address, whatever the list now
    if (!existing->peer_id.empty()) {
      rec.peer_id = existing->peer_id;
    }
  }
  for (const std::string& ma : multiaddrs) {
    auto parsed = ParseAdpMultiaddr(ma);
    if (!parsed) {
      continue;
    }
    if (std::any_of(rec.candidates.begin(), rec.candidates.end(),
                    [&](const std::string& candidate) { return SameAddress(candidate, ma); })) {
      continue; // the list names each address once, in the first form given
    }
    if (rec.peer_id == peer_key && !parsed->peer_id.empty()) {
      rec.peer_id = parsed->peer_id;
    }
    rec.candidates.push_back(ma);
    if (rec.candidates.size() >= kMaxCandidatesPerKey) {
      break;
    }
  }
  if (rec.candidates.empty()) {
    return Error(kNoParseableMultiaddrs);
  }
  if (proof == AddressProof::Proved) {
    for (const std::string& ma : rec.candidates) {
      MarkProved(rec, ma);
    }
  }
  if (existing && !existing->holds.empty()) {
    ++generation_; // a held address may leave the key's own, or find no room
    // What an append holds stays held: named by the list, the key's own and held; else behind the list, held only,
    // while there is room. Only its RemoveEndpoint, a full book or the stop takes it. One naming another peer than the
    // list's first goes.
    const auto first = ParseAdpMultiaddr(rec.candidates.front());
    const std::string list_peer = first && !first->peer_id.empty() ? first->peer_id : rec.peer_id;
    for (const std::string& candidate : existing->candidates) {
      const auto parsed = ParseAdpMultiaddr(candidate);
      if (!HoldsAddress(existing->holds, candidate) || !parsed || parsed->peer_id != list_peer) {
        continue;
      }
      const auto named = std::find_if(rec.candidates.begin(), rec.candidates.end(),
                                      [&](const std::string& listed) { return SameAddress(listed, candidate); });
      if (named != rec.candidates.end()) {
        rec.holds.push_back(*named);
      } else if (rec.candidates.size() < kMaxCandidatesPerKey) {
        rec.candidates.push_back(candidate);
        rec.holds.push_back(candidate);
        rec.appended.push_back(candidate);
      }
    }
  }
  rec.dial_index = 0;
  SyncActiveFromIndex(rec);
  const bool existed = existing != nullptr;
  endpoints_[peer_key] = std::move(rec);
  if (prev_preferred != endpoints_[peer_key].multiaddr) {
    ClearBackoff(peer_key);
  }
  NoteRegistered(existed, prev_preferred, prev_peer_id, endpoints_.at(peer_key));
  return {};
}

void DialBook::NoteRegistered(const bool existed, const std::string& prev_multiaddr, const std::string& prev_peer_id,
                              EndpointRecord& rec) {
  rec.used = ++last_used_;
  if (!existed || rec.multiaddr != prev_multiaddr || rec.peer_id != prev_peer_id) {
    ++generation_;
  }
}

void DialBook::MarkUsed(const DialKey& peer_key) {
  if (auto* rec = FindMutable(peer_key)) {
    rec->used = ++last_used_;
  }
}

size_t DialBook::KeyCap(const PeerLinkConfig& config) {
  constexpr size_t kMost = std::numeric_limits<size_t>::max();
  size_t cap = config.max_links;
  for (const size_t more : {config.max_concurrent_dials, config.max_concurrent_dials, config.dial_book_room}) {
    cap = more > kMost - cap ? kMost : cap + more;
  }
  return cap;
}

std::optional<DialKey> DialBook::LeastRecentlyUsed(const std::function<bool(const DialKey&)>& held) const {
  const DialKey* unproved = nullptr;
  uint64_t unproved_used = 0;
  const DialKey* proved = nullptr;
  uint64_t proved_used = 0;
  for (const auto& [key, rec] : endpoints_) {
    const bool is_proved = !rec.proved.empty();
    const DialKey*& best = is_proved ? proved : unproved;
    uint64_t& best_used = is_proved ? proved_used : unproved_used;
    if ((!best || rec.used < best_used) && !held(key)) {
      best = &key;
      best_used = rec.used;
    }
  }
  if (unproved) {
    return *unproved;
  }
  if (proved) {
    return *proved;
  }
  return std::nullopt;
}

std::optional<std::string> DialBook::PreferredMultiaddr(const std::string& peer_id) const {
  if (peer_id.empty()) {
    return std::nullopt;
  }
  for (const auto& [key, rec] : endpoints_) {
    if (rec.peer_id == peer_id || key == peer_id) {
      return rec.multiaddr;
    }
  }
  return std::nullopt;
}

const DialBook::EndpointRecord* DialBook::Find(const DialKey& peer_key) const {
  auto it = endpoints_.find(peer_key);
  return it == endpoints_.end() ? nullptr : &it->second;
}

DialBook::EndpointRecord* DialBook::FindMutable(const DialKey& peer_key) {
  auto it = endpoints_.find(peer_key);
  return it == endpoints_.end() ? nullptr : &it->second;
}

bool DialBook::AdvanceDialCandidate(const DialKey& peer_key, const std::string& failed) {
  auto* rec = FindMutable(peer_key);
  if (!rec || rec->candidates.empty()) {
    return false;
  }
  const auto& candidates = rec->candidates;
  const auto same = [&](const std::string& candidate) { return SameAddress(candidate, failed); };
  const auto at = std::find_if(candidates.begin(), candidates.end(), same);
  if (at == candidates.end()) {
    rec->dial_index = 0; // a list registered during the dial: none of it was tried
    SyncActiveNotingChange(*rec);
    return true;
  }
  const auto next = std::next(at); // the list names each address once: the walk only rises while it stands
  if (next == candidates.end()) {
    return false;
  }
  rec->dial_index = static_cast<size_t>(next - candidates.begin());
  SyncActiveNotingChange(*rec);
  return true;
}

void DialBook::ResetDialIndex(const DialKey& peer_key) {
  auto* rec = FindMutable(peer_key);
  if (!rec) {
    return;
  }
  rec->dial_index = 0;
  SyncActiveNotingChange(*rec);
}

void DialBook::PromoteDialWinner(const DialKey& peer_key, const std::string& multiaddr) {
  auto* rec = FindMutable(peer_key);
  if (!rec || multiaddr.empty()) {
    return;
  }
  InsertCandidateFront(rec->candidates, multiaddr);
  MarkProved(*rec, multiaddr);
  CutToRoom(*rec);
  rec->dial_index = 0;
  SyncActiveNotingChange(*rec);
}

void DialBook::ArmBackoff(const DialKey& peer_key, const LinkWork work) {
  if (!Contains(peer_key)) {
    return; // no record: a registration clears a key's backoff, so nothing would read it
  }
  Backoff& backoff_of = work == LinkWork::Yielding ? yielding_ : own_;
  const uint32_t failures = ++backoff_of.failures[peer_key];
  const auto cap = config_.dial_failure_backoff;
  auto backoff = std::min(config_.dial_failure_backoff_initial, cap);
  for (uint32_t i = 1; i < failures && backoff < cap; ++i) {
    backoff = std::min(backoff * 2, cap);
  }
  thread_local std::mt19937 rng{std::random_device{}()};
  const double jitter = std::uniform_real_distribution<double>(0.8, 1.2)(rng);
  backoff_of.until[peer_key] =
      std::chrono::steady_clock::now() +
      std::chrono::milliseconds(static_cast<int64_t>(static_cast<double>(backoff.count()) * jitter));
  if (&backoff_of == &own_) {
    ++generation_; // the view shows the host's own backoff only
  }
}

bool DialBook::InBackoff(const DialKey& peer_key, std::chrono::steady_clock::time_point now,
                         const LinkWork work) const {
  return own_.Active(peer_key, now) || (work == LinkWork::Yielding && yielding_.Active(peer_key, now));
}

std::optional<std::chrono::milliseconds> DialBook::BackoffRemaining(const DialKey& peer_key,
                                                                    std::chrono::steady_clock::time_point now) const {
  auto it = own_.until.find(peer_key);
  if (it == own_.until.end() || it->second <= now) {
    return std::nullopt;
  }
  return std::chrono::duration_cast<std::chrono::milliseconds>(it->second - now);
}

void DialBook::EraseExpiredBackoff(const DialKey& peer_key, std::chrono::steady_clock::time_point now) {
  for (Backoff* backoff : {&own_, &yielding_}) {
    auto it = backoff->until.find(peer_key);
    if (it != backoff->until.end() && it->second <= now) {
      backoff->until.erase(it);
      if (backoff == &own_) {
        ++generation_;
      }
    }
  }
}

namespace {

/** False for link-local (169.254/16, fe80::/10), loopback and unspecified addresses. */
bool IsRemotelyDialable(const pp::adp::IpEndpoint& ep) {
  const auto& a = ep.addr;
  if (ep.family == pp::adp::IpEndpoint::Family::V4) {
    if (a[0] == 169 && a[1] == 254) {
      return false;
    }
    if (a[0] == 127 || (a[0] == 0 && a[1] == 0 && a[2] == 0 && a[3] == 0)) {
      return false;
    }
    return true;
  }
  if (a[0] == 0xfe && (a[1] & 0xc0) == 0x80) {
    return false;
  }
  bool all_zero = true;
  for (size_t i = 0; i < 15; ++i) {
    all_zero = all_zero && a[i] == 0;
  }
  return !(all_zero && (a[15] == 0 || a[15] == 1));
}

} // namespace

void DialBook::IngestRemoteAddrs(const std::string& peer_id, const std::vector<std::string>& addrs) {
  if (peer_id.empty()) {
    return;
  }
  // Merge into an existing dial key for this peer_id when present; else under peer_id.
  DialKey target_key = peer_id;
  for (const auto& [key, existing] : endpoints_) {
    if (existing.peer_id == peer_id) {
      target_key = key;
      break;
    }
  }
  std::vector<std::string> merged; // the key's own, then what the peer says: a held-only one stays held (the list)
  if (const auto* existing = Find(target_key)) {
    for (const std::string& candidate : existing->candidates) {
      if (!HoldsAddress(existing->appended, candidate)) {
        merged.push_back(candidate);
      }
    }
  }
  for (const auto& ma : addrs) {
    auto parsed = ParseAdpMultiaddr(ma);
    if (!parsed) {
      continue;
    }
    // These addresses are the peer's own self-reported "here's where else to reach me" —
    // unauthenticated. A /p2p/<id> that disagrees with the identity this session already
    // authenticated (peer_id) must not be trusted, or RegisterEndpoints below would let it
    // silently repoint this record's peer_id at whatever the peer claims.
    if (!parsed->peer_id.empty() && parsed->peer_id != peer_id) {
      continue;
    }
    // A peer's link-local / loopback / unspecified addresses are only meaningful on its own host
    // or link (an IPv6 scope id is the peer's own interface index): never dialable from here, and
    // a stale one (e.g. a USB-tether 169.254 address) would be tried first and time out.
    if (!IsRemotelyDialable(parsed->endpoint)) {
      continue;
    }
    if (std::find(merged.begin(), merged.end(), ma) != merged.end()) {
      continue;
    }
    merged.push_back(ma);
    if (merged.size() >= kMaxCandidatesPerKey) {
      break;
    }
  }
  if (merged.empty()) {
    return;
  }
  (void)RegisterEndpoints(target_key, merged, AddressProof::Unproven); // the peer's word, not proved
}

} // namespace pp::amp
