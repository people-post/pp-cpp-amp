#pragma once

#include "amp/L1/Clock.h"
#include "amp/L1/DatagramIo.h"
#include "amp/link/AmpStack.h"
#include "amp/link/RuntimeAccess.h"

#include <cstdio>
#include <memory>
#include <string>

namespace pp::amp::perf {

/** A node as a host makes one (AmpStack::Create); null when it cannot be made. The cases reach behind it (RuntimeAccess). */
inline std::unique_ptr<AmpStack> MakePerfStack(std::shared_ptr<adp::DatagramIo> io, std::shared_ptr<adp::Clock> clock,
                                               const MshIdentity& identity, const std::string& peer_id,
                                               const PeerLinkConfig& config) {
  auto made = AmpStack::Create(std::move(io), std::move(clock), {identity, peer_id, config});
  if (!made) {
    std::fprintf(stderr, "perf stack: %s\n", made.error().message.c_str());
    return nullptr;
  }
  return std::move(*made);
}

} // namespace pp::amp::perf
