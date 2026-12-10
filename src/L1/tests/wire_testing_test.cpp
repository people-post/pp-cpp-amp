#include "amp/L1/Types.h"
#include "amp/L1/WireCodec.h"
#include "amp/testing/WireTesting.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

// The test-only encoder (amp/testing/WireTesting.h) writes the version negotiation datagram ADP itself decodes, so a
// host's test can fake a node of another wire version without copying the layout.
TEST(WireTestingTest, TheNegotiationAHostsTestFakesIsTheOneAdpReads) {
  std::vector<uint8_t> received(40);
  for (size_t i = 0; i < received.size(); ++i) {
    received[i] = static_cast<uint8_t>(i + 1);
  }
  const std::vector<uint8_t> versions{7, 9};
  const std::vector<uint8_t> reply = pp::amp::testing::EncodeVersionNegotiation(received, versions);
  ASSERT_FALSE(reply.empty());
  EXPECT_EQ(reply[0] >> 4, pp::adp::kVersionNegotiationNibble);
  const auto decoded = pp::adp::WireCodec::DecodeVersionNegotiation(reply);
  ASSERT_TRUE(decoded) << decoded.error().message;
  for (size_t i = 0; i < pp::adp::kVersionNegotiationEchoBytes; ++i) {
    EXPECT_EQ(decoded->echo[i], received[i]);
  }
  EXPECT_EQ(decoded->versions, versions);
}

TEST(WireTestingTest, TheMshVersionIsExportedAsTheOneTheHandshakeSpeaks) {
  EXPECT_EQ(pp::adp::kMshWireVersion, 1);
}
