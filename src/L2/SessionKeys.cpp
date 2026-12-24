#include "amp/L2/SessionKeys.h"

#include "crypto/SodiumUtil.h"

#include <sodium.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

namespace pp::amp {

namespace {

using Prk = crypto::SecretArray<crypto_kdf_hkdf_sha256_KEYBYTES>;

/** HKDF-SHA256 expand of `info` into a session key, filled in place: none when it fails. */
std::optional<SessionKey> Expand(const Prk& prk, std::string_view info) {
  return SessionKey::Filled([&](std::span<uint8_t> out) {
    return crypto_kdf_hkdf_sha256_expand(out.data(), out.size(), info.data(), info.size(), prk.View().data()) == 0;
  });
}

std::optional<SessionKey> DeriveLabel(const Prk& prk, const char* label, uint32_t session_epoch) {
  const std::string info = std::string(label) + "|epoch:" + std::to_string(session_epoch);
  return Expand(prk, info);
}

} // namespace

Roe<ByteVector> SessionKeys::TranscriptHash(const std::vector<ByteVector>& transcript_parts) {
  crypto::EnsureSodiumInit();
  crypto_hash_sha256_state state;
  crypto_hash_sha256_init(&state);
  for (const auto& part : transcript_parts) {
    crypto_hash_sha256_update(&state, part.data(), part.size());
  }
  ByteVector hash(crypto_hash_sha256_BYTES);
  crypto_hash_sha256_final(&state, hash.data());
  return hash;
}

Roe<SessionMaterial> SessionKeys::Derive(std::span<const uint8_t> master_ikm, std::span<const uint8_t> transcript_hash,
                                         bool initiator, uint32_t session_epoch) {
  if (master_ikm.empty()) {
    return Error("amp: empty master ikm");
  }
  if (transcript_hash.size() != crypto_hash_sha256_BYTES) {
    return Error("amp: bad transcript hash size");
  }
  crypto::EnsureSodiumInit();

  // master_ikm ‖ transcript_hash, built at its final size so no growth leaves a copy behind.
  auto ikm = crypto::SecretBytes::Filled(master_ikm.size() + transcript_hash.size(), [&](std::span<uint8_t> out) {
    std::copy(master_ikm.begin(), master_ikm.end(), out.begin());
    std::copy(transcript_hash.begin(), transcript_hash.end(),
              out.begin() + static_cast<std::ptrdiff_t>(master_ikm.size()));
    return true;
  });
  if (!ikm) {
    return Error("amp: ikm not made");
  }
  auto prk = Prk::Filled([&](std::span<uint8_t> out) {
    return crypto_kdf_hkdf_sha256_extract(out.data(), reinterpret_cast<const unsigned char*>(kAmpHkdfSalt),
                                          std::strlen(kAmpHkdfSalt), ikm->View().data(), ikm->View().size()) == 0;
  });
  if (!prk) {
    return Error("amp: HKDF extract failed");
  }

  auto k_assoc = Expand(*prk, kAmpKAssocInfo);
  auto k_client = DeriveLabel(*prk, kAmpKClientInfo, session_epoch);
  auto k_server = DeriveLabel(*prk, kAmpKServerInfo, session_epoch);
  if (!k_assoc || !k_client || !k_server) {
    return Error("amp: HKDF expand failed");
  }
  return SessionMaterial{std::move(*k_assoc), initiator ? std::move(*k_client) : std::move(*k_server),
                         initiator ? std::move(*k_server) : std::move(*k_client), session_epoch, initiator};
}

} // namespace pp::amp
