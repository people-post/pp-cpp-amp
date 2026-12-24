// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md): not installed, and not on a consumer's
// include path (v8). A host uses AmpStack and AmpRuntime instead.
#pragma once

#include "amp/L2/Types.h"

#include <span>

namespace pp::amp {

struct AeadBlob {
  ByteVector nonce;
  ByteVector ciphertext;
};

/** XChaCha20-Poly1305 session AEAD for AMP L2 seal/open (crypto::XChaCha20Poly1305: BoringSSL, libsodium bytes). */
class SessionAead {
public:
  /** Encrypt `plaintext` into `ciphertext_out` (must be ≥ plaintext.size() + tag). */
  static Roe<size_t> EncryptInto(std::span<const uint8_t> session_key, std::span<const uint8_t> plaintext,
                                 std::span<const uint8_t> aad, std::span<const uint8_t> nonce,
                                 std::span<uint8_t> ciphertext_out);

  static Roe<ByteVector> Decrypt(std::span<const uint8_t> session_key, std::span<const uint8_t> nonce,
                                 std::span<const uint8_t> ciphertext, std::span<const uint8_t> aad);

  static Roe<AeadBlob> Encrypt(std::span<const uint8_t> session_key, const ByteVector& plaintext, const ByteVector& aad,
                               const ByteVector& nonce);
  static Roe<ByteVector> Decrypt(std::span<const uint8_t> session_key, const AeadBlob& blob, const ByteVector& aad);
  static Roe<ByteVector> GenerateNonce();
};

} // namespace pp::amp
