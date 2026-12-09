// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md): it leaves the public include at the next
// major (v8). The old name of EndpointPump (link/EndpointPump.h; renamed in v7.3).
#pragma once

#include "amp/link/EndpointPump.h"

namespace pp::amp {

using MeshPump = EndpointPump;

} // namespace pp::amp
