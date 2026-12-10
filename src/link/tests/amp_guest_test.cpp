#include "amp/L3/ChannelPolicy.h"
#include "amp/link/AmpGuest.h"
#include "amp/link/AmpRuntime.h"
#include "support/mesh_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// The guest view (docs/HOST_API.md § The guest view, v7.6): what a library hosted on another's Amp node uses — ports,
// the lane, the clock, dial registration, counts — and none of the host's controls.

namespace amp_test {
namespace {

using namespace std::chrono_literals;
using pp::amp::AmpGuest;
using pp::amp::ControlJsonChannelPolicy;
using pp::amp::PortChannel;
using pp::amp::PortOpenRoe;

constexpr const char* kEcho = "/test/guest/echo/1";

// The host's controls are not the guest's: the driver, admission, advertising, listen addresses, the refuse switch.
template <typename G>
constexpr bool kDrives = requires(G g) { g.Drive(); };
template <typename G>
constexpr bool kRefuses = requires(G g) { g.SetRefuseUnhandledOpens(true); };
template <typename G>
constexpr bool kAdvertises = requires(G g) { g.SetAdvertisedProtocols(std::vector<std::string>{}); };
template <typename G>
constexpr bool kSetsListenAddrs = requires(G g) { g.SetLocalListenMultiaddrs(std::vector<std::string>{}); };
template <typename G>
constexpr bool kAdmits = requires(G g) { g.SetInboundAdmission(std::function<bool()>{}); };
static_assert(kDrives<pp::amp::AmpRuntime> && kRefuses<pp::amp::AmpRuntime>, "the checks see the runtime's controls");
static_assert(!kDrives<AmpGuest> && !kRefuses<AmpGuest> && !kAdvertises<AmpGuest> && !kSetsListenAddrs<AmpGuest> &&
                  !kAdmits<AmpGuest>,
              "a guest has none of the host's controls");

std::unique_ptr<AmpMeshHarness> Harness() {
  EXPECT_GE(sodium_init(), 0);
  auto created = AmpMeshHarness::Create();
  EXPECT_TRUE(created.isOk());
  return std::move(created.value());
}

void RunUntil(AmpMeshHarness& h, const std::function<bool()>& done, const int64_t budget_ms = 20000) {
  for (int64_t t = 0; t < budget_ms && !done(); t += 10) {
    h.runtime_a->Drive();
    h.runtime_b->Drive();
    h.clock->Advance(10);
  }
}

// Two guests, one on each node: B's serves an echo through its port, A's registers B's address and opens by that key.
TEST(AmpGuestTest, AGuestServesAndOpensThroughItsPorts) {
  auto h = Harness();
  h->runtime_b->SetRefuseUnhandledOpens(true); // the host's part
  const AmpGuest guest_a = h->runtime_a->Guest();
  const AmpGuest guest_b = h->runtime_b->Guest();
  EXPECT_EQ(guest_a.LocalPeerId(), h->peer_id_a);

  auto held = std::make_shared<std::vector<std::shared_ptr<pp::amp::ChannelSession>>>();
  auto served = guest_b.Port(kEcho, ControlJsonChannelPolicy());
  ASSERT_TRUE(served->Serve([held](PortChannel ch) {
    std::weak_ptr<pp::amp::ChannelSession> weak = ch.session;
    ch.session->SetFrameHandler([weak](pp::Roe<std::vector<uint8_t>> body) {
      if (auto s = weak.lock(); s && body) {
        (void)s->Send(std::move(body.value()));
      }
      return true;
    });
    held->push_back(ch.session);
  }));

  ASSERT_TRUE(guest_a.RegisterEndpoint("b", h->ma_b));
  EXPECT_FALSE(guest_a.IsConnected("b"));
  auto port = guest_a.Port(kEcho, ControlJsonChannelPolicy());
  auto opened = std::make_shared<std::optional<PortOpenRoe>>();
  auto echoed = std::make_shared<std::vector<uint8_t>>();
  port->Open("b", 10s,
             {[echoed](pp::Roe<std::vector<uint8_t>> body) {
                if (body) {
                  *echoed = std::move(body.value());
                }
                return true;
              },
              {}},
             [opened](PortOpenRoe r) { *opened = std::move(r); });
  RunUntil(*h, [&] { return opened->has_value(); });
  ASSERT_TRUE(opened->has_value());
  ASSERT_TRUE((*opened)->isOk()) << (*opened)->error().message;
  ASSERT_TRUE((*opened)->value().session->Send({'h', 'i'}).isOk());
  RunUntil(*h, [&] { return !echoed->empty(); });
  EXPECT_EQ(*echoed, (std::vector<uint8_t>{'h', 'i'}));

  EXPECT_TRUE(guest_a.IsConnected("b"));
  EXPECT_EQ(guest_a.CountLinks(), 1u);
  EXPECT_EQ(guest_a.SnapshotByDialKey("b").peer_id, h->peer_id_b);
  EXPECT_GT(guest_a.DatagramStats().rx_datagrams, 0u);
}

// The lane: a post runs on the next turn, a timer at its Amp-clock deadline, a cancelled one never.
TEST(AmpGuestTest, AGuestPostsAndTimesOnTheHostsLane) {
  auto h = Harness();
  const AmpGuest guest = h->runtime_a->Guest();
  EXPECT_EQ(guest.NowMs(), h->runtime_a->NowMs());
  EXPECT_EQ(guest.IoExecutor(), h->runtime_a->IoExecutor());

  int posted = 0;
  int fired = 0;
  int cancelled = 0;
  guest.PostToIo([&] { ++posted; });
  guest.PostToIo([&] { ++posted; }, pp::amp::TrafficTier::Immediate);
  const int64_t start = guest.NowMs();
  int64_t fired_at = 0;
  (void)guest.PostAfter(100ms, [&] {
    ++fired;
    fired_at = guest.NowMs();
  });
  const auto doomed = guest.PostAfter(100ms, [&] { ++cancelled; });
  guest.CancelTimer(doomed);

  h->runtime_a->Drive();
  EXPECT_EQ(posted, 2);
  EXPECT_EQ(guest.TrafficByClass().Of(pp::amp::TrafficClass::Audio).frames, 0u);
  EXPECT_FALSE(guest.TransferBudget(pp::amp::TrafficClass::Background).paused);
  EXPECT_EQ(fired, 0);
  for (int i = 0; i < 30 && fired == 0; ++i) {
    h->clock->Advance(10);
    h->runtime_a->Drive();
  }
  EXPECT_EQ(fired, 1);
  EXPECT_GE(fired_at - start, 100);
  EXPECT_EQ(cancelled, 0);
}

} // namespace
} // namespace amp_test
