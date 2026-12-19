#include "amp/L1/Clock.h"
#include "amp/L1/Endpoint.h"
#include "amp/L1/HmacBinder.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/L1/Types.h"
#include "amp/L1/WireCodec.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <memory>
#include <vector>

// An unasked inbound association (v9.12): its first datagram came from an endpoint this socket had sent nothing to in
// the last 10 minutes (Endpoint::kUnaskedWindowMs). A datagram, a corked one or a primer sent there first makes what
// comes back an answer. A host reads it as proof that it can be reached; a guess must never say unasked.

namespace pp::adp {
namespace {

PeerKey AcceptKey() {
  PeerKey k;
  k.bytes.fill(0x5A);
  return k;
}

AssocId Assoc(const uint8_t n) {
  AssocId id;
  id.bytes.fill(n);
  return id;
}

struct Node {
  std::shared_ptr<VirtualClock> clock = std::make_shared<VirtualClock>(1'000'000);
  std::shared_ptr<MemoryDatagramHub> hub = MemoryDatagramIo::MakeHub();
  IpEndpoint addr = IpEndpoint::V4(10, 0, 0, 2, 2000);
  std::shared_ptr<MemoryDatagramIo> io = std::make_shared<MemoryDatagramIo>(hub, addr);
  std::unique_ptr<Endpoint> ep = std::make_unique<Endpoint>(io, clock);

  Node() {
    ep->SetAcceptKey(AcceptKey());
    ep->SetAcceptEnabled(true);
  }

  std::vector<uint8_t> Plain(const uint8_t assoc) const {
    WirePacket pkt;
    pkt.type = PacketType::PlainBestEffort;
    pkt.assoc = Assoc(assoc);
    pkt.seq = 1;
    pkt.timestamp_ms = static_cast<uint32_t>(static_cast<uint64_t>(clock->NowMs()) & 0xffffffffull);
    pkt.payload = {1, 2, 3};
    auto encoded = WireCodec::Encode(pkt);
    EXPECT_TRUE(encoded);
    auto sealed = HmacBinder(AcceptKey()).Seal(*encoded);
    EXPECT_TRUE(sealed);
    return *sealed;
  }

  /** `from` opens association `assoc` here; whether the endpoint took it as unasked. */
  bool Unasked(const IpEndpoint& from, const uint8_t assoc) {
    MemoryDatagramIo remote(hub, from);
    EXPECT_TRUE(remote.SendTo(addr, Plain(assoc)));
    ep->Pump();
    auto conn = ep->Find(Assoc(assoc));
    EXPECT_NE(conn, nullptr) << "accepted";
    return conn && conn->UnaskedInbound();
  }
};

class UnaskedInboundTest : public ::testing::Test {
protected:
  void SetUp() override { ASSERT_GE(sodium_init(), 0); }
  Node node_;
};

TEST_F(UnaskedInboundTest, AStrangersFirstDatagramIsUnaskedAnAnswerIsNot) {
  const IpEndpoint stranger = IpEndpoint::V4(203, 0, 113, 1, 4001);
  EXPECT_TRUE(node_.Unasked(stranger, 1));

  const IpEndpoint answered = IpEndpoint::V4(203, 0, 113, 2, 4001);
  const std::vector<uint8_t> hello = {0x01, 0x02};
  ASSERT_TRUE(node_.ep->SendRaw(answered, std::span<const uint8_t>(hello)).isOk());
  EXPECT_TRUE(node_.ep->SentToWithin(answered, Endpoint::kUnaskedWindowMs));
  EXPECT_FALSE(node_.Unasked(answered, 2)) << "this socket sent there first: its NAT state may have let it in";

  const IpEndpoint same_host_other_port = IpEndpoint::V4(203, 0, 113, 2, 4002);
  EXPECT_TRUE(node_.Unasked(same_host_other_port, 3)) << "an endpoint is the address and the port";

  node_.clock->Advance(Endpoint::kUnaskedWindowMs + 1);
  EXPECT_FALSE(node_.ep->SentToWithin(answered, Endpoint::kUnaskedWindowMs));
  EXPECT_TRUE(node_.Unasked(answered, 4)) << "long enough ago that no NAT keeps the mapping";
}

TEST_F(UnaskedInboundTest, APrimerAndACorkedSendCountAsSent) {
  const IpEndpoint punched = IpEndpoint::V4(198, 51, 100, 7, 4001);
  ASSERT_TRUE(node_.ep->SendPrimer(punched, 2).isOk());
  EXPECT_FALSE(node_.Unasked(punched, 1)) << "a punch: what comes back is an answer";

  const IpEndpoint corked = IpEndpoint::V4(198, 51, 100, 8, 4001);
  const AssocId assoc = Assoc(9);
  node_.ep->CorkSends();
  ASSERT_TRUE(node_.ep->SendRaw(corked, std::vector<uint8_t>{1, 2}, &assoc).isOk());
  EXPECT_TRUE(node_.ep->SentToWithin(corked, Endpoint::kUnaskedWindowMs)) << "queued counts";
  node_.ep->FlushSends();
}

TEST_F(UnaskedInboundTest, OverTheCapEveryEndpointCountsAsSentForAWindow) {
  const std::vector<uint8_t> hello = {0x01};
  for (size_t i = 0; i <= Endpoint::kSentToCap; ++i) {
    const auto n = static_cast<uint32_t>(i);
    const IpEndpoint to = IpEndpoint::V4(100, 70, static_cast<uint8_t>(n >> 8), static_cast<uint8_t>(n), 4001);
    ASSERT_TRUE(node_.ep->SendRaw(to, std::span<const uint8_t>(hello)).isOk());
  }
  const IpEndpoint stranger = IpEndpoint::V4(203, 0, 113, 9, 4001);
  EXPECT_TRUE(node_.ep->SentToWithin(stranger, Endpoint::kUnaskedWindowMs)) << "forgotten: never a guess";
  EXPECT_FALSE(node_.Unasked(stranger, 1));
  node_.clock->Advance(Endpoint::kUnaskedWindowMs + 1);
  EXPECT_TRUE(node_.Unasked(stranger, 2));
}

} // namespace
} // namespace pp::adp
