// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md): not installed, and not on a consumer's
// include path (v8). A host uses AmpStack and AmpRuntime alone.
#pragma once

#include "amp/L1/Endpoint.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/AmpStack.h"
#include "amp/link/PeerLinkManager.h"
#include "amp/link/RuntimeCore.h"

namespace pp::amp {

/**
 * What is behind AmpRuntime's and AmpStack's pointers (v8's pimpl), for Amp's own code — the driver, the testing
 * faults — and its white-box tests of internal classes. A host never reaches these: it uses the supported surface.
 */
struct RuntimeAccess {
  static RuntimeCore& Core(AmpRuntime& runtime) { return *runtime.core_; }
  static const RuntimeCore& Core(const AmpRuntime& runtime) { return *runtime.core_; }
  /** The link manager (its tables, its live links). */
  static PeerLinkManager& Links(AmpRuntime& runtime) { return runtime.core_->Links(); }
  /** The ADP endpoint the runtime runs on (its socket, connections, clock). */
  static adp::Endpoint& Endpoint(AmpRuntime& runtime) { return runtime.core_->GetEndpoint(); }
  static adp::Endpoint& Endpoint(AmpStack& stack) { return *stack.endpoint_; }
};

} // namespace pp::amp
