// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md): it leaves the public include at the next
// major (v8). A host uses AmpStack and AmpRuntime instead.
#pragma once

#include "amp/L1/PacketProtection.h"
#include "amp/L1/Types.h"
#include "amp/L3/AmpChannelLimits.h"
#include "amp/L3/Capability.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelWire.h"
#include "amp/L3/MessageReassembly.h"
#include "amp/L3/Types.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace pp::amp {

/** Channel-mux policy a deployment may tune (see docs/TUNING.md). */
struct MuxTuning {
  size_t max_concurrent_channels = AmpChannelLimits::kMaxConcurrentChannels;
  /** Reliable bytes waiting for transport window space; SendData beyond it fails. */
  size_t max_queued_bytes = 32 * 1024 * 1024;
  /** A fragmented message not completed this long after its first fragment is dropped. */
  int64_t frag_assembly_timeout_ms = kDefaultFragAssemblyTimeoutMs;
};

/**
 * Channel opens one peer may send (A-ADV-05, docs/HOST_API.md "Budgets"). Zero is no limit: off unless a host sets
 * one (pp-cpp-mesh's role presets do; on at v8). Each open past the budget is refused as kOpenAckTooManyChannels,
 * which every release reads as a refusal (no wire change).
 */
struct OpenBudget {
  /** Opens a peer may send per window, refused or not. 0: no limit. */
  uint32_t per_window = 0;
  int64_t window_ms = 1000;
};

/**
 * Multiplexes L3 channels over one AMP Session. Io-thread affine. Frames go to and come from its transport in the
 * clear: the link seals and opens them (with the session's keys, the packet number as nonce — A029 H1).
 */
class ChannelMux {
public:
  /** One encoded frame (ChannelWire), to be sealed and sent by the link. */
  using TransportSend = std::function<Roe<void>(adp::QosClass qos, std::vector<uint8_t> frame)>;
  /** Remaining ADP reliable slots (SIZE_MAX = unlimited / BestEffort-only transport). */
  using TransportCredits = std::function<size_t()>;
  using DataHandler = std::function<void(uint32_t channel_id, std::vector<uint8_t> payload)>;
  using TerminalHandler = std::function<void(uint32_t channel_id, const char* reason)>;
  using InboundOpenHandler = std::function<void(uint32_t channel_id, const std::string& protocol_id)>;

  /** `initiator`: the end that dialed (odd channel ids; the responder's are even). */
  explicit ChannelMux(bool initiator);
  /** Tells each channel still holding a terminal handler kMuxDestroyedReason (see there). */
  ~ChannelMux();
  ChannelMux(const ChannelMux&) = delete;
  ChannelMux& operator=(const ChannelMux&) = delete;

  void SetTransport(TransportSend send);
  void SetTransportCredits(TransportCredits credits);
  void SetClock(std::function<int64_t()> now_ms);
  void SetTuning(const MuxTuning& tuning) { tuning_ = tuning; }
  /** Limit the peer's opens (A-ADV-05); `on_over_budget` is told of each open refused for it. */
  void SetOpenBudget(const OpenBudget& budget, std::function<void()> on_over_budget = {});
  /** Opens refused by the open budget so far. */
  uint64_t OpensOverBudget() const { return opens_over_budget_; }

  /**
   * The largest encoded frame its transport carries in one packet (the link's budget, A029 H1): a payload that fits
   * with a frame header goes as one DATA frame, a larger one as FRAG chunks that fill the budget. A budget below
   * kMinFrameBytes is refused and the old one kept.
   */
  Roe<void> SetMaxFrameBytes(size_t bytes);
  size_t MaxFrameBytes() const { return max_frame_bytes_; }
  /** A direct ADP link's budget: one sealed packet's payload. */
  static constexpr size_t kDirectMaxFrameBytes = adp::kMaxSealedPayload;
  /**
   * The smallest budget a link may set: a fragment then carries 39 B. Below it the frame header and fragment fields
   * outweigh what a fragment carries, and below 26 B a fragment carries nothing.
   */
  static constexpr size_t kMinFrameBytes = 64;
  /** The most fragments one message may take (a FRAG frame counts them in 16 bits). */
  static constexpr size_t kMaxFragmentsPerMessage = 0xFFFF;

  /** Allocate id and send OPEN (local initiator). Pass fixed_id for reserved channels (e.g. 0). */
  Roe<uint32_t> OpenOutbound(const std::string& protocol_id, ChannelPolicy policy,
                             std::optional<uint32_t> fixed_id = std::nullopt);

  /** Register handler for inbound DATA on a channel. */
  void SetDataHandler(uint32_t channel_id, DataHandler handler);

  /**
   * Update local channel policy (e.g. ChannelSession::Bind after inbound OPEN).
   * Recreates MessageReassembly from policy.max_message_bytes (drops in-flight partials).
   */
  Roe<void> ApplyChannelPolicy(uint32_t channel_id, ChannelPolicy policy);

  /** Invoked on inbound CLOSE/RESET for a channel. */
  void SetTerminalHandler(uint32_t channel_id, TerminalHandler handler);

  /** Invoked after inbound OPEN + OpenAck for registered protocol_id (L4 entry). */
  void SetProtocolHandler(const std::string& protocol_id, InboundOpenHandler handler);
  void ClearProtocolHandlers();

  /** Terminal reason when the link (and this mux) is being destroyed. */
  static constexpr const char* kLinkDroppedReason = "link-dropped";
  /**
   * Terminal reason, from the mux's destructor, for channels a link drop did not detach: the mux
   * dies with its owner (a PeerLinkManager torn down with links up). A session forgets the mux and
   * ends quietly — no closed callback, as its owner is mid-destruction. Without it a served session
   * whose own handlers own it was never told and leaked, and one that outlived the mux kept a
   * dangling pointer to it.
   */
  static constexpr const char* kMuxDestroyedReason = "mux-destroyed";
  /** Terminal reason when a channel's ChannelPolicy::read_timeout expired (the mux reset it). */
  static constexpr const char* kReadTimeoutReason = "read-timeout";
  /**
   * Terminal reason when an inbound message could not be reassembled — larger than the channel's
   * max_message_bytes, malformed fragments, too many partial messages — and the mux reset the
   * channel: the sender learns at the first fragment instead of sending the rest to be dropped.
   */
  static constexpr const char* kBadMessageReason = "bad-message";
  /**
   * The mux is about to be destroyed with its link: close every channel record and hand back each
   * channel's terminal notice (reason kLinkDroppedReason) for the caller to run **after** the mux is
   * gone — an opening channel's too, and a terminal handler set for a channel not recorded yet (a
   * session bound before its OPEN). Sessions bound to it forget the mux in that notice and report the
   * channel closed, once — without this they kept a dangling mux pointer (use-after-free on the next
   * write or on destruction).
   */
  std::vector<std::function<void()>> DetachAllChannels();

  /**
   * RESET codes. kResetCodeDefault is what every reset sent so far carries (ChannelSession::Reset, a read timeout, a
   * bad message). Amp's own codes are from 0x1'0000 up; the others are free for products.
   */
  static constexpr uint32_t kResetCodeDefault = 1;
  /** RESET code: the channel carried a frame type this release does not know (ChannelWire::IsKnownFrameType). */
  static constexpr uint32_t kResetCodeUnknownFrameType = 0x0001'0001;
  /**
   * Terminal reason of the peer's RESET with kResetCodeDefault — the same as before the code reached the reason, so a
   * product matching "peer_reset" sees no change from any v6.0.0 peer. Other codes read
   * "peer_reset: unknown-frame-type" or "peer_reset: code N" (PeerResetReason); match with PeerResetCode.
   */
  static constexpr const char* kPeerResetReason = "peer_reset";
  /** The terminal reason a peer's RESET with `code` gives (a string that lives as long as the process). */
  static const char* PeerResetReason(uint32_t code);
  /** The RESET code a terminal reason names: nullopt when it is not a peer's reset (or names a code past the 64th). */
  static std::optional<uint32_t> PeerResetCode(const char* reason);
  /**
   * Terminal reason, on this side, for a channel the mux reset because the peer sent a frame type this release does
   * not know (its peer reads PeerResetReason(kResetCodeUnknownFrameType)).
   */
  static constexpr const char* kUnknownFrameTypeReason = "unknown-frame-type";

  /** OpenAck result: the responder has no handler for the channel's protocol. */
  static constexpr uint8_t kOpenAckNoHandler = 1;
  /**
   * The terminal reason an opener's channel gets for kOpenAckNoHandler: the peer does not serve the protocol, as
   * opposed to a refusal it may lift or an open that ran out of time.
   */
  static constexpr const char* kOpenRejectedNoHandler = "open rejected: no handler";
  /** OpenAck result: too many concurrent channels already open on this mux. */
  static constexpr uint8_t kOpenAckTooManyChannels = 2;
  /** OpenAck result: channel id parity does not match the opener's role (dual-open glare guard). */
  static constexpr uint8_t kOpenAckBadIdParity = 3;
  /**
   * When true, an inbound OPEN is refused (OpenAck kOpenAckNoHandler, no channel record) unless a
   * protocol handler is registered for its protocol, a data handler was bound to its id before it
   * arrived, or it is the capability channel. Without this, the opener saw an open channel whose
   * requests were silently dropped and waited out its own timeout. Off by default;
   * PeerLinkManager::SetRefuseUnhandledOpens applies it to every link's mux.
   */
  void SetRefuseUnhandledOpens(bool refuse) { refuse_unhandled_opens_ = refuse; }

  Roe<void> SendData(uint32_t channel_id, std::vector<uint8_t> payload);
  /** The same from the caller's bytes: a payload that fits one frame is encoded straight from them (one copy). */
  Roe<void> SendData(uint32_t channel_id, std::span<const uint8_t> payload);
  Roe<void> ResetChannel(uint32_t channel_id, uint32_t code = kResetCodeDefault);
  Roe<void> CloseChannel(uint32_t channel_id, std::string reason = {});

  /** One inbound frame the link opened (ChannelWire bytes). */
  Roe<void> OnFrameInbound(std::span<const uint8_t> frame);

  ChannelState State(uint32_t channel_id) const;
  /** Whether the peer refused our open of `channel_id` for want of a handler (one of the last kRefusalsKept). */
  bool WasRefusedNoHandler(uint32_t channel_id) const;
  static constexpr size_t kRefusalsKept = 64;
  /** Add this mux's Open channels to `by_protocol` (protocol id → count). */
  void CountOpenChannels(std::unordered_map<std::string, size_t>& by_protocol) const;
  /**
   * Whether any channel but the capability channel is open (the link is in use). The capability
   * channel is told by its number, not its protocol id: a peer on another release may name it
   * differently.
   */
  bool HasOpenChannelsBesidesCapability() const;
  ChannelClass Class(uint32_t channel_id) const;
  /** The highest ChannelPolicy::keepalive among channels open or opening on this mux. */
  KeepaliveTier ChannelsKeepaliveTier() const;
  adp::QosClass LastSendQos() const { return last_send_qos_; }

  static Roe<void> SendCapabilityOffer(ChannelMux& mux, const CapabilityPayload& offer);
  /** The same with the offer already encoded (opens channel 0 when it is not yet). */
  static Roe<void> SendCapabilityOfferBytes(ChannelMux& mux, std::vector<uint8_t> encoded);

  /** Test hook — send an encoded frame on the mux transport as if `channel_id` sent it. */
  Roe<void> InjectFrameForTest(uint32_t channel_id, std::vector<uint8_t> frame);

  /**
   * Sweep expired FRAG partial-assembly state on every channel, reset channels
   * whose read_timeout expired, and send reliable frames waiting for transport
   * window space (drive periodically).
   */
  void Tick(int64_t now_ms);
  /**
   * The earliest Amp-clock ms Tick has something to do: a FRAG partial's or a read_timeout's expiry, a read clock
   * to start (now), reliable frames waiting (now: Tick flushes them as window frees). nullopt: nothing waits on time.
   */
  std::optional<int64_t> NextTickDueMs(int64_t now_ms) const;

  /** Reliable frames waiting for transport window space (all channels). */
  size_t QueuedFrameCount() const;

  /** Default cap on bytes waiting for window space (MuxTuning::max_queued_bytes). */
  static constexpr size_t kMaxQueuedBytes = 32 * 1024 * 1024;

  /** The transport has window again (an ack): send what waited for it. */
  void OnTransportCredit() { FlushQueued(); }

private:
  struct ChannelRecord {
    uint32_t id = 0;
    std::string protocol_id;
    ChannelPolicy policy;
    ChannelState state = ChannelState::Closed;
    uint32_t tx_seq = 1;
    uint32_t rx_seq = 1;
    /**
     * Shared, so a frame pins it with a reference count rather than a copy (a std::function's copy allocated and
     * copied its captures on every frame: a busy relay's largest libc cost).
     */
    std::shared_ptr<const DataHandler> on_data;
    TerminalHandler on_terminal;
    MessageReassembly reassembly;
    /** Tick time the read_timeout clock last (re)started; -1 = restart on the next Tick. */
    int64_t read_clock_ms = -1;
  };

  ChannelRecord* ChannelById(uint32_t channel_id);
  const ChannelRecord* ChannelById(uint32_t channel_id) const;
  /** A reliable frame encoded but not yet sealed/sent (waiting for window space). */
  struct QueuedFrame {
    std::vector<uint8_t> wire;
  };

  void AdvanceTxSeq(uint32_t channel_id);
  Roe<void> SendFrame(const ChannelFrame& frame, ChannelRecord& channel);
  /**
   * Send an encoded frame (the link seals it), or queue it: a reliable frame waits while
   * the transport window is full or its channel already has frames waiting, so
   * each channel's frames (and its CLOSE) stay in order.
   */
  Roe<void> SendWire(uint32_t channel_id, adp::QosClass qos, std::vector<uint8_t> wire);
  Roe<void> Transport(adp::QosClass qos, const std::vector<uint8_t>& wire);
  bool HasReliableCredit() const;
  /** Send queued frames round-robin across channels while window space lasts. */
  void FlushQueued();
  void DropQueued(uint32_t channel_id);
  Roe<void> DispatchFrame(ChannelFrame frame);
  /** A frame type this release does not know: RESET its channel (code kResetCodeUnknownFrameType); channel 0's is dropped. */
  Roe<void> AnswerUnknownFrame(const ChannelFrame& frame);
  Roe<void> DeliverPayload(ChannelRecord& channel, std::vector<uint8_t> payload);
  Roe<void> HandleOpen(ChannelFrame frame);
  /** Count one of the peer's opens against the open budget; false: over it. */
  bool TakeOpenBudget();
  Roe<void> RefuseOpen(const ChannelFrame& frame, uint8_t result);
  Roe<void> HandleOpenAck(ChannelFrame frame);
  void NotifyTerminal(ChannelRecord& channel, const char* reason);
  /** Tick: reset channels with nothing inbound for their policy's read_timeout. */
  void ExpireIdleReaders(int64_t now_ms);

  TransportSend transport_;
  size_t max_frame_bytes_ = kDirectMaxFrameBytes;
  TransportCredits transport_credits_;
  std::unordered_map<uint32_t, std::deque<QueuedFrame>> send_queues_;
  /** Channels with queued frames, in round-robin order. */
  std::deque<uint32_t> send_order_;
  size_t queued_bytes_ = 0;
  MuxTuning tuning_{};
  OpenBudget open_budget_{};
  std::function<void()> on_open_over_budget_;
  /** The peer's opens in this window (open_window_ms_ on): the open budget's count. */
  uint32_t opens_in_window_ = 0;
  int64_t open_window_ms_ = 0;
  uint64_t opens_over_budget_ = 0;
  /** Our opens the peer refused for want of a handler, newest last (WasRefusedNoHandler; at most kRefusalsKept). */
  std::deque<uint32_t> refused_no_handler_;
  std::function<int64_t()> now_ms_;
  std::unordered_map<uint32_t, ChannelRecord> channels_;
  std::unordered_map<uint32_t, DataHandler> pending_handlers_;
  std::unordered_map<uint32_t, TerminalHandler> pending_terminal_handlers_;
  std::unordered_map<uint32_t, std::vector<uint8_t>> pending_open_data_;
  std::unordered_map<std::string, InboundOpenHandler> protocol_handlers_;
  // Dual-open: initiator uses odd ids, responder even (see ChannelMux ctor).
  uint32_t next_dynamic_id_ = 1;
  adp::QosClass last_send_qos_ = adp::QosClass::Reliable;
  uint64_t next_frag_msg_id_ = 1;
  bool refuse_unhandled_opens_ = false;

  void FlushPendingOpenData(uint32_t channel_id);
};

} // namespace pp::amp
