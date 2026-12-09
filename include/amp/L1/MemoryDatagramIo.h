// Testing (docs/HOST_API.md): a test double consumers' tests may use; not for product code.
#pragma once

#include "amp/L1/DatagramIo.h"

#include <deque>
#include <mutex>
#include <memory>
#include <random>
#include <unordered_map>
#include <vector>

namespace pp::adp {

/**
 * In-process datagram fabric for tests. Endpoints share a Hub; optional
 * loss/reorder/dup injection is applied on SendTo.
 *
 * SetReorderWindow(N): hold up to N datagrams; when a send would exceed N,
 * deliver one randomly chosen buffered datagram (true reorder). Call
 * FlushReorder() to drain any remainder (FIFO).
 */
class MemoryDatagramHub;

class MemoryDatagramIo final : public DatagramIo {
public:
  static std::shared_ptr<MemoryDatagramHub> MakeHub();

  MemoryDatagramIo(std::shared_ptr<MemoryDatagramHub> hub, IpEndpoint local);

  Roe<void> SendTo(const IpEndpoint& peer, std::span<const uint8_t> datagram) override;
  /** A low-TTL datagram dies on the way: recorded (Primed), never delivered. */
  Roe<void> SendWithTtl(const IpEndpoint& peer, std::span<const uint8_t> datagram, int ttl) override;
  /** The (peer, ttl) of each SendWithTtl so far, in order. */
  const std::vector<std::pair<IpEndpoint, int>>& Primed() const { return primed_; }
  Roe<std::optional<std::pair<IpEndpoint, std::vector<uint8_t>>>> RecvFrom() override;
  IpEndpoint LocalEndpoint() const override { return local_; }

  void SetDropRate(double rate) { drop_rate_ = rate; }
  void SetDupRate(double rate) { dup_rate_ = rate; }
  void SetReorderWindow(size_t n) { reorder_window_ = n; }
  void SetRngSeed(uint32_t seed) { rng_.seed(seed); }

  /** Force next N sends to be dropped (after which drop_rate applies). */
  void DropNext(size_t n) { drop_next_ = n; }

  /** Tests: next N sends fail with a transient local error (e.g. EAGAIN / ENOBUFS). */
  void FailNextSends(size_t n) { fail_next_ = n; }

  /** Deliver any datagrams held for reorder (FIFO drain). */
  void FlushReorder();

  /**
   * Tests: move this socket to `new_local` (a NAT rebinding): later sends come from the new address
   * and datagrams to the old one are dropped. Connections on it keep their sequence counters.
   */
  void Rebind(IpEndpoint new_local);

  /** Tests: sends to `peer` fail with kDatagramSendUnreachable (no route) while set. */
  void SetUnreachable(const IpEndpoint& peer, bool unreachable);

  ~MemoryDatagramIo() override;

private:
  std::shared_ptr<MemoryDatagramHub> hub_;
  IpEndpoint local_;
  double drop_rate_ = 0;
  double dup_rate_ = 0;
  size_t reorder_window_ = 0;
  size_t drop_next_ = 0;
  size_t fail_next_ = 0;
  std::mt19937 rng_{1};
  std::deque<std::pair<IpEndpoint, std::vector<uint8_t>>> pending_reorder_;
  std::vector<IpEndpoint> unreachable_;
  std::vector<std::pair<IpEndpoint, int>> primed_;
};

/**
 * In-memory datagram network for tests. Thread-safe: each runtime drives its own endpoint, but
 * product senders (e.g. a media capture thread under its runtime's io lock) enqueue while another
 * runtime pops on the test's pump thread.
 */
class MemoryDatagramHub {
public:
  void Register(const IpEndpoint& local, MemoryDatagramIo* io);
  void Unregister(const IpEndpoint& local);
  Roe<void> Deliver(const IpEndpoint& from, const IpEndpoint& to, std::vector<uint8_t> datagram);

  void Enqueue(const IpEndpoint& to, IpEndpoint from, std::vector<uint8_t> datagram);
  Roe<std::optional<std::pair<IpEndpoint, std::vector<uint8_t>>>> Pop(const IpEndpoint& local);

private:
  std::mutex mu_;
  std::unordered_map<IpEndpoint, MemoryDatagramIo*, IpEndpointHash> ios_;
  std::unordered_map<IpEndpoint, std::deque<std::pair<IpEndpoint, std::vector<uint8_t>>>, IpEndpointHash> queues_;
};

} // namespace pp::adp
