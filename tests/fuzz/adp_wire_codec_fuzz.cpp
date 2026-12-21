// Fuzz target (pp-specs cpp-source-layout CS027): ADP's packet codecs, read as an endpoint reads a datagram — by its
// first byte: a version negotiation (another version's answer), a plain packet (WireCodec::Decode) and the Close
// payload it may carry, or a sealed packet's clear header. Each decodes and encodes back to the same bytes; the Close
// payload, which never fails and ignores later fields, decodes again to the same value.

#include "amp/L1/WireCodec.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>

namespace {

void Check(bool ok) {
  if (!ok) {
    std::abort();
  }
}

void CheckClosePayload(std::span<const uint8_t> payload) {
  using pp::adp::WireCodec;
  const auto close = WireCodec::DecodeClosePayload(payload);
  const auto again = WireCodec::DecodeClosePayload(WireCodec::EncodeClosePayload(close.reason, close.versions));
  Check(again.reason == close.reason && again.versions == close.versions);
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  using namespace pp::adp;
  const std::span<const uint8_t> datagram(data, size);

  if (auto negotiation = WireCodec::DecodeVersionNegotiation(datagram)) {
    const auto encoded = WireCodec::EncodeVersionNegotiation(negotiation->echo, negotiation->versions);
    Check(encoded.size() == size && std::equal(encoded.begin() + 1, encoded.end(), datagram.begin() + 1));
  }

  const auto type = WireCodec::PeekType(datagram);
  if (!type) {
    return 0;
  }
  if (IsSealed(*type)) {
    if (auto header = WireCodec::DecodeSealedHeader(datagram)) {
      const auto encoded = WireCodec::EncodeSealedHeader(*header);
      Check(std::equal(encoded.begin(), encoded.end(), datagram.begin()));
    }
    return 0;
  }
  if (auto packet = WireCodec::Decode(datagram)) {
    auto encoded = WireCodec::Encode(*packet);
    Check(encoded.isOk());
    const auto mac_input = WireCodec::MacInput(datagram);
    Check(encoded->size() == mac_input.size() && std::equal(encoded->begin(), encoded->end(), mac_input.begin()));
    CheckClosePayload(packet->payload);
  }
  return 0;
}
