#include "amp/L2/SessionKeys.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <string>

namespace pp::amp {
namespace {

TEST(SessionKeysTest, TranscriptHashDeterministic) {
  std::vector<ByteVector> parts = {ByteVector{'a', 'b'}, ByteVector{'c'}};
  auto h1 = SessionKeys::TranscriptHash(parts);
  auto h2 = SessionKeys::TranscriptHash(parts);
  ASSERT_TRUE(static_cast<bool>(h1));
  ASSERT_TRUE(static_cast<bool>(h2));
  EXPECT_EQ(*h1, *h2);
  EXPECT_EQ(h1->size(), 32u);
}

TEST(SessionKeysTest, DeriveDirectionalKeysDiffer) {
  ByteVector master(32, 0x11);
  ByteVector transcript(32, 0x22);
  auto initiator = SessionKeys::Derive(master, transcript, true, 1);
  auto responder = SessionKeys::Derive(master, transcript, false, 1);
  ASSERT_TRUE(static_cast<bool>(initiator));
  ASSERT_TRUE(static_cast<bool>(responder));
  EXPECT_TRUE(initiator->k_assoc == responder->k_assoc);
  EXPECT_FALSE(initiator->k_send == responder->k_send);
  EXPECT_TRUE(initiator->k_send == responder->k_recv);
  EXPECT_TRUE(initiator->k_recv == responder->k_send);
}

TEST(SessionKeysTest, RekeyChangesSendRecv) {
  ByteVector master(32, 0x33);
  ByteVector transcript(32, 0x44);
  auto epoch1 = SessionKeys::Derive(master, transcript, true, 1);
  auto epoch2 = SessionKeys::Derive(master, transcript, true, 2);
  ASSERT_TRUE(static_cast<bool>(epoch1));
  ASSERT_TRUE(static_cast<bool>(epoch2));
  EXPECT_TRUE(epoch1->k_assoc == epoch2->k_assoc);
  EXPECT_FALSE(epoch1->k_send == epoch2->k_send);
}

TEST(SessionKeysTest, RejectEmptyMasterIkm) {
  ByteVector transcript(32, 0x55);
  EXPECT_FALSE(static_cast<bool>(SessionKeys::Derive(ByteVector{}, transcript, true, 1)));
}

TEST(SessionKeysTest, RejectBadTranscriptHashSize) {
  ByteVector master(32, 0x66);
  EXPECT_FALSE(static_cast<bool>(SessionKeys::Derive(master, ByteVector{1, 2, 3}, true, 1)));
}

TEST(SessionKeysTest, AssocKeyDiffersFromDirectionalKeys) {
  ByteVector master(32, 0x77);
  ByteVector transcript(32, 0x88);
  auto material = SessionKeys::Derive(master, transcript, true, 1);
  ASSERT_TRUE(static_cast<bool>(material));
  EXPECT_FALSE(material->k_assoc == material->k_send);
  EXPECT_FALSE(material->k_assoc == material->k_recv);
}

TEST(SessionKeysTest, GoldenTranscriptHash) {
  const ByteVector part_a{'a', 'm', 'p'};
  const ByteVector part_b{'m', 's', 'h'};
  auto hash = SessionKeys::TranscriptHash({part_a, part_b});
  ASSERT_TRUE(static_cast<bool>(hash));
  EXPECT_EQ(hash->size(), 32u);
  const ByteVector expected = {0xae, 0xec, 0x57, 0x28, 0xee, 0x7b, 0x7d, 0xea, 0x49, 0x16, 0xd8,
                               0xab, 0x6e, 0x48, 0xcd, 0x00, 0xda, 0x48, 0x43, 0xae, 0x7f, 0xc6,
                               0x01, 0xc4, 0x2b, 0xda, 0xd5, 0xb0, 0xbe, 0x58, 0xab, 0x48};
  EXPECT_EQ(*hash, expected);
}

std::string Hex(const SessionKey& key) {
  std::string out;
  for (const uint8_t byte : key.View()) {
    char pair[3];
    std::snprintf(pair, sizeof(pair), "%02x", byte);
    out += pair;
  }
  return out;
}

// Fixed known answer for the session keys: a change to the salt, an info label or the input order fails here, not
// between two releases on the wire. Cross-checked with HKDF-SHA256 (RFC 5869) from Python's hmac and hashlib.
TEST(SessionKeysTest, GoldenDerive) {
  const ByteVector master(64, 0x42);
  const ByteVector transcript(32, 0x24);
  const std::string assoc = "5233022aca006061aa6cfcadeb358dc6cb71ae77d1a9d59d762e179dbb9c19bd";
  const std::string client_1 = "8289aeb1daa9dd0635d83a05e1cf0877c27575248b595755a36346a2057ee379";
  const std::string server_1 = "cb53bb8cde0cf7e31cedb2d23c349affda2ad75195bd0c96bbd2d96aaddfe61a";
  const std::string client_2 = "fb899ca156de7cbcbe78439e783ef26c30c924459809ab0b6a41f42879d5a94c";
  const std::string server_2 = "45960bda666526f0c8edbd43d3b5cf86b08739969882b1f168df21271dfa847d";

  auto initiator = SessionKeys::Derive(master, transcript, /*initiator=*/true, 1);
  ASSERT_TRUE(static_cast<bool>(initiator));
  EXPECT_EQ(Hex(initiator->k_assoc), assoc);
  EXPECT_EQ(Hex(initiator->k_send), client_1);
  EXPECT_EQ(Hex(initiator->k_recv), server_1);

  auto responder = SessionKeys::Derive(master, transcript, /*initiator=*/false, 2);
  ASSERT_TRUE(static_cast<bool>(responder));
  EXPECT_EQ(Hex(responder->k_assoc), assoc);
  EXPECT_EQ(Hex(responder->k_send), server_2);
  EXPECT_EQ(Hex(responder->k_recv), client_2);
}

} // namespace
} // namespace pp::amp
