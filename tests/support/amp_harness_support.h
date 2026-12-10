#pragma once

#include "common/Error.h"
#include "amp/link/Types.h"

namespace amp_test {

/** Deterministic test PeerIds for AMP harnesses (a hash of the key, not the real derivation). */
pp::Roe<std::string> DeriveTestPeerId(const pp::amp::ByteVector& identity_public_key);

/** Wires `peer_id_from_identity` via `DeriveTestPeerId` for MemoryDatagramIo harnesses. */
pp::amp::PeerLinkConfig AmpTestLinkConfig();

} // namespace amp_test
