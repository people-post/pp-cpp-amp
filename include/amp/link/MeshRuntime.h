// The old name of AmpRuntime (link/AmpRuntime.h; renamed in v7.3: Amp's runtime is not the mesh's, pp-dude CR031).
// Kept so a host's build does not break on a minor; it leaves at the next major (v8). Use AmpRuntime.
#pragma once

#include "amp/link/AmpRuntime.h"

namespace pp::amp {

using MeshRuntime = AmpRuntime;

} // namespace pp::amp
