// A dial whose link is dropped while its handshake is under way ends with it (PeerLinkManager::DropLinkNow): whole
// stacks over the in-memory network on a virtual clock.
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpStack.h"
#include "crypto/MlDsa.h"
#include "support/amp_harness_support.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <cstdint>
#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace amp_test {
namespace {

struct Node {
  std::shared_ptr<pp::adp::MemoryDatagramIo> io;
  std::unique_ptr<pp::amp::AmpStack> stack;
  pp::amp::AmpRuntime* rt = nullptr;
  pp::adp::IpEndpoint addr;
  std::string peer_id;
  std::string ma;
};

Node MakeNode(const std::shared_ptr<pp::adp::MemoryDatagramHub>& hub,
              const std::shared_ptr<pp::adp::VirtualClock>& clock, const pp::adp::IpEndpoint& addr,
              const pp::amp::PeerLinkConfig& cfg) {
  Node n;
  n.addr = addr;
  n.io = std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr);
  auto keys = pp::crypto::MlDsa::GenerateKeyPair();
  pp::amp::MshIdentity id;
  id.ml_dsa_secret_key = std::move(keys->secret_key);
  id.ml_dsa_public_key = std::move(keys->public_key);
  n.peer_id = *DeriveTestPeerId(id.ml_dsa_public_key);
  auto stack = pp::amp::AmpStack::Create(n.io, clock, {id, n.peer_id, cfg});
  EXPECT_TRUE(static_cast<bool>(stack));
  n.stack = std::move(*stack);
  n.rt = &n.stack->Runtime();
  n.ma = *pp::amp::FormatAdpMultiaddr(addr, n.peer_id);
  n.rt->SetAcceptInbound(true);
  n.rt->Start();
  return n;
}

/** Every node's pump and tick, then the clock, `ms` times one millisecond; `each_ms` after each. */
void RunFor(std::vector<Node*> nodes, const std::shared_ptr<pp::adp::VirtualClock>& clock, const int64_t ms,
            const std::function<void()>& each_ms = {}) {
  for (int64_t i = 0; i < ms; ++i) {
    for (auto* n : nodes) {
      n->rt->Pump();
    }
    for (auto* n : nodes) {
      n->rt->Tick();
    }
    if (each_ms) {
      each_ms();
    }
    clock->Advance(1);
  }
}

class DroppedDialTest : public ::testing::Test {
protected:
  void SetUp() override { ASSERT_GE(sodium_init(), 0); }
  Node Make(const uint8_t net, pp::amp::PeerLinkConfig cfg = AmpTestLinkConfig()) {
    return MakeNode(hub_, clock_, pp::adp::IpEndpoint::V4(11, net, 1, 2, 4001), cfg);
  }
  std::shared_ptr<pp::adp::VirtualClock> clock_ = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  std::shared_ptr<pp::adp::MemoryDatagramHub> hub_ = pp::adp::MemoryDatagramIo::MakeHub();
};

/** A waiter's result: "ok", or its failure's message. */
std::string Outcome(const pp::amp::LinkRoe& res) {
  return res ? std::string("ok") : res.error().message;
}

// A dial whose link is dropped 1 ms into its handshake (RequestDropLink) ends then: its waiter hears the failure,
// naming the drop. The link's Dropped event says Requested; the dial reports no DialFailed of its own.
TEST_F(DroppedDialTest, ADialWhoseLinkIsDroppedEndsWithIt) {
  Node a = Make(20);
  Node b = Make(21);
  std::vector<Node*> all{&a, &b};
  ASSERT_TRUE(static_cast<bool>(a.rt->RegisterEndpoint(b.peer_id, b.ma)));
  std::vector<std::string> events;
  (void)a.rt->AddLinkEventListener([&](const pp::amp::LinkEvent& e) {
    if (e.dial_key == b.peer_id) {
      events.push_back(std::string(pp::amp::LinkEventKindName(e.kind)) + "/" + pp::amp::LinkDropReasonName(e.reason));
    }
  });
  std::optional<std::string> done;
  a.rt->EnsureAssociation(b.peer_id, [&](pp::amp::LinkRoe res) { done = Outcome(res); });
  RunFor(all, clock_, 1);
  ASSERT_EQ(a.rt->RequestDropLink(b.peer_id), 1u);
  RunFor(all, clock_, 1'000);
  ASSERT_TRUE(done.has_value());
  EXPECT_NE(done->find("the dial's link was dropped (requested)"), std::string::npos) << *done;
  EXPECT_NE(std::find(events.begin(), events.end(), "dropped/requested"), events.end());
  EXPECT_EQ(std::count_if(events.begin(), events.end(), [](const std::string& e) { return e.starts_with("dial"); }), 0);
}

// Each dial so ended gives back its place among the concurrent dials: with max_concurrent_dials = 2, two of them
// dropped mid-handshake leave a third peer's dial free to start and connect.
TEST_F(DroppedDialTest, ADroppedDialGivesBackItsPlaceAmongTheDials) {
  auto cfg = AmpTestLinkConfig();
  cfg.max_concurrent_dials = 2;
  Node a = Make(20, cfg);
  Node b = Make(21);
  Node c = Make(22);
  Node d = Make(23);
  std::vector<Node*> all{&a, &b, &c, &d};
  for (Node* p : {&b, &c, &d}) {
    ASSERT_TRUE(static_cast<bool>(a.rt->RegisterEndpoint(p->peer_id, p->ma)));
  }
  for (Node* p : {&b, &c}) {
    a.rt->EnsureAssociation(p->peer_id, [](pp::amp::LinkRoe) {});
    RunFor(all, clock_, 1);
    ASSERT_EQ(a.rt->RequestDropLink(p->peer_id), 1u);
    RunFor(all, clock_, 1'000);
  }
  std::optional<std::string> third;
  a.rt->EnsureAssociation(d.peer_id, [&](pp::amp::LinkRoe res) { third = Outcome(res); });
  RunFor(all, clock_, 10'000);
  ASSERT_TRUE(third.has_value());
  EXPECT_EQ(*third, "ok");
  EXPECT_EQ(a.rt->CapStats().dials_refused_at_cap, 0u);
}

// The waiter of a dropped dial hears its failure at the drop, not a later dial's result; a dial after it under the same
// key connects.
TEST_F(DroppedDialTest, ADroppedDialsWaiterHearsAtTheDropAndARedialConnects) {
  Node a = Make(20);
  Node b = Make(21);
  std::vector<Node*> all{&a, &b};
  ASSERT_TRUE(static_cast<bool>(a.rt->RegisterEndpoint(b.peer_id, b.ma)));
  std::optional<std::string> first;
  std::optional<std::string> second;
  a.rt->EnsureAssociation(b.peer_id, [&](pp::amp::LinkRoe res) { first = Outcome(res); });
  RunFor(all, clock_, 1);
  ASSERT_EQ(a.rt->RequestDropLink(b.peer_id), 1u);
  RunFor(all, clock_, 1'000);
  ASSERT_TRUE(first.has_value());
  EXPECT_NE(*first, "ok");
  a.rt->ClearDialBackoff(b.peer_id);
  a.rt->EnsureAssociation(b.peer_id, [&](pp::amp::LinkRoe res) { second = Outcome(res); });
  RunFor(all, clock_, 10'000);
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(*second, "ok");
}

// Two nodes dialing each other at once (a dual dial: one link stays): each waiter hears the association, and each
// node's dials are free after it: a node allowed one dial at a time then dials a third peer.
TEST_F(DroppedDialTest, ADualDialLeavesBothWaitersTheAssociationAndTheDialsFree) {
  auto cfg = AmpTestLinkConfig();
  cfg.max_concurrent_dials = 1;
  Node a = Make(20, cfg);
  Node b = Make(21, cfg);
  Node c = Make(22);
  std::vector<Node*> all{&a, &b, &c};
  ASSERT_TRUE(static_cast<bool>(a.rt->RegisterEndpoint(b.peer_id, b.ma)));
  ASSERT_TRUE(static_cast<bool>(b.rt->RegisterEndpoint(a.peer_id, a.ma)));
  ASSERT_TRUE(static_cast<bool>(a.rt->RegisterEndpoint(c.peer_id, c.ma)));
  ASSERT_TRUE(static_cast<bool>(b.rt->RegisterEndpoint(c.peer_id, c.ma)));
  std::optional<std::string> ab;
  std::optional<std::string> ba;
  a.rt->EnsureAssociation(b.peer_id, [&](pp::amp::LinkRoe res) { ab = Outcome(res); });
  b.rt->EnsureAssociation(a.peer_id, [&](pp::amp::LinkRoe res) { ba = Outcome(res); });
  RunFor(all, clock_, 5'000);
  ASSERT_TRUE(ab.has_value());
  ASSERT_TRUE(ba.has_value());
  EXPECT_EQ(*ab, "ok");
  EXPECT_EQ(*ba, "ok");
  std::optional<std::string> ac;
  std::optional<std::string> bc;
  a.rt->EnsureAssociation(c.peer_id, [&](pp::amp::LinkRoe res) { ac = Outcome(res); });
  b.rt->EnsureAssociation(c.peer_id, [&](pp::amp::LinkRoe res) { bc = Outcome(res); });
  RunFor(all, clock_, 10'000);
  ASSERT_TRUE(ac.has_value());
  ASSERT_TRUE(bc.has_value());
  EXPECT_EQ(*ac, "ok");
  EXPECT_EQ(*bc, "ok");
}

// A node stopped with a dial under way ends that dial (Stop discards what its drops post, the dial's result with it):
// started again, a node allowed one dial at a time dials another peer.
TEST_F(DroppedDialTest, StoppingEndsADialUnderWay) {
  auto cfg = AmpTestLinkConfig();
  cfg.max_concurrent_dials = 1;
  Node a = Make(20, cfg);
  Node b = Make(21);
  Node c = Make(22);
  std::vector<Node*> all{&a, &b, &c};
  ASSERT_TRUE(static_cast<bool>(a.rt->RegisterEndpoint(b.peer_id, b.ma)));
  ASSERT_TRUE(static_cast<bool>(a.rt->RegisterEndpoint(c.peer_id, c.ma)));
  a.rt->EnsureAssociation(b.peer_id, [](pp::amp::LinkRoe) {});
  RunFor(all, clock_, 1);
  a.rt->Stop();
  a.rt->Start();
  std::optional<std::string> next;
  a.rt->EnsureAssociation(c.peer_id, [&](pp::amp::LinkRoe res) { next = Outcome(res); });
  RunFor(all, clock_, 10'000);
  ASSERT_TRUE(next.has_value());
  EXPECT_EQ(*next, "ok");
  EXPECT_EQ(a.rt->CapStats().dials_refused_at_cap, 0u);
}

} // namespace
} // namespace amp_test
