#include "amp/link/EndpointPump.h"

namespace pp::amp {

EndpointPump::EndpointPump(adp::Endpoint& endpoint, PeerLinkManager& links) : endpoint_(endpoint), links_(links) {}

size_t EndpointPump::Pump() {
  // ADP I/O only — PeerLinkManager::Tick is owned by AmpRuntime::TickLocked
  // (exactly once per Drive). Do not call links_.Tick() here.
  return endpoint_.Pump();
}

void EndpointPump::Tick(const bool sweep) {
  endpoint_.Tick(); // resends: only connections with packets in flight, every round
  links_.Tick(sweep);
}

} // namespace pp::amp
