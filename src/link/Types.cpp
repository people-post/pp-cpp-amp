#include "amp/link/Types.h"

#include "crypto/MlDsa.h"
#include "crypto/MlKem.h"

#include <sodium.h>

#include <algorithm>
#include <memory>
#include <utility>

namespace pp::amp {

static_assert(kMshIdentitySignKemKeyBytes == crypto::kMlKem768PublicKeyBytes, "one ML-KEM-768 public key");
static_assert(kMshIdentitySignatureBytes == crypto::kMlDsa65SignatureBytes, "one ML-DSA-65 signature");

bool IsMshIdentitySignMessage(const std::span<const uint8_t> message) {
  return message.size() == kMshIdentitySignMessageBytes &&
         std::equal(kMshIdentitySignPrefix.begin(), kMshIdentitySignPrefix.end(), message.begin(),
                    [](const char want, const uint8_t have) { return static_cast<uint8_t>(want) == have; });
}

Roe<MshIdentity> MshIdentity::FromSecretKey(crypto::SecretBytes secret_key, ByteVector public_key) {
  if (secret_key.size() != crypto::kMlDsa65SecretKeyBytes) {
    return Error("amp: an identity's secret key is not ML-DSA-65 size");
  }
  if (public_key.size() != crypto::kMlDsa65PublicKeyBytes) {
    return Error("amp: an identity's public key is not ML-DSA-65 size");
  }
  // One holder for every copy of the identity: wiped when the last signer goes.
  auto held = std::make_shared<const crypto::SecretBytes>(std::move(secret_key));
  MshIdentity identity;
  identity.ml_dsa_public_key = std::move(public_key);
  identity.sign = [held = std::move(held)](const std::span<const uint8_t> message) -> Roe<ByteVector> {
    if (!IsMshIdentitySignMessage(message)) {
      return Error("amp: the identity signer signs amp's identity message only");
    }
    return crypto::MlDsa::Sign(held->View(), message);
  };
  return identity;
}

adp::PeerKey PreSessionPeerKey() {
  adp::PeerKey key{};
  static const char kLabel[] = "pp-amp-msh-presession-v1";
  crypto_generichash(key.bytes.data(), key.bytes.size(), reinterpret_cast<const unsigned char*>(kLabel),
                     sizeof(kLabel) - 1, nullptr, 0);
  return key;
}

adp::AssocId PreSessionAssocId() {
  adp::AssocId id{};
  id.bytes[0] = 0x01;
  return id;
}

std::string IdentityPublicKeyFingerprint(const ByteVector& identity_public_key) {
  if (identity_public_key.empty()) {
    return {};
  }
  unsigned char digest[crypto_generichash_BYTES_MIN];
  crypto_generichash(digest, sizeof(digest), identity_public_key.data(), identity_public_key.size(), nullptr, 0);
  static const char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(2 + sizeof(digest) * 2);
  out.append("id:");
  for (const unsigned char byte : digest) {
    out.push_back(kHex[byte >> 4]);
    out.push_back(kHex[byte & 0x0f]);
  }
  return out;
}

} // namespace pp::amp
