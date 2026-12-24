#include "amp/link/Types.h"

#include "amp/L2/MshHandshake.h"
#include "amp/L2/MshMessages.h"

#include "crypto/MlDsa.h"
#include "crypto/MlKem.h"
#include "crypto/Secret.h"

#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>

namespace pp::amp {
namespace {

crypto::MlDsaKeyPair NewKeys() {
  auto keys = crypto::MlDsa::GenerateKeyPair();
  if (!keys) {
    throw std::runtime_error("keygen failed");
  }
  return std::move(*keys);
}

MshIdentity SignerIdentity() {
  auto keys = NewKeys();
  auto identity = MshIdentity::FromSecretKey(crypto::SecretBytes::Take(std::move(keys.secret_key)), keys.public_key);
  if (!identity) {
    throw std::runtime_error(identity.error().message);
  }
  return std::move(*identity);
}

ByteVector SignMessage() {
  auto kem = crypto::MlKem::GenerateKeyPair();
  if (!kem) {
    throw std::runtime_error("kem keygen failed");
  }
  auto message = MshMessages::BuildIdentitySignMessage(kem->public_key);
  if (!message) {
    throw std::runtime_error(message.error().message);
  }
  return std::move(*message);
}

bool Verifies(const MshIdentity& identity, const ByteVector& message, const ByteVector& signature) {
  auto ok = crypto::MlDsa::Verify(identity.ml_dsa_public_key, message, signature);
  return ok && *ok;
}

// The prefix is part of what each peer verifies: a change here is a change on the wire.
TEST(MshIdentitySignerTest, TheSignMessageShapeIsFixed) {
  EXPECT_EQ(kMshIdentitySignPrefix, "noise-libp2p-static-key:");
  EXPECT_EQ(kMshIdentitySignMessageBytes, 24u + 1184u);
  const ByteVector message = SignMessage();
  EXPECT_EQ(message.size(), kMshIdentitySignMessageBytes);
  EXPECT_TRUE(IsMshIdentitySignMessage(message));
}

TEST(MshIdentitySignerTest, OtherBytesAreNotTheSignMessage) {
  const ByteVector message = SignMessage();
  EXPECT_FALSE(IsMshIdentitySignMessage({}));
  EXPECT_FALSE(IsMshIdentitySignMessage(std::span<const uint8_t>(message).first(kMshIdentitySignPrefix.size())));
  EXPECT_FALSE(IsMshIdentitySignMessage(std::span<const uint8_t>(message).first(message.size() - 1)));
  ByteVector longer = message;
  longer.push_back(0x00);
  EXPECT_FALSE(IsMshIdentitySignMessage(longer));
  ByteVector other_prefix = message;
  other_prefix[0] ^= 0x01;
  EXPECT_FALSE(IsMshIdentitySignMessage(other_prefix));
}

TEST(MshIdentitySignerTest, FromSecretKeyRefusesKeysOfTheWrongSize) {
  auto keys = NewKeys();
  EXPECT_FALSE(static_cast<bool>(
      MshIdentity::FromSecretKey(crypto::SecretBytes::CopyOf(ByteVector(100, 0x01)), keys.public_key)));
  EXPECT_FALSE(
      static_cast<bool>(MshIdentity::FromSecretKey(crypto::SecretBytes::CopyOf(ByteVector{}), keys.public_key)));
  EXPECT_FALSE(static_cast<bool>(
      MshIdentity::FromSecretKey(crypto::SecretBytes::CopyOf(keys.secret_key), ByteVector(100, 0x02))));
  EXPECT_TRUE(
      static_cast<bool>(MshIdentity::FromSecretKey(crypto::SecretBytes::CopyOf(keys.secret_key), keys.public_key)));
}

TEST(MshIdentitySignerTest, FromSecretKeySignsTheSignMessage) {
  const MshIdentity identity = SignerIdentity();
  EXPECT_TRUE(identity.ml_dsa_secret_key.empty()) << "the key is the signer's alone";
  const ByteVector message = SignMessage();
  auto signature = identity.sign(message);
  ASSERT_TRUE(static_cast<bool>(signature)) << signature.error().message;
  EXPECT_EQ(signature->size(), kMshIdentitySignatureBytes);
  EXPECT_TRUE(Verifies(identity, message, *signature));
}

// A copy of the identity is no way to have other bytes signed with the device key.
TEST(MshIdentitySignerTest, FromSecretKeyRefusesToSignOtherBytes) {
  const MshIdentity identity = SignerIdentity();
  const ByteVector message = SignMessage();
  EXPECT_FALSE(static_cast<bool>(identity.sign({})));
  EXPECT_FALSE(static_cast<bool>(identity.sign(ByteVector{'h', 'i'})));
  EXPECT_FALSE(static_cast<bool>(identity.sign(std::span<const uint8_t>(message).first(message.size() - 1))));
  ByteVector longer = message;
  longer.push_back(0x00);
  EXPECT_FALSE(static_cast<bool>(identity.sign(longer)));
  ByteVector other_prefix = message;
  other_prefix[3] ^= 0x20;
  EXPECT_FALSE(static_cast<bool>(identity.sign(other_prefix)));
}

TEST(MshIdentitySignerTest, ACopyOutlivesTheIdentityItWasCopiedFrom) {
  std::optional<MshIdentity> copy;
  {
    const MshIdentity identity = SignerIdentity();
    copy = identity;
  }
  const ByteVector message = SignMessage();
  auto signature = copy->sign(message);
  ASSERT_TRUE(static_cast<bool>(signature)) << signature.error().message;
  EXPECT_TRUE(Verifies(*copy, message, *signature));
}

// The deprecated two-member form still builds and still works, until the next major.
TEST(MshIdentitySignerTest, TheTwoKeyFormStillBuildsAndHandshakes) {
  auto a = NewKeys();
  auto b = NewKeys();
  const MshIdentity initiator{a.secret_key, a.public_key};
  const MshIdentity responder{b.secret_key, b.public_key};
  auto established = MshHandshake::Run(initiator, responder);
  ASSERT_TRUE(static_cast<bool>(established)) << established.error().message;
}

TEST(MshIdentitySignerTest, AHandshakeOfSignersCompletes) {
  auto established = MshHandshake::Run(SignerIdentity(), SignerIdentity());
  ASSERT_TRUE(static_cast<bool>(established)) << established.error().message;
}

TEST(MshIdentitySignerTest, TheSignerIsAskedOnceForTheSignMessageOnly) {
  const MshIdentity inner = SignerIdentity();
  auto calls = std::make_shared<std::atomic<int>>(0);
  MshIdentity counted;
  counted.ml_dsa_public_key = inner.ml_dsa_public_key;
  counted.sign = [inner, calls](std::span<const uint8_t> message) -> Roe<ByteVector> {
    calls->fetch_add(1);
    EXPECT_TRUE(IsMshIdentitySignMessage(message));
    return inner.sign(message);
  };
  auto established = MshHandshake::Run(counted, SignerIdentity());
  ASSERT_TRUE(static_cast<bool>(established)) << established.error().message;
  EXPECT_EQ(calls->load(), 1);
}

// When a signer is set the old field is not read, whatever it holds.
TEST(MshIdentitySignerTest, ASignerWinsOverTheSecretKeyField) {
  MshIdentity identity = SignerIdentity();
  identity.ml_dsa_secret_key = ByteVector(7, 0x01);
  auto established = MshHandshake::Run(identity, SignerIdentity());
  ASSERT_TRUE(static_cast<bool>(established)) << established.error().message;
}

TEST(MshIdentitySignerTest, ASignersErrorFailsTheHandshakeWithAmpsOwnText) {
  MshIdentity identity = SignerIdentity();
  identity.sign = [](std::span<const uint8_t>) -> Roe<ByteVector> { return Error("host-private detail 7f3a"); };
  auto established = MshHandshake::Run(identity, SignerIdentity());
  ASSERT_FALSE(static_cast<bool>(established));
  EXPECT_EQ(established.error().message.find("7f3a"), std::string::npos) << established.error().message;
}

TEST(MshIdentitySignerTest, ASignatureOfTheWrongSizeFailsTheHandshake) {
  MshIdentity identity = SignerIdentity();
  identity.sign = [](std::span<const uint8_t>) -> Roe<ByteVector> {
    return ByteVector(kMshIdentitySignatureBytes - 1, 0x01);
  };
  EXPECT_FALSE(static_cast<bool>(MshHandshake::Run(identity, SignerIdentity())));
}

// A signer holding another key is caught by this side, not left to the peer.
TEST(MshIdentitySignerTest, ASignerForAnotherKeyFailsTheHandshake) {
  MshIdentity identity = SignerIdentity();
  identity.sign = SignerIdentity().sign;
  auto established = MshHandshake::Run(identity, SignerIdentity());
  ASSERT_FALSE(static_cast<bool>(established));
  EXPECT_NE(established.error().message.find("does not verify"), std::string::npos) << established.error().message;
}

TEST(MshIdentitySignerTest, AnIdentityThatCannotSignIsRefused) {
  MshIdentity no_signer;
  no_signer.ml_dsa_public_key = SignerIdentity().ml_dsa_public_key;
  EXPECT_FALSE(static_cast<bool>(CheckMshIdentity(no_signer)));
  MshIdentity bad_public = SignerIdentity();
  bad_public.ml_dsa_public_key.pop_back();
  EXPECT_FALSE(static_cast<bool>(CheckMshIdentity(bad_public)));
  EXPECT_TRUE(static_cast<bool>(CheckMshIdentity(SignerIdentity())));
  EXPECT_FALSE(static_cast<bool>(MshHandshake::Run(no_signer, SignerIdentity())));
}

} // namespace
} // namespace pp::amp
