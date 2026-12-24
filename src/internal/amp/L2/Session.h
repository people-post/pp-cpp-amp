// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md): not installed, and not on a consumer's
// include path (v8). A host uses AmpStack and AmpRuntime instead.
#pragma once

#include "amp/L1/PacketProtection.h"
#include "amp/L1/Types.h"
#include "amp/L2/SessionCrypto.h"
#include "amp/L2/SessionKeys.h"
#include "amp/L2/Types.h"

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace pp::amp {

/**
 * Established L2 session: its keys seal and open the link's packets (adp::IPacketProtection, A029 H1) and follow its
 * rekeys.
 */
class Session : public adp::IPacketProtection {
public:
  /** Refused unless every key and the master input are set and the transcript hash is not empty. */
  static Roe<Session> FromMaterial(SessionMaterial material, crypto::SecretBytes master_ikm,
                                   ByteVector transcript_hash);

  const SessionMaterial& Material() const { return material_; }

  /** A view of the association key (the L1 binder's key once the handshake is done); no copy is made. */
  std::span<const uint8_t> AssocKey() const { return material_.k_assoc.View(); }

  Roe<void> SealPacket(adp::PacketSpace space, uint32_t number, std::span<const uint8_t> header,
                       std::span<const uint8_t> plaintext, std::vector<uint8_t>& out) const override;

  /** Under the current key; in a rekey's grace window, under the previous one when the current one fails. */
  Roe<std::vector<uint8_t>> OpenPacket(adp::PacketSpace space, uint32_t number, std::span<const uint8_t> header,
                                       std::span<const uint8_t> sealed, int64_t now_ms) const override;

  /** Bump epoch and re-derive directional keys (assoc key unchanged). */
  Roe<void> Rekey();

  /** Coordinated rekey — retain previous recv key for grace window. */
  Roe<void> ApplyRekey(uint32_t target_epoch, int64_t now_ms);

  bool HasGraceRecvKey(int64_t now_ms) const;

private:
  explicit Session(SessionMaterial material, crypto::SecretBytes master_ikm, ByteVector transcript_hash);

  Direction OutDirection() const;
  Direction InDirection() const;

  SessionMaterial material_;
  crypto::SecretBytes master_ikm_;
  ByteVector transcript_hash_;
  std::optional<SessionKey> previous_recv_key_;
  int64_t grace_until_ms_ = 0;
};

} // namespace pp::amp
