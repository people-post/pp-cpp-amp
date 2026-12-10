#pragma once

#include "amp/L3/ChannelSession.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>

namespace pp::amp {

/**
 * Bidirectional DATA splice between two ChannelSessions (AMP StreamBridge).
 * Io-thread affine. Replaces frame handlers on both sessions.
 */
class ChannelBridge {
public:
  using CancelCheck = std::function<bool()>;
  using ClosedCallback = std::function<void()>;

  ChannelBridge() = default;
  ChannelBridge(const ChannelBridge&) = delete;
  ChannelBridge& operator=(const ChannelBridge&) = delete;

  /**
   * Arm forwarders on already-bound sessions. Either side close / cancel stops both.
   * `on_closed` runs at most once. Each side's bytes go out in the class of the session they go on; `origin` Forwarded
   * (a hop splicing for two others, v9.2) sends them after this node's own of that class's tier, within the uplink's
   * forwarding share.
   */
  void Attach(std::shared_ptr<ChannelSession> left, std::shared_ptr<ChannelSession> right,
              CancelCheck is_cancelled = {}, ClosedCallback on_closed = {}, TrafficOrigin origin = TrafficOrigin::Own);

  void Stop();

  /** DATA bytes forwarded so far, both directions. Any thread. */
  uint64_t ForwardedBytes() const { return forwarded_bytes_->load(std::memory_order_relaxed); }

private:
  void ArmOneWay(std::shared_ptr<ChannelSession> from, std::shared_ptr<ChannelSession> to);

  std::shared_ptr<ChannelSession> left_;
  std::shared_ptr<ChannelSession> right_;
  CancelCheck user_cancel_;
  std::shared_ptr<std::atomic<bool>> cancelled_;
  ClosedCallback on_closed_;
  std::shared_ptr<std::atomic<bool>> closed_fired_;
  TrafficOrigin origin_ = TrafficOrigin::Own;
  std::shared_ptr<std::atomic<uint64_t>> forwarded_bytes_ = std::make_shared<std::atomic<uint64_t>>(0);
};

} // namespace pp::amp
