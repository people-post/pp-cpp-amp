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

// The pre-session budget (A-ADV-01, docs/HOST_API.md "Budgets"): what an Endpoint takes from strangers before any
// handshake, per source and per association. Off unless set; the packets here are the ones anyone can make (the
// pre-session HMAC key is public), so the budget is all that stands between a flood and the handshake's work.

namespace pp::adp {
namespace {

PeerKey AcceptKey() {
  PeerKey k;
  k.bytes.fill(0x5A);
  return k;
}

struct Node {
  std::shared_ptr<VirtualClock> clock = std::make_shared<VirtualClock>(1'000'000);
  std::shared_ptr<MemoryDatagramHub> hub = MemoryDatagramIo::MakeHub();
  IpEndpoint addr = IpEndpoint::V4(10, 0, 0, 2, 2000);
  std::shared_ptr<MemoryDatagramIo> io = std::make_shared<MemoryDatagramIo>(hub, addr);
  std::unique_ptr<Endpoint> ep = std::make_unique<Endpoint>(io, clock);
  std::shared_ptr<int> accepted = std::make_shared<int>(0);
  uint8_t next_assoc = 1;

  Node() {
    ep->SetAcceptKey(AcceptKey());
    ep->SetAcceptEnabled(true);
    ep->SetAcceptHandler([accepted = accepted](std::shared_ptr<Connection>) { ++*accepted; });
  }

  /** A stranger's socket at `from`. */
  std::shared_ptr<MemoryDatagramIo> Stranger(const IpEndpoint& from) {
    return std::make_shared<MemoryDatagramIo>(hub, from);
  }

  /** A pre-session packet for association `assoc`, as anyone can make one. */
  std::vector<uint8_t> Plain(const uint8_t assoc, const uint32_t seq = 1) const {
    WirePacket pkt;
    pkt.type = PacketType::PlainBestEffort;
    pkt.assoc.bytes.fill(assoc);
    pkt.seq = seq;
    pkt.timestamp_ms = static_cast<uint32_t>(static_cast<uint64_t>(clock->NowMs()) & 0xffffffffull);
    pkt.payload = {1, 2, 3};
    auto encoded = WireCodec::Encode(pkt);
    EXPECT_TRUE(encoded);
    auto sealed = HmacBinder(AcceptKey()).Seal(*encoded);
    EXPECT_TRUE(sealed);
    return *sealed;
  }

  /** `n` packets from `stranger`, each for an association nobody has made yet. */
  void NewAssociations(MemoryDatagramIo& stranger, const int n) {
    for (int i = 0; i < n; ++i) {
      ASSERT_TRUE(stranger.SendTo(addr, Plain(next_assoc++)));
    }
    ep->Pump();
  }
};

IpEndpoint V6(const uint8_t sixth_byte, const uint8_t last_byte, const uint16_t port) {
  IpEndpoint e;
  e.family = IpEndpoint::Family::V6;
  e.addr = {0x20, 0x01, 0x0d, 0xb8, 0, sixth_byte, 0, 0, 0, 0, 0, 0, 0, 0, 0, last_byte};
  e.port = port;
  return e;
}

class PreSessionBudgetTest : public ::testing::Test {
protected:
  void SetUp() override { ASSERT_GE(sodium_init(), 0); }
};

TEST_F(PreSessionBudgetTest, OffByDefaultEveryStrangerIsTaken) {
  Node n;
  auto stranger = n.Stranger(IpEndpoint::V4(192, 0, 2, 1, 4000));
  n.NewAssociations(*stranger, 20);
  EXPECT_EQ(*n.accepted, 20);
  EXPECT_EQ(n.ep->Stats().rx_over_source_budget, 0u);
  EXPECT_EQ(n.ep->Stats().rx_over_association_budget, 0u);
}

TEST_F(PreSessionBudgetTest, OneSourceStartsAtMostItsBudgetAWindow) {
  Node n;
  n.ep->SetPreSessionBudget({.per_source = 3, .window_ms = 1000});
  auto x = n.Stranger(IpEndpoint::V4(192, 0, 2, 1, 4000));
  auto y = n.Stranger(IpEndpoint::V4(192, 0, 2, 2, 4000));

  n.NewAssociations(*x, 5);
  EXPECT_EQ(*n.accepted, 3);
  EXPECT_EQ(n.ep->Stats().rx_over_source_budget, 2u);

  n.NewAssociations(*y, 3);
  EXPECT_EQ(*n.accepted, 6) << "another source has its own budget";

  n.clock->Advance(1000);
  n.NewAssociations(*x, 3);
  EXPECT_EQ(*n.accepted, 9) << "a new window";
}

// A source is its address: a sender picks its ports. An IPv6 sender holds a whole /64.
TEST_F(PreSessionBudgetTest, ASourceIsAnAddressOrAnIpv6Slash64) {
  Node n;
  n.ep->SetPreSessionBudget({.per_source = 2, .window_ms = 1000});
  auto port_1 = n.Stranger(IpEndpoint::V4(192, 0, 2, 1, 4000));
  auto port_2 = n.Stranger(IpEndpoint::V4(192, 0, 2, 1, 4001));
  n.NewAssociations(*port_1, 2);
  n.NewAssociations(*port_2, 2);
  EXPECT_EQ(*n.accepted, 2);

  auto same_64_a = n.Stranger(V6(1, 0x0a, 5000));
  auto same_64_b = n.Stranger(V6(1, 0x0b, 5000));
  auto other_64 = n.Stranger(V6(2, 0x0a, 5000));
  n.NewAssociations(*same_64_a, 2);
  n.NewAssociations(*same_64_b, 2);
  EXPECT_EQ(*n.accepted, 4);
  n.NewAssociations(*other_64, 2);
  EXPECT_EQ(*n.accepted, 6);
  EXPECT_EQ(n.ep->Stats().rx_over_source_budget, 4u);
}

// The count itself is bounded: past max_sources in a window, a further source waits for the next window.
TEST_F(PreSessionBudgetTest, MoreSourcesThanAWindowCountsWaitForTheNext) {
  Node n;
  n.ep->SetPreSessionBudget({.per_source = 5, .max_sources = 2, .window_ms = 1000});
  auto a = n.Stranger(IpEndpoint::V4(192, 0, 2, 1, 4000));
  auto b = n.Stranger(IpEndpoint::V4(192, 0, 2, 2, 4000));
  auto c = n.Stranger(IpEndpoint::V4(192, 0, 2, 3, 4000));
  n.NewAssociations(*a, 1);
  n.NewAssociations(*b, 1);
  n.NewAssociations(*c, 1);
  EXPECT_EQ(*n.accepted, 2);
  n.clock->Advance(1000);
  n.NewAssociations(*c, 1);
  EXPECT_EQ(*n.accepted, 3);
}

// An association takes only so many plain datagrams before it has keys; the rest are dropped unread.
TEST_F(PreSessionBudgetTest, AnAssociationTakesItsBudgetOfPlainDatagramsBeforeKeys) {
  Node n;
  n.ep->SetPreSessionBudget({.per_association = 4});
  auto x = n.Stranger(IpEndpoint::V4(192, 0, 2, 1, 4000));
  for (uint32_t seq = 1; seq <= 10; ++seq) {
    ASSERT_TRUE(x->SendTo(n.addr, n.Plain(0x42, seq)));
  }
  n.ep->Pump();
  EXPECT_EQ(*n.accepted, 1);
  // The first made the association; the next four were its budget.
  EXPECT_EQ(n.ep->Stats().rx_over_association_budget, 5u);
}

TEST_F(PreSessionBudgetTest, WithoutAnAssociationBudgetItsPlainDatagramsAreAllRead) {
  Node n;
  auto x = n.Stranger(IpEndpoint::V4(192, 0, 2, 1, 4000));
  for (uint32_t seq = 1; seq <= 10; ++seq) {
    ASSERT_TRUE(x->SendTo(n.addr, n.Plain(0x42, seq)));
  }
  n.ep->Pump();
  EXPECT_EQ(n.ep->Stats().rx_over_association_budget, 0u);
}

} // namespace
} // namespace pp::adp
