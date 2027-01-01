#include "amp/link/AdpMultiaddr.h"
#include "amp/link/DialBook.h"
#include "amp/link/LinkStateView.h"
#include "support/amp_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

// The link plane's state as the lane publishes it (AmpRuntime::PublishLinkState): read on any thread with no io lock,
// the same answers a direct read gives, and a listener told only when something changed.

namespace amp_test {
namespace {

using pp::amp::AmpRuntime;
using pp::amp::DriveResult;
using pp::amp::kDefaultHousekeepingInterval;
using pp::amp::LinkStateView;
using pp::amp::PeerLinkPhase;
using std::chrono::milliseconds;

std::unique_ptr<AmpTestHarness> Harness() {
  EXPECT_GE(sodium_init(), 0);
  auto created = AmpTestHarness::Create();
  EXPECT_TRUE(created.isOk());
  return std::move(created.value());
}

/** Both sides through a few walks: each a housekeeping interval apart on the Amp clock. */
void Walks(AmpTestHarness& h, const int walks = 3) {
  for (int i = 0; i < walks; ++i) {
    for (int round = 0; round < 20; ++round) {
      const DriveResult a = h.runtime_a->Drive();
      const DriveResult b = h.runtime_b->Drive();
      if (a.received == 0 && b.received == 0 && !a.worked && !b.worked) {
        break;
      }
    }
    h.clock->Advance(kDefaultHousekeepingInterval.count());
  }
}

bool Associate(AmpTestHarness& h) {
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

/** The view answers as the runtime does for `keys` and `peers` (on the lane's thread, between turns). */
void ExpectSameAnswers(const AmpRuntime& rt, const LinkStateView& view, const std::vector<std::string>& keys,
                       const std::vector<std::string>& peers) {
  const auto now = std::chrono::steady_clock::now();
  for (const auto& key : keys) {
    const auto direct = rt.GetLinkSnapshot(key);
    const auto published = view.GetLinkSnapshot(key, now);
    EXPECT_EQ(published.phase, direct.phase) << key;
    EXPECT_EQ(published.has_endpoint, direct.has_endpoint) << key;
    EXPECT_EQ(published.has_own_endpoint, direct.has_own_endpoint) << key;
    EXPECT_EQ(published.carrier_backed, direct.carrier_backed) << key;
    EXPECT_EQ(published.multiaddr, direct.multiaddr) << key;
    EXPECT_EQ(published.detail, direct.detail) << key;
    EXPECT_EQ(view.IsConnected(key), rt.IsConnected(key)) << key;
    EXPECT_EQ(view.PreferredMultiaddr(key), rt.PreferredMultiaddr(key)) << key;
    EXPECT_EQ(view.HeldMultiaddr(key), rt.HeldMultiaddr(key)) << key;
  }
  for (const auto& peer : peers) {
    EXPECT_EQ(view.IsConnectedToPeerId(peer), rt.IsConnectedToPeerId(peer)) << peer;
    EXPECT_EQ(view.IsReachable(peer), rt.IsReachable(peer)) << peer;
    EXPECT_EQ(view.PreferredMultiaddr(peer), rt.PreferredMultiaddr(peer)) << peer;
    EXPECT_EQ(view.HeldMultiaddr(peer), rt.HeldMultiaddr(peer)) << peer;
    const auto adp = rt.SnapshotByPeerId(peer, pp::amp::TransportClass::Adp);
    EXPECT_EQ(view.SnapshotAdpConnected(peer),
              adp.transport == pp::amp::TransportClass::Adp && adp.base.phase == PeerLinkPhase::Connected)
        << peer;
    const auto carrier = rt.SnapshotByPeerId(peer, pp::amp::TransportClass::Carrier);
    EXPECT_EQ(view.SnapshotCarrierConnected(peer),
              carrier.transport == pp::amp::TransportClass::Carrier && carrier.base.phase == PeerLinkPhase::Connected)
        << peer;
  }
  EXPECT_EQ(view.link_count, rt.CountLinks());
}

TEST(LinkStateViewTest, NothingIsPublishedUntilAHostAsks) {
  auto h = Harness();
  ASSERT_TRUE(Associate(*h));
  Walks(*h);
  const auto view = h->runtime_a->LinkState();
  ASSERT_NE(view, nullptr);
  EXPECT_EQ(view->generation, 0u);
  EXPECT_TRUE(view->keys.empty());
  EXPECT_FALSE(view->IsConnected("b")) << "an empty view: nothing known";
}

TEST(LinkStateViewTest, ThePublishedViewAnswersAsTheRuntimeDoes) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  rt.PublishLinkState();
  ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoint("b", h->ma_b)));
  Walks(*h);
  {
    const auto view = rt.LinkState();
    EXPECT_GE(view->generation, 1u);
    EXPECT_EQ(view->GetLinkSnapshot("b").phase, PeerLinkPhase::Idle) << "booked, not dialed";
    ExpectSameAnswers(rt, *view, {"b", "nobody", h->peer_id_b}, {h->peer_id_b, "nobody"});
  }
  ASSERT_TRUE(Associate(*h));
  Walks(*h);
  const auto view = rt.LinkState();
  EXPECT_TRUE(view->IsConnected("b"));
  EXPECT_TRUE(view->IsConnected(h->peer_id_b)) << "a connected peer answers by its id too";
  EXPECT_TRUE(view->IsConnectedToPeerId(h->peer_id_b));
  EXPECT_TRUE(view->IsReachable(h->peer_id_b));
  ExpectSameAnswers(rt, *view, {"b", "nobody", h->peer_id_b}, {h->peer_id_b, "nobody"});
  // The answering side too: it has a link to a by its id, and no booked key.
  h->runtime_b->PublishLinkState();
  Walks(*h);
  ExpectSameAnswers(*h->runtime_b, *h->runtime_b->LinkState(), {h->peer_id_a, "a"}, {h->peer_id_a});
}

// The published HeldMultiaddr: none for a key with an appended address alone; another key's that names the peer; the
// address once it is the key's own (kept, or registered), the address dialled the same.
TEST(LinkStateViewTest, ThePublishedHeldAddressFollowsTheMarks) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  rt.PublishLinkState();
  const std::string& peer = h->peer_id_b;
  const std::string booked = "/ip4/192.0.2.1/udp/1/adp/2/p2p/" + peer;
  ASSERT_TRUE(static_cast<bool>(rt.AppendEndpoint(peer, booked)));
  Walks(*h);
  EXPECT_EQ(rt.LinkState()->PreferredMultiaddr(peer), std::optional<std::string>(booked));
  EXPECT_EQ(rt.LinkState()->HeldMultiaddr(peer), std::nullopt);
  EXPECT_TRUE(rt.LinkState()->GetLinkSnapshot(peer).has_endpoint);
  EXPECT_FALSE(rt.LinkState()->GetLinkSnapshot(peer).has_own_endpoint) << "appended alone";
  ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoint("b", h->ma_b)));
  Walks(*h);
  EXPECT_EQ(rt.LinkState()->HeldMultiaddr(peer), std::optional<std::string>(h->ma_b)) << "another key's";
  EXPECT_FALSE(rt.LinkState()->GetLinkSnapshot(peer).has_own_endpoint) << "the key's own record alone";
  EXPECT_TRUE(rt.LinkState()->GetLinkSnapshot("b").has_own_endpoint);
  EXPECT_EQ(rt.LinkState()->PreferredMultiaddr(peer), std::optional<std::string>(booked)) << "the peer id's own key";
  ExpectSameAnswers(rt, *rt.LinkState(), {peer, "b"}, {peer});
  ASSERT_TRUE(rt.KeepEndpoint(peer, booked));
  Walks(*h);
  EXPECT_EQ(rt.LinkState()->HeldMultiaddr(peer), std::optional<std::string>(booked)) << "kept";
  EXPECT_TRUE(rt.LinkState()->GetLinkSnapshot(peer).has_own_endpoint) << "kept";

  const std::string other = "/ip4/192.0.2.2/udp/1/adp/2/p2p/QmOther";
  ASSERT_TRUE(static_cast<bool>(rt.AppendEndpoint("QmOther", other)));
  Walks(*h);
  EXPECT_EQ(rt.LinkState()->HeldMultiaddr("QmOther"), std::nullopt);
  ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoints("QmOther", {other}, pp::amp::AddressProof::Unproven)));
  Walks(*h);
  EXPECT_EQ(rt.LinkState()->HeldMultiaddr("QmOther"), std::optional<std::string>(other)) << "registered";
  ExpectSameAnswers(rt, *rt.LinkState(), {peer, "QmOther", "nobody"}, {peer, "QmOther", "nobody"});
}

TEST(LinkStateViewTest, TheListenerIsToldOfAChangeAndNotOfAWalkThatChangedNothing) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  std::vector<uint64_t> told;
  rt.AddLinkStateListener([&](const std::shared_ptr<const LinkStateView>& view) { told.push_back(view->generation); });
  rt.PublishLinkState();
  Walks(*h);
  ASSERT_EQ(told.size(), 1u) << "the first view";
  EXPECT_EQ(told.back(), 1u);
  Walks(*h, 5);
  EXPECT_EQ(told.size(), 1u) << "nothing changed: no new generation";
  EXPECT_EQ(rt.LinkState()->generation, 1u);

  ASSERT_TRUE(Associate(*h));
  Walks(*h);
  ASSERT_GE(told.size(), 2u) << "booked and connected";
  EXPECT_EQ(told.back(), rt.LinkState()->generation);
  EXPECT_TRUE(rt.LinkState()->IsConnected("b"));

  const size_t before = told.size();
  ASSERT_GT(rt.RequestDropLink("b"), 0u);
  Walks(*h);
  ASSERT_GT(told.size(), before) << "a drop is told";
  EXPECT_FALSE(rt.LinkState()->IsConnected("b"));
  ExpectSameAnswers(rt, *rt.LinkState(), {"b", h->peer_id_b}, {h->peer_id_b});
}

TEST(LinkStateViewTest, ARemovedListenerIsNotToldAgain) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  int told = 0;
  const auto id = rt.AddLinkStateListener([&](const std::shared_ptr<const LinkStateView>&) { ++told; });
  rt.PublishLinkState();
  Walks(*h);
  ASSERT_EQ(told, 1);
  rt.RemoveLinkStateListener(id);
  ASSERT_TRUE(Associate(*h));
  Walks(*h);
  EXPECT_EQ(told, 1);
}

TEST(LinkStateViewTest, ABackoffEndsOnTimeInTheView) {
  LinkStateView view;
  LinkStateView::KeyState backing_off;
  backing_off.phase = PeerLinkPhase::Backoff;
  backing_off.has_endpoint = true;
  const auto now = std::chrono::steady_clock::now();
  backing_off.backoff_until = now + std::chrono::seconds(10);
  view.keys.emplace("x", backing_off);
  const auto during = view.GetLinkSnapshot("x", now);
  EXPECT_EQ(during.phase, PeerLinkPhase::Backoff);
  EXPECT_EQ(during.backoff_remaining, milliseconds(10000));
  const auto after = view.GetLinkSnapshot("x", now + std::chrono::seconds(11));
  EXPECT_EQ(after.phase, PeerLinkPhase::Idle) << "as the lane would say once the backoff ran out";
  EXPECT_EQ(after.backoff_remaining, milliseconds(0));
}

TEST(LinkStateViewTest, ReadingNeverWaitsForTheLane) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  rt.PublishLinkState();
  ASSERT_TRUE(Associate(*h));
  Walks(*h);
  std::promise<void> holding;
  std::promise<void> let_go;
  std::thread lane([&] {
    rt.WithIoLock([&] {
      holding.set_value();
      let_go.get_future().wait(); // a turn that does not end
    });
  });
  holding.get_future().wait();
  auto read = std::async(std::launch::async, [&] { return rt.LinkState()->IsConnected("b"); });
  const bool answered = read.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
  let_go.set_value();
  lane.join();
  ASSERT_TRUE(answered) << "the read waited for the io lock";
  EXPECT_TRUE(read.get());
}

TEST(LinkStateViewTest, ARegistrationIsPublishedAtTheEndOfItsTurnNotAtTheNextWalk) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  rt.PublishLinkState();
  Walks(*h);
  const uint64_t before = rt.LinkState()->generation;
  ASSERT_FALSE(rt.LinkState()->GetLinkSnapshot("b").has_endpoint);
  ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoint("b", h->ma_b)));
  (void)rt.Drive(); // the clock stands still: no walk is due in this turn
  EXPECT_GT(rt.LinkState()->generation, before);
  EXPECT_TRUE(rt.LinkState()->GetLinkSnapshot("b").has_endpoint) << "a reader off the lane sees it after one turn";
  rt.UnregisterEndpoint("b");
  (void)rt.Drive();
  EXPECT_FALSE(rt.LinkState()->GetLinkSnapshot("b").has_endpoint) << "and its removal";
}

TEST(LinkStateViewTest, ALinkIsPublishedConnectedInTheTurnItConnects) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  rt.PublishLinkState();
  Walks(*h);
  ASSERT_TRUE(Associate(*h)); // drives until the association's callback: its turn published the link
  EXPECT_TRUE(rt.LinkState()->IsConnected("b"));
  EXPECT_TRUE(rt.LinkState()->IsConnectedToPeerId(h->peer_id_b));
}

// The book's part of the view is built again only when the book or a key's last error changed: a publish for a link
// event shares the part the one before it had.
TEST(LinkStateViewTest, ALinkEventSharesTheBookPartOfTheViewBefore) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  rt.PublishLinkState();
  ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoint("b", h->ma_b)));
  ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoint("c", h->ma_a)));
  Walks(*h);
  const auto booked = rt.LinkState();
  ASSERT_TRUE(Associate(*h)); // registers "b" again at the same address: the book stands
  Walks(*h);
  const auto linked = rt.LinkState();
  EXPECT_GT(linked->generation, booked->generation);
  EXPECT_TRUE(linked->IsConnected("b"));
  EXPECT_EQ(linked->book, booked->book) << "the link changed no booked key";
  ExpectSameAnswers(rt, *linked, {"b", "c", h->peer_id_b}, {h->peer_id_b});

  ASSERT_GT(rt.RequestDropLink("b"), 0u);
  Walks(*h);
  const auto dropped = rt.LinkState();
  ASSERT_FALSE(dropped->IsConnected("b"));
  EXPECT_EQ(dropped->book, booked->book);
  ExpectSameAnswers(rt, *dropped, {"b", "c", h->peer_id_b}, {h->peer_id_b});
}

TEST(LinkStateViewTest, EachChangeToTheBookBuildsItsPartAgain) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  rt.PublishLinkState();
  Walks(*h);
  const std::vector<std::string> keys = {"b", "c", h->peer_id_b, h->peer_id_a};
  const std::vector<std::string> peers = {h->peer_id_b};
  auto book = rt.LinkState()->book;
  // After `change` and a walk: a new book part or the same, and the view answers as the runtime does either way.
  const auto after = [&](const char* change, const bool rebuilt) {
    Walks(*h);
    const auto view = rt.LinkState();
    if (rebuilt) {
      EXPECT_NE(view->book, book) << change << ": the book part was not built again";
    } else {
      EXPECT_EQ(view->book, book) << change << ": nothing the view shows changed";
    }
    ExpectSameAnswers(rt, *view, keys, peers);
    book = view->book;
  };
  ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoint("c", h->ma_a)));
  after("a key booked", true);
  ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoint("c", h->ma_a)));
  after("the same address again", false);
  ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoint("c", h->ma_b)));
  after("a new address", true);
  EXPECT_EQ(rt.LinkState()->PreferredMultiaddr("c"), h->ma_b);

  h->runtime_b->SetInboundAdmission([] { return false; });
  ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoint("b", h->ma_b)));
  after("b booked", true);
  const auto fail = [&](const pp::amp::LinkWork work) {
    bool failed = false;
    rt.EnsureAssociation("b", work, [&](pp::amp::LinkRoe r) { failed = !r; });
    for (int i = 0; i < 500 && !failed; ++i) {
      rt.Drive();
      h->runtime_b->Drive();
      h->clock->Advance(10);
    }
    return failed;
  };
  ASSERT_TRUE(fail(pp::amp::LinkWork::Yielding));
  after("a yielding dial's failure: a last error, and a backoff the view does not show", true);
  EXPECT_EQ(rt.LinkState()->GetLinkSnapshot("b").phase, PeerLinkPhase::Idle);
  EXPECT_FALSE(rt.LinkState()->GetLinkSnapshot("b").detail.empty());
  ASSERT_TRUE(fail(pp::amp::LinkWork::Own));
  after("the host's own dial failed: a backoff and a last error", true);
  const auto backing_off = rt.LinkState()->GetLinkSnapshot("b");
  EXPECT_EQ(backing_off.phase, PeerLinkPhase::Backoff);
  EXPECT_FALSE(backing_off.detail.empty());

  rt.ClearDialBackoff("b");
  after("the backoff cleared", true);
  EXPECT_EQ(rt.LinkState()->GetLinkSnapshot("b").phase, PeerLinkPhase::Idle);
  EXPECT_FALSE(rt.LinkState()->GetLinkSnapshot("b").detail.empty()) << "the last error stays";

  h->runtime_b->SetInboundAdmission({});
  ASSERT_TRUE(Associate(*h)); // the dial that connects clears the last error, and only it
  after("the last error cleared", true);
  ASSERT_GT(rt.RequestDropLink("b"), 0u);
  for (int i = 0; i < 500 && rt.IsConnected("b"); ++i) {
    rt.Drive();
  }
  ASSERT_FALSE(rt.IsConnected("b"));
  after("the link dropped", false);
  EXPECT_TRUE(rt.LinkState()->GetLinkSnapshot("b").detail.empty()) << "the booked key reads from the book part again";

  rt.UnregisterEndpoint("c");
  after("a key gone", true);
  EXPECT_FALSE(rt.LinkState()->GetLinkSnapshot("c").has_endpoint);
}

// A booked key whose record names a peer that another key's link reaches answers Connected, as the runtime does.
TEST(LinkStateViewTest, ABookedKeyAnswersConnectedThroughItsPeersLinkUnderAnotherKey) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  rt.PublishLinkState();
  ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoint("other", h->ma_b))); // the same peer id, never dialed
  ASSERT_TRUE(Associate(*h));
  Walks(*h);
  const auto view = rt.LinkState();
  ASSERT_TRUE(rt.IsConnected("other"));
  EXPECT_TRUE(view->IsConnected("other"));
  EXPECT_TRUE(view->ConnectedLinkFor("other").has_value());
  ExpectSameAnswers(rt, *view, {"b", "other", h->peer_id_b}, {h->peer_id_b});
}

// A booked key whose link is not Connected yet reads the link's phase, not the book part's: the book part holds each key
// as if no link were under it.
TEST(LinkStateViewTest, ABookedKeyWhoseLinkIsNotConnectedYetReadsTheLinksPhase) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  rt.PublishLinkState();
  ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoint("b", h->ma_b)));
  h->runtime_b->SetInboundAdmission([] { return false; }); // the dial stays short of Connected
  rt.EnsureAssociation("b", pp::amp::LinkWork::Own, [](pp::amp::LinkRoe) {});
  rt.Drive();
  h->runtime_b->Drive();
  rt.Drive();
  const PeerLinkPhase live = rt.GetLinkSnapshot("b").phase;
  ASSERT_TRUE(live == PeerLinkPhase::Dialing || live == PeerLinkPhase::Handshaking) << static_cast<int>(live);
  const auto view = rt.LinkState();
  ASSERT_TRUE(view->book->keys.contains("b"));
  EXPECT_EQ(view->book->keys.at("b").phase, PeerLinkPhase::Idle) << "the book part holds the key as if unlinked";
  EXPECT_EQ(view->GetLinkSnapshot("b").phase, live);
  ExpectSameAnswers(rt, *view, {"b", h->peer_id_b}, {});
}

// A key that left the book keeps its link: the view reads it from the link, as the runtime does.
TEST(LinkStateViewTest, AKeyThatLeftTheBookAnswersThroughTheLinkItKept) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  rt.PublishLinkState();
  ASSERT_TRUE(Associate(*h));
  rt.UnregisterEndpoint("b");
  Walks(*h);
  ASSERT_TRUE(rt.IsConnected("b")) << "the link stays";
  const auto view = rt.LinkState();
  EXPECT_FALSE(view->book->keys.contains("b"));
  EXPECT_TRUE(view->IsConnected("b"));
  EXPECT_TRUE(view->ConnectedLinkFor("b").has_value());
  ExpectSameAnswers(rt, *view, {"b", h->peer_id_b}, {h->peer_id_b});
}

TEST(LinkStateViewTest, TheEndpointChecksRefuseWhatRegistrationRefuses) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  EXPECT_TRUE(static_cast<bool>(pp::amp::DialBook::CheckEndpoint(h->ma_b)));
  EXPECT_FALSE(static_cast<bool>(pp::amp::DialBook::CheckEndpoint("not a multiaddr")));
  EXPECT_FALSE(static_cast<bool>(rt.RegisterEndpoint("x", "not a multiaddr")));
  EXPECT_TRUE(static_cast<bool>(pp::amp::DialBook::CheckEndpoints({"junk", h->ma_b})));
  const auto none = pp::amp::DialBook::CheckEndpoints({"junk", "more junk"});
  ASSERT_FALSE(static_cast<bool>(none));
  const auto refused = rt.RegisterEndpoints("y", {"junk", "more junk"});
  ASSERT_FALSE(static_cast<bool>(refused));
  EXPECT_EQ(none.error().message, refused.error().message) << "the same refusal";
  EXPECT_FALSE(static_cast<bool>(pp::amp::DialBook::CheckEndpoints({})));
}

} // namespace
} // namespace amp_test
