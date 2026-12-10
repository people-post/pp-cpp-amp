// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md): not installed, and not on a consumer's
// include path (v8). A host uses AmpStack and AmpRuntime instead.
#pragma once

#include "amp/L3/Types.h"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace pp::amp {

struct ChannelHeader {
  ChannelFrameType frame_type = ChannelFrameType::Data;
  uint32_t channel_id = 0;
  uint32_t channel_seq = 0;
};

struct ChannelOpenBody {
  std::string protocol_id;
  ChannelClass channel_class = ChannelClass::Control;
  uint16_t flags = 0;
  /** Receiver reassembly budget; 0 means use ChannelPolicy default on the peer. */
  uint32_t max_message_bytes = 0;
};

struct ChannelFragBody {
  uint64_t msg_id = 0;
  uint16_t frag_index = 0;
  uint16_t frag_count = 0;
  uint32_t total_len = 0;
  std::vector<uint8_t> chunk;
};

struct ChannelFrame {
  ChannelHeader header;
  std::vector<uint8_t> payload;
  ChannelOpenBody open;
  uint8_t open_ack_result = 0;
  uint32_t reset_code = 0;
  ChannelFragBody frag;
};

class ChannelWire {
public:
  static Roe<std::vector<uint8_t>> Encode(const ChannelFrame& frame);
  /** Encode a DATA frame from a payload span: one copy, into the wire (no ChannelFrame::payload in between). */
  static std::vector<uint8_t> EncodeData(const ChannelHeader& header, std::span<const uint8_t> payload);
  /** Encode a FRAG frame from a payload span (avoids copying into ChannelFragBody::chunk). */
  static Roe<std::vector<uint8_t>> EncodeFrag(const ChannelHeader& header, uint64_t msg_id, uint16_t frag_index,
                                              uint16_t frag_count, uint32_t total_len, std::span<const uint8_t> chunk);
  /**
   * Decode one frame. Readers tolerate what a later release adds (STACK.md § Release compatibility):
   * - OPEN, OpenAck, CLOSE and RESET ignore bytes past the fields they know (new fields append).
   * - A frame type this release does not know decodes as its header, its body in `payload`
   *   (IsKnownFrameType false): the mux answers it with a RESET (ChannelMux::kResetCodeUnknownFrameType).
   * Truncated known fields are still refused.
   */
  static Roe<ChannelFrame> Decode(std::span<const uint8_t> wire);
  /** Whether this release knows `type` (Open … Frag). */
  static bool IsKnownFrameType(ChannelFrameType type);

  static Roe<std::vector<uint8_t>> EncodeLenUtf8Le(std::string_view text);
  static Roe<std::string> DecodeLenUtf8Le(std::span<const uint8_t> wire, size_t& consumed);
};

} // namespace pp::amp
