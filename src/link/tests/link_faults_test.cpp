#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/Types.h"
#include "amp/link/AmpRuntime.h"
#include "amp/testing/LinkFaults.h"
#include "support/mesh_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <memory>
#include <optional>
#include <string>
#include <vector>

// The testing header's faults (amp/testing/LinkFaults.h, v7.8): a link's association lost below the link plane (told
// to the peer, or silently: a NAT rebind), and a channel closed by its mux with no session asked — what pp-cpp-mesh's
// tests did through FindLink(...)->ConnectionOrNull()->Close() and Mux()->CloseChannel.

namespace pbr::test {
namespace {

using pp::amp::ChannelEndReason;
using pp::amp::LinkDropReason;
using pp::amp::LinkEvent;
using pp::amp::LinkHandle;
using pp::amp::testing::AssociationLoss;
using pp::amp::testing::CloseChannelFromBelow;
using pp::amp::testing::LoseAssociation;

constexpr const char* kProto = "/test/link-faults/1";

std::unique_ptr<AmpMeshHarness> Harness() {
  EXPECT_GE(sodium_init(), 0);
  auto created = AmpMeshHarness::Create();
  EXPECT_TRUE(created.isOk());
  return std::move(created.value());
}

void Turns(AmpMeshHarness& h, const int n = 10, const int64_t ms = 20) {
  for (int i = 0; i < n; ++i) {
    (void)h.runtime_a->Drive();
    (void)h.runtime_b->Drive();
    h.clock->Advance(ms);
  }
}

std::optional<LinkHandle> Associate(AmpMeshHarness& h) {
  bool done = false;
  bool ok = false;
  h.runtime_a->EnsureAssociation("b", [&](pp::amp::LinkRoe r) {
    done = true;
    ok = static_cast<bool>(r);
  });
  for (int i = 0; i < 500 && !done; ++i) {
    Turns(h, 1, 5);
  }
  if (!ok) {
    return std::nullopt;
  }
  return h.runtime_a->ConnectedLinkFor("b");
}

/** Each side's Dropped events. */
struct Drops {
  std::vector<LinkEvent> a;
  std::vector<LinkEvent> b;
};
std::shared_ptr<Drops> WatchDrops(AmpMeshHarness& h) {
  auto drops = std::make_shared<Drops>();
  h.runtime_a->AddLinkEventListener([drops](const LinkEvent& e) {
    if (e.kind == LinkEvent::Kind::Dropped) {
      drops->a.push_back(e);
    }
  });
  h.runtime_b->AddLinkEventListener([drops](const LinkEvent& e) {
    if (e.kind == LinkEvent::Kind::Dropped) {
      drops->b.push_back(e);
    }
  });
  return drops;
}

// Told: both ends drop the link at once, as after a real close below the link plane (not a Requested drop).
TEST(LinkFaultsTest, AnAssociationLostAndToldDropsBothEnds) {
  auto h = Harness();
  ASSERT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint("b", h->ma_b)));
  const auto link = Associate(*h);
  ASSERT_TRUE(link.has_value());
  auto drops = WatchDrops(*h);

  EXPECT_TRUE(LoseAssociation(*h->runtime_a, *link, AssociationLoss::TellPeer));
  EXPECT_FALSE(LoseAssociation(*h->runtime_a, *link)) << "its association is gone already";
  Turns(*h);
  EXPECT_FALSE(h->runtime_a->SnapshotOf(*link).has_value());
  ASSERT_EQ(drops->a.size(), 1u);
  EXPECT_EQ(drops->a.front().reason, LinkDropReason::ConnectionClosed);
  EXPECT_TRUE(drops->a.front().was_connected);
  EXPECT_TRUE(h->runtime_b->LinksOfPeer(h->peer_id_a).empty()) << "the peer was told";
  EXPECT_EQ(drops->b.size(), 1u);
  EXPECT_FALSE(LoseAssociation(*h->runtime_a, *link)) << "the link is gone";
}

// Silent: this side drops the link; the peer keeps its stale one (a NAT rebind), and a new dial connects all the same.
TEST(LinkFaultsTest, AnAssociationLostSilentlyLeavesThePeersLinkStale) {
  auto h = Harness();
  ASSERT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint("b", h->ma_b)));
  const auto link = Associate(*h);
  ASSERT_TRUE(link.has_value());
  auto drops = WatchDrops(*h);

  EXPECT_TRUE(LoseAssociation(*h->runtime_a, *link, AssociationLoss::Silent));
  Turns(*h, 5);
  EXPECT_FALSE(h->runtime_a->SnapshotOf(*link).has_value());
  ASSERT_EQ(drops->a.size(), 1u);
  EXPECT_EQ(drops->a.front().reason, LinkDropReason::ConnectionClosed);
  EXPECT_EQ(h->runtime_b->LinksOfPeer(h->peer_id_a).size(), 1u) << "the peer was not told: its link is stale";
  EXPECT_TRUE(drops->b.empty());

  const auto again = Associate(*h);
  ASSERT_TRUE(again.has_value()) << "a new association to the peer holding a stale link";
  EXPECT_FALSE(*again == *link);
  EXPECT_TRUE(h->runtime_a->IsConnected("b"));
}

// From below: the peer's session ends as at a CLOSE (PeerClosed), though no session on this side closed it.
TEST(LinkFaultsTest, AChannelClosedFromBelowEndsThePeersSession) {
  auto h = Harness();
  auto served = std::make_shared<std::shared_ptr<pp::amp::ChannelSession>>();
  auto ended = std::make_shared<std::optional<pp::amp::ChannelEnd>>();
  pp::amp::AmpRuntime* b = h->runtime_b.get();
  h->runtime_b->SetProtocolHandler(kProto, [b, served, ended](LinkHandle on, const std::string&, uint32_t channel) {
    *served = b->BindChannel(
        on, channel, pp::amp::ControlJsonChannelPolicy(), [](pp::Roe<std::vector<uint8_t>>) { return true; },
        [ended](const char* reason) { *ended = pp::amp::DescribeChannelEnd(reason); });
  });
  ASSERT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint("b", h->ma_b)));
  const auto link = Associate(*h);
  ASSERT_TRUE(link.has_value());

  std::optional<uint32_t> channel;
  h->runtime_a->OpenChannel(*link, kProto, pp::amp::ControlJsonChannelPolicy(), [&](pp::amp::ChannelRoe r) {
    if (r) {
      channel = r.value();
    }
  });
  Turns(*h);
  ASSERT_TRUE(channel.has_value());
  ASSERT_TRUE(*served != nullptr);
  ASSERT_EQ(h->runtime_a->GetChannelState(*link, *channel), pp::amp::ChannelState::Open);

  EXPECT_FALSE(CloseChannelFromBelow(*h->runtime_a, *link, *channel + 1000).isOk()) << "no such channel";
  ASSERT_TRUE(CloseChannelFromBelow(*h->runtime_a, *link, *channel).isOk());
  Turns(*h);
  ASSERT_TRUE(ended->has_value());
  EXPECT_EQ((*ended)->reason, ChannelEndReason::PeerClosed);
  EXPECT_TRUE((*served)->IsClosed());
  EXPECT_NE(h->runtime_a->GetChannelState(*link, *channel), pp::amp::ChannelState::Open);

  EXPECT_EQ(h->runtime_a->RequestDropLink("b"), 1u);
  Turns(*h);
  EXPECT_FALSE(CloseChannelFromBelow(*h->runtime_a, *link, *channel).isOk()) << "the link is gone";
}

} // namespace
} // namespace pbr::test
