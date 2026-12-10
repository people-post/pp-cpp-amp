// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md): not installed, and not on a consumer's
// include path (v8). A host uses AmpStack and AmpRuntime instead.
#pragma once

#include "amp/L1/Types.h"

#include <array>
#include <span>
#include <vector>

namespace pp::adp {

/** A sealed packet's clear header, read before its body is opened. */
struct SealedHeader {
  PacketType type = PacketType::DataBestEffort;
  AssocId assoc{};
  uint32_t number = 0;
};

class WireCodec {
public:
  /** An HMAC packet (handshake / control) without its HMAC; a sealed type is refused. */
  static Roe<std::vector<uint8_t>> Encode(const WirePacket& pkt);
  /** An HMAC packet, HMAC included (not checked here); a sealed type is refused. */
  static Roe<WirePacket> Decode(std::span<const uint8_t> datagram);

  /** Bytes covered by HMAC (everything except the trailing tag). */
  static std::span<const uint8_t> MacInput(std::span<const uint8_t> datagram);

  /** The datagram's type, if its version is ours. */
  static Roe<PacketType> PeekType(std::span<const uint8_t> datagram);
  /** The association id (the same place in both layouts); all zero when the datagram is too short to hold one. */
  static AssocId PeekAssoc(std::span<const uint8_t> datagram);

  /** The version negotiation reply to `received` (a datagram of another version), listing `versions`. */
  static std::vector<uint8_t> EncodeVersionNegotiation(std::span<const uint8_t> received,
                                                       std::span<const uint8_t> versions);
  /** A version negotiation datagram: the echo of the datagram it answers and the versions its sender speaks. */
  struct VersionNegotiation {
    std::array<uint8_t, kVersionNegotiationEchoBytes> echo{};
    std::vector<uint8_t> versions;
  };
  static Roe<VersionNegotiation> DecodeVersionNegotiation(std::span<const uint8_t> datagram);

  /** A Close packet's payload: empty for Unspecified (as v6.0.0 sends), else the reason byte and its fields. */
  static std::vector<uint8_t> EncodeClosePayload(CloseReason reason, std::span<const uint8_t> versions = {});
  /**
   * Never fails: an empty payload is Unspecified, bytes past the known fields are ignored, and a truncated version
   * list keeps the versions present.
   */
  static ClosePayload DecodeClosePayload(std::span<const uint8_t> payload);

  /** A sealed packet's clear header (kSealedHeaderBytes): the AEAD's associated data. */
  static std::array<uint8_t, kSealedHeaderBytes> EncodeSealedHeader(const SealedHeader& header);
  /** The clear header of a sealed datagram; its body (ciphertext + tag) follows kSealedHeaderBytes in. */
  static Roe<SealedHeader> DecodeSealedHeader(std::span<const uint8_t> datagram);
};

} // namespace pp::adp
