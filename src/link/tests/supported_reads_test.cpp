#include "amp/L3/ChannelPolicy.h"
#include "amp/link/AmpGuest.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/RuntimeAccess.h"
#include "support/amp_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <future>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// v7.8's small reads (docs/HOST_API.md § v7.8): a link's snapshot by its handle, a link's keepalive tier, the local
// capability offer — what a relay and the tests read of a PeerLink today — and the guest's link-state reads.

namespace amp_test {
namespace {

using pp::amp::KeepaliveTier;
using pp::amp::LinkHandle;
using pp::amp::LinkPathKind;
using pp::amp::LinkSnapshotEx;
using pp::amp::PeerLinkPhase;
using pp::amp::TransportClass;

std::unique_ptr<AmpTestHarness> Harness() {
  EXPECT_GE(sodium_init(), 0);
  auto created = AmpTestHarness::Create();
  EXPECT_TRUE(created.isOk());
  return std::move(created.value());
}

void Turns(AmpTestHarness& h, const int n = 10, const int64_t ms = 20) {
  for (int i = 0; i < n; ++i) {
    (void)h.runtime_a->Drive();
    (void)h.runtime_b->Drive();
    h.clock->Advance(ms);
  }
}

bool Associate(AmpTestHarness& h) {
  bool done = false;
  bool ok = false;
  h.runtime_a->EnsureAssociation("b", [&](pp::amp::LinkRoe r) {
    done = true;
    ok = static_cast<bool>(r);
  });
  for (int i = 0; i < 500 && !done; ++i) {
    Turns(h, 1, 5);
  }
  return ok;
}

// A link's snapshot by its handle, on both ends: the dialer's names the dial key, the answerer's the peer (its
// inbound link has no dial key of the host's) — what the circuit relay read through WithLiveLink. Once the link is
// gone its handle reads nothing, published or not.
TEST(SupportedReadsTest, SnapshotOfALinkHandleNamesItsPeerUntilTheLinkGoes) {
  for (const bool published : {false, true}) {
    SCOPED_TRACE(published ? "published" : "not published");
    auto h = Harness();
    if (published) {
      h->runtime_a->PublishLinkState();
      h->runtime_b->PublishLinkState();
    }
    ASSERT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint("b", h->ma_b)));
    ASSERT_TRUE(Associate(*h));
    Turns(*h);

    const auto a_link = h->runtime_a->ConnectedLinkFor("b");
    ASSERT_TRUE(a_link.has_value());
    const std::optional<LinkSnapshotEx> a = h->runtime_a->SnapshotOf(*a_link);
    ASSERT_TRUE(a.has_value());
    EXPECT_TRUE(a->handle == *a_link);
    EXPECT_EQ(a->peer_id, h->peer_id_b);
    EXPECT_EQ(a->dial_key, "b");
    EXPECT_EQ(a->transport, TransportClass::Adp);
    EXPECT_EQ(a->path_kind, LinkPathKind::Direct);
    EXPECT_EQ(a->base.phase, PeerLinkPhase::Connected);
    EXPECT_TRUE(a->remote.has_value());

    const auto b_links = h->runtime_b->LinksOfPeer(h->peer_id_a);
    ASSERT_EQ(b_links.size(), 1u);
    const std::optional<LinkSnapshotEx> b = h->runtime_b->SnapshotOf(b_links.front().handle);
    ASSERT_TRUE(b.has_value());
    EXPECT_EQ(b->peer_id, h->peer_id_a);
    EXPECT_EQ(b->base.phase, PeerLinkPhase::Connected);
    // The same answer off the lane (from the view while published, else the table between turns).
    const auto off_lane = std::async(std::launch::async, [&] { return h->runtime_b->SnapshotOf(b->handle); }).get();
    ASSERT_TRUE(off_lane.has_value());
    EXPECT_EQ(off_lane->peer_id, h->peer_id_a);

    LinkHandle stale = *a_link;
    ++stale.generation;
    EXPECT_FALSE(h->runtime_a->SnapshotOf(stale).has_value()) << "another generation of the link is not it";
    EXPECT_FALSE(h->runtime_a->SnapshotOf(LinkHandle{}).has_value());

    EXPECT_EQ(h->runtime_a->RequestDropLink("b"), 1u);
    Turns(*h);
    EXPECT_FALSE(h->runtime_a->SnapshotOf(*a_link).has_value());
    EXPECT_FALSE(std::async(std::launch::async, [&] { return h->runtime_a->SnapshotOf(*a_link); }).get().has_value());
  }
}

// The keepalive tier a link keeps, in its snapshot: the host's mark, and an open channel's policy, as the link reads it.
TEST(SupportedReadsTest, ASnapshotSaysTheLinksKeepaliveTier) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoint("b", h->ma_b)));
  ASSERT_TRUE(Associate(*h));
  const auto link = rt.ConnectedLinkFor("b");
  ASSERT_TRUE(link.has_value());
  auto tier = [&] {
    const auto snap = rt.SnapshotOf(*link);
    EXPECT_TRUE(snap.has_value());
    const auto* live = pp::amp::RuntimeAccess::Links(rt).FindLink("b");
    EXPECT_NE(live, nullptr);
    if (snap && live) {
      EXPECT_EQ(snap->keepalive_tier, live->GetKeepaliveTier()) << "the snapshot reads the link";
      EXPECT_EQ(rt.SnapshotByDialKey("b").keepalive_tier, snap->keepalive_tier);
    }
    return snap ? snap->keepalive_tier : KeepaliveTier::None;
  };
  EXPECT_EQ(tier(), KeepaliveTier::None);
  rt.MarkWarm("b");
  EXPECT_EQ(tier(), KeepaliveTier::Warm);
  rt.MarkHot("b");
  EXPECT_EQ(tier(), KeepaliveTier::Hot);
  rt.ClearWarm("b");
  EXPECT_EQ(tier(), KeepaliveTier::None);

  // A channel whose policy asks for a keepalive holds the link at its tier.
  pp::amp::ChannelPolicy hot = pp::amp::ControlJsonChannelPolicy();
  hot.keepalive = KeepaliveTier::Hot;
  bool opened = false;
  rt.OpenChannel("b", "/test/supported-reads/hot", hot, [&](pp::amp::ChannelRoe r) { opened = static_cast<bool>(r); });
  Turns(*h);
  ASSERT_TRUE(opened);
  EXPECT_EQ(tier(), KeepaliveTier::Hot);
  EXPECT_EQ(LinkSnapshotEx{}.keepalive_tier, KeepaliveTier::None) << "no link: None";
}

// A channel raises and lowers the tier it holds its link at while it lasts (ChannelSession::SetKeepaliveTier): a
// request kept waiting for its answer holds the link up, then lets it go; the host's mark is left as it was.
TEST(SupportedReadsTest, AChannelRaisesAndLowersTheTierItHoldsItsLinkAt) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoint("b", h->ma_b)));
  ASSERT_TRUE(Associate(*h));
  const auto tier = [&] { return rt.SnapshotByDialKey("b").keepalive_tier; };
  std::optional<uint32_t> channel;
  rt.OpenChannel("b", "/test/supported-reads/held", pp::amp::ControlJsonChannelPolicy(), [&](pp::amp::ChannelRoe r) {
    if (r) {
      channel = *r;
    }
  });
  Turns(*h);
  ASSERT_TRUE(channel.has_value());
  auto session = rt.BindChannel("b", *channel, pp::amp::ControlJsonChannelPolicy(),
                                [](pp::Roe<std::vector<uint8_t>>) { return true; });
  ASSERT_TRUE(session);
  EXPECT_EQ(tier(), KeepaliveTier::None);

  ASSERT_TRUE(static_cast<bool>(session->SetKeepaliveTier(KeepaliveTier::Warm)));
  EXPECT_EQ(tier(), KeepaliveTier::Warm);
  ASSERT_TRUE(static_cast<bool>(session->SetKeepaliveTier(KeepaliveTier::None)));
  EXPECT_EQ(tier(), KeepaliveTier::None);

  rt.MarkHot("b");
  ASSERT_TRUE(static_cast<bool>(session->SetKeepaliveTier(KeepaliveTier::Warm)));
  ASSERT_TRUE(static_cast<bool>(session->SetKeepaliveTier(KeepaliveTier::None)));
  EXPECT_EQ(tier(), KeepaliveTier::Hot) << "lowering the channel's tier leaves the host's mark";

  session->Close();
  EXPECT_FALSE(session->SetKeepaliveTier(KeepaliveTier::Warm).isOk()) << "closed";
}

// The capability offer this node makes, as the host set it, from the lane and off it.
TEST(SupportedReadsTest, LocalCapabilityIsWhatTheHostAdvertises) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  rt.SetLocalListenMultiaddrs({h->ma_a});
  rt.SetAdvertisedProtocols({"/test/a/1", "/test/b/1"});
  rt.SetAdvertisedNodeInfo("1.2.3", {"hop_data_lane"});

  const pp::amp::CapabilityPayload local = rt.LocalCapability();
  EXPECT_EQ(local.local_peer_id, h->peer_id_a);
  EXPECT_EQ(local.listen_multiaddrs, std::vector<std::string>{h->ma_a});
  EXPECT_EQ(local.protocols, (std::vector<std::string>{"/test/a/1", "/test/b/1"}));
  EXPECT_EQ(local.amp_wire, pp::adp::kWireVersion);
  EXPECT_EQ(local.node_version, "1.2.3");
  EXPECT_EQ(local.features, std::vector<std::string>{"hop_data_lane"});

  const auto off_lane = std::async(std::launch::async, [&] { return rt.LocalCapability(); }).get();
  EXPECT_EQ(off_lane.listen_multiaddrs, local.listen_multiaddrs);
  EXPECT_EQ(off_lane.protocols, local.protocols);

  // What a peer learns of it (the disclosure policy aside): B reads A's offer as A makes it.
  ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoint("b", h->ma_b)));
  ASSERT_TRUE(Associate(*h));
  Turns(*h);
  const auto remote = h->runtime_b->RemoteCapability(h->peer_id_a);
  ASSERT_TRUE(remote.has_value());
  EXPECT_EQ(remote->protocols, local.protocols);
  EXPECT_EQ(remote->listen_multiaddrs, local.listen_multiaddrs);
}

// The guest's link-state reads answer as the runtime's.
TEST(SupportedReadsTest, TheGuestReadsTheLinkStateAsTheRuntime) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  const pp::amp::AmpGuest guest = rt.Guest();
  ASSERT_TRUE(static_cast<bool>(guest.RegisterEndpoints("b", {h->ma_b})));
  EXPECT_FALSE(guest.IsReachable(h->peer_id_b));
  EXPECT_EQ(guest.GetLinkSnapshot("b").phase, PeerLinkPhase::Idle);
  ASSERT_TRUE(Associate(*h));
  Turns(*h);

  EXPECT_TRUE(guest.IsReachable(h->peer_id_b));
  EXPECT_EQ(guest.PreferredMultiaddr("b"), rt.PreferredMultiaddr("b"));
  EXPECT_EQ(guest.PreferredMultiaddr("b"), std::optional<std::string>(h->ma_b));
  EXPECT_EQ(guest.HeldMultiaddr("b"), rt.HeldMultiaddr("b"));
  EXPECT_EQ(guest.HeldMultiaddr(h->peer_id_b), std::optional<std::string>(h->ma_b));
  EXPECT_EQ(guest.GetLinkSnapshot("b").phase, PeerLinkPhase::Connected);
  EXPECT_EQ(guest.SnapshotByPeerId(h->peer_id_b).base.phase, PeerLinkPhase::Connected);
  EXPECT_EQ(guest.SnapshotByPeerId(h->peer_id_b, TransportClass::Carrier).transport, TransportClass::Adp)
      << "no carrier link: the ADP one";
  const auto links = guest.LinksOfPeer(h->peer_id_b);
  ASSERT_EQ(links.size(), 1u);
  const auto snap = guest.SnapshotOf(links.front().handle);
  ASSERT_TRUE(snap.has_value());
  EXPECT_EQ(snap->peer_id, h->peer_id_b);
  EXPECT_EQ(snap->dial_key, "b");
}

} // namespace
} // namespace amp_test
