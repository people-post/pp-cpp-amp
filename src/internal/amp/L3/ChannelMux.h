// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md): not installed, and not on a consumer's
// include path (v8). A host uses AmpStack and AmpRuntime instead.
#pragma once

#include "amp/L1/PacketProtection.h"
#include "amp/L1/Types.h"
#include "amp/L3/AmpChannelLimits.h"
#include "amp/L3/Capability.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelWire.h"
#include "amp/L3/MessageReassembly.h"
#include "amp/L3/SendScheduler.h"
#include "amp/L3/TrafficCounters.h"
#include "amp/L3/UplinkPacer.h"
#include "amp/L3/Types.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace pp::amp {

// MuxTuning and OpenBudget are in the supported L3/Types.h (v7.8); this header keeps naming them through its include.

/**
 * Multiplexes L3 channels over one AMP Session. Io-thread affine. Frames go to and come from its transport in the
 * clear: the link seals and opens them (with the session's keys, the packet number as nonce — A029 H1).
 */
class ChannelMux final : public PacedSender {
public:
  /** One encoded frame (ChannelWire), to be sealed and sent by the link. */
  using TransportSend = std::function<Roe<void>(adp::QosClass qos, std::vector<uint8_t> frame)>;
  /**
   * Remaining reliable slots for a tier's frames (SIZE_MAX = unlimited / BestEffort-only transport): the same for every
   * tier on a link with one window; a nested link with a lane per tier has one each.
   */
  using TransportCredits = std::function<size_t(TrafficTier tier)>;
  using DataHandler = std::function<void(uint32_t channel_id, std::vector<uint8_t> payload)>;
  using TerminalHandler = std::function<void(uint32_t channel_id, const char* reason)>;
  using InboundOpenHandler = std::function<void(uint32_t channel_id, const std::string& protocol_id)>;

  /** `initiator`: the end that dialed (odd channel ids; the responder's are even). */
  explicit ChannelMux(bool initiator);
  /** Tells each channel still holding a terminal handler kMuxDestroyedReason (see there). */
  ~ChannelMux() override;
  ChannelMux(const ChannelMux&) = delete;
  ChannelMux& operator=(const ChannelMux&) = delete;

  void SetTransport(TransportSend send);
  void SetTransportCredits(TransportCredits credits);
  void SetClock(std::function<int64_t()> now_ms);
  void SetTuning(const MuxTuning& tuning) { tuning_ = tuning; }
  /** Count sends into `counters` (a runtime's, shared by its links); by default the mux keeps its own. */
  void SetTrafficCounters(std::shared_ptr<TrafficCounters> counters);
  /**
   * Share the device's uplink (a runtime's, pp-specs traffic-classes phase 2): past its rate, frames — best effort ones
   * too — wait here and go as it allows, the most urgent across links first; a best-effort frame past its class's
   * deadline is dropped before it is sent. Null (the default) or a pacer without a rate: no limit. It outlives the mux.
   */
  void SetUplink(UplinkPacer* uplink);
  const TrafficCounters& Counters() const { return *counters_; }
  /**
   * Change how urgent a channel's sends are while it lasts (TC002): its waiting frames move with it, in order. Fails
   * for an unknown channel.
   */
  Roe<void> SetTrafficClass(uint32_t channel_id, TrafficClass cls);
  /**
   * Change the keepalive tier a channel holds its link at while it lasts (ChannelPolicy::keepalive), and nothing else
   * of its policy. Fails for an unknown channel.
   */
  Roe<void> SetKeepaliveTier(uint32_t channel_id, KeepaliveTier tier);
  /** The traffic class `channel_id`'s sends get (Messages for an unknown channel). */
  TrafficClass TrafficClassOf(uint32_t channel_id) const;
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
   * Expires when the mux is detached (DetachAllChannels) or destroyed. A session bound to it checks this before each
   * call into it: a link drop's notices run one by one after the mux is gone, and a closed callback run by one notice
   * (a bridge closing its other side, a service closing its other lane) reaches sessions whose own notice is still to
   * come.
   */
  std::weak_ptr<const void> Lifetime() const { return lifetime_; }

  /**
   * RESET codes beside kChannelResetCodeDefault (L3/Types.h: what every reset sent so far carries — ChannelSession::Reset,
   * a read timeout, a bad message). Amp's own codes are from 0x1'0000 up; the others are free for products.
   *
   * RESET code: the channel carried a frame type this release does not know (ChannelWire::IsKnownFrameType). */
  static constexpr uint32_t kResetCodeUnknownFrameType = 0x0001'0001;
  /**
   * Terminal reason of the peer's RESET with kChannelResetCodeDefault — the same as before the code reached the reason, so a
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

  /**
   * `cls`: this message's traffic class (TC002), for a best-effort channel whose messages differ (a call's audio and
   * video on one media channel); on a reliable channel it becomes the channel's from this message on
   * (SetTrafficClass), so its frames keep their order. nullopt: the channel's class.
   */
  /** `origin`: Forwarded when relayed for another (TrafficOrigin; v9.1): its class kept, within the forwarding share. */
  Roe<void> SendData(uint32_t channel_id, std::vector<uint8_t> payload, std::optional<TrafficClass> cls = std::nullopt,
                     TrafficOrigin origin = TrafficOrigin::Own);
  /** The same from the caller's bytes: a payload that fits one frame is encoded straight from them (one copy). */
  Roe<void> SendData(uint32_t channel_id, std::span<const uint8_t> payload,
                     std::optional<TrafficClass> cls = std::nullopt, TrafficOrigin origin = TrafficOrigin::Own);
  Roe<void> ResetChannel(uint32_t channel_id, uint32_t code = kChannelResetCodeDefault);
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
  /**
   * Every channel besides the capability channel that is not closed is yielding work (ChannelPolicy::yielding): true
   * with none. A channel the far side opened counts as not yielding until it is bound with a yielding policy.
   */
  bool CarriesOnlyYieldingWork() const;
  ChannelClass Class(uint32_t channel_id) const;
  /** The highest ChannelPolicy::keepalive among channels open or opening on this mux. */
  KeepaliveTier ChannelsKeepaliveTier() const;
  adp::QosClass LastSendQos() const { return last_send_qos_; }
  /** The class of the frame being handed to the transport (read by it while it sends: a nested link's carrier by tier). */
  TrafficClass LastSendClass() const { return last_send_cls_; }

  static Roe<void> SendCapabilityOffer(ChannelMux& mux, const CapabilityPayload& offer);
  /** The same with the offer already encoded (opens channel 0 when it is not yet). */
  static Roe<void> SendCapabilityOfferBytes(ChannelMux& mux, std::vector<uint8_t> encoded);

  /** Test hook — send an encoded frame on the mux transport as if `channel_id` sent it. */
  Roe<void> InjectFrameForTest(uint32_t channel_id, std::vector<uint8_t> frame);
  /**
   * Tests: off, this mux sends no OPEN or OpenAck again, opens none of its channels on the peer's frame, takes a
   * repeat of an OPEN whose channel ended here as a new open, and lets an OpenAck open a channel in any state, as an
   * end before v10.5 (StartControlResend, AcceptFrame, HandleOpen, HandleOpenAck).
   */
  void SetControlResendForTest(bool on) { control_resend_ = on; }
  /** Tests: a frame `lose` returns true for is not sent; the send reports it went (a loss on the way). */
  void SetLoseForTest(std::function<bool(std::span<const uint8_t> wire)> lose) { lose_for_test_ = std::move(lose); }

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
  /** Lifetime()'s token: reset by DetachAllChannels and the destructor. */
  std::shared_ptr<const int> lifetime_ = std::make_shared<const int>(0);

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
    /** Opened here at an id of our own range (OpenOutbound without a fixed id): such an id is never used again. */
    bool dynamic = false;
  };

  ChannelRecord* ChannelById(uint32_t channel_id);
  const ChannelRecord* ChannelById(uint32_t channel_id) const;
  void AdvanceTxSeq(uint32_t channel_id);
  Roe<void> SendFrame(const ChannelFrame& frame, ChannelRecord& channel,
                      std::optional<TrafficClass> cls = std::nullopt);
  /**
   * Send an encoded frame (the link seals it), or queue it: a reliable frame waits while the transport window is full
   * or its channel already has frames waiting, so each channel's frames (and its CLOSE) stay in order.
   */
  Roe<void> SendWire(uint32_t channel_id, adp::QosClass qos, std::vector<uint8_t> wire,
                     std::optional<TrafficClass> cls = std::nullopt);
  /** A message's class for a send: a reliable channel takes it on (SetTrafficClass); nullopt for none. */
  std::optional<TrafficClass> MessageClass(uint32_t channel_id, std::optional<TrafficClass> cls);
  Roe<void> Transport(adp::QosClass qos, TrafficClass cls, const std::vector<uint8_t>& wire);
  int64_t NowMs() const { return now_ms_ ? now_ms_() : 0; }
  bool HasReliableCredit(TrafficTier tier) const;
  TierCredit ReliableCredit() const;
  /** Send queued frames while window space lasts, in the order the scheduler gives (tiers, deadlines, weights). */
  void FlushQueued();
  /** The scheduler holds what the device's policy holds now (the uplink's, shared by every mux on it). */
  void SyncPolicy();
  void DropQueued(uint32_t channel_id);
  Roe<void> DispatchFrame(ChannelFrame frame);
  /**
   * Ordering per channel (v9; pp-specs traffic-classes TC004): the link hands reliable frames up as they arrive, so a
   * channel's own (DATA, FRAG, CLOSE: its seq) are dispatched in its order and one that comes early is held; one for a
   * channel not open yet (its OPEN not read, its OPEN-ACK not back) is held until it opens. OPEN, OPEN-ACK and RESET go
   * at once (a RESET drops what is held).
   */
  Roe<void> AcceptFrame(ChannelFrame frame);
  Roe<void> HoldFrame(ChannelFrame frame);
  /** Dispatch what `channel_id` holds that is now in order. */
  void DrainHeld(uint32_t channel_id);
  void DropHeld(uint32_t channel_id);
  /** Tick: what is held for a channel that never opened goes after the reassembly timeout. */
  void ExpireHeld(int64_t now_ms);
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

  std::optional<SendScheduler::Head> PacedHead(int64_t now_ms, bool forwarded_ok) override;
  size_t PacedSend(int64_t now_ms, bool forwarded_ok, bool& forwarded) override;
  /** The origin of the message SendData is sending now (its frames' SendWire reads it); Own outside a SendData. */
  TrafficOrigin sending_origin_ = TrafficOrigin::Own;
  /** The scheduler's deadline drops into the counters. */
  void CountDrops();
  bool UplinkLimited() const { return uplink_ && uplink_->Limited(); }

  UplinkPacer* uplink_ = nullptr;
  TransportSend transport_;
  size_t max_frame_bytes_ = kDirectMaxFrameBytes;
  TransportCredits transport_credits_;
  /** Reliable frames waiting for window space (or a rate cap), by channel. */
  SendScheduler scheduler_;
  std::shared_ptr<TrafficCounters> counters_ = std::make_shared<TrafficCounters>();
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
  /** Frames held for their channel's order or its opening, by channel and seq; since when the first waits. */
  struct Held {
    std::map<uint32_t, ChannelFrame> by_seq;
    int64_t since_ms = 0;
  };
  std::unordered_map<uint32_t, Held> held_;
  size_t held_total_ = 0;
  /** A peer that makes us hold more is misbehaving (its window is 128 packets): the channel is reset. */
  static constexpr size_t kMaxHeldPerChannel = 1024;
  static constexpr size_t kMaxHeldTotal = 8192;
  /** Channels that ended here lately: a frame of theirs that comes late is dropped, not held. */
  std::deque<uint32_t> ended_recently_;
  static constexpr size_t kEndedKept = 256;
  void NoteEnded(uint32_t channel_id);
  bool EndedRecently(uint32_t channel_id) const;

  /**
   * A channel of a class that is not Reliable sends its OPEN, and answers with its OpenAck, as a lossy frame: each is
   * sent again while no word has come back (docs/contracts/AMP-CHANNEL.md § A lossy channel's open). The OPEN until the
   * channel opens or ends; the OpenAck until the opener sends anything on the channel, or it ends. 250 ms after the
   * first send, then twice the last wait, at most 5 times; at most 4 channels of a link at once (past that, once).
   */
  struct ControlResend {
    int64_t next_ms = 0;
    int64_t wait_ms = 0;
    int sent = 0;
  };
  static constexpr int64_t kControlResendFirstMs = 250;
  static constexpr int kControlResendsAtMost = 5;
  static constexpr size_t kControlResendChannelsAtMost = 4;
  bool control_resend_ = true;
  std::function<bool(std::span<const uint8_t>)> lose_for_test_;
  std::map<uint32_t, ControlResend> open_resends_;
  std::map<uint32_t, ControlResend> ack_resends_;
  /** Forget the resends whose channel ended, or opened (an OPEN's), or is not open here (an OpenAck's). */
  void PruneControlResends();
  /** Start a channel's resend when its class is lossy and fewer than kControlResendChannelsAtMost are running. */
  void StartControlResend(std::map<uint32_t, ControlResend>& resends, const ChannelRecord& channel);
  void TickControlResends(int64_t now_ms);
  Roe<void> SendOpen(ChannelRecord& channel);
  Roe<void> SendOpenAck(ChannelRecord& channel);
  std::unordered_map<std::string, InboundOpenHandler> protocol_handlers_;
  // Dual-open: initiator uses odd ids, responder even (see ChannelMux ctor).
  uint32_t next_dynamic_id_ = 1;
  adp::QosClass last_send_qos_ = adp::QosClass::Reliable;
  TrafficClass last_send_cls_ = TrafficClass::Messages;
  uint64_t next_frag_msg_id_ = 1;
  bool refuse_unhandled_opens_ = false;

  void FlushPendingOpenData(uint32_t channel_id);
};

} // namespace pp::amp
