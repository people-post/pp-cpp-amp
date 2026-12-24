#include "amp/L2/MshHandshake.h"

#include "amp/L2/SessionKeys.h"

#include "crypto/MlDsa.h"
#include "crypto/MlKem.h"
#include "crypto/SodiumUtil.h"

#include <sodium.h>

#include <algorithm>
#include <cstring>

namespace pp::amp {

namespace {

struct KemState {
  crypto::SecretBytes ephemeral_secret;
  ByteVector ephemeral_public;
};

void AppendPart(std::vector<ByteVector>& transcript, const std::vector<uint8_t>& wire) {
  transcript.emplace_back(wire.begin(), wire.end());
}

Roe<ByteVector> RandomNonce() {
  crypto::EnsureSodiumInit();
  ByteVector nonce(kHandshakeNonceBytes);
  randombytes_buf(nonce.data(), nonce.size());
  return nonce;
}

Roe<KemState> NewEphemeralKem() {
  auto keys = ::pp::crypto::MlKem::GenerateSecretKeyPair();
  if (!keys) {
    return keys.error();
  }
  return KemState{std::move(keys->private_key), std::move(keys->public_key)};
}

Roe<std::vector<uint8_t>> EncodeHello(const MshMessageType type, const KemState& kem) {
  auto nonce = RandomNonce();
  if (!nonce) {
    return nonce.error();
  }
  MshHello hello;
  hello.kem_public_key = kem.ephemeral_public;
  hello.nonce = std::move(*nonce);
  return MshMessages::EncodeHello(type, hello);
}

Roe<MshPayload> BuildPayload(const MshIdentity& identity, const KemState& kem,
                             const ByteVector& remote_ephemeral_public) {
  if (auto usable = CheckMshIdentity(identity); !usable) {
    return usable.error();
  }
  auto encap = ::pp::crypto::MlKem::EncapsulateSecret(remote_ephemeral_public); // its secret: the peer decapsulates
  if (!encap) {
    return encap.error();
  }
  auto sign_msg = MshMessages::BuildIdentitySignMessage(kem.ephemeral_public);
  if (!sign_msg) {
    return sign_msg.error();
  }
  auto sig = SignIdentityMessage(identity, *sign_msg);
  if (!sig) {
    return sig.error();
  }
  MshPayload payload;
  payload.kem_ciphertext = std::move(encap->ciphertext);
  payload.identity_public_key = identity.ml_dsa_public_key;
  payload.static_kem_public_key = kem.ephemeral_public;
  payload.identity_signature = std::move(*sig);
  return payload;
}

Roe<void> VerifyPayload(const MshPayload& payload) {
  auto sign_msg = MshMessages::BuildIdentitySignMessage(payload.static_kem_public_key);
  if (!sign_msg) {
    return sign_msg.error();
  }
  auto ok = crypto::MlDsa::Verify(payload.identity_public_key, *sign_msg, payload.identity_signature);
  if (!ok) {
    return ok.error();
  }
  if (!*ok) {
    return Error("amp msh: identity signature invalid");
  }
  return Roe<void>();
}

Roe<ByteVector> FinishedMac(std::span<const uint8_t> master_ikm, const ByteVector& transcript_hash) {
  if (master_ikm.empty()) {
    return Error("amp msh: empty master ikm");
  }
  crypto::EnsureSodiumInit();
  auto prk = crypto::SecretArray<crypto_kdf_hkdf_sha256_KEYBYTES>::Filled([&](std::span<uint8_t> out) {
    return crypto_kdf_hkdf_sha256_extract(out.data(), reinterpret_cast<const unsigned char*>(kAmpHkdfSalt),
                                          std::strlen(kAmpHkdfSalt), master_ikm.data(), master_ikm.size()) == 0;
  });
  if (!prk) {
    return Error("amp msh: finished hkdf extract failed");
  }
  auto finished_key = SessionKey::Filled([&](std::span<uint8_t> out) {
    return crypto_kdf_hkdf_sha256_expand(out.data(), out.size(), kAmpFinishedInfo, std::strlen(kAmpFinishedInfo),
                                         prk->View().data()) == 0;
  });
  if (!finished_key) {
    return Error("amp msh: finished hkdf expand failed");
  }
  ByteVector mac(kFinishedMacBytes);
  if (crypto_auth_hmacsha256(mac.data(), transcript_hash.data(), transcript_hash.size(), finished_key->View().data()) !=
      0) {
    return Error("amp msh: finished hmac failed");
  }
  return mac;
}

} // namespace

Roe<void> CheckMshIdentity(const MshIdentity& identity) {
  if (identity.ml_dsa_public_key.size() != crypto::kMlDsa65PublicKeyBytes) {
    return Error("amp msh: the identity's public key is not ML-DSA-65 size");
  }
  if (!identity.sign && identity.ml_dsa_secret_key.size() != crypto::kMlDsa65SecretKeyBytes) {
    return Error("amp msh: the identity has no signer and no ML-DSA-65 secret key");
  }
  return Roe<void>();
}

Roe<ByteVector> SignIdentityMessage(const MshIdentity& identity, std::span<const uint8_t> message) {
  if (!identity.sign) {
    if (identity.ml_dsa_secret_key.size() != crypto::kMlDsa65SecretKeyBytes) {
      return Error("amp msh: the identity has no signer and no ML-DSA-65 secret key");
    }
    auto sig = crypto::MlDsa::Sign(std::span<const uint8_t>(identity.ml_dsa_secret_key), message);
    if (!sig) {
      return Error("amp msh: identity signing failed");
    }
    return std::move(*sig);
  }
  auto sig = identity.sign(message);
  if (!sig) {
    return Error("amp msh: the identity signer did not sign"); // its own text stays the host's
  }
  if (sig->size() != crypto::kMlDsa65SignatureBytes) {
    return Error("amp msh: the identity signer gave a signature of the wrong size");
  }
  // A signer holding another key would fail only at the peer, as a bad signature: caught here, by this side.
  auto verified = crypto::MlDsa::Verify(identity.ml_dsa_public_key, ByteVector(message.begin(), message.end()), *sig);
  if (!verified || !*verified) {
    return Error("amp msh: the identity signer's signature does not verify with the identity's public key");
  }
  return std::move(*sig);
}

Roe<crypto::SecretBytes> CombineMasterIkm(const KemSharedSecret& client_ss, const KemSharedSecret& server_ss) {
  if (!client_ss.IsSet() || !server_ss.IsSet()) {
    return Error("amp msh: kem shared secret not set");
  }
  auto out = crypto::SecretBytes::Filled(client_ss.size() + server_ss.size(), [&](std::span<uint8_t> bytes) {
    std::copy(client_ss.View().begin(), client_ss.View().end(), bytes.begin());
    std::copy(server_ss.View().begin(), server_ss.View().end(), bytes.begin() + client_ss.size());
    return true;
  });
  if (!out) {
    return Error("amp msh: master ikm not made");
  }
  return std::move(*out);
}

Roe<std::vector<uint8_t>> MshHandshake::BuildFinished(std::span<const uint8_t> master_ikm,
                                                      const std::vector<ByteVector>& transcript_parts) {
  auto transcript_hash = SessionKeys::TranscriptHash(transcript_parts);
  if (!transcript_hash) {
    return transcript_hash.error();
  }
  auto mac = FinishedMac(master_ikm, *transcript_hash);
  if (!mac) {
    return mac.error();
  }
  MshFinished finished;
  finished.mac = std::move(*mac);
  return MshMessages::EncodeFinished(finished);
}

Roe<void> MshHandshake::VerifyFinished(std::span<const uint8_t> master_ikm,
                                       const std::vector<ByteVector>& transcript_parts,
                                       std::span<const uint8_t> finished_wire) {
  auto finished = MshMessages::DecodeFinished(finished_wire);
  if (!finished) {
    return finished.error();
  }
  auto transcript_hash = SessionKeys::TranscriptHash(transcript_parts);
  if (!transcript_hash) {
    return transcript_hash.error();
  }
  auto expected = FinishedMac(master_ikm, *transcript_hash);
  if (!expected) {
    return expected.error();
  }
  if (finished->mac.size() != expected->size() ||
      sodium_memcmp(finished->mac.data(), expected->data(), expected->size()) != 0) {
    return Error("amp msh: finished mismatch");
  }
  return Roe<void>();
}

Roe<MshEstablished> MshHandshake::Run(const MshIdentity& initiator, const MshIdentity& responder) {
  if (auto usable = CheckMshIdentity(initiator); !usable) {
    return usable.error();
  }
  if (auto usable = CheckMshIdentity(responder); !usable) {
    return usable.error();
  }
  auto initiator_kem = NewEphemeralKem();
  if (!initiator_kem) {
    return initiator_kem.error();
  }
  auto client_hello = EncodeHello(MshMessageType::ClientHello, *initiator_kem);
  if (!client_hello) {
    return client_hello.error();
  }

  auto client_parsed = MshMessages::DecodeHello(MshMessageType::ClientHello, *client_hello);
  if (!client_parsed) {
    return client_parsed.error();
  }

  auto responder_kem = NewEphemeralKem();
  if (!responder_kem) {
    return responder_kem.error();
  }
  auto server_hello = EncodeHello(MshMessageType::ServerHello, *responder_kem);
  if (!server_hello) {
    return server_hello.error();
  }

  std::vector<ByteVector> transcript;
  AppendPart(transcript, *client_hello);
  AppendPart(transcript, *server_hello);

  auto client_payload_struct = BuildPayload(initiator, *initiator_kem, responder_kem->ephemeral_public);
  if (!client_payload_struct) {
    return client_payload_struct.error();
  }
  auto client_payload = MshMessages::EncodePayload(MshMessageType::ClientPayload, *client_payload_struct);
  if (!client_payload) {
    return client_payload.error();
  }
  auto client_ss = ::pp::crypto::MlKem::DecapsulateSecret(responder_kem->ephemeral_secret.View(),
                                                          client_payload_struct->kem_ciphertext);
  if (!client_ss) {
    return client_ss.error();
  }

  auto server_payload_struct = BuildPayload(responder, *responder_kem, client_parsed->kem_public_key);
  if (!server_payload_struct) {
    return server_payload_struct.error();
  }
  auto server_payload = MshMessages::EncodePayload(MshMessageType::ServerPayload, *server_payload_struct);
  if (!server_payload) {
    return server_payload.error();
  }
  auto server_ss = ::pp::crypto::MlKem::DecapsulateSecret(initiator_kem->ephemeral_secret.View(),
                                                          server_payload_struct->kem_ciphertext);
  if (!server_ss) {
    return server_ss.error();
  }

  auto client_verified = VerifyPayload(*client_payload_struct);
  if (!client_verified) {
    return client_verified.error();
  }
  auto server_verified = VerifyPayload(*server_payload_struct);
  if (!server_verified) {
    return server_verified.error();
  }

  AppendPart(transcript, *client_payload);
  AppendPart(transcript, *server_payload);

  auto master_ikm = CombineMasterIkm(*client_ss, *server_ss);
  if (!master_ikm) {
    return master_ikm.error();
  }

  auto client_finished = BuildFinished(master_ikm->View(), transcript);
  if (!client_finished) {
    return client_finished.error();
  }
  auto client_finished_ok = VerifyFinished(master_ikm->View(), transcript, *client_finished);
  if (!client_finished_ok) {
    return client_finished_ok.error();
  }

  auto server_finished = BuildFinished(master_ikm->View(), transcript);
  if (!server_finished) {
    return server_finished.error();
  }
  auto server_finished_ok = VerifyFinished(master_ikm->View(), transcript, *server_finished);
  if (!server_finished_ok) {
    return server_finished_ok.error();
  }

  auto transcript_hash = SessionKeys::TranscriptHash(transcript);
  if (!transcript_hash) {
    return transcript_hash.error();
  }
  auto initiator_material = SessionKeys::Derive(master_ikm->View(), *transcript_hash, true, 1);
  if (!initiator_material) {
    return initiator_material.error();
  }
  auto responder_material = SessionKeys::Derive(master_ikm->View(), *transcript_hash, false, 1);
  if (!responder_material) {
    return responder_material.error();
  }

  return MshEstablished{std::move(*initiator_material), std::move(*responder_material), std::move(*master_ikm),
                        std::move(*transcript_hash)};
}

} // namespace pp::amp
