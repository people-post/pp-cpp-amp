#include "amp/L1/Clock.h"
#include "amp/L1/Endpoint.h"
#include "amp/L1/HmacBinder.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/L1/Types.h"
#include "amp/L1/ReplayWindow.h"
#include "amp/L1/WireCodec.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <string>
#include <vector>

namespace {

pp::adp::PeerKey Key(uint8_t v = 9) {
  pp::adp::PeerKey k;
  k.bytes.fill(v);
  return k;
}

pp::adp::AssocId Aid(uint8_t v = 3) {
  pp::adp::AssocId id;
  id.bytes.fill(v);
  return id;
}

struct Pair {
  std::shared_ptr<pp::adp::VirtualClock> clock;
  std::shared_ptr<pp::adp::MemoryDatagramHub> hub;
  std::shared_ptr<pp::adp::MemoryDatagramIo> io_a;
  std::shared_ptr<pp::adp::MemoryDatagramIo> io_b;
  std::unique_ptr<pp::adp::Endpoint> ep_a;
  std::unique_ptr<pp::adp::Endpoint> ep_b;
  pp::adp::IpEndpoint addr_a;
  pp::adp::IpEndpoint addr_b;
};

Pair MakePair() {
  Pair p;
  p.clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  p.hub = pp::adp::MemoryDatagramIo::MakeHub();
  p.addr_a = pp::adp::IpEndpoint::V4(10, 0, 0, 1, 1000);
  p.addr_b = pp::adp::IpEndpoint::V4(10, 0, 0, 2, 2000);
  p.io_a = std::make_shared<pp::adp::MemoryDatagramIo>(p.hub, p.addr_a);
  p.io_b = std::make_shared<pp::adp::MemoryDatagramIo>(p.hub, p.addr_b);
  p.ep_a = std::make_unique<pp::adp::Endpoint>(p.io_a, p.clock);
  p.ep_b = std::make_unique<pp::adp::Endpoint>(p.io_b, p.clock);
  return p;
}

class AdpConnTest : public ::testing::Test {
protected:
  void SetUp() override { ASSERT_GE(sodium_init(), 0); }
};

TEST_F(AdpConnTest, ReplayWindowBasics) {
  pp::adp::ReplayWindow w(8);
  EXPECT_TRUE(w.Accept(1));
  EXPECT_FALSE(w.Accept(1));
  EXPECT_TRUE(w.Accept(3));
  EXPECT_TRUE(w.Accept(2));
  EXPECT_EQ(w.LastContiguous(), 3u);
  EXPECT_FALSE(w.Accept(2));
}

TEST_F(AdpConnTest, ReplayWindowStrictRejectsFarGap) {
  pp::adp::ReplayWindow w(8, /*slide_on_gap=*/false);
  EXPECT_TRUE(w.Accept(1));
  EXPECT_FALSE(w.Accept(1 + 8 + 1)); // beyond window, no slide
}

TEST_F(AdpConnTest, ReplayWindowSlideAcceptsFarGap) {
  pp::adp::ReplayWindow w(8, /*slide_on_gap=*/true);
  EXPECT_TRUE(w.Accept(1));
  EXPECT_TRUE(w.Accept(1 + 8 + 5)); // beyond window: slide and accept
  EXPECT_EQ(w.LastContiguous(), 1u + 8 + 5);
  EXPECT_TRUE(w.Accept(1 + 8 + 6));
}

TEST_F(AdpConnTest, BestEffortDeliver) {
  auto p = MakePair();
  p.ep_b->SetAcceptKey(Key());
  p.ep_b->SetAcceptEnabled(true);

  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  auto ca = p.ep_a->Open(op);
  ASSERT_TRUE(ca);

  std::vector<std::string> got;
  // Accept path creates conn on B; attach handler after first pump via Find.
  ASSERT_TRUE(
      (*ca)->Send(pp::adp::QosClass::BestEffort, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("hi"), 2)));
  p.ep_b->Pump();
  auto cb = p.ep_b->Find(Aid());
  ASSERT_NE(cb, nullptr);
  cb->OnMessage([&](const pp::adp::Message& m) { got.emplace_back(m.payload.begin(), m.payload.end()); });
  // Message already delivered before handler — send again.
  ASSERT_TRUE(
      (*ca)->Send(pp::adp::QosClass::BestEffort, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("yo"), 2)));
  p.ep_b->Pump();
  ASSERT_EQ(got.size(), 1u);
  EXPECT_EQ(got[0], "yo");
}

// A corked round queues its sends and FlushSends sends them, in order within a peer (AmpRuntime::Drive corks each
// round so a hop's fan-out to one member goes as one GSO run). Nothing goes before the flush.
TEST_F(AdpConnTest, CorkedSendsGoAtTheFlushInOrder) {
  auto p = MakePair();
  p.ep_b->SetAcceptKey(Key());
  p.ep_b->SetAcceptEnabled(true);
  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  auto ca = p.ep_a->Open(op);
  ASSERT_TRUE(ca);
  ASSERT_TRUE((*ca)->Send(pp::adp::QosClass::BestEffort, std::vector<uint8_t>{0}));
  p.ep_b->Pump();
  auto cb = p.ep_b->Find(Aid());
  ASSERT_NE(cb, nullptr);
  std::vector<int> got;
  cb->OnMessage([&](const pp::adp::Message& m) { got.push_back(m.payload.at(0)); });

  p.ep_a->CorkSends();
  for (int i = 1; i <= 20; ++i) {
    std::vector<uint8_t> payload(i == 20 ? 30 : 500, static_cast<uint8_t>(i));
    ASSERT_TRUE((*ca)->Send(pp::adp::QosClass::BestEffort, payload));
  }
  p.ep_b->Pump();
  EXPECT_TRUE(got.empty()) << "corked: nothing sent yet";
  p.ep_a->FlushSends();
  p.ep_b->Pump();
  ASSERT_EQ(got.size(), 20u);
  for (int i = 1; i <= 20; ++i) {
    EXPECT_EQ(got[static_cast<size_t>(i - 1)], i) << "in order";
  }
}

// A corked send that finds no route at the flush marks its association, as an immediate one does (the link then
// drops it at once rather than after its liveness window).
TEST_F(AdpConnTest, ACorkedSendWithNoRouteMarksTheConnection) {
  auto p = MakePair();
  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  auto ca = p.ep_a->Open(op);
  ASSERT_TRUE(ca);
  p.io_a->SetUnreachable(p.addr_b, true);
  p.ep_a->CorkSends();
  (void)(*ca)->Send(pp::adp::QosClass::BestEffort, std::vector<uint8_t>{1, 2, 3});
  EXPECT_FALSE((*ca)->PeerUnreachable()) << "queued, not sent yet";
  p.ep_a->FlushSends();
  EXPECT_TRUE((*ca)->PeerUnreachable());
}

TEST_F(AdpConnTest, BestEffortNoRtxOnDrop) {
  auto p = MakePair();
  p.ep_b->SetAcceptKey(Key());
  p.ep_b->SetAcceptEnabled(true);
  p.io_a->DropNext(1);

  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  auto ca = p.ep_a->Open(op);
  ASSERT_TRUE(ca);
  ASSERT_TRUE(
      (*ca)->Send(pp::adp::QosClass::BestEffort, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("x"), 1)));
  p.ep_b->Pump();
  EXPECT_EQ(p.ep_b->Find(Aid()), nullptr);
  p.clock->Advance(1000);
  p.ep_a->Tick();
  p.ep_b->Pump();
  EXPECT_EQ(p.ep_b->Find(Aid()), nullptr);
}

// docs/architecture/KEEPALIVE.md: keepalive announces the sender's cadence, requests an echo, and widens the
// liveness window on both ends to max(kAliveTimeoutMs, 5/2 × cadence).
TEST_F(AdpConnTest, KeepaliveAnnouncesCadenceAndEchoes) {
  auto p = MakePair();
  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  auto ca = p.ep_a->Open(op);
  ASSERT_TRUE(ca);
  pp::adp::OpenParams opb = op;
  opb.peer = p.addr_a;
  auto cb = p.ep_b->Open(opb);
  ASSERT_TRUE(cb);

  EXPECT_EQ((*ca)->LivenessWindowMs(), pp::adp::kAliveTimeoutMs);
  ASSERT_TRUE((*ca)->SendKeepalive(p.clock->NowMs(), 10'000));
  p.ep_b->Pump();
  EXPECT_EQ((*cb)->PeerKeepaliveIntervalMs(), 10'000u);
  EXPECT_EQ((*cb)->LivenessWindowMs(), 25'000);

  // B echoed at once (flags 0, its own cadence 0) — A has fresh RX and does not echo back.
  p.ep_a->Pump();
  EXPECT_EQ((*ca)->LastAuthRxMs(), p.clock->NowMs());
  EXPECT_EQ((*ca)->PeerKeepaliveIntervalMs(), 0u);
  EXPECT_EQ((*ca)->LivenessWindowMs(), 25'000) << "local cadence widens the sender's window too";
  p.ep_b->Pump();

  // Silent for 20 s: alive under the widened window, dead under the cold one.
  p.clock->Advance(20'000);
  EXPECT_TRUE((*cb)->LooksAlive(p.clock->NowMs()));
  EXPECT_TRUE((*ca)->LooksAlive(p.clock->NowMs()));

  // Stop: both sides fall back to the cold window.
  ASSERT_TRUE((*ca)->StopKeepalive(p.clock->NowMs()));
  p.ep_b->Pump();
  EXPECT_EQ((*cb)->PeerKeepaliveIntervalMs(), 0u);
  EXPECT_EQ((*cb)->LivenessWindowMs(), pp::adp::kAliveTimeoutMs);
  EXPECT_EQ((*ca)->LivenessWindowMs(), pp::adp::kAliveTimeoutMs);
}

TEST_F(AdpConnTest, PathMigrate) {
  auto p = MakePair();

  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  auto ca = p.ep_a->Open(op);
  ASSERT_TRUE(ca);

  pp::adp::OpenParams opb = op;
  opb.peer = p.addr_a;
  auto cb = p.ep_b->Open(opb);
  ASSERT_TRUE(cb);

  std::vector<pp::adp::IpEndpoint> paths;
  (*cb)->OnPathChange([&](const pp::adp::IpEndpoint&, const pp::adp::IpEndpoint& to) { paths.push_back(to); });

  // New client path (same assoc) — B should migrate peer endpoint.
  auto addr_c = pp::adp::IpEndpoint::V4(10, 0, 0, 1, 1001);
  auto io_c = std::make_shared<pp::adp::MemoryDatagramIo>(p.hub, addr_c);
  auto ep_c = std::make_unique<pp::adp::Endpoint>(io_c, p.clock);
  pp::adp::OpenParams opc = op;
  opc.peer = p.addr_b;
  auto cc = ep_c->Open(opc);
  ASSERT_TRUE(cc);
  ASSERT_TRUE(
      (*cc)->Send(pp::adp::QosClass::BestEffort, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("b"), 1)));
  p.ep_b->Pump();
  ASSERT_FALSE(paths.empty());
  EXPECT_EQ(paths.back(), addr_c);
  EXPECT_EQ((*cb)->PeerEndpoint(), addr_c);
}

/** A fresh plain packet on `conn`'s association from `from`, HMAC'd with `key`, delivered at the clock's now. */
void DeliverPlain(pp::adp::Connection& conn, const pp::adp::VirtualClock& clock, const pp::adp::IpEndpoint& from,
                  const pp::adp::PeerKey& key, const uint32_t seq) {
  pp::adp::WirePacket pkt;
  pkt.type = pp::adp::PacketType::PlainBestEffort;
  pkt.assoc = conn.Id();
  pkt.seq = seq;
  pkt.timestamp_ms = static_cast<uint32_t>(static_cast<uint64_t>(clock.NowMs()) & 0xffffffffull);
  pkt.payload = {1};
  auto encoded = pp::adp::WireCodec::Encode(pkt);
  ASSERT_TRUE(encoded);
  auto sealed = pp::adp::HmacBinder(key).Seal(*encoded);
  ASSERT_TRUE(sealed);
  conn.HandleDatagram(from, *sealed, clock.NowMs());
}

/** How many datagrams wait at `io` (taken off it). */
size_t Drain(pp::adp::MemoryDatagramIo& io) {
  size_t n = 0;
  for (auto got = io.RecvFrom(); got && got->has_value(); got = io.RecvFrom()) {
    ++n;
  }
  return n;
}

// Before its binder key is upgraded an association's packets are HMAC'd with the public pre-session key: a fresh one
// from another address is taken, and the association keeps sending where it was opened to. Once authenticated, a fresh
// packet from a new address moves it there (a NAT rebinding, a handoff).
TEST_F(AdpConnTest, APathMovesOnlyOnceTheAssociationIsAuthenticated) {
  auto p = MakePair();
  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  op.reduce_rtx_until_authenticated = true; // authenticated only once its binder is upgraded, as a host's are
  auto ca = p.ep_a->Open(op);
  ASSERT_TRUE(ca);
  std::vector<pp::adp::IpEndpoint> paths;
  (*ca)->OnPathChange([&](const pp::adp::IpEndpoint&, const pp::adp::IpEndpoint& to) { paths.push_back(to); });
  const auto addr_c = pp::adp::IpEndpoint::V4(10, 0, 0, 9, 1009);
  pp::adp::MemoryDatagramIo io_c(p.hub, addr_c);

  DeliverPlain(**ca, *p.clock, addr_c, Key(), 1);
  EXPECT_EQ((*ca)->LastAuthRxMs(), p.clock->NowMs()) << "taken";
  EXPECT_EQ((*ca)->PeerEndpoint(), p.addr_b) << "not authenticated: the path stays";
  EXPECT_TRUE(paths.empty());
  ASSERT_TRUE((*ca)->Send(pp::adp::QosClass::BestEffort, std::vector<uint8_t>{7}));
  EXPECT_EQ(Drain(*p.io_b), 1u) << "it still sends where it was opened to";
  EXPECT_EQ(Drain(io_c), 0u);

  const pp::adp::PeerKey session = Key(2);
  ASSERT_TRUE((*ca)->UpgradeBinder(session.bytes));
  p.clock->Advance(10);
  DeliverPlain(**ca, *p.clock, addr_c, session, 2);
  EXPECT_EQ((*ca)->PeerEndpoint(), addr_c) << "authenticated: a fresh packet from a new address moves it";
  ASSERT_EQ(paths.size(), 1u);
  EXPECT_EQ(paths[0], addr_c);
  ASSERT_TRUE((*ca)->Send(pp::adp::QosClass::BestEffort, std::vector<uint8_t>{8}));
  EXPECT_EQ(Drain(io_c), 1u);
  EXPECT_EQ(Drain(*p.io_b), 0u);
}

// An accepted association sends where its first datagram came from; a fresh pre-session packet of the same association
// from elsewhere does not move it before the association is authenticated.
TEST_F(AdpConnTest, AnAcceptedAssociationKeepsItsFirstAddressUntilAuthenticated) {
  auto p = MakePair();
  p.ep_b->SetAcceptKey(Key());
  p.ep_b->SetAcceptEnabled(true);
  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  auto ca = p.ep_a->Open(op);
  ASSERT_TRUE(ca);
  ASSERT_TRUE((*ca)->Send(pp::adp::QosClass::BestEffort, std::vector<uint8_t>{1}));
  p.ep_b->Pump();
  auto cb = p.ep_b->Find(Aid());
  ASSERT_NE(cb, nullptr);
  ASSERT_EQ(cb->PeerEndpoint(), p.addr_a);

  const auto addr_c = pp::adp::IpEndpoint::V4(10, 0, 0, 9, 1009);
  p.clock->Advance(10);
  DeliverPlain(*cb, *p.clock, addr_c, Key(), 2);
  EXPECT_EQ(cb->LastAuthRxMs(), p.clock->NowMs()) << "taken";
  EXPECT_EQ(cb->PeerEndpoint(), p.addr_a) << "not authenticated: the path stays";
}

// An association opened with no peer address (0.0.0.0) has nowhere to send: the first fresh packet's address is its
// peer's, authenticated or not.
TEST_F(AdpConnTest, AnAssociationWithNoPeerAddressTakesTheFirstPacketsAddress) {
  auto p = MakePair();
  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = pp::adp::IpEndpoint::V4(0, 0, 0, 0, 0);
  op.reduce_rtx_until_authenticated = true;
  auto ca = p.ep_a->Open(op);
  ASSERT_TRUE(ca);
  DeliverPlain(**ca, *p.clock, p.addr_b, Key(), 1);
  EXPECT_EQ((*ca)->PeerEndpoint(), p.addr_b);
}

// The path followed any authenticated packet before the replay check —
// a replayed packet from a new address redirected the association. A replayed data seq must not
// move the path (or refresh liveness); a fresh packet from the new address still does.
TEST_F(AdpConnTest, ReplayedPacketFromANewAddressDoesNotMoveThePath) {
  auto p = MakePair();
  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  auto ca = p.ep_a->Open(op);
  ASSERT_TRUE(ca);
  pp::adp::OpenParams opb = op;
  opb.peer = p.addr_a;
  auto cb = p.ep_b->Open(opb);
  ASSERT_TRUE(cb);
  std::vector<pp::adp::IpEndpoint> paths;
  (*cb)->OnPathChange([&](const pp::adp::IpEndpoint&, const pp::adp::IpEndpoint& to) { paths.push_back(to); });

  const auto one = std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("a"), 1);
  ASSERT_TRUE((*ca)->Send(pp::adp::QosClass::BestEffort, one)); // seq 1 from A's path
  p.ep_b->Pump();
  ASSERT_EQ((*cb)->PeerEndpoint(), p.addr_a);

  // Same association, other address, same seq 1: B has seen it — a replay.
  auto addr_c = pp::adp::IpEndpoint::V4(10, 0, 0, 9, 1009);
  auto io_c = std::make_shared<pp::adp::MemoryDatagramIo>(p.hub, addr_c);
  auto ep_c = std::make_unique<pp::adp::Endpoint>(io_c, p.clock);
  pp::adp::OpenParams opc = op;
  opc.peer = p.addr_b;
  auto cc = ep_c->Open(opc);
  ASSERT_TRUE(cc);
  const int64_t rx_before = (*cb)->LastAuthRxMs();
  p.clock->Advance(10);
  ASSERT_TRUE((*cc)->Send(pp::adp::QosClass::BestEffort, one));
  p.ep_b->Pump();
  EXPECT_EQ((*cb)->PeerEndpoint(), p.addr_a) << "a replayed seq must not redirect the path";
  EXPECT_TRUE(paths.empty());
  EXPECT_EQ((*cb)->LastAuthRxMs(), rx_before) << "nor count as the peer being alive";

  // A fresh seq from the new address (a real rebind) moves it.
  ASSERT_TRUE((*cc)->Send(pp::adp::QosClass::BestEffort, one)); // seq 2
  p.ep_b->Pump();
  EXPECT_EQ((*cb)->PeerEndpoint(), addr_c);
  ASSERT_FALSE(paths.empty());
  EXPECT_EQ(paths.back(), addr_c);
}

// An idle warm/hot link sends only keepalives (seq 0): after a NAT rebind the newest keepalive
// alone must still move the path.
TEST_F(AdpConnTest, KeepaliveAfterRebindMovesThePath) {
  auto p = MakePair();
  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  auto ca = p.ep_a->Open(op);
  ASSERT_TRUE(ca);
  pp::adp::OpenParams opb = op;
  opb.peer = p.addr_a;
  auto cb = p.ep_b->Open(opb);
  ASSERT_TRUE(cb);
  ASSERT_TRUE((*ca)->SendKeepalive(p.clock->NowMs(), 10'000));
  p.ep_b->Pump();
  ASSERT_EQ((*cb)->PeerEndpoint(), p.addr_a);

  const auto rebound = pp::adp::IpEndpoint::V4(10, 0, 0, 1, 4242);
  p.io_a->Rebind(rebound);
  p.clock->Advance(10'000);
  ASSERT_TRUE((*ca)->SendKeepalive(p.clock->NowMs(), 10'000));
  p.ep_b->Pump();
  EXPECT_EQ((*cb)->PeerEndpoint(), rebound);
  EXPECT_EQ((*cb)->LastAuthRxMs(), p.clock->NowMs());
}

TEST_F(AdpConnTest, NatReplyUsesObservedAddr) {
  auto p = MakePair();
  p.ep_b->SetAcceptKey(Key());
  p.ep_b->SetAcceptEnabled(true);

  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  auto ca = p.ep_a->Open(op);
  ASSERT_TRUE(ca);

  std::string reply;
  (*ca)->OnMessage([&](const pp::adp::Message& m) { reply.assign(m.payload.begin(), m.payload.end()); });

  ASSERT_TRUE((*ca)->Send(pp::adp::QosClass::BestEffort,
                          std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("ping"), 4)));
  p.ep_b->Pump();
  auto cb = p.ep_b->Find(Aid());
  ASSERT_NE(cb, nullptr);
  EXPECT_EQ(cb->PeerEndpoint(), p.addr_a);
  ASSERT_TRUE(
      cb->Send(pp::adp::QosClass::BestEffort, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("pong"), 4)));
  p.ep_a->Pump();
  EXPECT_EQ(reply, "pong");
}

TEST_F(AdpConnTest, TimestampSkewReject) {
  auto p = MakePair();
  p.ep_b->SetAcceptKey(Key());
  p.ep_b->SetAcceptEnabled(true);

  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  op.skew_ms = 1000;
  auto ca = p.ep_a->Open(op);
  ASSERT_TRUE(ca);

  ASSERT_TRUE(
      (*ca)->Send(pp::adp::QosClass::BestEffort, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("z"), 1)));
  p.clock->Advance(120'000); // > kDefaultSkewMs on accept path
  p.ep_b->Pump();
  EXPECT_EQ(p.ep_b->Find(Aid()), nullptr);
}

TEST_F(AdpConnTest, SendAfterCloseFails) {
  auto p = MakePair();
  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  auto ca = p.ep_a->Open(op);
  ASSERT_TRUE(ca);
  (*ca)->Close();
  EXPECT_FALSE(
      (*ca)->Send(pp::adp::QosClass::BestEffort, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("z"), 1)));
}

TEST_F(AdpConnTest, DemuxMultipleAssocs) {
  auto p = MakePair();
  p.ep_b->SetAcceptKey(Key());
  p.ep_b->SetAcceptEnabled(true);

  auto open = [&](uint8_t idv) {
    pp::adp::OpenParams op;
    op.key = Key();
    op.id = Aid(idv);
    op.mint_id = false;
    op.peer = p.addr_b;
    return p.ep_a->Open(op);
  };
  auto c1 = open(1);
  auto c2 = open(2);
  ASSERT_TRUE(c1);
  ASSERT_TRUE(c2);
  ASSERT_TRUE(
      (*c1)->Send(pp::adp::QosClass::BestEffort, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("1"), 1)));
  ASSERT_TRUE(
      (*c2)->Send(pp::adp::QosClass::BestEffort, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("2"), 1)));
  p.ep_b->Pump();
  EXPECT_NE(p.ep_b->Find(Aid(1)), nullptr);
  EXPECT_NE(p.ep_b->Find(Aid(2)), nullptr);
}

// Release compatibility: a Close's payload says why. Unspecified is an empty payload, exactly what v6.0.0 sends.
TEST_F(AdpConnTest, ClosePayloadRoundTrip) {
  using pp::adp::CloseReason;
  using pp::adp::WireCodec;
  EXPECT_TRUE(WireCodec::EncodeClosePayload(CloseReason::Unspecified).empty());
  EXPECT_EQ(WireCodec::EncodeClosePayload(CloseReason::TableFull), (std::vector<uint8_t>{1}));
  EXPECT_EQ(WireCodec::EncodeClosePayload(CloseReason::Admission), (std::vector<uint8_t>{2}));
  EXPECT_EQ(WireCodec::EncodeClosePayload(CloseReason::HandshakeFailed), (std::vector<uint8_t>{3}));
  EXPECT_EQ(WireCodec::EncodeClosePayload(CloseReason::Shutdown), (std::vector<uint8_t>{5}));
  const uint8_t ours[] = {1};
  EXPECT_EQ(WireCodec::EncodeClosePayload(CloseReason::UnsupportedMshVersion, ours), (std::vector<uint8_t>{4, 1, 1}));

  // A v6.0.0 Close: no payload.
  EXPECT_EQ(WireCodec::DecodeClosePayload({}).reason, CloseReason::Unspecified);
  const std::vector<uint8_t> msh = {4, 2, 1, 2, 0xEE}; // a later release's byte after the versions
  const auto decoded = WireCodec::DecodeClosePayload(msh);
  EXPECT_EQ(decoded.reason, CloseReason::UnsupportedMshVersion);
  EXPECT_EQ(decoded.versions, (std::vector<uint8_t>{1, 2}));
  const std::vector<uint8_t> truncated = {4, 3, 1};
  EXPECT_EQ(WireCodec::DecodeClosePayload(truncated).versions, (std::vector<uint8_t>{1}));
  const std::vector<uint8_t> later = {0x40, 9, 9};
  EXPECT_EQ(static_cast<uint8_t>(WireCodec::DecodeClosePayload(later).reason), 0x40);
  EXPECT_STREQ(pp::adp::CloseReasonName(WireCodec::DecodeClosePayload(later).reason), "unknown");
  EXPECT_STREQ(pp::adp::CloseReasonName(CloseReason::TableFull), "table-full");
}

// The reason crosses the wire inside the HMAC'd Close, read by the dialer; an empty one (v6.0.0) reads Unspecified.
TEST_F(AdpConnTest, ADialerReadsTheReasonOfThePeersClose) {
  for (const bool with_reason : {true, false}) {
    auto p = MakePair();
    p.ep_b->SetAcceptKey(Key());
    p.ep_b->SetAcceptEnabled(true);
    pp::adp::OpenParams op;
    op.key = Key();
    op.id = Aid();
    op.mint_id = false;
    op.peer = p.addr_b;
    op.dialer_backoff = true; // a dialer takes a pre-auth Close as a refusal
    auto ca = p.ep_a->Open(op);
    ASSERT_TRUE(ca);
    ASSERT_TRUE((*ca)->Send(pp::adp::QosClass::BestEffort,
                            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("hi"), 2)));
    p.ep_b->Pump();
    auto cb = p.ep_b->Find(Aid());
    ASSERT_NE(cb, nullptr);
    const uint8_t ours[] = {1};
    if (with_reason) {
      cb->Close(pp::adp::CloseReason::UnsupportedMshVersion, ours);
    } else {
      cb->Close();
    }
    p.ep_a->Pump();
    ASSERT_TRUE((*ca)->PeerClosed()) << with_reason;
    if (with_reason) {
      EXPECT_EQ((*ca)->PeerClose().reason, pp::adp::CloseReason::UnsupportedMshVersion);
      EXPECT_EQ((*ca)->PeerClose().versions, (std::vector<uint8_t>{1}));
    } else {
      EXPECT_EQ((*ca)->PeerClose().reason, pp::adp::CloseReason::Unspecified);
      EXPECT_TRUE((*ca)->PeerClose().versions.empty());
    }
  }
}

} // namespace
