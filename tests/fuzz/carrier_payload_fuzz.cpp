// Fuzz target (pp-specs cpp-source-layout CS027): a link's payloads before the session opens them — what a stranger
// sends in an ADP packet's payload, or through a circuit relay as a carrier frame (AmpAdpCarrier: the same format
// both ways). Read by its kind byte as PeerLink reads it: an MSH message whole or in pieces, and the MSH message
// inside (MshMessages: hello, payload, finished), a sealed packet's clear header, a lane's data or ack, a tier's join.
// What decodes encodes again and decodes to the same value.

#include "amp/L2/MshMessages.h"
#include "amp/link/AmpAdpCarrier.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <tuple>
#include <vector>

namespace {

using pp::amp::AmpAdpCarrier;
using pp::amp::AmpAdpPayloadKind;
using pp::amp::MshMessages;
using pp::amp::MshMessageType;

void Check(bool ok) {
  if (!ok) {
    std::abort();
  }
}

/** An MSH message body of `type`, as the handshake decodes it. */
void MshBody(MshMessageType type, std::span<const uint8_t> body) {
  switch (type) {
    case MshMessageType::ClientHello:
    case MshMessageType::ServerHello:
      if (auto hello = MshMessages::DecodeHello(type, body)) {
        auto encoded = MshMessages::EncodeHello(type, *hello);
        Check(encoded.isOk());
        auto again = MshMessages::DecodeHello(type, *encoded);
        Check(again.isOk() && again->version == hello->version && again->kem_public_key == hello->kem_public_key &&
              again->nonce == hello->nonce);
      }
      break;
    case MshMessageType::ClientPayload:
    case MshMessageType::ServerPayload:
      if (auto payload = MshMessages::DecodePayload(type, body)) {
        auto encoded = MshMessages::EncodePayload(type, *payload);
        Check(encoded.isOk());
        auto again = MshMessages::DecodePayload(type, *encoded);
        Check(again.isOk() && again->kem_ciphertext == payload->kem_ciphertext &&
              again->identity_public_key == payload->identity_public_key &&
              again->static_kem_public_key == payload->static_kem_public_key &&
              again->identity_signature == payload->identity_signature);
      }
      break;
    case MshMessageType::Finished:
      if (auto finished = MshMessages::DecodeFinished(body)) {
        auto encoded = MshMessages::EncodeFinished(*finished);
        Check(encoded.isOk());
        auto again = MshMessages::DecodeFinished(*encoded);
        Check(again.isOk() && again->mac == finished->mac);
      }
      break;
  }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  const std::span<const uint8_t> payload(data, size);
  const auto kind = AmpAdpCarrier::DecodeKind(payload);
  if (!kind) {
    return 0;
  }
  if (AmpAdpCarrier::IsSealedKind(*kind)) {
    if (auto header = AmpAdpCarrier::DecodeSealedHeader(payload)) {
      const auto encoded = AmpAdpCarrier::EncodeSealedHeader(header->reliable, header->number, header->tier);
      std::vector<uint8_t> again_bytes(encoded.begin(), encoded.end());
      again_bytes.insert(again_bytes.end(), payload.begin() + static_cast<std::ptrdiff_t>(encoded.size()),
                         payload.end());
      auto again = AmpAdpCarrier::DecodeSealedHeader(again_bytes);
      Check(again.isOk() && again->reliable == header->reliable && again->number == header->number &&
            again->tier == header->tier);
    }
    return 0;
  }
  switch (*kind) {
    case AmpAdpPayloadKind::Msh: {
      auto type = AmpAdpCarrier::DecodeMshType(payload);
      auto body = AmpAdpCarrier::DecodeMshBody(payload);
      if (type && body) {
        auto encoded = AmpAdpCarrier::EncodeMsh(*type, *body);
        if (encoded) { // a body too long for one frame is refused, not a fault
          auto again = AmpAdpCarrier::DecodeMshBody(*encoded);
          Check(again.isOk() && *again == *body);
        }
        MshBody(*type, *body);
      }
      break;
    }
    case AmpAdpPayloadKind::MshChunk:
      if (auto chunk = AmpAdpCarrier::DecodeMshChunk(payload)) {
        // A piece's body is a slice of a message, not one: PeerLink reassembles it (the link_datagrams and
        // msh_handshake targets reach that); here it is read as the message it would be if it were whole.
        const auto& bytes = std::get<3>(*chunk);
        MshBody(std::get<0>(*chunk), bytes);
      }
      break;
    case AmpAdpPayloadKind::LaneData:
      if (auto lane = AmpAdpCarrier::DecodeLaneData(payload)) {
        const auto encoded = AmpAdpCarrier::EncodeLaneData(lane->first, lane->second);
        auto again = AmpAdpCarrier::DecodeLaneData(encoded);
        Check(again.isOk() && again->first == lane->first &&
              std::vector<uint8_t>(again->second.begin(), again->second.end()) ==
                  std::vector<uint8_t>(lane->second.begin(), lane->second.end()));
      }
      break;
    case AmpAdpPayloadKind::LaneAck:
      if (auto ack = AmpAdpCarrier::DecodeLaneAck(payload)) {
        auto again = AmpAdpCarrier::DecodeLaneAck(AmpAdpCarrier::EncodeLaneAck(*ack));
        Check(again.isOk() && again->cumulative == ack->cumulative && again->selective == ack->selective);
      }
      break;
    case AmpAdpPayloadKind::Join:
      if (auto join = AmpAdpCarrier::DecodeJoin(payload)) {
        const auto header = AmpAdpCarrier::EncodeJoinHeader(join->tier);
        std::vector<uint8_t> again_bytes(header.begin(), header.end());
        again_bytes.insert(again_bytes.end(), join->tag.begin(), join->tag.end());
        auto again = AmpAdpCarrier::DecodeJoin(again_bytes);
        Check(again.isOk() && again->tier == join->tier);
      }
      break;
    default:
      break;
  }
  return 0;
}
