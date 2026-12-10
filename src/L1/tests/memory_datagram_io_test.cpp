#include "amp/L1/Clock.h"
#include "amp/L1/MemoryDatagramIo.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <set>
#include <vector>

namespace {

std::vector<uint8_t> Byte(uint8_t v) {
  return {v};
}

// A bottleneck (v8.4, for congestion tests): datagrams arrive as the link carries them, on the hub's clock, and one
// that would overfill its queue is dropped.
TEST(MemoryDatagramIoTest, ABottleneckDelaysAndTailDrops) {
  auto hub = pp::adp::MemoryDatagramIo::MakeHub();
  auto clock = std::make_shared<pp::adp::VirtualClock>(1'000);
  hub->SetClock(clock);
  const auto addr_a = pp::adp::IpEndpoint::V4(10, 0, 0, 1, 1000);
  const auto addr_b = pp::adp::IpEndpoint::V4(10, 0, 0, 2, 2000);
  auto io_a = std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr_a);
  auto io_b = std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr_b);
  io_a->SetBottleneck(100'000, 2'500); // 100 kB/s: 1000 B take 10 ms; room for two and a half
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(io_a->SendTo(addr_b, std::vector<uint8_t>(1'000, static_cast<uint8_t>(i))).isOk());
  }
  const auto received = [&] {
    size_t n = 0;
    while (true) {
      auto got = io_b->RecvFrom();
      if (!got.isOk() || !got.value().has_value()) {
        return n;
      }
      ++n;
    }
  };
  EXPECT_EQ(received(), 0u) << "still on the link";
  clock->Advance(10);
  EXPECT_EQ(received(), 1u);
  clock->Advance(10);
  EXPECT_EQ(received(), 1u);
  clock->Advance(100);
  EXPECT_EQ(received(), 0u) << "the third overfilled the queue: dropped";
}

TEST(MemoryDatagramIoTest, ReorderWindowDeliversAllAndCanPermute) {
  auto hub = pp::adp::MemoryDatagramIo::MakeHub();
  const auto addr_a = pp::adp::IpEndpoint::V4(10, 0, 0, 1, 1000);
  const auto addr_b = pp::adp::IpEndpoint::V4(10, 0, 0, 2, 2000);

  bool saw_non_fifo_release = false;
  for (uint32_t seed = 0; seed < 64; ++seed) {
    auto io_a = std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr_a);
    auto io_b = std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr_b);
    io_a->SetReorderWindow(2);
    io_a->SetRngSeed(seed);

    ASSERT_TRUE(io_a->SendTo(addr_b, Byte(1)).isOk());
    ASSERT_TRUE(io_a->SendTo(addr_b, Byte(2)).isOk());
    {
      auto empty = io_b->RecvFrom();
      ASSERT_TRUE(empty.isOk());
      EXPECT_FALSE(empty.value().has_value()) << "first two sends should stay buffered";
    }

    ASSERT_TRUE(io_a->SendTo(addr_b, Byte(3)).isOk());
    auto first = io_b->RecvFrom();
    ASSERT_TRUE(first.isOk());
    ASSERT_TRUE(first.value().has_value());
    const auto& first_pkt = *first.value();
    ASSERT_EQ(first_pkt.second.size(), 1u);
    ASSERT_GE(first_pkt.second[0], 1);
    ASSERT_LE(first_pkt.second[0], 3);
    if (first_pkt.second[0] != 1) {
      saw_non_fifo_release = true;
    }

    io_a->FlushReorder();
    std::set<uint8_t> got{first_pkt.second[0]};
    for (;;) {
      auto pkt = io_b->RecvFrom();
      ASSERT_TRUE(pkt.isOk());
      if (!pkt.value().has_value()) {
        break;
      }
      const auto& delivered = *pkt.value();
      ASSERT_EQ(delivered.second.size(), 1u);
      got.insert(delivered.second[0]);
    }
    const std::set<uint8_t> expected{1, 2, 3};
    EXPECT_EQ(got, expected) << "seed=" << seed;
  }
  EXPECT_TRUE(saw_non_fifo_release) << "reorder window should release a non-FIFO packet for some seeds";
}

TEST(MemoryDatagramIoTest, FlushReorderDrainsHeldDatagrams) {
  auto hub = pp::adp::MemoryDatagramIo::MakeHub();
  const auto addr_a = pp::adp::IpEndpoint::V4(10, 0, 0, 1, 1000);
  const auto addr_b = pp::adp::IpEndpoint::V4(10, 0, 0, 2, 2000);
  auto io_a = std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr_a);
  auto io_b = std::make_shared<pp::adp::MemoryDatagramIo>(hub, addr_b);

  io_a->SetReorderWindow(4);
  ASSERT_TRUE(io_a->SendTo(addr_b, Byte(9)).isOk());
  ASSERT_TRUE(io_a->SendTo(addr_b, Byte(8)).isOk());

  auto before = io_b->RecvFrom();
  ASSERT_TRUE(before.isOk());
  EXPECT_FALSE(before.value().has_value());

  io_a->FlushReorder();
  std::vector<uint8_t> got;
  for (;;) {
    auto pkt = io_b->RecvFrom();
    ASSERT_TRUE(pkt.isOk());
    if (!pkt.value().has_value()) {
      break;
    }
    const auto& delivered = *pkt.value();
    ASSERT_EQ(delivered.second.size(), 1u);
    got.push_back(delivered.second[0]);
  }
  const std::vector<uint8_t> expected{9, 8};
  EXPECT_EQ(got, expected);
}

} // namespace
