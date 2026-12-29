// An association starts only from a plain handshake packet (adp::Endpoint): whole stacks over the in-memory network on
// a virtual clock, a full peer and the packets its refusals and its closes leave behind.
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

/** A MemoryDatagramIo that notes the association of every datagram it sends, and when. */
class NotingIo final : public pp::adp::DatagramIo {
public:
  NotingIo(std::shared_ptr<pp::adp::MemoryDatagramIo> inner, std::shared_ptr<pp::adp::VirtualClock> clock)
      : inner_(std::move(inner)), clock_(std::move(clock)) {}

  pp::Roe<void> SendTo(const pp::adp::IpEndpoint& peer, std::span<const uint8_t> datagram) override {
    Note(peer, datagram);
    return inner_->SendTo(peer, datagram);
  }
  pp::Roe<void> SendWithTtl(const pp::adp::IpEndpoint& peer, std::span<const uint8_t> datagram, int ttl) override {
    Note(peer, datagram);
    return inner_->SendWithTtl(peer, datagram, ttl);
  }
  pp::Roe<std::optional<std::pair<pp::adp::IpEndpoint, std::vector<uint8_t>>>> RecvFrom() override {
    return inner_->RecvFrom();
  }
  pp::adp::IpEndpoint LocalEndpoint() const override { return inner_->LocalEndpoint(); }

  /** The datagrams this side sent to `to` at or after `since_ms`. */
  size_t SentToSince(const pp::adp::IpEndpoint& to, const int64_t since_ms) const {
    return static_cast<size_t>(std::count_if(
        sent_.begin(), sent_.end(), [&](const Sent& sent) { return sent.to == to && sent.at_ms >= since_ms; }));
  }

private:
  struct Sent {
    int64_t at_ms = 0;
    pp::adp::IpEndpoint to;
  };
  void Note(const pp::adp::IpEndpoint& to, std::span<const uint8_t> datagram) {
    (void)datagram;
    sent_.push_back({clock_->NowMs(), to});
  }

  std::shared_ptr<pp::adp::MemoryDatagramIo> inner_;
  std::shared_ptr<pp::adp::VirtualClock> clock_;
  std::vector<Sent> sent_;
};

struct Node {
  std::shared_ptr<NotingIo> io;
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
  n.io = std::make_shared<NotingIo>(std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr), clock);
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

/** How many times a node's link count went up: each a link (an association) it took up. */
struct LinkUps {
  size_t last = 0;
  size_t ups = 0;
  void Note(const size_t links) {
    ups += links > last ? links - last : 0;
    last = links;
  }
};

class AcceptFromHandshakeTest : public ::testing::Test {
protected:
  void SetUp() override { ASSERT_GE(sodium_init(), 0); }
  std::shared_ptr<pp::adp::VirtualClock> clock_ = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  std::shared_ptr<pp::adp::MemoryDatagramHub> hub_ = pp::adp::MemoryDatagramIo::MakeHub();
};

// A peer whose table is full refuses every dialler with a Close, round after round, with one handshake slot.
TEST_F(AcceptFromHandshakeTest, AFullPeerRefusesEveryRoundOfDiallers) {
  pp::amp::PeerLinkConfig server_cfg = AmpTestLinkConfig();
  server_cfg.max_links = 2;
  server_cfg.max_pending_inbound = 1;
  Node server = MakeNode(hub_, clock_, pp::adp::IpEndpoint::V4(11, 20, 12, 2, 4001), server_cfg);
  constexpr int kDiallers = 5;
  constexpr int kRounds = 4;
  std::vector<Node> diallers;
  for (int i = 0; i < kDiallers; ++i) {
    diallers.push_back(MakeNode(hub_, clock_, pp::adp::IpEndpoint::V4(11, 21, static_cast<uint8_t>(i + 1), 2, 4001),
                                AmpTestLinkConfig()));
    ASSERT_TRUE(static_cast<bool>(diallers.back().rt->RegisterEndpoint(server.peer_id, server.ma)));
  }
  std::vector<Node*> all{&server};
  for (auto& d : diallers) {
    all.push_back(&d);
  }
  for (int r = 0; r < kRounds; ++r) {
    int ok = 0;
    int refused = 0;
    int other = 0;
    int64_t ms = 0;
    RunFor(all, clock_, 15'000, [&] {
      for (int i = 0; i < kDiallers; ++i) {
        if (ms == 23 * i) {
          diallers[i].rt->ClearDialBackoff(server.peer_id);
          diallers[i].rt->EnsureAssociation(server.peer_id, [&](pp::amp::LinkRoe res) {
            if (res) {
              ++ok;
            } else if (res.error().message.find("table is full") != std::string::npos) {
              ++refused;
            } else {
              ++other;
            }
          });
        }
      }
      ++ms;
    });
    SCOPED_TRACE("round " + std::to_string(r));
    EXPECT_EQ(ok + refused, kDiallers) << "a dial neither connected nor was refused: " << other;
    EXPECT_EQ(other, 0);
  }
}

// A refused dial leaves no association behind on either side: for ten minutes after it, neither takes up a link or
// sends the other anything.
TEST_F(AcceptFromHandshakeTest, ARefusedDialLeavesNoAssociationBehind) {
  pp::amp::PeerLinkConfig server_cfg = AmpTestLinkConfig();
  server_cfg.max_links = 1;
  Node server = MakeNode(hub_, clock_, pp::adp::IpEndpoint::V4(11, 20, 1, 2, 4001), server_cfg);
  Node holder = MakeNode(hub_, clock_, pp::adp::IpEndpoint::V4(11, 21, 1, 2, 4001), AmpTestLinkConfig());
  Node dialler = MakeNode(hub_, clock_, pp::adp::IpEndpoint::V4(11, 21, 2, 2, 4001), AmpTestLinkConfig());
  std::vector<Node*> all{&server, &holder, &dialler};
  // The server's one seat: its own dial (an inbound link would be given up to a newcomer once idle).
  ASSERT_TRUE(static_cast<bool>(server.rt->RegisterEndpoint(holder.peer_id, holder.ma)));
  ASSERT_TRUE(static_cast<bool>(dialler.rt->RegisterEndpoint(server.peer_id, server.ma)));
  bool held = false;
  server.rt->EnsureAssociation(holder.peer_id, [&](pp::amp::LinkRoe res) { held = static_cast<bool>(res); });
  RunFor(all, clock_, 2'000);
  ASSERT_TRUE(held);

  std::optional<std::string> refused;
  dialler.rt->EnsureAssociation(server.peer_id,
                                [&](pp::amp::LinkRoe res) { refused = res ? "connected" : res.error().message; });
  RunFor(all, clock_, 2'000);
  ASSERT_TRUE(refused.has_value());
  ASSERT_NE(refused->find("table is full"), std::string::npos) << *refused;

  // Ten minutes with no dial: neither side takes up a link, and neither sends the other anything.
  const int64_t settled = clock_->NowMs();
  LinkUps server_ups{server.rt->CountLinks()};
  LinkUps dialler_ups{dialler.rt->CountLinks()};
  RunFor(all, clock_, 10 * 60'000, [&] {
    server_ups.Note(server.rt->CountLinks());
    dialler_ups.Note(dialler.rt->CountLinks());
  });
  EXPECT_EQ(server_ups.ups, 0u);
  EXPECT_EQ(dialler_ups.ups, 0u);
  EXPECT_EQ(server.io->SentToSince(dialler.addr, settled), 0u);
  EXPECT_EQ(dialler.io->SentToSince(server.addr, settled), 0u);
}

// A link closed by either side, soon or late after it connected, with the other's packets on their way, or one that
// idles out, leaves no association behind on either side.
TEST_F(AcceptFromHandshakeTest, AClosedLinkLeavesNoAssociationBehind) {
  constexpr int64_t kIdlesOut = -1;
  const int64_t kAfterMs[] = {0, 3, 20, 200, 1'000, kIdlesOut};
  uint8_t net = 0;
  for (const int64_t after_ms : kAfterMs) {
    for (const bool dialler_closes : {true, false}) {
      if (after_ms == kIdlesOut && !dialler_closes) {
        continue; // nobody closes it
      }
      SCOPED_TRACE(after_ms == kIdlesOut ? std::string("idled out")
                                         : "closed " + std::to_string(after_ms) + " ms after connecting, by the " +
                                               (dialler_closes ? "dialler" : "dialled"));
      ++net;
      Node a = MakeNode(hub_, clock_, pp::adp::IpEndpoint::V4(11, 20, net, 2, 4001), AmpTestLinkConfig());
      Node b = MakeNode(hub_, clock_, pp::adp::IpEndpoint::V4(11, 21, net, 2, 4001), AmpTestLinkConfig());
      std::vector<Node*> all{&a, &b};
      ASSERT_TRUE(static_cast<bool>(a.rt->RegisterEndpoint(b.peer_id, b.ma)));
      bool up = false;
      a.rt->EnsureAssociation(b.peer_id, [&](pp::amp::LinkRoe res) { up = static_cast<bool>(res); });
      RunFor(all, clock_, 2'000);
      ASSERT_TRUE(up);
      if (after_ms == kIdlesOut) {
        for (int i = 0; i < 120 && (a.rt->CountLinks() > 0 || b.rt->CountLinks() > 0); ++i) {
          RunFor(all, clock_, 1'000);
        }
        ASSERT_EQ(a.rt->CountLinks() + b.rt->CountLinks(), 0u) << "the link never idled out";
      } else {
        RunFor(all, clock_, after_ms);
        Node& closer = dialler_closes ? a : b;
        Node& other = dialler_closes ? b : a;
        ASSERT_EQ(closer.rt->RequestDropLink(other.peer_id), 1u);
      }

      // Ten minutes from two seconds after the close: neither side takes up a link or sends the other anything.
      RunFor(all, clock_, 2'000);
      const int64_t settled = clock_->NowMs();
      EXPECT_EQ(a.rt->CountLinks(), 0u);
      EXPECT_EQ(b.rt->CountLinks(), 0u);
      LinkUps a_ups;
      LinkUps b_ups;
      RunFor(all, clock_, 10 * 60'000, [&] {
        a_ups.Note(a.rt->CountLinks());
        b_ups.Note(b.rt->CountLinks());
      });
      EXPECT_EQ(a_ups.ups, 0u);
      EXPECT_EQ(b_ups.ups, 0u);
      EXPECT_EQ(a.io->SentToSince(b.addr, settled), 0u);
      EXPECT_EQ(b.io->SentToSince(a.addr, settled), 0u);
    }
  }
}

// A dial given up while its handshake is under way leaves no association behind: once the two halves of its own
// association have ended, neither side takes up a link or sends the other anything for ten minutes.
TEST_F(AcceptFromHandshakeTest, ADialGivenUpMidHandshakeLeavesNoAssociationBehind) {
  Node a = MakeNode(hub_, clock_, pp::adp::IpEndpoint::V4(11, 20, 1, 2, 4001), AmpTestLinkConfig());
  Node b = MakeNode(hub_, clock_, pp::adp::IpEndpoint::V4(11, 21, 1, 2, 4001), AmpTestLinkConfig());
  std::vector<Node*> all{&a, &b};
  ASSERT_TRUE(static_cast<bool>(a.rt->RegisterEndpoint(b.peer_id, b.ma)));
  std::optional<bool> connected;
  a.rt->EnsureAssociation(b.peer_id, [&](pp::amp::LinkRoe res) { connected = static_cast<bool>(res); });
  RunFor(all, clock_, 1);
  a.rt->AbortInflightDial(b.peer_id);
  RunFor(all, clock_, 20'000); // both halves end: the dialer's at once, the responder's at its handshake timeout
  ASSERT_TRUE(connected.has_value());
  ASSERT_FALSE(*connected);
  ASSERT_EQ(a.rt->CountLinks() + b.rt->CountLinks(), 0u);

  const int64_t settled = clock_->NowMs();
  LinkUps a_ups;
  LinkUps b_ups;
  RunFor(all, clock_, 10 * 60'000, [&] {
    a_ups.Note(a.rt->CountLinks());
    b_ups.Note(b.rt->CountLinks());
  });
  EXPECT_EQ(a_ups.ups, 0u);
  EXPECT_EQ(b_ups.ups, 0u);
  EXPECT_EQ(a.io->SentToSince(b.addr, settled), 0u);
  EXPECT_EQ(b.io->SentToSince(a.addr, settled), 0u);
}

} // namespace
} // namespace amp_test
