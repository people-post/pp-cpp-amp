#pragma once

#include "amp/L2/Types.h"

#include <span>

namespace pp::amp {

struct AeadBlob {
  pp::crypto::ByteVector nonce;
  pp::crypto::ByteVector ciphertext;
};

/** XChaCha20-Poly1305 session AEAD for AMP L2 seal/open (pp::crypto::XChaCha20Poly1305: BoringSSL, libsodium bytes). */
class SessionAead {
public:
  /** Encrypt `plaintext` into `ciphertext_out` (must be ≥ plaintext.size() + tag). */
  static Roe<size_t> EncryptInto(const pp::crypto::ByteVector& session_key, std::span<const uint8_t> plaintext,
                                 std::span<const uint8_t> aad, std::span<const uint8_t> nonce,
                                 std::span<uint8_t> ciphertext_out);

  static Roe<pp::crypto::ByteVector> Decrypt(const pp::crypto::ByteVector& session_key, std::span<const uint8_t> nonce,
                                             std::span<const uint8_t> ciphertext, std::span<const uint8_t> aad);

  static Roe<AeadBlob> Encrypt(const pp::crypto::ByteVector& session_key, const pp::crypto::ByteVector& plaintext,
                               const pp::crypto::ByteVector& aad, const pp::crypto::ByteVector& nonce);
  static Roe<pp::crypto::ByteVector> Decrypt(const pp::crypto::ByteVector& session_key, const AeadBlob& blob,
                                             const pp::crypto::ByteVector& aad);
  static Roe<pp::crypto::ByteVector> GenerateNonce();
};

} // namespace pp::amp
