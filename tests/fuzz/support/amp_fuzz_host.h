// What Amp's fuzz targets stand on: a fixed identity, and a host that takes datagrams as the network hands them over
// (an Endpoint and a PeerLinkManager on in-memory I/O, on a virtual clock), and random bytes that repeat. Each input
// builds its own host, so no state passes from one input to the next; the identities are fixed and only read.
#pragma once

#include "amp/L1/Clock.h"
#include "amp/L1/Endpoint.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/link/EndpointPump.h"
#include "amp/link/PeerLinkManager.h"

#include <cstdint>
#include <memory>
#include <span>

namespace pp::amp::fuzz {

/**
 * Every random byte Amp and its crypto draw comes from libsodium's randombytes; a target calls this first, so each
 * input sees the same stream (fixed keys, nonces, association ids) whatever ran before it — else a run would not
 * repeat (ML-DSA's signing loops, for one, take a number of rounds that depends on the bytes).
 */
void FuzzResetRandom();

/** One of two identities (0 or 1), from fixed seeds. */
const MshIdentity& FuzzIdentity(int which);

/** The host under test listens at 10.0.0.2:2000; a stranger writes from 10.0.0.1:1000 (or 10.0.0.3:3000). */
adp::IpEndpoint FuzzHostAddress();
adp::IpEndpoint FuzzStrangerAddress(bool other = false);

struct FuzzLinkHost {
  std::shared_ptr<adp::VirtualClock> clock;
  std::shared_ptr<adp::MemoryDatagramHub> hub;
  std::shared_ptr<adp::MemoryDatagramIo> io;
  std::unique_ptr<adp::Endpoint> endpoint;
  std::unique_ptr<PeerLinkManager> links;
  std::unique_ptr<EndpointPump> pump;
  /** The strangers' sockets on the same network (FuzzStrangerAddress). */
  std::shared_ptr<adp::MemoryDatagramIo> stranger;
  std::shared_ptr<adp::MemoryDatagramIo> other_stranger;

  /** A host accepting inbound associations, as a node's is; on `hub` when given (the seed maker's dialer shares it). */
  static std::unique_ptr<FuzzLinkHost> Make(std::shared_ptr<adp::MemoryDatagramHub> hub = nullptr);
  /**
   * A stranger (or the other one) sends `datagram`; the host's socket reads it (EndpointPump::Pump, then the
   * endpoint's datagram handling), its housekeeping runs, and 10 ms pass.
   */
  void Deliver(bool other, std::span<const uint8_t> datagram);
  ~FuzzLinkHost();
};

} // namespace pp::amp::fuzz
