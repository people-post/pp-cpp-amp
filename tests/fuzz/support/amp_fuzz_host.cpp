#include "amp_fuzz_host.h"

#include "crypto/MlDsa.h"

#include <sodium/core.h>
#include <sodium/randombytes.h>

#include <array>
#include <cstdlib>
#include <cstring>

namespace pp::amp::fuzz {

namespace {

// splitmix64: not for keys anyone relies on, only a stream that repeats.
uint64_t g_random_state = 0;

uint64_t NextRandom() {
  uint64_t z = (g_random_state += 0x9e3779b97f4a7c15ULL);
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
  return z ^ (z >> 31);
}

const char* RandomName() {
  return "pp-amp-fuzz";
}
uint32_t RandomWord() {
  return static_cast<uint32_t>(NextRandom());
}
void RandomBuf(void* const out, const size_t size) {
  auto* bytes = static_cast<uint8_t*>(out);
  for (size_t at = 0; at < size; at += 8) {
    const uint64_t word = NextRandom();
    std::memcpy(bytes + at, &word, size - at < 8 ? size - at : 8);
  }
}

randombytes_implementation g_random = {RandomName, RandomWord, nullptr, nullptr, RandomBuf, nullptr};

MshIdentity MakeIdentity(const uint8_t seed_byte) {
  const ByteVector seed(32, seed_byte);
  auto keys = crypto::MlDsa::GenerateKeyPairFromSeed(seed);
  if (!keys) {
    std::abort(); // not the decoder's fault: the target cannot run
  }
  MshIdentity identity;
  identity.ml_dsa_secret_key = std::move(keys->secret_key);
  identity.ml_dsa_public_key = std::move(keys->public_key);
  return identity;
}

} // namespace

void FuzzResetRandom() {
  static const bool installed = [] {
    randombytes_set_implementation(&g_random);
    // sodium_init draws from the stream once (its guarded memory's canary): before the stream starts, or the first
    // input in a process would get other keys than every later one.
    return sodium_init() >= 0;
  }();
  (void)installed;
  g_random_state = 0x5eed;
}

const MshIdentity& FuzzIdentity(const int which) {
  static const std::array<MshIdentity, 2> identities = {MakeIdentity(1), MakeIdentity(2)};
  return identities[which == 0 ? 0 : 1];
}

adp::IpEndpoint FuzzHostAddress() {
  return adp::IpEndpoint::V4(10, 0, 0, 2, 2000);
}

adp::IpEndpoint FuzzStrangerAddress(const bool other) {
  return other ? adp::IpEndpoint::V4(10, 0, 0, 3, 3000) : adp::IpEndpoint::V4(10, 0, 0, 1, 1000);
}

std::unique_ptr<FuzzLinkHost> FuzzLinkHost::Make(std::shared_ptr<adp::MemoryDatagramHub> hub) {
  FuzzResetRandom();
  const bool hub_given = hub != nullptr;
  auto host = std::make_unique<FuzzLinkHost>();
  host->clock = std::make_shared<adp::VirtualClock>(1'000'000);
  host->hub = hub ? std::move(hub) : adp::MemoryDatagramIo::MakeHub();
  host->io = std::make_shared<adp::MemoryDatagramIo>(host->hub, FuzzHostAddress());
  host->endpoint = std::make_unique<adp::Endpoint>(host->io, host->clock);
  host->endpoint->SetAcceptEnabled(true);
  host->links = std::make_unique<PeerLinkManager>(*host->endpoint, FuzzIdentity(1), "QmFuzzHost");
  host->pump = std::make_unique<EndpointPump>(*host->endpoint, *host->links);
  if (!hub_given) {
    host->stranger = std::make_shared<adp::MemoryDatagramIo>(host->hub, FuzzStrangerAddress(false));
    host->other_stranger = std::make_shared<adp::MemoryDatagramIo>(host->hub, FuzzStrangerAddress(true));
  }
  return host;
}

void FuzzLinkHost::Deliver(const bool other, const std::span<const uint8_t> datagram) {
  (void)(other ? other_stranger : stranger)->SendTo(FuzzHostAddress(), datagram);
  pump->Pump();
  pump->Tick();
  clock->Advance(10);
}

FuzzLinkHost::~FuzzLinkHost() {
  // In the order a runtime tears down: the links before the endpoint they hold.
  pump.reset();
  links.reset();
  endpoint.reset();
}

} // namespace pp::amp::fuzz
