// Internal to pp-cpp-amp, not part of the host API (docs/HOST_API.md): not installed, and not on a consumer's
// include path (v8). A host uses AmpStack and AmpRuntime instead.
#pragma once

#include "amp/L2/MshHandshake.h"
#include "amp/L2/Types.h"

#include <functional>
#include <optional>
#include <span>
#include <vector>

namespace pp::amp {

struct MshAdpEstablished {
  SessionMaterial local_material;
  crypto::SecretBytes master_ikm;
  ByteVector transcript_hash;
  ByteVector remote_identity_public_key;
};

/** One-sided MSH v1 driver over ADP Reliable payloads. */
class MshAdpHandshake {
public:
  enum class Role { Initiator, Responder };

  /**
   * Error::code of a failed handshake's result (on_complete's error; -1 for a failure on this side: its identity, its
   * own key, message or secret). The first two fail the handshake at once (STACK.md § Release compatibility) instead
   * of leaving it to time out.
   */
  /** The peer's hello names an MSH version we do not speak (RemoteHelloVersion has it). */
  static constexpr int32_t kErrUnsupportedVersion = 1;
  /** The peer sent an MSH message type this release does not know (IsKnownMshMessageType). */
  static constexpr int32_t kErrUnknownMessageType = 2;
  /**
   * A message from the peer failed: its hello, payload or Finished did not decode, its identity signature did not
   * verify, its payload's KEM key is not its hello's, or its Finished does not match the transcript.
   */
  static constexpr int32_t kErrPeerMessage = 3;

  using SendWire = std::function<Roe<void>(std::vector<uint8_t> adp_payload)>;
  using CompleteHandler = std::function<void(Roe<MshAdpEstablished>)>;

  /**
   * Each MSH message goes as AmpAdpCarrier::EncodeMshChunked pieces (one frame when it fits).
   * @param over_carrier True over a ChannelSession (A024 nested carrier): this handshake resends (below).
   * @param on_complete Runs once, success or failure, as the last thing the handshake does: it may
   *        destroy this handshake (PeerLink drops it on failure).
   */
  MshAdpHandshake(Role role, MshIdentity identity, SendWire send, CompleteHandler on_complete,
                  bool over_carrier = false);

  /** Begin handshake (initiator only). */
  Roe<void> Start();

  /** Feed decoded MSH message body (without carrier header). */
  Roe<void> HandleMsh(MshMessageType type, std::span<const uint8_t> body);

  bool IsComplete() const { return complete_; }
  /** The version byte of the peer's hello once one arrived (also when it failed as kErrUnsupportedVersion). */
  std::optional<uint8_t> RemoteHelloVersion() const { return remote_hello_version_; }

  /**
   * Over a carrier nothing below resends a lost message: the initiator resends its last one on a timer
   * (PeerLink::TickCarrierHandshake), and the responder answers a repeat of the message it last answered by
   * resending its reply (HandleMsh). Each send goes as pieces that each fit one outer frame, which the receiver
   * keeps across resends: a lost piece does not lose the whole message on every try. LastChunks is the last
   * message sent, in its pieces (the responder's Finished once complete, for a repeated Finished after it).
   */
  Roe<void> Resend();
  Roe<std::vector<std::vector<uint8_t>>> LastChunks() const;

private:
  struct KemState {
    crypto::SecretBytes ephemeral_secret;
    ByteVector ephemeral_public;
  };

  Roe<KemState> NewEphemeralKem();
  Roe<std::vector<uint8_t>> EncodeHello(MshMessageType type, const KemState& kem);
  /** The payload and the shared secret this side encapsulated to the peer's hello key. */
  struct LocalPayload {
    MshPayload payload;
    KemSharedSecret shared_secret;
  };
  Roe<LocalPayload> BuildLocalPayload(const KemState& kem, const ByteVector& remote_kem_pk);
  Roe<void> SendMessage(MshMessageType type, std::span<const uint8_t> body);
  /** Marks the handshake complete, then runs on_complete_ (which may destroy `this`). */
  Roe<void> Finish(Roe<MshAdpEstablished> outcome);
  Roe<void> Fail(std::string message);
  Roe<void> Fail(int32_t code, std::string message);
  /** A hello that did not decode: kErrUnsupportedVersion when it names another version, else kErrPeerMessage. */
  Roe<void> FailHello(std::span<const uint8_t> body, const Error& error);
  Roe<void> MaybeComplete();
  /** Responder: `type` / `body` is the message it last answered, sent again (its reply was lost). */
  bool IsRepeatOfLastAnswered(MshMessageType type, std::span<const uint8_t> body) const;

  Role role_;
  MshIdentity identity_;
  SendWire send_;
  CompleteHandler on_complete_;
  bool over_carrier_ = false;
  bool complete_ = false;
  bool started_ = false;

  std::optional<KemState> local_kem_;
  std::optional<MshHello> remote_hello_;
  std::optional<uint8_t> remote_hello_version_;
  std::optional<MshPayload> remote_payload_;
  std::vector<ByteVector> transcript_;
  std::optional<KemSharedSecret> client_ss_;
  std::optional<crypto::SecretBytes> master_ikm_;
  /** Over a carrier only: the last message sent, its type and body. */
  std::optional<MshMessageType> last_type_;
  ByteVector last_body_;
  /** Responder: the last message it answered. */
  std::optional<MshMessageType> answered_type_;
  ByteVector answered_body_;
};

} // namespace pp::amp
