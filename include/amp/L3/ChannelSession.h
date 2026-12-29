#pragma once

#include "common/CodedFailure.h"
#include "common/Error.h"

#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/Types.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace pp::amp {

class ChannelMux;
struct ChannelSessionAccess;

/**
 * Single-channel L3 pipe (io-thread affine) — AMP counterpart to DuplexFrameSession.
 *
 * A host gets one bound: from AmpRuntime::BindChannel, or from a port (ProtocolPort's Serve and Open). Binding it to a
 * mux is Amp's own plumbing (v8: private).
 *
 * Ownership (docs/architecture/OWNERSHIP.md; A027): durable owner is the L4 parent slot;
 * prefer `std::shared_ptr` so a bound session is pinned across mux dispatch. Callbacks request
 * close; parent destroys / unbinds.
 */
class ChannelSession : public std::enable_shared_from_this<ChannelSession> {
public:
  using FrameHandler = std::function<bool(Roe<std::vector<uint8_t>> body)>;
  /** Told how the channel ended (v8: a ChannelEnd; its `text` is the log name the `const char*` was). */
  using ClosedCallback = std::function<void(const ChannelEnd& end)>;

  ChannelSession() = default;
  ~ChannelSession();

  ChannelSession(const ChannelSession&) = delete;
  ChannelSession& operator=(const ChannelSession&) = delete;

  /** Replace the DATA handler after Bind (e.g. circuit tunnel: JSON handshake → forward). */
  void SetFrameHandler(FrameHandler on_frame);
  /** Replace the terminal/close callback after Bind. */
  void SetClosedCallback(ClosedCallback on_closed);
  /**
   * Change a bound channel's policy (a relay's near leg, once its request says what it carries). Messages part-way
   * through reassembly are dropped. Fails when the session is closed or not bound.
   */
  Roe<void> SetPolicy(ChannelPolicy policy);
  /**
   * Raise or lower how urgent this side's sends are while the channel lasts (pp-specs traffic-classes TC002): a
   * prefetch raised to ForegroundTransfer when its file is opened, a send lowered to Background when its screen is
   * left. Frames already waiting move with it. Unlike SetPolicy, nothing part-way through reassembly is dropped. Fails
   * when the session is closed or not bound.
   */
  Roe<void> SetTrafficClass(TrafficClass cls);
  /**
   * Raise or lower the keepalive tier this channel holds its link at (ChannelPolicy::keepalive) while it lasts: a
   * request kept waiting for its answer holds the link up, and lets it go once answered. The link's next walk sends
   * the keepalives, or the stop notice when nothing else holds it. Unlike SetPolicy, nothing part-way through
   * reassembly is dropped. Fails when the session is closed or not bound.
   */
  Roe<void> SetKeepaliveTier(KeepaliveTier tier);

  /**
   * Send an L4 payload: to the mux at once, which sends a best-effort frame to the link and holds a reliable one for
   * window space. Nothing waits here, but a payload sent from inside a write (its call chain), which goes right after
   * it. Closed when the session was closed already; TooLarge or Failed when the write failed, which closes the session.
   */
  pp::CodedRoe<void, ChannelSendErr> Send(std::vector<uint8_t> body);
  /**
   * Send from the caller's bytes, encoded straight from them (a relay's fan-out: one frame to many channels, no copy per
   * channel); copied only when sent from inside a write. As Send(vector) otherwise.
   */
  pp::CodedRoe<void, ChannelSendErr> Send(std::span<const uint8_t> body);
  /**
   * The same, naming this message's traffic class (pp-specs traffic-classes TC002): on a best-effort channel each
   * message's own (a call's audio and video frames on one media channel); on a reliable channel the channel's from this
   * message on (SetTrafficClass), so its frames keep their order.
   */
  pp::CodedRoe<void, ChannelSendErr> Send(std::vector<uint8_t> body, TrafficClass cls);
  pp::CodedRoe<void, ChannelSendErr> Send(std::span<const uint8_t> body, TrafficClass cls);
  /**
   * The same, for a message relayed for another (TrafficOrigin::Forwarded, v9.1): it keeps its class, goes after this
   * side's own of its tier, and within the uplink's forwarding share (PeerLinkConfig::forwarded_share).
   */
  pp::CodedRoe<void, ChannelSendErr> Send(std::vector<uint8_t> body, TrafficClass cls, TrafficOrigin origin);
  pp::CodedRoe<void, ChannelSendErr> Send(std::span<const uint8_t> body, TrafficClass cls, TrafficOrigin origin);
  /** The same in the channel's own class (a hop's bridge forwards each leg in that leg's class, v9.2). */
  pp::CodedRoe<void, ChannelSendErr> Send(std::vector<uint8_t> body, TrafficOrigin origin);

  /**
   * Once a session is closed — Close, CloseQuiet, Reset, the peer's CLOSE / RESET, a read
   * timeout, the link dropping, a failed write — it drops its frame handler and closed callback
   * (after delivering the closed notice) and forgets its mux. Handlers commonly
   * capture the session itself; held past close, every such session stayed alive for the
   * process's lifetime. The mux may be gone by the time the session is destroyed.
   */
  void Close();
  /** Close the mux channel without invoking `on_closed` (provisional / abandoned roles). */
  void CloseQuiet();
  void Reset(uint32_t code = kChannelResetCodeDefault);

  /**
   * Drop the bound callbacks + mux handlers (parent unbind — [A027]).
   * Safe during an on_frame_ callback when Bind holds a dispatch pin.
   * Prefer after CloseQuiet from the owning L4 slot helper.
   */
  void ReleaseHandlers();

  uint32_t ChannelId() const { return channel_id_; }
  bool IsClosed() const { return closed_; }

private:
  friend struct ChannelSessionAccess;

  void Bind(ChannelMux& mux, uint32_t channel_id, ChannelPolicy policy, FrameHandler on_frame,
            ClosedCallback on_closed = {});
  /**
   * Detach from a mux that is already gone or about to be destroyed (PeerLink drop).
   * Does not call into mux_ — only clears local state ([A027] / dangling mux safety).
   */
  void OrphanFromMux();
  ChannelMux* Mux() { return LiveMux(); }
  /** LiveMux for a read: null once detached or destroyed, mux_ left as it is. */
  const ChannelMux* Mux() const { return mux_ && !mux_life_.expired() ? mux_ : nullptr; }
  /** mux_ while it is attached; null (and mux_ dropped) once it was detached or destroyed (ChannelMux::Lifetime). */
  ChannelMux* LiveMux();

  /** The payloads sent from inside a write, after it. */
  void SendReentrant();
  pp::CodedRoe<void, ChannelSendErr> SendOwned(std::vector<uint8_t> body, std::optional<TrafficClass> cls,
                                               TrafficOrigin origin = TrafficOrigin::Own);
  pp::CodedRoe<void, ChannelSendErr> SendSpan(std::span<const uint8_t> body, std::optional<TrafficClass> cls,
                                              TrafficOrigin origin = TrafficOrigin::Own);
  void FailOutbound(const Error& error);
  /** The mux's terminal notice for this channel: a CLOSE / RESET, a link drop, or the mux's end. */
  void OnMuxTerminal(const char* reason);
  void NotifyRemoteTerminal(const char* reason);
  /**
   * The session has just closed: drop both handlers, then deliver `reason` to the closed callback
   * (none when null). Must be the caller's last use of `this` — releasing a handler can release
   * the last owner of the session.
   */
  void FinishClosed(const char* reason);
  void InstallMuxHandlers();

  ChannelMux* mux_ = nullptr;
  std::weak_ptr<const void> mux_life_;
  uint32_t channel_id_ = 0;
  ChannelPolicy policy_;
  /** Shared, so a frame pins it with a reference count (A027) rather than a copy of the callable and its captures. */
  std::shared_ptr<const FrameHandler> on_frame_;
  ClosedCallback on_closed_;
  struct Reentrant {
    std::vector<uint8_t> body;
    std::optional<TrafficClass> cls;
    TrafficOrigin origin = TrafficOrigin::Own;
  };
  std::deque<Reentrant> reentrant_;
  bool write_inflight_ = false;
  bool closed_ = false;
};

} // namespace pp::amp
