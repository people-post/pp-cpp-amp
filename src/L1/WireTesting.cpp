#include "amp/testing/WireTesting.h"

#include "amp/L1/WireCodec.h"

namespace pp::amp::testing {

std::vector<uint8_t> EncodeVersionNegotiation(const std::span<const uint8_t> received,
                                              const std::span<const uint8_t> versions) {
  return adp::WireCodec::EncodeVersionNegotiation(received, versions);
}

} // namespace pp::amp::testing
