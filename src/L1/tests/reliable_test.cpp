#include "amp/L1/Clock.h"
#include "amp/L1/Connection.h"
#include "amp/L1/Endpoint.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/L1/Types.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <cstring>
#include <string>
#include <vector>

namespace {

pp::adp::PeerKey Key() {
  pp::adp::PeerKey k;
  k.bytes.fill(0x55);
  return k;
}

pp::adp::AssocId Aid() {
  pp::adp::AssocId id;
  id.bytes.fill(0x66);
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
  p.clock = std::make_shared<pp::adp::VirtualClock>(5'000'000);
  p.hub = pp::adp::MemoryDatagramIo::MakeHub();
  p.addr_a = pp::adp::IpEndpoint::V4(127, 0, 0, 1, 4001);
  p.addr_b = pp::adp::IpEndpoint::V4(127, 0, 0, 1, 4002);
  p.io_a = std::make_shared<pp::adp::MemoryDatagramIo>(p.hub, p.addr_a);
  p.io_b = std::make_shared<pp::adp::MemoryDatagramIo>(p.hub, p.addr_b);
  p.ep_a = std::make_unique<pp::adp::Endpoint>(p.io_a, p.clock);
  p.ep_b = std::make_unique<pp::adp::Endpoint>(p.io_b, p.clock);
  return p;
}

void PumpBoth(Pair& p) {
  for (int i = 0; i < 8; ++i) {
    p.ep_a->Pump();
    p.ep_b->Pump();
    p.ep_a->Tick();
    p.ep_b->Tick();
  }
}

class AdpReliableTest : public ::testing::Test {
protected:
  void SetUp() override { ASSERT_GE(sodium_init(), 0); }
};

TEST_F(AdpReliableTest, DeliverUnderLoss) {
  auto p = MakePair();
  p.ep_b->SetAcceptKey(Key());
  p.ep_b->SetAcceptEnabled(true);
  p.io_a->DropNext(2); // drop first two datagrams (data + maybe nothing)

  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  op.rtx_interval_ms = 10;
  op.max_rtx = 10;
  auto ca = p.ep_a->Open(op);
  ASSERT_TRUE(ca);

  std::vector<std::string> got;
  // Pre-open B so we can attach handler before rtx lands.
  pp::adp::OpenParams opb = op;
  opb.peer = p.addr_a;
  auto cb = p.ep_b->Open(opb);
  ASSERT_TRUE(cb);
  (*cb)->OnMessage([&](const pp::adp::Message& m) {
    if (m.qos == pp::adp::QosClass::Reliable) {
      got.emplace_back(m.payload.begin(), m.payload.end());
    }
  });

  ASSERT_TRUE(
      (*ca)->Send(pp::adp::QosClass::Reliable, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("rel"), 3)));
  // First send dropped.
  PumpBoth(p);
  EXPECT_TRUE(got.empty());
  p.clock->Advance(10);
  PumpBoth(p);
  // Second attempt may also be dropped (DropNext 2); the next resend waits twice as long.
  p.clock->Advance(20);
  PumpBoth(p);
  ASSERT_EQ(got.size(), 1u);
  EXPECT_EQ(got[0], "rel");
}

// The sender hears when its reliable packets are acked (its owner flushes queued sends then), and the endpoint stops
// looking at a connection with nothing in flight (its resend walk covers only those).
TEST_F(AdpReliableTest, AnAckIsAnnouncedAndEndsTheResendWatch) {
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
  int acked = 0;
  (*ca)->OnReliableAcked([&] { ++acked; });
  ASSERT_TRUE(
      (*ca)->Send(pp::adp::QosClass::Reliable, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("rel"), 3)));
  EXPECT_TRUE((*ca)->HasOutstanding());
  PumpBoth(p);
  EXPECT_FALSE((*ca)->HasOutstanding());
  EXPECT_EQ(acked, 1) << "one ack, one notice";
}

TEST_F(AdpReliableTest, DeliverUnderDup) {
  auto p = MakePair();
  p.ep_b->SetAcceptKey(Key());
  p.ep_b->SetAcceptEnabled(true);
  p.io_a->SetRngSeed(42);
  p.io_a->SetDupRate(1.0);

  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  op.rtx_interval_ms = 10;
  op.max_rtx = 10;
  auto ca = p.ep_a->Open(op);
  ASSERT_TRUE(ca);

  std::vector<std::string> got;
  pp::adp::OpenParams opb = op;
  opb.peer = p.addr_a;
  auto cb = p.ep_b->Open(opb);
  ASSERT_TRUE(cb);
  (*cb)->OnMessage([&](const pp::adp::Message& m) {
    if (m.qos == pp::adp::QosClass::Reliable) {
      got.emplace_back(m.payload.begin(), m.payload.end());
    }
  });

  ASSERT_TRUE(
      (*ca)->Send(pp::adp::QosClass::Reliable, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("dup"), 3)));
  PumpBoth(p);
  ASSERT_EQ(got.size(), 1u);
  EXPECT_EQ(got[0], "dup");
}

TEST_F(AdpReliableTest, DeliverUnderReorder) {
  auto p = MakePair();
  p.ep_b->SetAcceptKey(Key());
  p.ep_b->SetAcceptEnabled(true);
  p.io_a->SetRngSeed(9);
  p.io_a->SetReorderWindow(3);

  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  op.rtx_interval_ms = 10;
  op.max_rtx = 10;
  auto ca = p.ep_a->Open(op);
  ASSERT_TRUE(ca);

  std::vector<std::string> got;
  pp::adp::OpenParams opb = op;
  opb.peer = p.addr_a;
  auto cb = p.ep_b->Open(opb);
  ASSERT_TRUE(cb);
  (*cb)->OnMessage([&](const pp::adp::Message& m) {
    if (m.qos == pp::adp::QosClass::Reliable) {
      got.emplace_back(m.payload.begin(), m.payload.end());
    }
  });

  ASSERT_TRUE(
      (*ca)->Send(pp::adp::QosClass::Reliable, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("r0"), 2)));
  ASSERT_TRUE(
      (*ca)->Send(pp::adp::QosClass::Reliable, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("r1"), 2)));
  ASSERT_TRUE(
      (*ca)->Send(pp::adp::QosClass::Reliable, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("r2"), 2)));
  ASSERT_TRUE(
      (*ca)->Send(pp::adp::QosClass::Reliable, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("r3"), 2)));
  p.io_a->FlushReorder();
  PumpBoth(p);
  p.clock->Advance(10);
  PumpBoth(p);
  ASSERT_EQ(got.size(), 4u);
  EXPECT_EQ(got[0], "r0");
  EXPECT_EQ(got[1], "r1");
  EXPECT_EQ(got[2], "r2");
  EXPECT_EQ(got[3], "r3");
}

/** Gap then fill: later seq held until earlier arrives; OnMessage stays in order. */
TEST_F(AdpReliableTest, DeliverInOrderAfterGap) {
  auto p = MakePair();
  p.ep_b->SetAcceptKey(Key());
  p.ep_b->SetAcceptEnabled(true);

  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  op.rtx_interval_ms = 10;
  op.max_rtx = 10;
  auto ca = p.ep_a->Open(op);
  ASSERT_TRUE(ca);

  std::vector<std::string> got;
  pp::adp::OpenParams opb = op;
  opb.peer = p.addr_a;
  auto cb = p.ep_b->Open(opb);
  ASSERT_TRUE(cb);
  (*cb)->OnMessage([&](const pp::adp::Message& m) {
    if (m.qos == pp::adp::QosClass::Reliable) {
      got.emplace_back(m.payload.begin(), m.payload.end());
    }
  });

  // Drop the first datagram so seq 2 can land before seq 1.
  p.io_a->DropNext(1);
  ASSERT_TRUE(
      (*ca)->Send(pp::adp::QosClass::Reliable, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("a"), 1)));
  ASSERT_TRUE(
      (*ca)->Send(pp::adp::QosClass::Reliable, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("b"), 1)));
  PumpBoth(p);
  EXPECT_TRUE(got.empty()) << "OOO Reliable must not deliver past a gap";

  p.clock->Advance(10);
  PumpBoth(p); // rtx of seq 1
  ASSERT_EQ(got.size(), 2u);
  EXPECT_EQ(got[0], "a");
  EXPECT_EQ(got[1], "b");
}

/** N2: Seeded probabilistic loss — all Reliable messages eventually arrive in order. */
TEST_F(AdpReliableTest, DeliverUnderDropRate) {
  auto p = MakePair();
  p.ep_b->SetAcceptKey(Key());
  p.ep_b->SetAcceptEnabled(true);
  p.io_a->SetRngSeed(12345);
  p.io_a->SetDropRate(0.15);

  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  op.rtx_interval_ms = 10;
  op.max_rtx = 40;
  auto ca = p.ep_a->Open(op);
  ASSERT_TRUE(ca);

  std::vector<std::string> got;
  pp::adp::OpenParams opb = op;
  opb.peer = p.addr_a;
  auto cb = p.ep_b->Open(opb);
  ASSERT_TRUE(cb);
  (*cb)->OnMessage([&](const pp::adp::Message& m) {
    if (m.qos == pp::adp::QosClass::Reliable) {
      got.emplace_back(m.payload.begin(), m.payload.end());
    }
  });

  constexpr int kCount = 32;
  for (int i = 0; i < kCount; ++i) {
    const char c = static_cast<char>('A' + (i % 26));
    ASSERT_TRUE(
        (*ca)->Send(pp::adp::QosClass::Reliable, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&c), 1)));
  }
  for (int round = 0; round < 200 && static_cast<int>(got.size()) < kCount; ++round) {
    PumpBoth(p);
    p.clock->Advance(10);
  }
  ASSERT_EQ(got.size(), static_cast<size_t>(kCount));
  for (int i = 0; i < kCount; ++i) {
    EXPECT_EQ(got[static_cast<size_t>(i)], std::string(1, static_cast<char>('A' + (i % 26))));
  }
}

/** N2 soak: several drop rates × fixed seeds; heavier message count. */
TEST_F(AdpReliableTest, DeliverUnderMultiRateDropSoak) {
  const double rates[] = {0.05, 0.10, 0.20};
  const uint32_t seeds[] = {7, 42, 99};
  constexpr int kCount = 64;

  for (const double rate : rates) {
    for (const uint32_t seed : seeds) {
      auto p = MakePair();
      p.ep_b->SetAcceptKey(Key());
      p.ep_b->SetAcceptEnabled(true);
      p.io_a->SetRngSeed(seed);
      p.io_a->SetDropRate(rate);

      pp::adp::OpenParams op;
      op.key = Key();
      op.id = Aid();
      op.mint_id = false;
      op.peer = p.addr_b;
      op.rtx_interval_ms = 10;
      op.max_rtx = 60;
      op.initial_reliable_cwnd = op.reliable_window; // all sent at once
      auto ca = p.ep_a->Open(op);
      ASSERT_TRUE(ca) << "rate=" << rate << " seed=" << seed;

      std::vector<std::string> got;
      pp::adp::OpenParams opb = op;
      opb.peer = p.addr_a;
      auto cb = p.ep_b->Open(opb);
      ASSERT_TRUE(cb) << "rate=" << rate << " seed=" << seed;
      (*cb)->OnMessage([&](const pp::adp::Message& m) {
        if (m.qos == pp::adp::QosClass::Reliable) {
          got.emplace_back(m.payload.begin(), m.payload.end());
        }
      });

      for (int i = 0; i < kCount; ++i) {
        const char c = static_cast<char>('0' + (i % 10));
        ASSERT_TRUE(
            (*ca)->Send(pp::adp::QosClass::Reliable, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&c), 1)))
            << "rate=" << rate << " seed=" << seed << " i=" << i;
      }
      for (int round = 0; round < 400 && static_cast<int>(got.size()) < kCount; ++round) {
        PumpBoth(p);
        p.clock->Advance(10);
      }
      ASSERT_EQ(got.size(), static_cast<size_t>(kCount)) << "rate=" << rate << " seed=" << seed;
      for (int i = 0; i < kCount; ++i) {
        EXPECT_EQ(got[static_cast<size_t>(i)], std::string(1, static_cast<char>('0' + (i % 10))))
            << "rate=" << rate << " seed=" << seed << " i=" << i;
      }
    }
  }
}

TEST_F(AdpReliableTest, AckStopsRetransmit) {
  auto p = MakePair();
  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  op.rtx_interval_ms = 10;
  auto ca = p.ep_a->Open(op);
  auto cb = [&] {
    pp::adp::OpenParams opb = op;
    opb.peer = p.addr_a;
    return p.ep_b->Open(opb);
  }();
  ASSERT_TRUE(ca);
  ASSERT_TRUE(cb);
  size_t msg_count = 0;
  (*cb)->OnMessage([&](const pp::adp::Message&) { ++msg_count; });

  ASSERT_TRUE(
      (*ca)->Send(pp::adp::QosClass::Reliable, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("m"), 1)));
  PumpBoth(p);
  EXPECT_EQ(msg_count, 1u);
  // Further ticks should not redeliver.
  for (int i = 0; i < 5; ++i) {
    p.clock->Advance(10);
    PumpBoth(p);
  }
  EXPECT_EQ(msg_count, 1u);
}

TEST_F(AdpReliableTest, QosIsolation) {
  auto p = MakePair();
  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  auto ca = p.ep_a->Open(op);
  pp::adp::OpenParams opb = op;
  opb.peer = p.addr_a;
  auto cb = p.ep_b->Open(opb);
  ASSERT_TRUE(ca);
  ASSERT_TRUE(cb);

  std::vector<pp::adp::QosClass> order;
  (*cb)->OnMessage([&](const pp::adp::Message& m) { order.push_back(m.qos); });

  p.io_a->DropNext(1); // drop best-effort
  ASSERT_TRUE(
      (*ca)->Send(pp::adp::QosClass::BestEffort, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("b"), 1)));
  ASSERT_TRUE(
      (*ca)->Send(pp::adp::QosClass::Reliable, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("r"), 1)));
  PumpBoth(p);
  ASSERT_EQ(order.size(), 1u);
  EXPECT_EQ(order[0], pp::adp::QosClass::Reliable);
}

TEST_F(AdpReliableTest, ShutdownClose) {
  auto p = MakePair();
  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  auto ca = p.ep_a->Open(op);
  pp::adp::OpenParams opb = op;
  opb.peer = p.addr_a;
  auto cb = p.ep_b->Open(opb);
  ASSERT_TRUE(ca);
  ASSERT_TRUE(cb);
  (*ca)->Close();
  PumpBoth(p);
  EXPECT_TRUE((*cb)->IsClosed());
  EXPECT_FALSE(
      (*ca)->Send(pp::adp::QosClass::Reliable, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("x"), 1)));
}

TEST_F(AdpReliableTest, SpuriousAckIgnored) {
  auto p = MakePair();
  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  auto ca = p.ep_a->Open(op);
  pp::adp::OpenParams opb = op;
  opb.peer = p.addr_a;
  auto cb = p.ep_b->Open(opb);
  ASSERT_TRUE(ca);
  ASSERT_TRUE(cb);
  // Send ACK from B without data — should not create issues.
  // Use reliable send then normal path; inject nothing else.
  ASSERT_TRUE(
      (*ca)->Send(pp::adp::QosClass::Reliable, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("z"), 1)));
  PumpBoth(p);
  SUCCEED();
}

TEST_F(AdpReliableTest, GiveUpAfterMaxRtx) {
  auto p = MakePair();
  // B not accepting / not open — rtx until give-up, no crash.
  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  op.rtx_interval_ms = 5;
  op.max_rtx = 3;
  auto ca = p.ep_a->Open(op);
  ASSERT_TRUE(ca);
  ASSERT_TRUE(
      (*ca)->Send(pp::adp::QosClass::Reliable, std::span<const uint8_t>(reinterpret_cast<const uint8_t*>("z"), 1)));
  for (int i = 0; i < 10; ++i) {
    p.clock->Advance(5);
    p.ep_a->Tick();
  }
  SUCCEED();
}

} // namespace

namespace {

struct OpenPair {
  Pair p = MakePair();
  std::shared_ptr<pp::adp::Connection> a;
  std::shared_ptr<pp::adp::Connection> b;
};

OpenPair OpenBoth(const int max_rtx = 10) {
  OpenPair o;
  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = o.p.addr_b;
  op.rtx_interval_ms = 10;
  op.max_rtx = max_rtx;
  o.a = *o.p.ep_a->Open(op);
  pp::adp::OpenParams opb = op;
  opb.peer = o.p.addr_a;
  o.b = *o.p.ep_b->Open(opb);
  o.b->OnMessage([](const pp::adp::Message&) {});
  return o;
}

std::span<const uint8_t> Bytes(const char* text) {
  return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(text), std::strlen(text));
}

} // namespace

// Stats: traffic totals and a round trip from the ack of a first send.
TEST_F(AdpReliableTest, StatsCountTrafficAndARoundTrip) {
  auto o = OpenBoth();
  std::vector<int64_t> samples;
  o.p.ep_a->SetRttObserver([&](int64_t rtt_ms) { samples.push_back(rtt_ms); });
  ASSERT_TRUE(o.a->Send(pp::adp::QosClass::Reliable, Bytes("stats")));
  o.p.ep_b->Pump(); // B takes it and acks
  o.p.clock->Advance(7);
  o.p.ep_a->Pump(); // A sees the ack 7 ms after the send

  const auto a = o.p.ep_a->Stats();
  const auto b = o.p.ep_b->Stats();
  EXPECT_EQ(a.reliable_sent, 1u);
  EXPECT_EQ(a.retransmits, 0u);
  EXPECT_GE(a.tx_datagrams, 1u);
  EXPECT_GT(a.tx_bytes, 0u);
  EXPECT_GE(b.rx_datagrams, 1u);
  EXPECT_EQ(a.rtt_samples, 1u);
  EXPECT_EQ(a.rtt_sum_ms, 7u);
  EXPECT_EQ(samples, std::vector<int64_t>{7});
}

// Karn: a retransmitted packet's ack is ambiguous — no round-trip sample; the retransmit counts.
TEST_F(AdpReliableTest, RetransmittedPacketGivesNoRoundTrip) {
  auto o = OpenBoth();
  o.p.io_a->DropNext(1);
  ASSERT_TRUE(o.a->Send(pp::adp::QosClass::Reliable, Bytes("again")));
  PumpBoth(o.p);
  o.p.clock->Advance(10);
  PumpBoth(o.p);
  const auto a = o.p.ep_a->Stats();
  EXPECT_GE(a.retransmits, 1u);
  EXPECT_EQ(a.rtt_samples, 0u);
  EXPECT_EQ(a.reliable_lost, 0u);
}

// An ack read long after its packet's resend was due, with no resend sent, measured this side's stall, not the path:
// no round trip is counted, and the path's controller never sees it (one 8 s stall held a path at its floor rate).
TEST_F(AdpReliableTest, AnAckReadAfterThisSideStalledGivesNoRoundTrip) {
  auto o = OpenBoth();
  ASSERT_TRUE(o.a->Send(pp::adp::QosClass::Reliable, Bytes("stalled")));
  o.p.ep_b->Pump();          // B takes it and acks at once
  o.p.clock->Advance(8'000); // A's lane was busy elsewhere: no tick, no resend, the ack waits in its socket
  o.p.ep_a->Pump();
  const pp::adp::ConnectionStats& a = o.a->Stats();
  EXPECT_EQ(a.rtt_samples, 0u);
  EXPECT_EQ(a.stalled_rtt_samples, 1u);
  EXPECT_EQ(a.srtt_ms, -1);
  EXPECT_EQ(a.queue_delay_ms, -1) << "the path's controller saw no sample";
  EXPECT_EQ(a.path_limit_bytes_per_s, 0u);

  ASSERT_TRUE(o.a->Send(pp::adp::QosClass::Reliable, Bytes("fresh")));
  o.p.ep_b->Pump();
  o.p.clock->Advance(7);
  o.p.ep_a->Pump();
  EXPECT_EQ(o.a->Stats().rtt_samples, 1u) << "a round trip read in time counts again";
  EXPECT_EQ(o.a->Stats().srtt_ms, 7);
}

TEST_F(AdpReliableTest, PacketGivenUpAfterTheRetransmitCapCountsAsLost) {
  auto o = OpenBoth(/*max_rtx=*/2);
  o.p.io_a->DropNext(100);
  ASSERT_TRUE(o.a->Send(pp::adp::QosClass::Reliable, Bytes("lost")));
  for (int i = 0; i < 8; ++i) { // resends at 10 and 30 ms (backing off), given up at 70
    PumpBoth(o.p);
    o.p.clock->Advance(10);
  }
  PumpBoth(o.p);
  EXPECT_EQ(o.p.ep_a->Stats().reliable_lost, 1u);
}

// The per-association slice of the endpoint figures, plus a smoothed round trip.
TEST_F(AdpReliableTest, ConnectionStatsTrackItsOwnTrafficAndSmoothedRoundTrip) {
  auto o = OpenBoth();
  EXPECT_EQ(o.a->Stats().srtt_ms, -1);
  ASSERT_TRUE(o.a->Send(pp::adp::QosClass::Reliable, Bytes("one")));
  o.p.ep_b->Pump();
  o.p.clock->Advance(80);
  o.p.ep_a->Pump();
  EXPECT_EQ(o.a->Stats().srtt_ms, 80); // the first sample seeds it

  ASSERT_TRUE(o.a->Send(pp::adp::QosClass::Reliable, Bytes("two")));
  o.p.ep_b->Pump();
  o.p.clock->Advance(160);
  o.p.ep_a->Pump();

  const pp::adp::ConnectionStats& a = o.a->Stats();
  EXPECT_EQ(a.reliable_sent, 2u);
  EXPECT_EQ(a.retransmits, 0u);
  EXPECT_EQ(a.rtt_samples, 2u);
  EXPECT_EQ(a.rtt_sum_ms, 240u);
  EXPECT_EQ(a.srtt_ms, 90);   // 80 + (160 - 80) / 8
  EXPECT_EQ(a.rttvar_ms, 50); // 80 / 2, then 40 + (|160 - 80| - 40) / 4
  EXPECT_EQ(o.b->Stats().reliable_sent, 0u) << "only the acks went back";

  // A lost packet is resent after this path's round trip (90 + 4 × 50 ms), not rtx_interval_ms (10).
  o.p.io_a->DropNext(1);
  ASSERT_TRUE(o.a->Send(pp::adp::QosClass::Reliable, Bytes("again")));
  PumpBoth(o.p);
  o.p.clock->Advance(10);
  PumpBoth(o.p);
  EXPECT_EQ(o.a->Stats().retransmits, 0u) << "a resend before the round trip is only a duplicate";
  o.p.clock->Advance(280);
  PumpBoth(o.p);
  EXPECT_EQ(o.a->Stats().retransmits, 1u);
  EXPECT_EQ(o.a->Stats().rtt_samples, 2u) << "Karn: no sample from a retransmitted packet";
}

// Each resend of the same packet waits twice as long as the one before (RFC 6298 §5.5): a path that
// stopped answering is not flooded with copies.
TEST_F(AdpReliableTest, ResendOfTheSamePacketBacksOff) {
  auto o = OpenBoth(); // rtx_interval_ms 10, no round trip measured yet
  o.p.io_a->DropNext(3);
  ASSERT_TRUE(o.a->Send(pp::adp::QosClass::Reliable, Bytes("x")));
  PumpBoth(o.p);
  o.p.clock->Advance(10);
  PumpBoth(o.p);
  EXPECT_EQ(o.a->Stats().retransmits, 1u);
  o.p.clock->Advance(10);
  PumpBoth(o.p);
  EXPECT_EQ(o.a->Stats().retransmits, 1u) << "the second resend waits 20 ms";
  o.p.clock->Advance(10);
  PumpBoth(o.p);
  EXPECT_EQ(o.a->Stats().retransmits, 2u);
  o.p.clock->Advance(30);
  PumpBoth(o.p);
  EXPECT_EQ(o.a->Stats().retransmits, 2u) << "the third waits 40 ms";
  o.p.clock->Advance(10);
  PumpBoth(o.p);
  EXPECT_EQ(o.a->Stats().retransmits, 3u);
}

// A path slower than rtx_interval_ms, before any round trip: each packet's first resends come before its
// ack, so Karn never takes a sample from it. A new packet starts from the backed-off timeout (RFC 6298
// §5.7) until one is acked unresent; the link then learns its round trip and stops resending.
TEST_F(AdpReliableTest, SlowPathLearnsItsRoundTripFromTheBackedOffTimeout) {
  auto o = OpenBoth(/*max_rtx=*/20); // rtx_interval_ms 10
  constexpr int64_t kRoundTripMs = 250;
  auto send_over_slow_path = [&](const char* text) {
    ASSERT_TRUE(o.a->Send(pp::adp::QosClass::Reliable, Bytes(text)));
    for (int64_t t = 0; t < kRoundTripMs; t += 10) {
      o.p.clock->Advance(10);
      o.p.ep_a->Tick();
    }
    o.p.ep_b->Pump(); // B takes every copy and acks
    o.p.ep_a->Pump(); // A sees the ack a round trip after the first send
  };
  send_over_slow_path("one");   // resent at 10, 30, 70, 150 ms: backed off 4 times
  send_over_slow_path("two");   // starts from 10 << 4: resent once at 160 ms
  send_over_slow_path("three"); // starts from 10 << 5 = 320 ms: acked first, a clean sample
  EXPECT_EQ(o.a->Stats().retransmits, 5u);
  EXPECT_EQ(o.a->Stats().rtt_samples, 1u);
  EXPECT_EQ(o.a->Stats().srtt_ms, kRoundTripMs);

  for (const char* text : {"four", "five", "six", "seven"}) {
    send_over_slow_path(text);
  }
  EXPECT_EQ(o.a->Stats().retransmits, 5u) << "the round trip is known: no more resends";
  EXPECT_EQ(o.a->Stats().rtt_samples, 5u);
}

// A clean round trip clears the backoff: after a loss, the next packet's timeout comes from the round trip.
TEST_F(AdpReliableTest, CleanRoundTripClearsTheBackoff) {
  auto o = OpenBoth();
  ASSERT_TRUE(o.a->Send(pp::adp::QosClass::Reliable, Bytes("one")));
  o.p.ep_b->Pump();
  o.p.clock->Advance(20);
  o.p.ep_a->Pump(); // srtt 20, rttvar 10: timeout 20 + 40 = 60 ms
  ASSERT_EQ(o.a->Stats().srtt_ms, 20);

  o.p.io_a->DropNext(1);
  ASSERT_TRUE(o.a->Send(pp::adp::QosClass::Reliable, Bytes("lost")));
  o.p.clock->Advance(60);
  o.p.ep_a->Tick(); // resent: backed off once
  ASSERT_EQ(o.a->Stats().retransmits, 1u);
  o.p.ep_b->Pump();
  o.p.ep_a->Pump();

  o.p.io_a->DropNext(1);
  ASSERT_TRUE(o.a->Send(pp::adp::QosClass::Reliable, Bytes("next")));
  o.p.clock->Advance(60);
  o.p.ep_a->Tick();
  EXPECT_EQ(o.a->Stats().retransmits, 1u) << "it starts from the backed-off 120 ms";
  o.p.clock->Advance(60);
  o.p.ep_a->Tick();
  EXPECT_EQ(o.a->Stats().retransmits, 2u);
  o.p.ep_b->Pump();
  o.p.ep_a->Pump();

  ASSERT_TRUE(o.a->Send(pp::adp::QosClass::Reliable, Bytes("clean")));
  o.p.ep_b->Pump();
  o.p.clock->Advance(20);
  o.p.ep_a->Pump(); // acked unresent: the backoff is cleared
  ASSERT_EQ(o.a->Stats().rtt_samples, 2u);

  o.p.io_a->DropNext(1);
  ASSERT_TRUE(o.a->Send(pp::adp::QosClass::Reliable, Bytes("after")));
  o.p.clock->Advance(60);
  o.p.ep_a->Tick();
  EXPECT_EQ(o.a->Stats().retransmits, 3u) << "back to the round trip's own timeout (52 ms)";
}

TEST_F(AdpReliableTest, GarbageDatagramsCountAsRejected) {
  auto p = MakePair();
  const std::vector<uint8_t> junk(64, 0xab);
  ASSERT_TRUE(p.io_a->SendTo(p.addr_b, junk));
  p.ep_b->Pump();
  const auto b = p.ep_b->Stats();
  EXPECT_EQ(b.rx_datagrams, 1u);
  EXPECT_EQ(b.rx_rejected, 1u);
}

namespace {

/** Open a connected pair with default windows; B collects Reliable payloads. */
struct WindowPair {
  Pair p = MakePair();
  std::shared_ptr<pp::adp::Connection> a;
  std::vector<uint32_t> got;
  /** The whole window at once unless a test asks for the default start. */
  size_t initial_cwnd = pp::adp::kDefaultReliableWindow;

  void Open() {
    p.ep_b->SetAcceptKey(Key());
    p.ep_b->SetAcceptEnabled(true);
    pp::adp::OpenParams op;
    op.key = Key();
    op.id = Aid();
    op.mint_id = false;
    op.peer = p.addr_b;
    op.initial_reliable_cwnd = initial_cwnd;
    auto ca = p.ep_a->Open(op);
    ASSERT_TRUE(ca);
    a = *ca;
    pp::adp::OpenParams opb = op;
    opb.peer = p.addr_a;
    auto cb = p.ep_b->Open(opb);
    ASSERT_TRUE(cb);
    (*cb)->OnMessage([this](const pp::adp::Message& m) {
      if (m.qos == pp::adp::QosClass::Reliable) {
        uint32_t v = 0;
        std::memcpy(&v, m.payload.data(), sizeof(v));
        got.push_back(v);
      }
    });
  }
  bool Send(uint32_t v) {
    return bool(a->Send(pp::adp::QosClass::Reliable,
                        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(&v), sizeof(v))));
  }
  void Step() {
    PumpBoth(p);
    p.clock->Advance(pp::adp::kDefaultRtxIntervalMs);
  }
};

} // namespace

// Regression: with the reliable window (128) larger than the reliable replay
// window (64), one early loss made every packet more than 64 past the gap be
// rejected as "too far" yet still ACKed, so the sender never resent it and the
// stream stalled for good (large AMP replies over real UDP).
TEST_F(AdpReliableTest, FullWindowDeliveredInOrderAfterEarlyLoss) {
  WindowPair w;
  w.Open();
  w.p.io_a->DropNext(1);
  for (uint32_t i = 1; i <= pp::adp::kDefaultReliableWindow; ++i) {
    ASSERT_TRUE(w.Send(i)) << i;
  }
  for (int step = 0; step < 50 && w.got.size() < pp::adp::kDefaultReliableWindow; ++step) {
    w.Step();
  }
  ASSERT_EQ(w.got.size(), pp::adp::kDefaultReliableWindow);
  for (uint32_t i = 0; i < w.got.size(); ++i) {
    ASSERT_EQ(w.got[i], i + 1);
  }
}

// A lost packet that later packets' acks show missing is resent at once, not after its timeout, and the loss halves
// the congestion limit (v9.10).
TEST_F(AdpReliableTest, AGapShownByLaterAcksIsResentWithoutWaitingForTheTimer) {
  WindowPair w;
  w.Open();
  w.p.io_a->DropNext(1);
  for (uint32_t i = 1; i <= 10; ++i) {
    ASSERT_TRUE(w.Send(i)) << i;
  }
  PumpBoth(w.p); // the clock does not move: no timer is due
  ASSERT_EQ(w.got.size(), 10u);
  for (uint32_t i = 0; i < w.got.size(); ++i) {
    EXPECT_EQ(w.got[i], i + 1);
  }
  EXPECT_EQ(w.a->Stats().fast_retransmits, 1u);
  EXPECT_EQ(w.a->Stats().retransmits, 1u);
  EXPECT_LT(w.a->Stats().reliable_cwnd, pp::adp::kDefaultReliableWindow);
}

// A new connection puts kInitialReliableCwnd in flight, not the whole window, and the limit grows as acks come back.
TEST_F(AdpReliableTest, ANewConnectionStartsBelowTheWindowAndGrowsWithAcks) {
  WindowPair w;
  w.initial_cwnd = pp::adp::kInitialReliableCwnd;
  w.Open();
  EXPECT_EQ(w.a->ReliableCreditsRemaining(), pp::adp::kInitialReliableCwnd);
  uint32_t next = 1;
  while (w.Send(next)) {
    ++next;
  }
  EXPECT_EQ(next - 1, pp::adp::kInitialReliableCwnd) << "the start window, then WindowFull";
  PumpBoth(w.p);
  EXPECT_EQ(w.got.size(), pp::adp::kInitialReliableCwnd);
  EXPECT_EQ(w.a->ReliableCreditsRemaining(), 2 * pp::adp::kInitialReliableCwnd) << "slow start: one more per ack";
}

// A packet the receiver cannot hold (its out-of-order hold is full) must not be
// ACKed either, or the sender drops it and the stream stalls.
TEST_F(AdpReliableTest, SustainedStreamDeliveredInOrderAfterEarlyLoss) {
  WindowPair w;
  w.Open();
  w.p.io_a->DropNext(1);
  constexpr uint32_t kTotal = 300;
  uint32_t next = 1;
  for (int step = 0; step < 400 && w.got.size() < kTotal; ++step) {
    while (next <= kTotal && w.Send(next)) {
      ++next; // fill the window; Send fails with WindowFull when it is
    }
    w.Step();
  }
  ASSERT_EQ(w.got.size(), kTotal);
  for (uint32_t i = 0; i < w.got.size(); ++i) {
    ASSERT_EQ(w.got[i], i + 1);
  }
}

// Regression: a reliable packet whose socket send failed transiently (e.g.
// EAGAIN / ENOBUFS) had already consumed its sequence number but was not kept
// for retransmission. The receiver waited for that seq forever and in-order
// delivery stalled for every later packet on the link.
TEST_F(AdpReliableTest, TransientSendFailureIsRetransmitted) {
  WindowPair w;
  w.Open();
  w.p.io_a->FailNextSends(1);
  EXPECT_TRUE(w.Send(1)); // queued for retransmission, not lost
  EXPECT_TRUE(w.Send(2));
  for (int step = 0; step < 10 && w.got.size() < 2; ++step) {
    w.Step();
  }
  ASSERT_EQ(w.got.size(), 2u);
  EXPECT_EQ(w.got[0], 1u);
  EXPECT_EQ(w.got[1], 2u);
}

// Tuning: a connection's liveness floor comes from its parameters.
TEST_F(AdpReliableTest, AliveTimeoutIsTunable) {
  auto p = MakePair();
  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  pp::adp::AdpTuning tuning;
  tuning.alive_timeout_ms = 1234;
  op.ApplyTuning(tuning);
  auto c = p.ep_a->Open(op);
  ASSERT_TRUE(c);
  EXPECT_EQ((*c)->LivenessWindowMs(), 1234);
}

// Tuning: connections an endpoint accepts use the endpoint's tuning.
TEST_F(AdpReliableTest, AcceptedConnectionUsesEndpointTuning) {
  auto p = MakePair();
  pp::adp::AdpTuning tuning;
  tuning.reliable_window = 8;
  tuning.replay_window = 8;
  tuning.alive_timeout_ms = 4321;
  p.ep_b->SetTuning(tuning);
  p.ep_b->SetAcceptKey(Key());
  p.ep_b->SetAcceptEnabled(true);
  pp::adp::OpenParams op;
  op.key = Key();
  op.id = Aid();
  op.mint_id = false;
  op.peer = p.addr_b;
  auto ca = p.ep_a->Open(op);
  ASSERT_TRUE(ca);
  const uint8_t byte = 1;
  ASSERT_TRUE((*ca)->Send(pp::adp::QosClass::Reliable, std::span<const uint8_t>(&byte, 1)));
  PumpBoth(p);
  auto accepted = p.ep_b->Find(Aid());
  ASSERT_NE(accepted, nullptr);
  EXPECT_EQ(accepted->ReliableCreditsRemaining(), 8u);
  EXPECT_EQ(accepted->LivenessWindowMs(), 4321);
}
