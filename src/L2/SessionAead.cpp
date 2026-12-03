#include "amp/L2/SessionAead.h"

#include "amp/L2/Types.h"

#include "crypto/Aead.h"

namespace pp::amp {

static_assert(kSessionKeyBytes == pp::crypto::XChaCha20Poly1305::kKeyBytes);
static_assert(kAeadNonceSize == pp::crypto::XChaCha20Poly1305::kNonceBytes);

Roe<pp::crypto::ByteVector> SessionAead::GenerateNonce() {
  return pp::crypto::XChaCha20Poly1305::RandomNonce();
}

Roe<size_t> SessionAead::EncryptInto(const pp::crypto::ByteVector& session_key,
                                     const std::span<const uint8_t> plaintext, const std::span<const uint8_t> aad,
                                     const std::span<const uint8_t> nonce, const std::span<uint8_t> ciphertext_out) {
  return pp::crypto::XChaCha20Poly1305::SealInto(session_key, nonce, plaintext, aad, ciphertext_out);
}

Roe<pp::crypto::ByteVector> SessionAead::Decrypt(const pp::crypto::ByteVector& session_key,
                                                 const std::span<const uint8_t> nonce,
                                                 const std::span<const uint8_t> ciphertext,
                                                 const std::span<const uint8_t> aad) {
  pp::crypto::ByteVector plaintext(ciphertext.size() >= pp::crypto::XChaCha20Poly1305::kTagBytes
                                       ? ciphertext.size() - pp::crypto::XChaCha20Poly1305::kTagBytes
                                       : 0);
  auto length = pp::crypto::XChaCha20Poly1305::OpenInto(session_key, nonce, ciphertext, aad, plaintext);
  if (!length) {
    return length.error();
  }
  plaintext.resize(*length);
  return plaintext;
}

Roe<AeadBlob> SessionAead::Encrypt(const pp::crypto::ByteVector& session_key, const pp::crypto::ByteVector& plaintext,
                                   const pp::crypto::ByteVector& aad, const pp::crypto::ByteVector& nonce) {
  AeadBlob blob;
  blob.nonce = nonce;
  blob.ciphertext.resize(plaintext.size() + pp::crypto::XChaCha20Poly1305::kTagBytes);
  auto len = EncryptInto(session_key, plaintext, aad, nonce, blob.ciphertext);
  if (!len) {
    return len.error();
  }
  blob.ciphertext.resize(*len);
  return blob;
}

Roe<pp::crypto::ByteVector> SessionAead::Decrypt(const pp::crypto::ByteVector& session_key, const AeadBlob& blob,
                                                 const pp::crypto::ByteVector& aad) {
  return Decrypt(session_key, blob.nonce, blob.ciphertext, aad);
}

} // namespace pp::amp
