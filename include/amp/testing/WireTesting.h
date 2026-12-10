#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace pp::amp::testing {

/**
 * Test-only (docs/HOST_API.md § Testing headers): the bytes a node of another wire version answers `received` with —
 * ADP's version negotiation datagram (L1/Types.h: kVersionNegotiationNibble, the echo, the versions it speaks). For a
 * host's test that fakes such a node on a MemoryDatagramIo hub, so it need not copy the layout.
 */
std::vector<uint8_t> EncodeVersionNegotiation(std::span<const uint8_t> received, std::span<const uint8_t> versions);

} // namespace pp::amp::testing
