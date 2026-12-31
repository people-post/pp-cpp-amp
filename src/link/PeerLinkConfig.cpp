#include "amp/link/Types.h"

#include <chrono>
#include <string>

namespace pp::amp {

Roe<void> ValidatePeerLinkConfig(const PeerLinkConfig& config) {
  // max_dial_keys > max_links + 2 x max_concurrent_dials, without a sum that can wrap.
  const size_t past_links = config.max_dial_keys > config.max_links ? config.max_dial_keys - config.max_links : 0;
  const bool dial_keys_fit = config.max_concurrent_dials < past_links / 2 + past_links % 2; // 2 x dials < past_links
  if (!dial_keys_fit) {
    return Error("amp config: max_dial_keys must be more than max_links + 2 x max_concurrent_dials");
  }
  // A deadline is the clock plus dial_timeout: at most an hour, so the sum never wraps.
  if (config.dial_timeout.count() <= 0 || config.dial_timeout > std::chrono::hours(1)) {
    return Error("amp config: dial_timeout must be more than 0 and at most 1 hour");
  }
  const auto& adp = config.adp;
  if (adp.reliable_window == 0) {
    return Error("amp config: adp.reliable_window must be > 0");
  }
  // A packet the peer may legitimately have in flight must never be "too far".
  if (adp.replay_window < adp.reliable_window) {
    return Error("amp config: adp.replay_window (" + std::to_string(adp.replay_window) +
                 ") must be >= adp.reliable_window (" + std::to_string(adp.reliable_window) + ")");
  }
  if (adp.rtx_interval_ms <= 0 || adp.max_rtx <= 0) {
    return Error("amp config: adp.rtx_interval_ms and adp.max_rtx must be > 0");
  }
  if (adp.skew_ms <= 0) {
    return Error("amp config: adp.skew_ms must be > 0");
  }
  // A live link must survive a couple of retransmit rounds of silence.
  if (adp.alive_timeout_ms < 2 * adp.rtx_interval_ms) {
    return Error("amp config: adp.alive_timeout_ms must be >= 2 x adp.rtx_interval_ms");
  }
  const auto& mux = config.mux;
  if (mux.max_concurrent_channels == 0) {
    return Error("amp config: mux.max_concurrent_channels must be > 0");
  }
  if (mux.max_queued_bytes < AmpChannelLimits::kMaxControlJsonFrameBytes) {
    return Error("amp config: mux.max_queued_bytes must hold at least one control message (" +
                 std::to_string(AmpChannelLimits::kMaxControlJsonFrameBytes) + " bytes)");
  }
  // A fragment may need the whole retransmit budget before it arrives.
  const auto& budgets = config.budgets;
  if (budgets.pre_session.per_source != 0 &&
      (budgets.pre_session.window_ms <= 0 || budgets.pre_session.max_sources == 0)) {
    return Error("amp config: budgets.pre_session needs window_ms > 0 and max_sources > 0");
  }
  if (budgets.opens.per_window != 0 && budgets.opens.window_ms <= 0) {
    return Error("amp config: budgets.opens.window_ms must be > 0");
  }
  if (budgets.min_rekey_interval.count() < 0) {
    return Error("amp config: budgets.min_rekey_interval must be >= 0");
  }
  if (mux.frag_assembly_timeout_ms < adp.rtx_interval_ms * adp.max_rtx) {
    return Error("amp config: mux.frag_assembly_timeout_ms must be >= adp.rtx_interval_ms x adp.max_rtx");
  }
  return {};
}

} // namespace pp::amp
