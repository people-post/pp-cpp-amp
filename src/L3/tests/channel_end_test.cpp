#include "amp/L3/ChannelMux.h"
#include "amp/L3/Types.h"

#include <gtest/gtest.h>

#include <optional>
#include <string>

// What a closed callback's reason means (docs/HOST_API.md, step 3c): every reason a channel ends with maps to a
// ChannelEndReason, and a peer's RESET keeps its code. The strings stay the log names.

namespace pp::amp {
namespace {

TEST(ChannelEndTest, EveryReasonAChannelEndsWithHasItsMeaning) {
  const struct {
    const char* reason;
    ChannelEndReason expected;
  } cases[] = {
      {"close", ChannelEndReason::Closed},
      {"reset", ChannelEndReason::Reset},
      {"peer_close", ChannelEndReason::PeerClosed},
      {"open rejected", ChannelEndReason::OpenRefused},
      {ChannelMux::kOpenRejectedNoHandler, ChannelEndReason::OpenRefusedNoHandler},
      {ChannelMux::kReadTimeoutReason, ChannelEndReason::ReadTimeout},
      {ChannelMux::kBadMessageReason, ChannelEndReason::BadMessage},
      {ChannelMux::kUnknownFrameTypeReason, ChannelEndReason::UnknownFrameType},
      {"write_failed", ChannelEndReason::WriteFailed},
      {ChannelMux::kLinkDroppedReason, ChannelEndReason::LinkDropped},
      {ChannelMux::kMuxDestroyedReason, ChannelEndReason::MuxDestroyed},
  };
  for (const auto& c : cases) {
    const ChannelEnd end = DescribeChannelEnd(c.reason);
    EXPECT_EQ(end.reason, c.expected) << c.reason;
    EXPECT_FALSE(end.reset_code.has_value()) << c.reason;
  }
}

// A v6 peer's plain "peer_reset" is still the default RESET; other codes come back as sent.
TEST(ChannelEndTest, APeersResetKeepsItsCode) {
  for (const uint32_t code : {ChannelMux::kResetCodeDefault, ChannelMux::kResetCodeUnknownFrameType, 7u, 4096u}) {
    const ChannelEnd end = DescribeChannelEnd(ChannelMux::PeerResetReason(code));
    EXPECT_EQ(end.reason, ChannelEndReason::PeerReset) << code;
    EXPECT_EQ(end.reset_code, std::optional<uint32_t>(code)) << ChannelMux::PeerResetReason(code);
  }
  EXPECT_EQ(DescribeChannelEnd(ChannelMux::kPeerResetReason).reset_code, std::optional(ChannelMux::kResetCodeDefault));
  const ChannelEnd other = DescribeChannelEnd("peer_reset: code other");
  EXPECT_EQ(other.reason, ChannelEndReason::PeerReset) << "a code past the ones the reason table keeps";
  EXPECT_FALSE(other.reset_code.has_value());
}

TEST(ChannelEndTest, NoReasonOrAnUnknownOneIsOther) {
  EXPECT_EQ(DescribeChannelEnd(nullptr).reason, ChannelEndReason::Other);
  EXPECT_EQ(DescribeChannelEnd("").reason, ChannelEndReason::Other);
  EXPECT_EQ(DescribeChannelEnd("a reason from a newer release").reason, ChannelEndReason::Other);
  EXPECT_EQ(DescribeChannelEnd("peer_reset: code x").reason, ChannelEndReason::Other) << "not a number";
}

TEST(ChannelEndTest, ItsTextIsTheReasonItself) {
  EXPECT_STREQ(DescribeChannelEnd(nullptr).text, "") << "never null";
  EXPECT_STREQ(DescribeChannelEnd("close").text, "close");
  EXPECT_STREQ(DescribeChannelEnd("a reason from a newer release").text, "a reason from a newer release");
}

} // namespace
} // namespace pp::amp
