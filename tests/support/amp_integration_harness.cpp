#include "support/amp_integration_harness.h"

namespace pbr::test {

pp::Roe<std::unique_ptr<AmpIntegrationHarness>> MakeAmpIntegrationHarness(
    std::optional<pp::amp::PeerLinkConfig> link_config) {
  auto harness = std::make_unique<AmpIntegrationHarness>();
  if (auto built = AmpMeshHarness::Build(*harness, link_config.value_or(AmpMeshTestLinkConfig())); !built) {
    return built.error();
  }
  return harness;
}

} // namespace pbr::test
