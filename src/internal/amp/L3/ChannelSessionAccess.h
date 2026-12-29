// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md): not installed, and not on a consumer's
// include path (v8). A host gets a bound session from AmpRuntime::BindChannel or a port.
#pragma once

#include "amp/L3/ChannelMux.h"
#include "amp/L3/ChannelSession.h"

#include <cstdint>

namespace pp::amp {

/**
 * A ChannelSession's mux plumbing, private on the supported class since v8: binding a session to a mux, the mux it is
 * bound to, and dropping a mux that is gone. For Amp's own code (the link plane) and its white-box tests.
 */
struct ChannelSessionAccess {
  static void Bind(ChannelSession& session, ChannelMux& mux, const uint32_t channel_id, ChannelPolicy policy,
                   ChannelSession::FrameHandler on_frame, ChannelSession::ClosedCallback on_closed = {}) {
    session.Bind(mux, channel_id, std::move(policy), std::move(on_frame), std::move(on_closed));
  }
  /** The mux the session is bound to; null once it closed or its mux went. */
  static ChannelMux* Mux(ChannelSession& session) { return session.Mux(); }
  static const ChannelMux* Mux(const ChannelSession& session) { return session.Mux(); }
  static void OrphanFromMux(ChannelSession& session) { session.OrphanFromMux(); }
};

} // namespace pp::amp
