#include "amp/link/MshAdpHandshake.h"

#include "amp/link/AmpAdpCarrier.h"
#include "amp/L2/MshHandshake.h"
#include "amp/L2/SessionKeys.h"

#include "crypto/MlDsa.h"
#include "crypto/MlKem.h"
#include "crypto/SodiumUtil.h"

#include <algorithm>
#include <sodium.h>
#include <string>

namespace pp::amp {

namespace {

void AppendPart(std::vector<pp::crypto::ByteVector>& transcript, const std::vector<uint8_t>& wire) {
  transcript.emplace_back(wire.begin(), wire.end());
}

Roe<pp::crypto::ByteVector> RandomNonce() {
  pp::crypto::EnsureSodiumInit();
  pp::crypto::ByteVector nonce(kHandshakeNonceBytes);
  randombytes_buf(nonce.data(), nonce.size());
  return nonce;
}

Roe<pp::crypto::ByteVector> CombineMasterIkm(const pp::crypto::ByteVector& client_ss,
                                             const pp::crypto::ByteVector& server_ss) {
  if (client_ss.size() != pp::crypto::kMlKem768SharedSecretBytes ||
      server_ss.size() != pp::crypto::kMlKem768SharedSecretBytes) {
    return Error("amp msh adp: bad kem shared secret size");
  }
  pp::crypto::ByteVector out;
  out.reserve(client_ss.size() + server_ss.size());
  out.insert(out.end(), client_ss.begin(), client_ss.end());
  out.insert(out.end(), server_ss.begin(), server_ss.end());
  return out;
}

Roe<void> VerifyPayload(const MshPayload& payload) {
  auto sign_msg = MshMessages::BuildIdentitySignMessage(payload.static_kem_public_key);
  if (!sign_msg) {
    return sign_msg.error();
  }
  auto ok = pp::crypto::MlDsa::Verify(payload.identity_public_key, *sign_msg, payload.identity_signature);
  if (!ok) {
    return ok.error();
  }
  if (!*ok) {
    return Error("amp msh adp: identity signature invalid");
  }
  return Roe<void>();
}

} // namespace

Roe<MshAdpHandshake::KemState> MshAdpHandshake::NewEphemeralKem() {
  auto keys = ::pp::crypto::MlKem::GenerateKeyPair();
  if (!keys) {
    return keys.error();
  }
  KemState kem;
  kem.ephemeral_secret = std::move(keys->private_key);
  kem.ephemeral_public = std::move(keys->public_key);
  return kem;
}

Roe<std::vector<uint8_t>> MshAdpHandshake::EncodeHello(const MshMessageType type, const KemState& kem) {
  auto nonce = RandomNonce();
  if (!nonce) {
    return nonce.error();
  }
  MshHello hello;
  hello.kem_public_key = kem.ephemeral_public;
  hello.nonce = std::move(*nonce);
  return MshMessages::EncodeHello(type, hello);
}

Roe<MshPayload> MshAdpHandshake::BuildLocalPayload(const KemState& kem, const pp::crypto::ByteVector& remote_kem_pk,
                                                   pp::crypto::ByteVector& shared_secret_out) {
  if (identity_.ml_dsa_public_key.size() != pp::crypto::kMlDsa65PublicKeyBytes ||
      identity_.ml_dsa_secret_key.size() != pp::crypto::kMlDsa65SecretKeyBytes) {
    return Error("amp msh adp: bad identity key sizes");
  }
  auto encap = ::pp::crypto::MlKem::Encapsulate(remote_kem_pk);
  if (!encap) {
    return encap.error();
  }
  shared_secret_out = std::move(encap->shared_secret);
  auto sign_msg = MshMessages::BuildIdentitySignMessage(kem.ephemeral_public);
  if (!sign_msg) {
    return sign_msg.error();
  }
  auto sig = pp::crypto::MlDsa::Sign(identity_.ml_dsa_secret_key, *sign_msg);
  if (!sig) {
    return sig.error();
  }
  MshPayload payload;
  payload.kem_ciphertext = std::move(encap->ciphertext);
  payload.identity_public_key = identity_.ml_dsa_public_key;
  payload.static_kem_public_key = kem.ephemeral_public;
  payload.identity_signature = std::move(*sig);
  return payload;
}

MshAdpHandshake::MshAdpHandshake(const Role role, MshIdentity identity, SendWire send, CompleteHandler on_complete,
                                 const bool over_carrier)
    : role_(role),
      identity_(std::move(identity)),
      send_(std::move(send)),
      on_complete_(std::move(on_complete)),
      over_carrier_(over_carrier) {}

Roe<void> MshAdpHandshake::SendMessage(const MshMessageType type, const std::span<const uint8_t> body) {
  if (over_carrier_) {
    last_type_ = type;
    last_body_.assign(body.begin(), body.end());
  }
  auto chunks = AmpAdpCarrier::EncodeMshChunked(type, body);
  if (!chunks) {
    return chunks.error();
  }
  for (auto& chunk : *chunks) {
    if (auto sent = send_(std::move(chunk)); !sent) {
      return sent.error();
    }
  }
  return Roe<void>();
}

Roe<void> MshAdpHandshake::Resend() {
  auto chunks = LastChunks();
  if (!chunks) {
    return chunks.error();
  }
  for (auto& chunk : *chunks) {
    if (auto sent = send_(std::move(chunk)); !sent) {
      return sent.error();
    }
  }
  return Roe<void>();
}

Roe<std::vector<std::vector<uint8_t>>> MshAdpHandshake::LastChunks() const {
  if (!last_type_) {
    return Error("amp msh adp: nothing to resend");
  }
  return AmpAdpCarrier::EncodeMshChunked(*last_type_, last_body_);
}

bool MshAdpHandshake::IsRepeatOfLastAnswered(const MshMessageType type, const std::span<const uint8_t> body) const {
  return answered_type_ == type && std::equal(body.begin(), body.end(), answered_body_.begin(), answered_body_.end());
}

Roe<void> MshAdpHandshake::Finish(Roe<MshAdpEstablished> outcome) {
  // on_complete_ may destroy this handshake (PeerLink::FailAssociation resets it), so the callback
  // runs from a local, last: nothing here touches `this` after it. A bad message from the remote
  // reaches Fail, so a member written after the callback was a write into freed memory.
  complete_ = true;
  CompleteHandler on_complete = std::move(on_complete_);
  on_complete_ = {};
  Roe<void> result = outcome ? Roe<void>() : Roe<void>(Error(outcome.error().message));
  if (on_complete) {
    on_complete(std::move(outcome));
  }
  return result;
}

Roe<void> MshAdpHandshake::Fail(const std::string message) {
  return Finish(Error(message));
}

Roe<void> MshAdpHandshake::Fail(const int32_t code, std::string message) {
  return Finish(Error(code, std::move(message)));
}

Roe<void> MshAdpHandshake::FailHello(const std::span<const uint8_t> body, const Error& error) {
  if (error.code == kMshErrUnsupportedVersion) {
    remote_hello_version_ = MshMessages::PeekHelloVersion(body);
    return Fail(kErrUnsupportedVersion, error.message);
  }
  return Fail(error.message);
}

Roe<void> MshAdpHandshake::Start() {
  if (role_ != Role::Initiator) {
    return Error("amp msh adp: start on non-initiator");
  }
  if (started_) {
    return Error("amp msh adp: already started");
  }
  started_ = true;
  auto kem = NewEphemeralKem();
  if (!kem) {
    return Fail(kem.error().message);
  }
  local_kem_ = std::move(*kem);
  auto hello = EncodeHello(MshMessageType::ClientHello, *local_kem_);
  if (!hello) {
    return Fail(hello.error().message);
  }
  AppendPart(transcript_, *hello);
  return SendMessage(MshMessageType::ClientHello, *hello);
}

Roe<void> MshAdpHandshake::HandleMsh(const MshMessageType type, const std::span<const uint8_t> body) {
  if (complete_) {
    return Error("amp msh adp: handshake complete");
  }
  if (!IsKnownMshMessageType(static_cast<uint8_t>(type))) {
    // A later release's message: this handshake cannot go on, and waiting would only end in the timeout.
    return Fail(kErrUnknownMessageType,
                "amp msh adp: unknown message type " + std::to_string(static_cast<unsigned>(type)));
  }

  if (role_ == Role::Responder) {
    if (over_carrier_ && IsRepeatOfLastAnswered(type, body)) {
      return Resend(); // the initiator resent it: our reply was lost
    }
    if (type == MshMessageType::ClientHello || type == MshMessageType::ClientPayload) {
      answered_type_ = type;
      answered_body_.assign(body.begin(), body.end());
    }
    switch (type) {
      case MshMessageType::ClientHello: {
        if (started_) {
          return Error("amp msh adp: duplicate client hello");
        }
        started_ = true;
        auto parsed = MshMessages::DecodeHello(MshMessageType::ClientHello, body);
        if (!parsed) {
          return FailHello(body, parsed.error());
        }
        remote_hello_version_ = parsed->version;
        remote_hello_ = std::move(*parsed);
        AppendPart(transcript_, std::vector<uint8_t>(body.begin(), body.end()));

        auto kem = NewEphemeralKem();
        if (!kem) {
          return Fail(kem.error().message);
        }
        local_kem_ = std::move(*kem);
        auto server_hello = EncodeHello(MshMessageType::ServerHello, *local_kem_);
        if (!server_hello) {
          return Fail(server_hello.error().message);
        }
        AppendPart(transcript_, *server_hello);
        return SendMessage(MshMessageType::ServerHello, *server_hello);
      }
      case MshMessageType::ClientPayload: {
        if (!remote_hello_ || !local_kem_) {
          return Error("amp msh adp: client payload out of order");
        }
        auto parsed = MshMessages::DecodePayload(MshMessageType::ClientPayload, body);
        if (!parsed) {
          return Fail(parsed.error().message);
        }
        if (auto verified = VerifyPayload(*parsed); !verified) {
          return Fail(verified.error().message);
        }
        if (parsed->static_kem_public_key != remote_hello_->kem_public_key) {
          return Fail("amp msh adp: client payload kem key does not match client hello");
        }
        remote_payload_ = std::move(*parsed);
        AppendPart(transcript_, std::vector<uint8_t>(body.begin(), body.end()));

        auto client_ss =
            ::pp::crypto::MlKem::Decapsulate(local_kem_->ephemeral_secret, remote_payload_->kem_ciphertext);
        if (!client_ss) {
          return Fail(client_ss.error().message);
        }

        pp::crypto::ByteVector server_ss;
        auto server_payload_struct = BuildLocalPayload(*local_kem_, remote_hello_->kem_public_key, server_ss);
        if (!server_payload_struct) {
          return Fail(server_payload_struct.error().message);
        }
        auto server_payload = MshMessages::EncodePayload(MshMessageType::ServerPayload, *server_payload_struct);
        if (!server_payload) {
          return Fail(server_payload.error().message);
        }
        AppendPart(transcript_, *server_payload);
        if (auto sent = SendMessage(MshMessageType::ServerPayload, *server_payload); !sent) {
          return sent.error();
        }

        auto master = CombineMasterIkm(*client_ss, server_ss);
        if (!master) {
          return Fail(master.error().message);
        }
        master_ikm_ = std::move(*master);
        return Roe<void>();
      }
      case MshMessageType::Finished: {
        if (master_ikm_.empty()) {
          return Error("amp msh adp: finished out of order");
        }
        if (auto ok = MshHandshake::VerifyFinished(master_ikm_, transcript_, body); !ok) {
          return Fail(ok.error().message);
        }
        AppendPart(transcript_, std::vector<uint8_t>(body.begin(), body.end()));

        auto finished = MshHandshake::BuildFinished(master_ikm_, transcript_);
        if (!finished) {
          return Fail(finished.error().message);
        }
        AppendPart(transcript_, *finished);
        if (auto sent = SendMessage(MshMessageType::Finished, *finished); !sent) {
          return sent.error();
        }
        return MaybeComplete();
      }
      default:
        return Error("amp msh adp: unexpected responder message");
    }
  }

  switch (type) {
    case MshMessageType::ServerHello: {
      if (remote_hello_.has_value() && over_carrier_) {
        return Roe<void>(); // the responder answered a resend of ours: already taken
      }
      if (!started_ || remote_hello_.has_value()) {
        return Error("amp msh adp: server hello out of order");
      }
      auto parsed = MshMessages::DecodeHello(MshMessageType::ServerHello, body);
      if (!parsed) {
        return FailHello(body, parsed.error());
      }
      remote_hello_version_ = parsed->version;
      remote_hello_ = std::move(*parsed);
      AppendPart(transcript_, std::vector<uint8_t>(body.begin(), body.end()));

      pp::crypto::ByteVector client_ss;
      auto client_payload_struct = BuildLocalPayload(*local_kem_, remote_hello_->kem_public_key, client_ss);
      if (!client_payload_struct) {
        return Fail(client_payload_struct.error().message);
      }
      client_ss_ = std::move(client_ss);
      auto client_payload = MshMessages::EncodePayload(MshMessageType::ClientPayload, *client_payload_struct);
      if (!client_payload) {
        return Fail(client_payload.error().message);
      }
      AppendPart(transcript_, *client_payload);
      return SendMessage(MshMessageType::ClientPayload, *client_payload);
    }
    case MshMessageType::ServerPayload: {
      if (remote_payload_.has_value() && over_carrier_) {
        return Roe<void>(); // the responder answered a resend of ours: already taken
      }
      if (!remote_hello_ || client_ss_.empty()) {
        return Error("amp msh adp: server payload out of order");
      }
      auto parsed = MshMessages::DecodePayload(MshMessageType::ServerPayload, body);
      if (!parsed) {
        return Fail(parsed.error().message);
      }
      if (auto verified = VerifyPayload(*parsed); !verified) {
        return Fail(verified.error().message);
      }
      if (parsed->static_kem_public_key != remote_hello_->kem_public_key) {
        return Fail("amp msh adp: server payload kem key does not match server hello");
      }
      remote_payload_ = std::move(*parsed);
      AppendPart(transcript_, std::vector<uint8_t>(body.begin(), body.end()));

      auto server_ss = ::pp::crypto::MlKem::Decapsulate(local_kem_->ephemeral_secret, remote_payload_->kem_ciphertext);
      if (!server_ss) {
        return Fail(server_ss.error().message);
      }
      auto master = CombineMasterIkm(client_ss_, *server_ss);
      if (!master) {
        return Fail(master.error().message);
      }
      master_ikm_ = std::move(*master);

      auto finished = MshHandshake::BuildFinished(master_ikm_, transcript_);
      if (!finished) {
        return Fail(finished.error().message);
      }
      AppendPart(transcript_, *finished);
      return SendMessage(MshMessageType::Finished, *finished);
    }
    case MshMessageType::Finished: {
      if (master_ikm_.empty()) {
        return Error("amp msh adp: finished out of order");
      }
      if (auto ok = MshHandshake::VerifyFinished(master_ikm_, transcript_, body); !ok) {
        return Fail(ok.error().message);
      }
      AppendPart(transcript_, std::vector<uint8_t>(body.begin(), body.end()));
      return MaybeComplete();
    }
    default:
      return Error("amp msh adp: unexpected initiator message");
  }
}

Roe<void> MshAdpHandshake::MaybeComplete() {
  if (complete_ || master_ikm_.empty() || transcript_.size() < 6) {
    return Roe<void>();
  }

  auto transcript_hash = SessionKeys::TranscriptHash(transcript_);
  if (!transcript_hash) {
    return Fail(transcript_hash.error().message);
  }
  const bool initiator = role_ == Role::Initiator;
  auto material = SessionKeys::Derive(master_ikm_, *transcript_hash, initiator, 1);
  if (!material) {
    return Fail(material.error().message);
  }

  MshAdpEstablished established;
  established.local_material = std::move(*material);
  established.master_ikm = master_ikm_;
  established.transcript_hash = std::move(*transcript_hash);
  if (remote_payload_) {
    established.remote_identity_public_key = remote_payload_->identity_public_key;
  }
  return Finish(std::move(established));
}

} // namespace pp::amp
