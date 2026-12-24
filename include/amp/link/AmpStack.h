#pragma once

#include "amp/L1/Clock.h"
#include "amp/L1/DatagramIo.h"
#include "amp/L1/Types.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/Types.h"
#include "common/Error.h"

#include <memory>
#include <string>

namespace pp::adp {
class Endpoint;
} // namespace pp::adp

namespace pp::amp {

/**
 * One local peer's Amp node (docs/HOST_API.md, "A node"): the socket (a DatagramIo: OsUdpDatagramIo in production,
 * MemoryDatagramIo in tests), the identity and the peer table, and the AmpRuntime a host drives and uses. A host
 * makes its node here (since v8 the only way to make an AmpRuntime).
 */
class AmpStack {
public:
  struct Config {
    MshIdentity identity;
    std::string local_peer_id;
    PeerLinkConfig link_config;
  };

  /**
   * Fails when the io or the clock is missing, the PeerId is empty, the config is not valid (ValidatePeerLinkConfig), or
   * (since v9.17.0) the identity cannot sign: its public key is not ML-DSA-65 size, or it has neither a signer nor an
   * ML-DSA-65 secret key. Each handshake checks the same; a signer itself is first asked at the first handshake.
   */
  static Roe<std::unique_ptr<AmpStack>> Create(std::shared_ptr<adp::DatagramIo> io, std::shared_ptr<adp::Clock> clock,
                                               Config config);
  /** The runtime goes first, then the socket's endpoint. */
  ~AmpStack();
  AmpStack(const AmpStack&) = delete;
  AmpStack& operator=(const AmpStack&) = delete;

  AmpRuntime& Runtime() { return *runtime_; }
  const std::string& LocalPeerId() const { return local_peer_id_; }
  adp::IpEndpoint LocalEndpoint() const { return io_->LocalEndpoint(); }

  void Start();
  void Stop();
  bool IsStarted() const { return runtime_ && runtime_->IsStarted(); }

  void Pump();
  void Tick();
  void PostToIo(AmpRuntime::IoTask task);

private:
  friend struct RuntimeAccess;

  AmpStack() = default;

  std::shared_ptr<adp::DatagramIo> io_;
  std::shared_ptr<adp::Clock> clock_;
  /** Internal (behind a pointer since v8, so this header includes no internal one). */
  std::unique_ptr<adp::Endpoint> endpoint_;
  std::unique_ptr<AmpRuntime> runtime_;
  std::string local_peer_id_;
};

} // namespace pp::amp
