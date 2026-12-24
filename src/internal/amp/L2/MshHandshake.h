// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md): not installed, and not on a consumer's
// include path (v8). A host uses AmpStack and AmpRuntime instead.
#pragma once

#include "amp/L2/MshMessages.h"
#include "amp/L2/Types.h"

#include "crypto/MlKem.h"
#include "crypto/Secret.h"

#include <span>
#include <vector>

namespace pp::amp {

/** One ML-KEM-768 shared secret, wiped when it goes. */
using KemSharedSecret = crypto::SecretArray<crypto::kMlKem768SharedSecretBytes>;

/** The master input: the client's shared secret, then the server's (64 bytes), as secret bytes. */
Roe<crypto::SecretBytes> CombineMasterIkm(const KemSharedSecret& client_ss, const KemSharedSecret& server_ss);

/**
 * Refused when the identity cannot take part: its public key is not ML-DSA-65 size, or it has no signer and no secret
 * key of that size. Each side checks before it sends anything.
 */
Roe<void> CheckMshIdentity(const MshIdentity& identity);

/**
 * amp's identity message (MshMessages::BuildIdentitySignMessage) signed by `identity`: by its signer when set, else
 * by its secret key. A signer's answer must be one signature that verifies with the identity's public key. The error
 * text is amp's own: neither a signer's text nor crypto's is passed on.
 */
Roe<ByteVector> SignIdentityMessage(const MshIdentity& identity, std::span<const uint8_t> message);

struct MshEstablished {
  SessionMaterial initiator_material;
  SessionMaterial responder_material;
  crypto::SecretBytes master_ikm;
  ByteVector transcript_hash;
};

/** In-memory MSH v1 runner for tests and future ADP Reliable carriage. */
class MshHandshake {
public:
  static Roe<MshEstablished> Run(const MshIdentity& initiator, const MshIdentity& responder);

  static Roe<std::vector<uint8_t>> BuildFinished(std::span<const uint8_t> master_ikm,
                                                 const std::vector<ByteVector>& transcript_parts);
  static Roe<void> VerifyFinished(std::span<const uint8_t> master_ikm, const std::vector<ByteVector>& transcript_parts,
                                  std::span<const uint8_t> finished_wire);
};

} // namespace pp::amp
