#include "amp/L1/Clock.h"
#include "amp/L1/Endpoint.h"
#include "amp/L1/HmacBinder.h"
#include "amp/L1/IpNetworks.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/L1/Types.h"
#include "amp/L1/WireCodec.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <memory>
#include <string>
#include <vector>

// Heard from outside: an association whose peer is past this host's local networks (neither in a fixed local range
// nor in a network the host is attached to) took a fresh packet under its upgraded binder key. The endpoint keeps when
// that last happened, by family: what a failed dial or a lost link is read against (LinkEvent::heard_outside).

namespace pp::adp {
namespace {

IpEndpoint V6(const std::string& text, const uint16_t port = 4000) {
  auto prefix = ParseIpPrefix(text + "/128");
  EXPECT_TRUE(prefix) << text;
  if (prefix && prefix->family == IpEndpoint::Family::V4) { // an IPv4-mapped address: the prefix holds it unmapped
    const auto& a = prefix->addr;
    return IpEndpoint::V6({0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, a[0], a[1], a[2], a[3]}, port);
  }
  return IpEndpoint::V6(prefix ? prefix->addr : std::array<uint8_t, 16>{}, port);
}

TEST(IpNetworksTest, APrefixParsesWithItsHostBitsCleared) {
  auto v4 = ParseIpPrefix("203.0.113.77/24");
  ASSERT_TRUE(v4);
  EXPECT_EQ(v4->family, IpEndpoint::Family::V4);
  EXPECT_EQ(v4->length, 24);
  EXPECT_EQ(v4->addr[3], 0) << "host bits cleared";
  auto v6 = ParseIpPrefix("2001:db8:1:2::9/64");
  ASSERT_TRUE(v6);
  EXPECT_EQ(v6->family, IpEndpoint::Family::V6);
  EXPECT_EQ(v6->addr[15], 0);
  EXPECT_TRUE(ParseIpPrefix("198.51.100.7/32"));
  EXPECT_TRUE(ParseIpPrefix("2001:db8::1/128"));
}

TEST(IpNetworksTest, AMalformedOrEverythingPrefixIsRefused) {
  for (const char* bad :
       {"203.0.113.0", "203.0.113.0/", "203.0.113.0/x", "203.0.113.0/24x", "203.0.113/24", "203.0.113.0/33",
        "2001:db8::/129", "fe80::1%eth0/64", "nonsense/8", "0.0.0.0/0", "::/0", "203.0.113.0/0", "2001:db8::/0"}) {
    EXPECT_FALSE(ParseIpPrefix(bad)) << bad;
  }
}

TEST(IpNetworksTest, AnIPv4MappedPrefixIsTheIPv4PrefixUnderIt) {
  const auto mapped = ParseIpPrefix("::ffff:203.0.113.77/120");
  ASSERT_TRUE(mapped);
  EXPECT_EQ(*mapped, *ParseIpPrefix("203.0.113.0/24")) << "::ffff:a.b.c.d/(96+n) is a.b.c.d/n";
  EXPECT_TRUE(PrefixContains(*mapped, IpEndpoint::V4(203, 0, 113, 9, 1)));
  EXPECT_TRUE(PrefixContains(*mapped, V6("::ffff:203.0.113.9")));
  EXPECT_FALSE(PrefixContains(*mapped, IpEndpoint::V4(203, 0, 114, 9, 1)));
  EXPECT_EQ(*ParseIpPrefix("::ffff:203.0.113.77/128"), *ParseIpPrefix("203.0.113.77/32"));
  for (const char* bad : {"::ffff:203.0.113.0/96", "::ffff:0.0.0.0/96", "::ffff:203.0.113.0/129"}) {
    EXPECT_FALSE(ParseIpPrefix(bad)) << bad << ": every IPv4 address, or no prefix at all";
  }
}

TEST(IpNetworksTest, AListIsTakenWholeOrNotAtAll) {
  EXPECT_TRUE(ParseIpPrefixes({}));
  EXPECT_FALSE(ParseIpPrefixes({"203.0.113.0/24", "bad"})) << "one bad entry refuses the list";
  EXPECT_FALSE(ParseIpPrefixes({"203.0.113.0/24", "::/0"}));
  std::vector<std::string> many(kMaxAttachedNetworks, "203.0.113.0/24");
  EXPECT_TRUE(ParseIpPrefixes(many));
  many.push_back("198.51.100.0/24");
  EXPECT_FALSE(ParseIpPrefixes(many)) << "more than the bound";
}

TEST(IpNetworksTest, APrefixHoldsTheAddressesUnderIt) {
  const IpPrefix net = *ParseIpPrefix("203.0.113.0/25");
  EXPECT_TRUE(PrefixContains(net, IpEndpoint::V4(203, 0, 113, 1, 1)));
  EXPECT_TRUE(PrefixContains(net, IpEndpoint::V4(203, 0, 113, 127, 1)));
  EXPECT_FALSE(PrefixContains(net, IpEndpoint::V4(203, 0, 113, 128, 1)));
  EXPECT_TRUE(PrefixContains(net, V6("::ffff:203.0.113.5"))) << "an IPv4-mapped address by its IPv4 address";
  const IpPrefix net6 = *ParseIpPrefix("2001:db8:1:2::/64");
  EXPECT_TRUE(PrefixContains(net6, V6("2001:db8:1:2::abcd")));
  EXPECT_FALSE(PrefixContains(net6, V6("2001:db8:1:3::abcd")));
  EXPECT_FALSE(PrefixContains(net6, IpEndpoint::V4(203, 0, 113, 1, 1))) << "another family";
}

TEST(IpNetworksTest, TheFixedLocalRanges) {
  for (const IpEndpoint& local :
       {IpEndpoint::V4(10, 1, 2, 3, 1), IpEndpoint::V4(172, 16, 0, 1, 1), IpEndpoint::V4(172, 31, 255, 1, 1),
        IpEndpoint::V4(192, 168, 1, 1, 1), IpEndpoint::V4(169, 254, 1, 1, 1), IpEndpoint::V4(127, 0, 0, 1, 1),
        IpEndpoint::V4(100, 64, 0, 1, 1), IpEndpoint::V4(100, 127, 255, 1, 1), V6("::1"), V6("fe80::1"), V6("febf::1"),
        V6("fc00::1"), V6("fd12:3456::1"), V6("::ffff:10.0.0.1")}) {
    EXPECT_TRUE(IsInLocalRange(local));
  }
  for (const IpEndpoint& outside :
       {IpEndpoint::V4(172, 32, 0, 1, 1), IpEndpoint::V4(100, 128, 0, 1, 1), IpEndpoint::V4(11, 20, 1, 2, 1),
        IpEndpoint::V4(203, 0, 113, 1, 1), V6("2001:db8::1"), V6("fec0::1"), V6("::ffff:203.0.113.1")}) {
    EXPECT_FALSE(IsInLocalRange(outside));
  }
  EXPECT_EQ(EffectiveFamily(V6("::ffff:203.0.113.1")), IpEndpoint::Family::V4);
  EXPECT_EQ(EffectiveFamily(V6("2001:db8::1")), IpEndpoint::Family::V6);
}

TEST(IpNetworksTest, AnAttachedNetworkIsLocal) {
  const std::vector<IpPrefix> attached = {*ParseIpPrefix("2001:db8:1:2::/64"), *ParseIpPrefix("203.0.113.0/24")};
  EXPECT_FALSE(IsOutsideNetworks(V6("2001:db8:1:2::9"), attached)) << "the phone beside it, on its prefix";
  EXPECT_FALSE(IsOutsideNetworks(IpEndpoint::V4(203, 0, 113, 9, 1), attached)) << "a neighbour in its subnet";
  EXPECT_TRUE(IsOutsideNetworks(V6("2001:db8:9::1"), attached));
  EXPECT_TRUE(IsOutsideNetworks(IpEndpoint::V4(198, 51, 100, 1, 1), attached));
  EXPECT_FALSE(IsOutsideNetworks(IpEndpoint::V4(10, 0, 0, 1, 1), {})) << "the fixed ranges, with none attached";
}

PeerKey Key(const uint8_t v) {
  PeerKey k;
  k.bytes.fill(v);
  return k;
}

AssocId Aid(const uint8_t v) {
  AssocId id;
  id.bytes.fill(v);
  return id;
}

class HeardOutsideTest : public ::testing::Test {
protected:
  void SetUp() override { ASSERT_GE(sodium_init(), 0); }

  /** An association to `peer` that took its binder's upgrade (or not), on this host's endpoint. */
  std::shared_ptr<Connection> Open(const IpEndpoint& peer, const uint8_t id, const bool upgraded = true) {
    OpenParams op;
    op.key = Key(1);
    op.id = Aid(id);
    op.mint_id = false;
    op.peer = peer;
    op.reduce_rtx_until_authenticated = true; // authenticated only once its binder is upgraded, as a host's are
    auto conn = ep_->Open(op);
    EXPECT_TRUE(conn);
    if (conn && upgraded) {
      EXPECT_TRUE(static_cast<bool>((*conn)->UpgradeBinder(Key(2).bytes)));
    }
    return conn ? *conn : nullptr;
  }

  /** A fresh packet to `conn` from `from`, sealed with `key`, at the clock's now. */
  void Deliver(Connection& conn, const IpEndpoint& from, const uint8_t key = 2) {
    WirePacket pkt;
    pkt.type = PacketType::PlainBestEffort;
    pkt.assoc = conn.Id();
    pkt.seq = ++seq_;
    pkt.timestamp_ms = static_cast<uint32_t>(static_cast<uint64_t>(clock_->NowMs()) & 0xffffffffull);
    pkt.payload = {1};
    auto encoded = WireCodec::Encode(pkt);
    ASSERT_TRUE(encoded);
    auto sealed = HmacBinder(Key(key)).Seal(*encoded);
    ASSERT_TRUE(sealed);
    conn.HandleDatagram(from, *sealed, clock_->NowMs());
  }

  std::shared_ptr<VirtualClock> clock_ = std::make_shared<VirtualClock>(1'000'000);
  std::shared_ptr<MemoryDatagramHub> hub_ = MemoryDatagramIo::MakeHub();
  std::shared_ptr<MemoryDatagramIo> io_ = std::make_shared<MemoryDatagramIo>(hub_, IpEndpoint::V4(10, 0, 0, 2, 2000));
  std::unique_ptr<Endpoint> ep_ = std::make_unique<Endpoint>(io_, clock_);
  uint32_t seq_ = 0;
};

TEST_F(HeardOutsideTest, APacketFromOutsideSetsItsFamilysTime) {
  const IpEndpoint far = IpEndpoint::V4(203, 0, 113, 1, 4000);
  auto conn = Open(far, 1);
  EXPECT_EQ(ep_->LastHeardOutsideMs(IpEndpoint::Family::V4), 0) << "never";
  Deliver(*conn, far);
  EXPECT_EQ(ep_->LastHeardOutsideMs(IpEndpoint::Family::V4), clock_->NowMs());
  EXPECT_EQ(ep_->LastHeardOutsideMs(IpEndpoint::Family::V6), 0) << "only its family";

  clock_->Advance(500);
  const IpEndpoint far6 = V6("2001:db8:9::1");
  auto conn6 = Open(far6, 2);
  Deliver(*conn6, far6);
  EXPECT_EQ(ep_->LastHeardOutsideMs(IpEndpoint::Family::V6), clock_->NowMs());
  EXPECT_EQ(ep_->LastHeardOutsideMs(IpEndpoint::Family::V4), clock_->NowMs() - 500);
}

TEST_F(HeardOutsideTest, APacketFromALocalNetworkDoesNot) {
  const IpEndpoint lan = IpEndpoint::V4(10, 0, 0, 7, 4000);
  auto conn = Open(lan, 1);
  Deliver(*conn, lan);
  EXPECT_EQ(ep_->LastHeardOutsideMs(IpEndpoint::Family::V4), 0);

  ep_->SetAttachedNetworks({*ParseIpPrefix("2001:db8:1:2::/64"), *ParseIpPrefix("198.51.100.0/24")});
  const IpEndpoint phone = V6("2001:db8:1:2::9");
  auto conn6 = Open(phone, 2);
  Deliver(*conn6, phone);
  EXPECT_EQ(ep_->LastHeardOutsideMs(IpEndpoint::Family::V6), 0) << "a global address on this host's own prefix";
  const IpEndpoint neighbour = IpEndpoint::V4(198, 51, 100, 9, 4000);
  auto conn_n = Open(neighbour, 3);
  Deliver(*conn_n, neighbour);
  EXPECT_EQ(ep_->LastHeardOutsideMs(IpEndpoint::Family::V4), 0) << "a public address in this host's subnet";
}

TEST_F(HeardOutsideTest, APacketBeforeTheBindersUpgradeProvesNothing) {
  const IpEndpoint far = IpEndpoint::V4(203, 0, 113, 1, 4000);
  auto conn = Open(far, 1, /*upgraded=*/false);
  Deliver(*conn, far, /*key=*/1);
  EXPECT_EQ(ep_->LastHeardOutsideMs(IpEndpoint::Family::V4), 0) << "the pre-session key is anyone's";
  ASSERT_TRUE(static_cast<bool>(conn->UpgradeBinder(Key(2).bytes)));
  clock_->Advance(10);
  Deliver(*conn, far);
  EXPECT_EQ(ep_->LastHeardOutsideMs(IpEndpoint::Family::V4), clock_->NowMs());
}

TEST_F(HeardOutsideTest, EachPacketIsJudgedByTheNetworksHeldWhenItCame) {
  const IpEndpoint peer = IpEndpoint::V4(198, 51, 100, 9, 4000);
  auto conn = Open(peer, 1);
  Deliver(*conn, peer);
  const int64_t before_replace = clock_->NowMs();
  EXPECT_EQ(ep_->LastHeardOutsideMs(IpEndpoint::Family::V4), before_replace) << "outside, with none attached";

  ep_->SetAttachedNetworks({*ParseIpPrefix("198.51.100.0/24")}); // the host's interface came up in that subnet
  clock_->Advance(100);
  Deliver(*conn, peer);
  EXPECT_EQ(ep_->LastHeardOutsideMs(IpEndpoint::Family::V4), before_replace)
      << "judged again: now on a local network, and the time taken before stays";

  ep_->SetAttachedNetworks({});
  clock_->Advance(100);
  Deliver(*conn, peer);
  EXPECT_EQ(ep_->LastHeardOutsideMs(IpEndpoint::Family::V4), clock_->NowMs()) << "outside again";
}

TEST_F(HeardOutsideTest, APathChangeIsJudgedAgain) {
  const IpEndpoint lan = IpEndpoint::V4(192, 168, 1, 7, 4000);
  auto conn = Open(lan, 1);
  Deliver(*conn, lan);
  EXPECT_EQ(ep_->LastHeardOutsideMs(IpEndpoint::Family::V4), 0);
  clock_->Advance(10);
  const IpEndpoint moved = IpEndpoint::V4(203, 0, 113, 50, 5000);
  Deliver(*conn, moved); // its packets now come from past the LAN: the association moves there
  EXPECT_EQ(conn->PeerEndpoint(), moved);
  EXPECT_EQ(ep_->LastHeardOutsideMs(IpEndpoint::Family::V4), clock_->NowMs());
}

} // namespace
} // namespace pp::adp
