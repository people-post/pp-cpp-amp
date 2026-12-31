#pragma once

#include "amp/L1/DatagramIo.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>

namespace pp::adp {

/** Thin non-blocking UDP socket (POSIX / Winsock). Asio-free. */
/**
 * Socket buffers to ask the kernel for (0: the OS default). A node's one UDP socket carries every
 * peer: when its receive buffer overflows, the kernel drops datagrams of all peers alike —
 * handshakes, keepalives, other peers' requests. Linux grants at most net.core.rmem_max /
 * wmem_max (often 208 KiB) unless the process may force more (CAP_NET_ADMIN, effective or only
 * permitted — `setcap cap_net_admin+p`: raised for the call alone); Stats() tells what was granted.
 */
struct UdpSocketOptions {
  size_t receive_buffer_bytes = 0;
  size_t send_buffer_bytes = 0;
};

/**
 * Whether the kernel segments UDP sends (UDP GSO, Linux 4.18+) on `fd`: getsockopt names UDP_SEGMENT.
 * Always false off Linux. An older kernel ignores the send's UDP_SEGMENT instead of refusing it.
 */
bool UdpSegmentSupported(int fd);

class OsUdpDatagramIo final : public DatagramIo {
public:
  /**
   * A socket bound on `local`. A dual-stack one (the IPv6 wildcard, ::) has its port on IPv4 as well as on IPv6; on
   * macOS and iOS the transport makes sure the IPv4 side of the port is its own, and on Windows it binds its port for
   * its own use alone (SO_EXCLUSIVEADDRUSE). A port the caller named (non-zero)
   * that it cannot have, on either side, is refused: the open fails, saying the port is in use. A port left to the
   * system (0) that it cannot have is given up for another, up to kPortTries in all.
   */
  static Roe<std::unique_ptr<OsUdpDatagramIo>> Bind(const IpEndpoint& local, const UdpSocketOptions& options = {});
  /** Ports tried, one after another, for a port left to the system (Bind, Reopen). */
  static constexpr int kPortTries = 8;

  ~OsUdpDatagramIo() override;

  Roe<void> SendTo(const IpEndpoint& peer, std::span<const uint8_t> datagram) override;
  Roe<void> SendWithTtl(const IpEndpoint& peer, std::span<const uint8_t> datagram, int ttl) override;
  Roe<void> SendSegments(const IpEndpoint& peer, std::span<const std::span<const uint8_t>> parts,
                         size_t segment) override;
  Roe<std::optional<std::pair<IpEndpoint, std::vector<uint8_t>>>> RecvFrom() override;
  Roe<size_t> RecvBatch(size_t max, const DatagramVisitor& visit) override;
  /**
   * poll() on the socket and the wake handle. It never says "ready" for ever: a socket the poll reports hung up or
   * closed (POLLHUP / POLLNVAL: iOS defuncts a suspended app's socket, a shutdown) is no longer polled — RecvBatch
   * reports it as an error until Reopen; one reported readable that then reads nothing twice running (an error
   * pending that reading does not clear) is left out of the poll for a while (50 ms, doubling to 1 s) and RecvBatch
   * says so once. A wake handle that hangs up or fails (its write end closed) is replaced. A poll that fails waits
   * out the timeout instead. Before, each of these returned at once, the read found nothing, and a driver waiting
   * here spun at 100 % of a core.
   */
  bool WaitReadable(std::chrono::milliseconds timeout) override;
  void WakeWaiter() override;
  IpEndpoint LocalEndpoint() const override;
  std::optional<DatagramIoStats> Stats() const override;
  /**
   * Binds `LocalEndpoint()` again with the same options, as Bind does: it keeps its port when it can. A port the
   * caller named that it cannot have now fails the reopen, as at Bind. A port the system picked that it cannot have
   * now is given up for another, as at Bind: LocalEndpoint() then says the new one.
   */
  Roe<void> Reopen() override;

  OsUdpDatagramIo(const OsUdpDatagramIo&) = delete;
  OsUdpDatagramIo& operator=(const OsUdpDatagramIo&) = delete;

private:
  friend struct OsUdpDatagramIoTestPeer;

  OsUdpDatagramIo(int fd, IpEndpoint local, UdpSocketOptions options, bool port_named);
  /** The port to bind on each try (0: the system picks); the tests hand their own in. */
  using PortForTry = std::function<uint16_t(int attempt)>;
  /**
   * The one door Bind and Reopen go through: `local` bound on the port `port_for` names for each try in turn, up to
   * `tries`, while the port is in use; any other failure, or the last try's, ends it.
   */
  static Roe<std::pair<int, IpEndpoint>> OpenOnOwnPort(const IpEndpoint& local, const UdpSocketOptions& options,
                                                       const PortForTry& port_for, int tries);
  void CloseSocket();
  /** The wake handle WaitReadable polls beside the socket (a pipe; Windows: a loopback UDP socket). wake_mu_ held. */
  void OpenWakeHandleLocked();
  /** False when the handle is spent (its write end closed: a read finds end of file). */
  bool DrainWakeHandle();
  /** A new wake handle for one the poll found broken (`read_end_invalid`: POLLNVAL, not ours to close any more). */
  void ReplaceWakeHandle(bool read_end_invalid);
  /** RecvBatch's read, then what a "ready" poll followed by nothing tells. */
  Roe<size_t> ReceiveReady(size_t max, const DatagramVisitor& visit);
  /** The socket may go in the poll: no fault seen, not paused. */
  bool SocketPollable(std::chrono::steady_clock::time_point now) const;

  /** What the poll last saw wrong with the socket (Reopen clears it). */
  enum class SocketFault : uint8_t { None, HungUp, Closed };
  /** A wait saw the socket readable; the next RecvBatch tells whether it was. */
  bool ready_reported_ = false;
  /** "Readable" polls in a row that read nothing. */
  int ready_misses_ = 0;
  static constexpr int kReadyMissLimit = 2;
  static constexpr std::chrono::milliseconds kFirstPollPause{50};
  static constexpr std::chrono::milliseconds kMaxPollPause{1000};
  std::chrono::milliseconds poll_pause_{0};
  std::chrono::steady_clock::time_point socket_paused_until_{};
  std::atomic<SocketFault> socket_fault_{SocketFault::None};
  std::atomic<uint64_t> wake_handle_replacements_{0};
  std::atomic<uint64_t> socket_poll_pauses_{0};
  /** One datagram into `buf`: its sender and length, or nullopt when none is ready. */
  Roe<std::optional<std::pair<IpEndpoint, size_t>>> RecvOneInto(std::span<uint8_t> buf);
  /** One recvfrom / recvmsg: a transient error (a signal, an earlier send's ICMP) as an error of its own code. */
  Roe<std::optional<std::pair<IpEndpoint, size_t>>> RecvOneAttempt(std::span<uint8_t> buf);
  /** Linux: up to kRecvBatch datagrams per recvmmsg into buffers kept across calls. */
  Roe<size_t> RecvMany(size_t max, const DatagramVisitor& visit);
  void NoteReceiveDrops(uint32_t drops) { receive_drops_.store(drops, std::memory_order_relaxed); }

  /** Datagrams read per system call (recvmmsg). */
  static constexpr size_t kRecvBatch = 32;
  /** Room for one datagram (kMaxDatagramBytes fits). */
  static constexpr size_t kRecvBufferBytes = 2048;
  struct RecvBatchBuffers;
  std::unique_ptr<RecvBatchBuffers> batch_;

  int fd_ = -1;
  /** Written by Reopen (a port the system picked may change); read from any thread. */
  mutable std::mutex local_mu_;
  IpEndpoint local_;
  UdpSocketOptions options_;
  /** Bind was asked for a port (non-zero): a reopen keeps it or fails. False: the system picked it. */
  bool port_named_ = false;
  std::vector<uint8_t> recv_scratch_;
  /** The kernel segments UDP (UdpSegmentSupported at open) and has not refused a run since; false: SendSegments
   *  loops SendTo. */
  bool gso_ok_ = false;
  /**
   * POSIX: the pipe's read and write ends. Windows: [0] a loopback UDP socket, [1] unused. -1: none. Written under
   * wake_mu_ (WakeWaiter, any thread, writes through it); [0] read by the waiting thread, the only one replacing it.
   */
  int wake_fds_[2] = {-1, -1};
  IpEndpoint wake_addr_;
  std::mutex wake_mu_;
  /** Kernel's count of datagrams dropped for want of receive buffer (Linux SO_RXQ_OVFL); -1: not told. */
  std::atomic<int64_t> receive_drops_{-1};
};

} // namespace pp::adp
