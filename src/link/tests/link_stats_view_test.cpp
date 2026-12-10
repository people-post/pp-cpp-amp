#include "amp/link/LinkStatsView.h"
#include "amp/link/RuntimeAccess.h"
#include "support/mesh_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <chrono>
#include <future>
#include <memory>
#include <thread>

// Each link's connection stats as the lane publishes them (pp-browser #816, step 5b): a call's counters and hop health
// are read after every task of its owner, with no io lock.

namespace pbr::test {
namespace {

using pp::amp::kDefaultHousekeepingInterval;
using pp::amp::LinkHandle;

std::unique_ptr<AmpMeshHarness> Harness() {
  EXPECT_GE(sodium_init(), 0);
  auto created = AmpMeshHarness::Create();
  EXPECT_TRUE(created.isOk());
  return std::move(created.value());
}

void Walks(AmpMeshHarness& h, const int walks = 3) {
  for (int i = 0; i < walks; ++i) {
    for (int round = 0; round < 20; ++round) {
      const auto a = h.runtime_a->Drive();
      const auto b = h.runtime_b->Drive();
      if (a.received == 0 && b.received == 0 && !a.worked && !b.worked) {
        break;
      }
    }
    h.clock->Advance(kDefaultHousekeepingInterval.count());
  }
}

bool Associate(AmpMeshHarness& h) {
  if (!h.runtime_a->RegisterEndpoint("b", h.ma_b)) {
    return false;
  }
  bool done = false;
  bool ok = false;
  h.runtime_a->EnsureAssociation("b", [&](pp::amp::LinkRoe r) {
    done = true;
    ok = static_cast<bool>(r);
  });
  for (int i = 0; i < 500 && !done; ++i) {
    h.runtime_a->Drive();
    h.runtime_b->Drive();
  }
  return ok;
}

TEST(LinkStatsViewTest, ThePublishedStatsAndLinksAreTheLiveOnes) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  rt.PublishLinkState();
  ASSERT_TRUE(Associate(*h));
  Walks(*h);
  const auto view = rt.LinkStats();
  ASSERT_GT(view->generation, 0u);
  std::optional<LinkHandle> live;
  pp::amp::RuntimeAccess::Links(rt).WithLiveLinkByDialKey("b", [&](pp::amp::PeerLink& link) { live = link.Handle(); });
  ASSERT_TRUE(live.has_value());
  EXPECT_EQ(view->LinkByDialKey("b"), live);
  EXPECT_EQ(view->LinkByDialKey(h->peer_id_b), live) << "by the peer's id too, as WithLiveLinkByDialKey";
  EXPECT_FALSE(view->LinkByDialKey("nobody").has_value());
  const auto published = view->StatsOf(*live);
  const auto direct = pp::amp::RuntimeAccess::Links(rt).LinkConnectionStats(*live);
  ASSERT_TRUE(published.has_value());
  ASSERT_TRUE(direct.has_value());
  EXPECT_EQ(published->reliable_sent, direct->reliable_sent);
  EXPECT_EQ(published->srtt_ms, direct->srtt_ms);
  LinkHandle stale = *live;
  ++stale.generation;
  EXPECT_FALSE(view->StatsOf(stale).has_value()) << "another generation of the link is not this one";
}

TEST(LinkStatsViewTest, WhileTheLaneIsActiveEachWalkPublishesAgain) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  rt.PublishLinkState();
  Walks(*h, 1);
  uint64_t last = rt.LinkStats()->generation;
  for (int i = 0; i < 3; ++i) {
    rt.PostToIo([] {}); // activity (a call's traffic): the walk runs every housekeeping interval
    h->clock->Advance(kDefaultHousekeepingInterval.count());
    (void)rt.Drive();
    EXPECT_GT(rt.LinkStats()->generation, last) << "no change check: the stats move all the time";
    last = rt.LinkStats()->generation;
  }
}

TEST(LinkStatsViewTest, ReadingNeverWaitsForTheLaneAndFallsBackWhileNothingIsPublished) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  ASSERT_TRUE(Associate(*h));
  EXPECT_EQ(rt.LinkStats()->generation, 0u);
  ASSERT_TRUE(rt.PublishedLinkByDialKey("b").has_value()) << "nothing published: the live read";
  EXPECT_TRUE(rt.PublishedConnectionStats(*rt.PublishedLinkByDialKey("b")).has_value());

  rt.PublishLinkState();
  Walks(*h);
  std::promise<void> holding;
  std::promise<void> let_go;
  std::thread lane([&] {
    rt.WithIoLock([&] {
      holding.set_value();
      let_go.get_future().wait();
    });
  });
  holding.get_future().wait();
  auto read = std::async(std::launch::async, [&] {
    const auto link = rt.PublishedLinkByDialKey("b");
    return link.has_value() && rt.PublishedConnectionStats(*link).has_value();
  });
  const bool answered = read.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  let_go.set_value();
  lane.join();
  ASSERT_TRUE(answered) << "a published read waited for the io lock";
  EXPECT_TRUE(read.get());
}

} // namespace
} // namespace pbr::test
