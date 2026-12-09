#include "amp/L1/Clock.h"
#include "amp/L1/Endpoint.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/L1/OsUdpDatagramIo.h"
#include "amp/L1/Types.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <chrono>
#include <memory>
#include <thread>

// The NAT primer (Endpoint::SendPrimer, v7.3): one byte with a low IP TTL, which opens this side's NAT mapping before a
// punch's burst and dies before the peer's NAT. An endpoint that does get one drops it unread.

namespace pp::adp {
namespace {

class PrimerTest : public ::testing::Test {
protected:
  void SetUp() override { ASSERT_GE(sodium_init(), 0); }
};

// On loopback there is no hop to die at: the primer arrives, and the endpoint drops it as a datagram it cannot read.
TEST_F(PrimerTest, AnOsSocketSendsItAndAnEndpointDropsIt) {
  auto bound_a = OsUdpDatagramIo::Bind(IpEndpoint::V4(127, 0, 0, 1, 0));
  auto bound_b = OsUdpDatagramIo::Bind(IpEndpoint::V4(127, 0, 0, 1, 0));
  ASSERT_TRUE(bound_a && bound_b);
  std::shared_ptr<DatagramIo> io_a(std::move(*bound_a));
  std::shared_ptr<DatagramIo> io_b(std::move(*bound_b));
  auto clock = std::make_shared<VirtualClock>(1'000'000);
  Endpoint a(io_a, clock);
  Endpoint b(io_b, clock);
  b.SetAcceptEnabled(true);

  ASSERT_TRUE(a.SendPrimer(io_b->LocalEndpoint(), 1).isOk());
  const uint64_t rejected_before = b.Stats().rx_rejected;
  for (int i = 0; i < 100 && b.Stats().rx_datagrams == 0; ++i) {
    b.Pump();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_EQ(b.Stats().rx_datagrams, 1u);
  EXPECT_EQ(b.Stats().rx_rejected, rejected_before + 1) << "too short to read: dropped";

  // The socket's own TTL is back: an ordinary send after it still arrives (a TTL left at 1 would too on loopback, so
  // this checks the send path, not the hop count).
  const uint8_t ping[] = {0x01, 0x02};
  ASSERT_TRUE(io_a->SendTo(io_b->LocalEndpoint(), ping).isOk());
}

TEST_F(PrimerTest, ATtlOutOfRangeIsRefused) {
  auto bound = OsUdpDatagramIo::Bind(IpEndpoint::V4(127, 0, 0, 1, 0));
  ASSERT_TRUE(bound);
  std::shared_ptr<DatagramIo> io(std::move(*bound));
  EXPECT_FALSE(io->SendWithTtl(IpEndpoint::V4(127, 0, 0, 1, 9), std::vector<uint8_t>{1}, 0).isOk());
  EXPECT_FALSE(io->SendWithTtl(IpEndpoint::V4(127, 0, 0, 1, 9), std::vector<uint8_t>{1}, 256).isOk());
}

// In memory there are no hops: a primer is recorded and never delivered (it would have died on the way).
TEST_F(PrimerTest, InMemoryItIsRecordedNotDelivered) {
  auto hub = MemoryDatagramIo::MakeHub();
  auto io_a = std::make_shared<MemoryDatagramIo>(hub, IpEndpoint::V4(10, 0, 0, 1, 1000));
  auto io_b = std::make_shared<MemoryDatagramIo>(hub, IpEndpoint::V4(10, 0, 0, 2, 1000));
  Endpoint a(io_a, std::make_shared<VirtualClock>(1'000'000));
  ASSERT_TRUE(a.SendPrimer(io_b->LocalEndpoint(), 3).isOk());
  ASSERT_EQ(io_a->Primed().size(), 1u);
  EXPECT_EQ(io_a->Primed()[0].first, io_b->LocalEndpoint());
  EXPECT_EQ(io_a->Primed()[0].second, 3);
  auto got = io_b->RecvFrom();
  ASSERT_TRUE(got);
  EXPECT_FALSE(got->has_value());
}

// An IO that cannot set a datagram's TTL sends nothing: a full-TTL primer would do the harm it exists to prevent.
TEST_F(PrimerTest, AnIoWithoutPerDatagramTtlSendsNothing) {
  struct PlainIo : DatagramIo {
    int sends = 0;
    Roe<void> SendTo(const IpEndpoint&, std::span<const uint8_t>) override {
      ++sends;
      return {};
    }
    Roe<std::optional<std::pair<IpEndpoint, std::vector<uint8_t>>>> RecvFrom() override {
      return std::optional<std::pair<IpEndpoint, std::vector<uint8_t>>>{};
    }
    IpEndpoint LocalEndpoint() const override { return IpEndpoint::V4(10, 0, 0, 1, 1); }
  };
  auto io = std::make_shared<PlainIo>();
  Endpoint e(io, std::make_shared<VirtualClock>(1'000'000));
  EXPECT_FALSE(e.SendPrimer(IpEndpoint::V4(10, 0, 0, 2, 1), 3).isOk());
  EXPECT_EQ(io->sends, 0);
}

} // namespace
} // namespace pp::adp
