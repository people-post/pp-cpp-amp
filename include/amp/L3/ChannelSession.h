#pragma once

#include "common/CodedFailure.h"

#include "amp/L3/ChannelMux.h"
#include "amp/L3/ChannelPolicy.h"

#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <span>
#include <vector>

namespace pp::amp {

/**
 * Single-channel L3 pipe (io-thread affine) — AMP counterpart to DuplexFrameSession.
 *
 * Ownership (repo OWNERSHIP.md; mesh A027): durable owner is the L4 parent slot;
 * prefer `std::shared_ptr` so Bind can pin across mux dispatch. Callbacks request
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

  void Bind(ChannelMux& mux, uint32_t channel_id, ChannelPolicy policy, FrameHandler on_frame,
            ClosedCallback on_closed = {});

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
   * Send an L4 payload: to the mux at once, which sends a best-effort frame to the link and holds a reliable one for
   * window space. Nothing waits here, but a payload sent from inside a write (its call chain), which goes right after
   * it. False once the session is closed; a write that fails closes it.
   */
  bool EnqueueOutbound(std::vector<uint8_t> body);
  /**
   * EnqueueOutbound with a coded result (ChannelSendErr): Closed when the session was closed already; TooLarge or Failed
   * when the write failed, which closes the session as EnqueueOutbound does. EnqueueOutbound's bool form leaves at v8.
   */
  pp::CodedRoe<void, ChannelSendErr> Send(std::vector<uint8_t> body);

  /**
   * Once a session is closed — Close, CloseQuiet, Reset, the peer's CLOSE / RESET, a read
   * timeout, the link dropping, a failed write — it drops its frame handler and closed callback
   * (after delivering the closed notice) and forgets its mux (`Mux()` is null). Handlers commonly
   * capture the session itself; held past close, every such session stayed alive for the
   * process's lifetime. The mux may be gone by the time the session is destroyed.
   */
  void Close();
  /** Close the mux channel without invoking `on_closed` (provisional / abandoned roles). */
  void CloseQuiet();
  void Reset(uint32_t code = kChannelResetCodeDefault);

  /**
   * Drop Bind callbacks + mux handlers (parent unbind — [A027]).
   * Safe during an on_frame_ callback when Bind holds a dispatch pin.
   * Prefer after CloseQuiet from the owning L4 slot helper.
   */
  void ReleaseHandlers();

  /**
   * Detach from a mux that is already gone or about to be destroyed (PeerLink drop).
   * Does not call into mux_ — only clears local state ([A027] / dangling mux safety).
   */
  void OrphanFromMux();

  uint32_t ChannelId() const { return channel_id_; }
  ChannelMux* Mux() { return mux_; }
  /**
   * EnqueueOutbound from the caller's bytes, encoded straight from them (a relay's fan-out: one frame to many
   * channels, no copy per channel); copied only when sent from inside a write.
   */
  bool EnqueueOutbound(std::span<const uint8_t> body);
  /**
   * Send from the caller's bytes with a coded result (v7.8): EnqueueOutbound(span)'s, as Send(vector) is
   * EnqueueOutbound(vector)'s — what a relay's fan-out moves to before the bool forms leave at v8.
   */
  pp::CodedRoe<void, ChannelSendErr> Send(std::span<const uint8_t> body);
  bool IsClosed() const { return closed_; }

private:
  /** The payloads sent from inside a write, after it. */
  void SendReentrant();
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
  uint32_t channel_id_ = 0;
  ChannelPolicy policy_;
  /** Shared, so a frame pins it with a reference count (A027) rather than a copy of the callable and its captures. */
  std::shared_ptr<const FrameHandler> on_frame_;
  ClosedCallback on_closed_;
  std::deque<std::vector<uint8_t>> reentrant_;
  bool write_inflight_ = false;
  bool closed_ = false;
};

} // namespace pp::amp
