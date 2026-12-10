#pragma once

#include "amp/L1/Clock.h"
#include "amp/L1/Endpoint.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "crypto/MlDsa.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/AmpStack.h"
#include "amp/link/RuntimeAccess.h"
#include "support/mesh_harness_support.h"

#include <functional>
#include <memory>
#include <string>

namespace pbr::test {

/**
 * Two-peer MemoryDatagramIo harness for AMP L4 protocol tests: two nodes made as a host makes them (AmpStack::Create on
 * MemoryDatagramIo and a VirtualClock), driven by hand. `runtime_a` / `runtime_b` are the supported surface; `ep_*` and
 * `mgr_*` reach behind it (RuntimeAccess) for white-box tests of the internal classes.
 */
struct AmpMeshHarness {
  std::shared_ptr<pp::adp::VirtualClock> clock;
  std::shared_ptr<pp::adp::MemoryDatagramHub> hub;
  std::shared_ptr<pp::adp::MemoryDatagramIo> io_a;
  std::shared_ptr<pp::adp::MemoryDatagramIo> io_b;
  std::unique_ptr<pp::amp::AmpStack> stack_a;
  std::unique_ptr<pp::amp::AmpStack> stack_b;
  /** Each stack's endpoint (internal: white-box tests only). */
  pp::adp::Endpoint* ep_a = nullptr;
  pp::adp::Endpoint* ep_b = nullptr;
  pp::adp::IpEndpoint addr_a;
  pp::adp::IpEndpoint addr_b;
  pp::amp::MshIdentity alice;
  pp::amp::MshIdentity bob;
  /** Each stack's runtime. */
  pp::amp::AmpRuntime* runtime_a = nullptr;
  pp::amp::AmpRuntime* runtime_b = nullptr;
  std::string peer_id_a;
  std::string peer_id_b;
  std::string ma_a;
  std::string ma_b;

  /** Each runtime's link manager (internal: white-box tests only). */
  pp::amp::PeerLinkManager& mgr_a() { return pp::amp::RuntimeAccess::Links(*runtime_a); }
  pp::amp::PeerLinkManager& mgr_b() { return pp::amp::RuntimeAccess::Links(*runtime_b); }

  static pp::Roe<std::unique_ptr<AmpMeshHarness>> Create();
  /** Fills `harness` (a subclass's too): clock, hub, both nodes, started. */
  static pp::Roe<void> Build(AmpMeshHarness& harness, const pp::amp::PeerLinkConfig& link_config);

  void PumpBoth();
  void PumpUntil(const std::function<bool()>& done, size_t max_rounds = 500);
};

} // namespace pbr::test
