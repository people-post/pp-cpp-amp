// Testing (docs/HOST_API.md): a test double consumers' tests may use; not for product code.
#pragma once

#include "amp/L1/Clock.h"
#include "amp/L1/DatagramIo.h"

#include <deque>
#include <mutex>
#include <optional>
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
  /**
   * Tests: this socket's uplink is a bottleneck of `bytes_per_s` with a queue of `queue_bytes` (v8.4): each datagram
   * arrives when the link has carried the ones before it (on the hub's clock, MemoryDatagramHub::SetClock), and one
   * that would overfill the queue is dropped (tail drop), as a congested access link does. 0: no bottleneck.
   */
  void SetBottleneck(uint64_t bytes_per_s, size_t queue_bytes);
  /**
   * Tests: this socket's receive buffer holds `bytes` of datagrams not yet read, each charged its size plus
   * `per_datagram_overhead` (a kernel's bookkeeping: Linux charges a full 1232-byte datagram about 2.3 kB). One that
   * arrives to a full buffer is dropped, as a socket drops it (v9.10). 0: no limit (the default).
   */
  void SetReceiveBuffer(size_t bytes, size_t per_datagram_overhead = 1100);
  /** Datagrams dropped at this socket's full receive buffer (SetReceiveBuffer). */
  size_t ReceiveBufferDrops() const;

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
  uint64_t bottleneck_bytes_per_s_ = 0;
  size_t bottleneck_queue_bytes_ = 0;
  /** When the bottleneck has carried what it holds (hub clock ms), and what it holds: (arrival ms, bytes). */
  int64_t bottleneck_free_ms_ = 0;
  std::deque<std::pair<int64_t, size_t>> bottleneck_held_;
  /** The hub's delivery time for a datagram of `bytes` sent now; nullopt: the queue is full (dropped). */
  std::optional<int64_t> BottleneckArrival(size_t bytes);

  friend class MemoryDatagramHub;
  /** Hub-owned (its lock): the receive buffer's size, its charge per datagram, what it holds now and what it dropped. */
  size_t rcvbuf_bytes_ = 0;
  size_t rcvbuf_overhead_ = 0;
  size_t rcvbuf_held_ = 0;
  size_t rcvbuf_drops_ = 0;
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
  Roe<void> Deliver(const IpEndpoint& from, const IpEndpoint& to, std::vector<uint8_t> datagram,
                    int64_t not_before_ms = 0);

  void Enqueue(const IpEndpoint& to, IpEndpoint from, std::vector<uint8_t> datagram, int64_t not_before_ms = 0);
  /** The next datagram for `local` whose time has come (SetClock; without one, any). */
  Roe<std::optional<std::pair<IpEndpoint, std::vector<uint8_t>>>> Pop(const IpEndpoint& local);
  /** The clock bottlenecks schedule deliveries on (MemoryDatagramIo::SetBottleneck): the test's virtual one. */
  void SetClock(std::shared_ptr<const Clock> clock);
  int64_t NowMs() const;
  /** MemoryDatagramIo::SetReceiveBuffer / ReceiveBufferDrops (under the hub's lock). */
  void SetReceiveBuffer(MemoryDatagramIo& io, size_t bytes, size_t overhead);
  size_t ReceiveBufferDrops(const MemoryDatagramIo& io) const;

private:
  struct Held {
    IpEndpoint from;
    std::vector<uint8_t> datagram;
    int64_t not_before_ms = 0;
  };
  mutable std::mutex mu_;
  std::unordered_map<IpEndpoint, MemoryDatagramIo*, IpEndpointHash> ios_;
  std::unordered_map<IpEndpoint, std::deque<Held>, IpEndpointHash> queues_;
  std::shared_ptr<const Clock> clock_;
};

} // namespace pp::adp
