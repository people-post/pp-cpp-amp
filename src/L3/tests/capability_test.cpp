#include "amp/L2/SessionControl.h"
#include "amp/L3/Capability.h"

#include <gtest/gtest.h>

#include <algorithm>

namespace pp::amp {
namespace {

TEST(CapabilityTest, EncodeDecodeRoundTrip) {
  CapabilityPayload payload;
  payload.local_peer_id = "QmTestPeer";
  payload.listen_multiaddrs = {"/ip4/127.0.0.1/udp/4001/adp/2/p2p/QmTestPeer"};
  payload.protocols = {"/test/chat/1.0.0", "/test/call-media/1.0.0"};
  payload.amp_wire = 2;
  payload.node_version = "4.1.0";
  payload.features = {"hop_data_lane", "standby_keepalive"};

  auto wire = CapabilityCodec::Encode(payload);
  ASSERT_TRUE(static_cast<bool>(wire));
  EXPECT_FALSE(SessionControlCodec::LooksLike(*wire)) << "never taken for session control (channel 0's other message)";
  auto decoded = CapabilityCodec::Decode(*wire);
  ASSERT_TRUE(static_cast<bool>(decoded)) << decoded.error().message;
  EXPECT_EQ(decoded->local_peer_id, payload.local_peer_id);
  EXPECT_EQ(decoded->listen_multiaddrs, payload.listen_multiaddrs);
  EXPECT_EQ(decoded->protocols, payload.protocols);
  EXPECT_EQ(decoded->amp_wire, 2);
  EXPECT_EQ(decoded->node_version, "4.1.0");
  EXPECT_EQ(decoded->features, payload.features);

  // A later version's extra fields are ignored, not refused.
  auto with_later_fields = *wire;
  with_later_fields.insert(with_later_fields.end(), {0x01, 0x02, 0x03});
  auto later = CapabilityCodec::Decode(with_later_fields);
  ASSERT_TRUE(static_cast<bool>(later)) << later.error().message;
  EXPECT_EQ(later->features, payload.features);
  EXPECT_TRUE(later->amp_features.empty()) << "bytes that are no list are not Amp's features";
}

// Amp's own features (v8.2) follow the host's, only when there are any: an offer without them is a v8.1 one, byte for
// byte; one with them reads the same to a v8.1 reader (it stops after `features`).
TEST(CapabilityTest, AmpFeaturesAreAppendedOnlyWhenThereAreAny) {
  CapabilityPayload payload;
  payload.local_peer_id = "QmTestPeer";
  payload.features = {"hop_data_lane"};
  auto plain = CapabilityCodec::Encode(payload);
  ASSERT_TRUE(static_cast<bool>(plain));
  payload.amp_features = {"amp-receiver-reports/1"};
  auto with_amp = CapabilityCodec::Encode(payload);
  ASSERT_TRUE(static_cast<bool>(with_amp));
  ASSERT_GT(with_amp->size(), plain->size());
  EXPECT_TRUE(std::equal(plain->begin(), plain->end(), with_amp->begin())) << "the v8.1 offer, then the list";
  auto decoded = CapabilityCodec::Decode(*with_amp);
  ASSERT_TRUE(static_cast<bool>(decoded));
  EXPECT_EQ(decoded->features, payload.features);
  EXPECT_EQ(decoded->amp_features, payload.amp_features);
  auto later = *with_amp;
  later.insert(later.end(), {0x09, 0x09}); // a later release's field after them
  auto decoded_later = CapabilityCodec::Decode(later);
  ASSERT_TRUE(static_cast<bool>(decoded_later));
  EXPECT_EQ(decoded_later->amp_features, payload.amp_features);
}

// The retired offer versions (1: before the offer said what the node runs; 3: that, alone) are refused, as is an
// offer cut short.
TEST(CapabilityTest, ARetiredOrShortOfferIsRefused) {
  CapabilityPayload payload;
  payload.local_peer_id = "QmTestPeer";
  auto wire = CapabilityCodec::Encode(payload);
  ASSERT_TRUE(static_cast<bool>(wire));
  for (const uint8_t retired : {uint8_t{1}, uint8_t{3}}) {
    auto old = *wire;
    old[0] = retired;
    EXPECT_FALSE(static_cast<bool>(CapabilityCodec::Decode(old))) << int(retired);
  }
  auto cut = *wire;
  cut.resize(cut.size() - 3);
  EXPECT_FALSE(static_cast<bool>(CapabilityCodec::Decode(cut)));
}

} // namespace
} // namespace pp::amp
