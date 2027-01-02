// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md): not installed, and not on a consumer's
// include path (v8). A host uses AmpStack and AmpRuntime instead.
#pragma once

#include "amp/L1/Endpoint.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/CodedFailure.h"
#include "amp/link/LinkIdentity.h"
#include "amp/link/Types.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace pp::amp {

/** Endpoint directory + dial backoff / concurrent-dial caps. Strand-affine. */
class DialBook {
public:
  static constexpr size_t kMaxCandidatesPerKey = 16;

  struct EndpointRecord {
    std::string multiaddr; // active dial target (= candidates[dial_index] when non-empty)
    adp::IpEndpoint endpoint;
    std::string peer_id;
    /** Best-first ordered candidates. Empty until first Register. */
    std::vector<std::string> candidates;
    /** Index into `candidates` for the active / in-flight dial attempt. */
    size_t dial_index = 0;
    /** The active candidate is `/dns*`: `endpoint` holds its address once resolved (`resolved`). */
    std::string hostname;
    HostFamily host_family = HostFamily::Any;
    bool resolved = true;
    /**
     * The key's proved addresses (AddressProof): registered as proved, or where a dial of this host's completed. Kept
     * when the candidates are replaced (it is a fact about the address); the oldest goes past kMaxCandidatesPerKey.
     */
    std::vector<std::string> proved;
    /**
     * Two facts about a candidate (v10.4): the key's own (registered, proved, taken among the peer's own addresses, or
     * kept), and held by an append (AppendEndpoint). A candidate stays while either holds.
     *
     * `holds`: every candidate an append holds, the key's own or not. RemoveEndpoint and KeepEndpoint drop a hold; a
     * forget of the key's own (ForgetOwn) leaves the held ones.
     * `appended`: the held candidates that are not the key's own (held only), a subset of `holds`. Every reader of "the
     * key's own" (HeldAddress, has_own_endpoint) passes over these.
     * Both name only candidates: a cut (CutToRoom) or a replaced list prunes them.
     */
    std::vector<std::string> holds;
    std::vector<std::string> appended;
    /** When the key was last registered or connected by a dial of this host's (the book's own count): the oldest
     * key a full book lets go is the one with the lowest. */
    uint64_t used = 0;
  };

  explicit DialBook(PeerLinkConfig config) : config_(std::move(config)) {}

  const PeerLinkConfig& Config() const { return config_; }
  PeerLinkConfig& Config() { return config_; }

  /**
   * What RegisterEndpoint / RegisterEndpoints refuse, checked without the book: `multiaddr` does not parse; none of
   * `multiaddrs` parses. Any thread (it reads nothing), so a caller off the lane can answer at once and post the
   * change. Not a full book's refusal (PeerLinkConfig::dial_book_room): only the registration itself, on the lane, can
   * say that.
   */
  static Roe<void> CheckEndpoint(const std::string& multiaddr);
  static Roe<void> CheckEndpoints(const std::vector<std::string>& multiaddrs);
  Roe<void> RegisterEndpoint(const DialKey& peer_key, const std::string& multiaddr,
                             AddressProof proof = AddressProof::Proved);
  /**
   * Replace candidate list (best-first). Preferred = first parseable entry. The list names each address once: a later
   * entry naming an address already listed, in whichever form (IsProvedAddress), is left out. The list is the key's
   * own; an address an append holds stays held, named or not (v10.4): one the list does not name stays behind it, held
   * only, in its order, while there is room (CutToRoom). One naming another PeerId than the list's first goes.
   */
  Roe<void> RegisterEndpoints(const DialKey& peer_key, const std::vector<std::string>& multiaddrs,
                              AddressProof proof = AddressProof::Proved);
  /**
   * Hold `multiaddr` for `peer_key` by an append (EndpointRecord::holds). A new address goes behind the candidates,
   * unproven, held only (EndpointRecord::appended); one the key holds as its own stays where it is, its own, and held
   * too (v10.4). A key the book has not is taken only as the PeerId the address names, with this as its only address.
   * The active address, the dial index, a dial in flight, the backoff and the key's last use stay as they are. True:
   * the hold is set; false: an append holds it already, in whichever form. Refused: an empty key; an address that does
   * not parse or names another peer id than the key's; a new key other than the address's PeerId; a new address when
   * the key's candidates are full (kMaxCandidatesPerKey). A full book is the caller's to check
   * (PeerLinkManager::AppendEndpoint).
   */
  Roe<bool> AppendEndpoint(const DialKey& peer_key, const std::string& multiaddr);
  /**
   * Drop the hold on `multiaddr`, in whichever form. Held only, the address goes wherever it stands: when it was the
   * active address the first is again; when it was the only one the key goes with its backoff (UnregisterEndpoint).
   * The key's own, it stays where it is (v10.4). The backoff and the key's last use stay. True: a hold was dropped.
   */
  bool RemoveEndpoint(const DialKey& peer_key, const std::string& multiaddr);
  /**
   * Keep `multiaddr`, in whichever form, as `peer_key`'s own while an append holds it: the hold goes (RemoveEndpoint
   * takes it back no more), the address is the key's own, and the list, the dial index and the backoff stay. True: a
   * hold was there (held only, or the key's own and held, v10.4).
   */
  bool KeepEndpoint(const DialKey& peer_key, const std::string& multiaddr);
  /**
   * The address `rec` holds as its own, not there by AppendEndpoint alone (EndpointRecord::appended): the active one
   * when it is such, else the first such in the list. None: every address is an appended one.
   */
  static std::optional<std::string> HeldAddress(const EndpointRecord& rec);
  /** `multiaddr` is one of `peer_key`'s proved addresses. */
  bool IsProved(const DialKey& peer_key, const std::string& multiaddr) const;
  /**
   * `multiaddr` names the same address as one of `peer_key`'s proved addresses, in whichever form each is written: the
   * same peer id and IP address and port (an IPv4-mapped IPv6 address read as its IPv4 address), or the same hostname
   * (in any letter case), family and port.
   */
  bool IsProvedAddress(const DialKey& peer_key, const std::string& multiaddr) const;
  /** `a` and `b` name the same address, in whichever form (the compare IsProvedAddress makes). */
  static bool SameAddress(const std::string& a, const std::string& b);
  /** Forget `peer_key`'s endpoints, backoff and resolved address: the whole key (a full book's choice, its stop). */
  void UnregisterEndpoint(const DialKey& peer_key);
  /**
   * Forget `peer_key`'s own addresses (PeerLinkManager::UnregisterEndpoint, v10.4): the ones an append holds stay,
   * held only, in their order, the first dialled next, with the key's last use and its backoff as they are. Its proved
   * addresses and its resolved address go. With none held the key goes (UnregisterEndpoint). True: the key stays.
   */
  bool ForgetOwn(const DialKey& peer_key);
  /** Booked keys. */
  size_t Size() const { return endpoints_.size(); }
  /**
   * The most keys the book holds: max_links + 2 x max_concurrent_dials + dial_book_room, a sum that stops at the type's
   * most.
   */
  static size_t KeyCap(const PeerLinkConfig& config);
  size_t KeyCap() const { return KeyCap(config_); }
  /** A dial of this host's connected `peer_key`: it is used now (EndpointRecord::used). */
  void MarkUsed(const DialKey& peer_key);
  /**
   * The key a full book lets go for a new one: the least recently used of those `held` does not keep and with no
   * proved address, else the least recently used proved one; none when `held` keeps every key.
   */
  std::optional<DialKey> LeastRecentlyUsed(const std::function<bool(const DialKey&)>& held) const;
  std::optional<std::string> PreferredMultiaddr(const std::string& peer_id) const;
  /** Read only: every change goes through a method of the book's own, so its generation sees it. */
  const EndpointRecord* Find(const DialKey& peer_key) const;
  bool Contains(const DialKey& peer_key) const { return endpoints_.contains(peer_key); }
  const std::unordered_map<DialKey, EndpointRecord>& Endpoints() const { return endpoints_; }

  /**
   * A dial's attempt did not complete, and `tried` names every address its attempts went to (that one among them): make
   * the first candidate `tried` does not name (in whichever form) the active one. Returns false when every candidate
   * was tried. A list registered while the dial was out is walked from its first untried candidate, wherever it
   * places the addresses tried.
   */
  bool AdvanceDialCandidate(const DialKey& peer_key, const std::vector<std::string>& tried);
  /** Reset dial_index to 0 and sync multiaddr/endpoint (after success or full miss). */
  void ResetDialIndex(const DialKey& peer_key);
  /** Promote the winning multiaddr to front after a successful dial; a dial completed there proves it. */
  void PromoteDialWinner(const DialKey& peer_key, const std::string& multiaddr);

  void ClearBackoff(const DialKey& peer_key) {
    if (own_.Clear(peer_key)) {
      ++generation_;
    }
    yielding_.Clear(peer_key);
  }
  void ClearAllBackoff() {
    if (!own_.until.empty()) {
      ++generation_;
    }
    own_ = {};
    yielding_ = {};
  }
  /**
   * Rises with each change a published view shows (LinkStateView): a key booked or gone, a record's active address or
   * peer id, an appended address's mark gone, a backoff of the host's own dials armed or ended. Not a resolution or a
   * yielding backoff.
   */
  uint64_t Generation() const { return generation_; }
  /**
   * A dial of `work` to `peer_key` failed: back off. A yielding dial's failure arms a backoff only yielding dials see:
   * the host's own dial to the key is never refused for it (docs/architecture/YIELDING.md).
   */
  void ArmBackoff(const DialKey& peer_key, LinkWork work = LinkWork::Own);
  /** The host's own dials see their own backoff; yielding dials see it and their own too. */
  bool InBackoff(const DialKey& peer_key, std::chrono::steady_clock::time_point now,
                 LinkWork work = LinkWork::Own) const;
  std::optional<std::chrono::milliseconds> BackoffRemaining(const DialKey& peer_key,
                                                            std::chrono::steady_clock::time_point now) const;
  /** When `peer_key`'s backoff for the host's own dials ends; unset when it is not backing off at `now`. */
  std::optional<std::chrono::steady_clock::time_point> BackoffUntil(const DialKey& peer_key,
                                                                    std::chrono::steady_clock::time_point now) const {
    const auto it = own_.until.find(peer_key);
    if (it == own_.until.end() || it->second <= now) {
      return std::nullopt;
    }
    return it->second;
  }
  void EraseExpiredBackoff(const DialKey& peer_key, std::chrono::steady_clock::time_point now);

  size_t ConcurrentDials() const { return concurrent_dials_; }
  void IncConcurrentDials() { ++concurrent_dials_; }
  void DecConcurrentDials() {
    if (concurrent_dials_ > 0) {
      --concurrent_dials_;
    }
  }

  /** A peer's own report of where else to reach it: merged in, unproven (AddressProof::Unproven). */
  void IngestRemoteAddrs(const std::string& peer_id, const std::vector<std::string>& addrs);

  /** The active candidate of `peer_key` is a hostname with no address resolved within the TTL. */
  bool NeedsResolution(const DialKey& peer_key) const;
  /** `multiaddr` (a hostname candidate) resolved to `endpoint`: every record dialing it takes it. */
  void SetResolution(const std::string& multiaddr, const adp::IpEndpoint& endpoint);
  /** A dial of `peer_key`'s active hostname candidate failed: its address may be stale (the host
   *  moved), so the next dial resolves it again. */
  void ForgetResolution(const DialKey& peer_key);

private:
  EndpointRecord* FindMutable(const DialKey& peer_key);
  /** Add `multiaddr` to `rec.proved` (newest last; the oldest goes past kMaxCandidatesPerKey); its mark goes. */
  void MarkProved(EndpointRecord& rec, const std::string& multiaddr);
  /**
   * `multiaddr` is the key's own: it leaves `rec.appended`, in whichever form, the generation rising (a hold stays).
   * True: it was held only.
   */
  bool DropMark(EndpointRecord& rec, const std::string& multiaddr);
  /**
   * The room rule (v10.4): past kMaxCandidatesPerKey candidates, the last held-only one goes, then the last of the
   * key's own, until they fit; `holds` and `appended` keep only candidates then.
   */
  static void CutToRoom(EndpointRecord& rec);
  bool ApplyParsed(EndpointRecord& rec, const std::string& multiaddr, const DialKey& peer_key);
  void SyncActiveFromIndex(EndpointRecord& rec);
  /**
   * After a registration: `rec` is used now, and the generation rises when the key is new or its active address or peer
   * id moved.
   */
  void NoteRegistered(bool existed, const std::string& prev_multiaddr, const std::string& prev_peer_id,
                      EndpointRecord& rec);
  /** SyncActiveFromIndex, the generation rising when the active address moved. */
  void SyncActiveNotingChange(EndpointRecord& rec);
  /** Point `rec` at `parsed` (its active candidate): the address, or a hostname's cached one. */
  void ApplyAddress(EndpointRecord& rec, const std::string& multiaddr, const ParsedAdpMultiaddr& parsed);

  struct Resolution {
    adp::IpEndpoint endpoint;
    std::chrono::steady_clock::time_point at;
  };
  /** Hostname candidates resolved, by multiaddr: dialed until the TTL passes. */
  std::unordered_map<std::string, Resolution> resolutions_;

  PeerLinkConfig config_;
  std::unordered_map<DialKey, EndpointRecord> endpoints_;
  /** One backoff per kind of work: until when each key backs off, and its failures in a row (each doubles it). */
  struct Backoff {
    std::unordered_map<DialKey, std::chrono::steady_clock::time_point> until;
    std::unordered_map<DialKey, uint32_t> failures;
    /** True when a backoff deadline went. */
    bool Clear(const DialKey& peer_key) {
      failures.erase(peer_key);
      return until.erase(peer_key) > 0;
    }
    bool Active(const DialKey& peer_key, std::chrono::steady_clock::time_point now) const {
      const auto it = until.find(peer_key);
      return it != until.end() && it->second > now;
    }
  };
  Backoff own_;
  Backoff yielding_;
  uint64_t generation_ = 0;
  uint64_t last_used_ = 0;
  size_t concurrent_dials_ = 0;
};

} // namespace pp::amp
