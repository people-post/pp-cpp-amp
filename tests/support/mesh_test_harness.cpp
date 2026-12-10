#include "support/mesh_test_harness.h"

namespace pbr::test {

pp::Roe<std::unique_ptr<AmpMeshHarness>> AmpMeshHarness::Create() {
  auto harness = std::make_unique<AmpMeshHarness>();
  if (auto built = Build(*harness, AmpMeshTestLinkConfig()); !built) {
    return built.error();
  }
  return harness;
}

pp::Roe<void> AmpMeshHarness::Build(AmpMeshHarness& harness, const pp::amp::PeerLinkConfig& link_config) {
  harness.clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  harness.hub = pp::adp::MemoryDatagramIo::MakeHub();
  harness.addr_a = pp::adp::IpEndpoint::V4(10, 0, 0, 1, 1000);
  harness.addr_b = pp::adp::IpEndpoint::V4(10, 0, 0, 2, 2000);
  harness.io_a = std::make_shared<pp::adp::MemoryDatagramIo>(harness.hub, harness.addr_a);
  harness.io_b = std::make_shared<pp::adp::MemoryDatagramIo>(harness.hub, harness.addr_b);

  auto alice_keys = pp::crypto::MlDsa::GenerateKeyPair();
  auto bob_keys = pp::crypto::MlDsa::GenerateKeyPair();
  if (!alice_keys || !bob_keys) {
    return pp::Error("amp mesh harness: keygen failed");
  }
  harness.alice.ml_dsa_secret_key = std::move(alice_keys->secret_key);
  harness.alice.ml_dsa_public_key = std::move(alice_keys->public_key);
  harness.bob.ml_dsa_secret_key = std::move(bob_keys->secret_key);
  harness.bob.ml_dsa_public_key = std::move(bob_keys->public_key);

  auto alice_id = DeriveTestPeerId(harness.alice.ml_dsa_public_key);
  auto bob_id = DeriveTestPeerId(harness.bob.ml_dsa_public_key);
  if (!alice_id || !bob_id) {
    return pp::Error("amp mesh harness: peer id derivation failed");
  }
  harness.peer_id_a = *alice_id;
  harness.peer_id_b = *bob_id;

  auto stack_a =
      pp::amp::AmpStack::Create(harness.io_a, harness.clock, {harness.alice, harness.peer_id_a, link_config});
  auto stack_b = pp::amp::AmpStack::Create(harness.io_b, harness.clock, {harness.bob, harness.peer_id_b, link_config});
  if (!stack_a || !stack_b) {
    return pp::Error("amp mesh harness: " + (stack_a ? stack_b.error().message : stack_a.error().message));
  }
  harness.stack_a = std::move(*stack_a);
  harness.stack_b = std::move(*stack_b);
  harness.runtime_a = &harness.stack_a->Runtime();
  harness.runtime_b = &harness.stack_b->Runtime();
  harness.ep_a = &pp::amp::RuntimeAccess::Endpoint(*harness.stack_a);
  harness.ep_b = &pp::amp::RuntimeAccess::Endpoint(*harness.stack_b);
  harness.runtime_b->SetAcceptInbound(true);
  harness.runtime_a->Start();
  harness.runtime_b->Start();

  auto ma_b = pp::amp::FormatAdpMultiaddr(harness.addr_b, harness.peer_id_b);
  auto ma_a = pp::amp::FormatAdpMultiaddr(harness.addr_a, harness.peer_id_a);
  if (!ma_b || !ma_a) {
    return pp::Error("amp mesh harness: multiaddr format failed");
  }
  harness.ma_a = *ma_a;
  harness.ma_b = *ma_b;
  return pp::Roe<void>();
}

void AmpMeshHarness::PumpBoth() {
  runtime_a->Pump();
  runtime_b->Pump();
  runtime_a->Tick();
  runtime_b->Tick();
}

void AmpMeshHarness::PumpUntil(const std::function<bool()>& done, const size_t max_rounds) {
  for (size_t i = 0; i < max_rounds && !done(); ++i) {
    PumpBoth();
  }
}

} // namespace pbr::test
