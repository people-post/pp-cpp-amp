#include "amp/L1/CodedFailure.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/CodedFailure.h"
#include "amp/link/AmpRuntime.h"
#include "support/mesh_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <vector>

// The host API's coded results (docs/HOST_API.md, step 3c): a host switches on a code for a channel's open, a send and
// a burst dial, instead of reading a bool or matching text. Asked of AmpRuntime and ChannelSession alone.

namespace pbr::test {
namespace {

using namespace std::chrono_literals;
using pp::amp::BurstDialResult;
using pp::amp::ChannelOpenErr;
using pp::amp::ChannelOpenRoe;
using pp::amp::ChannelSendErr;
using pp::amp::ControlJsonChannelPolicy;
using pp::amp::LinkHandle;
using pp::amp::PeerLinkManager;

enum class SampleErr : int32_t { Ok = 0, Broken };

// One coded failure for every layer: Amp's two names are pp-cpp-common's type, not copies of it.
static_assert(std::is_same_v<pp::amp::CodedFailure<SampleErr>, pp::CodedFailure<SampleErr>>);
static_assert(std::is_same_v<pp::adp::CodedFailure<SampleErr>, pp::CodedFailure<SampleErr>>);
static_assert(std::is_same_v<pp::amp::CodedRoe<int, SampleErr>, pp::CodedRoe<int, SampleErr>>);

constexpr const char* kServed = "/test/host-results/served/1";
constexpr const char* kUnserved = "/test/host-results/unserved/1";

std::unique_ptr<AmpMeshHarness> Harness() {
  EXPECT_GE(sodium_init(), 0);
  auto created = AmpMeshHarness::Create();
  EXPECT_TRUE(created.isOk());
  return std::move(created.value());
}

/** Drive both runtimes, moving the virtual clock 10 ms a round, until `done` or `budget_ms` of virtual time. */
void RunUntil(AmpMeshHarness& h, const std::function<bool()>& done, const int64_t budget_ms = 9000) {
  for (int64_t t = 0; t < budget_ms && !done(); t += 10) {
    h.runtime_a->Drive();
    h.runtime_b->Drive();
    h.clock->Advance(10);
  }
}

void Connect(AmpMeshHarness& h) {
  ASSERT_TRUE(h.runtime_a->RegisterEndpoint("b", h.ma_b));
  auto ok = std::make_shared<std::optional<bool>>(); // a late answer lands here, never in a returned frame
  h.runtime_a->EnsureAssociation("b", [ok](PeerLinkManager::LinkRoe r) { *ok = static_cast<bool>(r); });
  RunUntil(h, [&] { return ok->has_value(); });
  ASSERT_EQ(*ok, std::optional<bool>(true));
}

/** A opens `protocol` on B and returns the channel's id (the open is sent; whether B takes it is AwaitChannelOpen's). */
uint32_t Open(AmpMeshHarness& h, const std::string& protocol) {
  auto channel = std::make_shared<std::optional<uint32_t>>();
  h.runtime_a->OpenChannel("b", protocol, ControlJsonChannelPolicy(), [channel](PeerLinkManager::ChannelRoe r) {
    if (r) {
      *channel = r.value();
    }
  });
  RunUntil(h, [&] { return channel->has_value(); });
  EXPECT_TRUE(channel->has_value());
  return channel->value_or(0);
}

/** B serves kServed (and refuses what it does not serve). */
void Serve(AmpMeshHarness& h) {
  h.runtime_b->SetRefuseUnhandledOpens(true);
  h.runtime_b->SetProtocolHandler(kServed, [](LinkHandle, const std::string&, uint32_t) {});
}

std::optional<ChannelOpenRoe> Await(AmpMeshHarness& h, const std::function<void(pp::amp::ChannelOpenCb)>& start) {
  auto result = std::make_shared<std::optional<ChannelOpenRoe>>();
  start([result](ChannelOpenRoe r) { *result = std::move(r); });
  RunUntil(h, [&] { return result->has_value(); });
  return *result;
}

TEST(HostApiResultsTest, AnOpenedChannelCompletesWithItsId) {
  auto h = Harness();
  Serve(*h);
  Connect(*h);
  const uint32_t channel = Open(*h, kServed);
  const auto result = Await(*h, [&](auto done) { h->runtime_a->AwaitChannelOpen("b", channel, 5s, done); });
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->isOk()) << result->error().message;
  EXPECT_EQ(result->value(), channel);
}

// A peer that does not serve the protocol refuses at once; the code says so (RefusedNoHandler since v7.2: another
// refusal, such as the peer's open budget, stays Refused), not a bool and not the deadline.
TEST(HostApiResultsTest, AnOpenThePeerDoesNotServeSaysRefusedNoHandlerAtOnce) {
  auto h = Harness();
  Serve(*h);
  Connect(*h);
  const uint32_t channel = Open(*h, kUnserved);
  const int64_t asked_at = h->clock->NowMs();
  const auto result = Await(*h, [&](auto done) { h->runtime_a->AwaitChannelOpen("b", channel, 30s, done); });
  ASSERT_TRUE(result.has_value());
  ASSERT_FALSE(result->isOk());
  EXPECT_EQ(result->error().GetCode(), ChannelOpenErr::RefusedNoHandler);
  EXPECT_LT(h->clock->NowMs() - asked_at, 1000) << "on the refusal, not at the deadline";
}

TEST(HostApiResultsTest, AChannelWhoseLinkIsGoneSaysLinkGone) {
  auto h = Harness();
  Serve(*h);
  Connect(*h);
  const uint32_t channel = Open(*h, kServed);
  auto link = h->runtime_a->PublishedLinkByDialKey("b");
  ASSERT_TRUE(link.has_value());
  ++link->generation; // a link that is not there (any more)
  const auto result = Await(*h, [&](auto done) { h->runtime_a->AwaitChannelOpen(*link, channel, 5s, done); });
  ASSERT_TRUE(result.has_value());
  ASSERT_FALSE(result->isOk());
  EXPECT_EQ(result->error().GetCode(), ChannelOpenErr::LinkGone);
}

TEST(HostApiResultsTest, AChannelThatNeverOpensSaysTimeoutAtItsDeadline) {
  auto h = Harness();
  const int64_t asked_at = h->clock->NowMs();
  const auto result = Await(*h, [&](auto done) { h->runtime_a->AwaitChannelOpen("nobody", 7, 300ms, done); });
  ASSERT_TRUE(result.has_value());
  ASSERT_FALSE(result->isOk());
  EXPECT_EQ(result->error().GetCode(), ChannelOpenErr::Timeout);
  EXPECT_GE(h->clock->NowMs() - asked_at, 300);
}

// The bool forms keep answering as before (they leave at v8).
TEST(HostApiResultsTest, TheBoolFormStillAnswersTrueAndFalse) {
  auto h = Harness();
  Serve(*h);
  Connect(*h);
  const uint32_t served = Open(*h, kServed);
  const uint32_t unserved = Open(*h, kUnserved);
  auto served_ok = std::make_shared<std::optional<bool>>();
  auto unserved_ok = std::make_shared<std::optional<bool>>();
  h->runtime_a->WhenChannelOpenIn("b", served, 5s, [served_ok](bool ok) { *served_ok = ok; });
  h->runtime_a->WhenChannelOpenIn("b", unserved, 5s, [unserved_ok](bool ok) { *unserved_ok = ok; });
  RunUntil(*h, [&] { return served_ok->has_value() && unserved_ok->has_value(); });
  EXPECT_EQ(*served_ok, std::optional<bool>(true));
  EXPECT_EQ(*unserved_ok, std::optional<bool>(false));
}

TEST(HostApiResultsTest, SendSaysSentTooLargeAndClosed) {
  auto h = Harness();
  Serve(*h);
  Connect(*h);
  const uint32_t channel = Open(*h, kServed);
  const auto opened = Await(*h, [&](auto done) { h->runtime_a->AwaitChannelOpen("b", channel, 5s, done); });
  ASSERT_TRUE(opened.has_value() && opened->isOk());
  const auto policy = ControlJsonChannelPolicy();
  auto session = h->runtime_a->BindChannel("b", channel, policy, [](pp::Roe<std::vector<uint8_t>>) { return true; });
  ASSERT_NE(session, nullptr);

  EXPECT_TRUE(session->Send({'h', 'i'}).isOk());
  const auto too_large = session->Send(std::vector<uint8_t>(policy.max_message_bytes + 1, 'x'));
  ASSERT_FALSE(too_large.isOk());
  EXPECT_EQ(too_large.error().GetCode(), ChannelSendErr::TooLarge);
  const auto after = session->Send({'h', 'i'});
  ASSERT_FALSE(after.isOk()) << "a failed write closes the session, as EnqueueOutbound's always did";
  EXPECT_EQ(after.error().GetCode(), ChannelSendErr::Closed);
}

// Send from the caller's bytes (v7.8): the span form of EnqueueOutbound, coded as Send(vector) is.
TEST(HostApiResultsTest, SendFromASpanSaysSentTooLargeAndClosed) {
  auto h = Harness();
  Serve(*h);
  Connect(*h);
  const uint32_t channel = Open(*h, kServed);
  const auto opened = Await(*h, [&](auto done) { h->runtime_a->AwaitChannelOpen("b", channel, 5s, done); });
  ASSERT_TRUE(opened.has_value() && opened->isOk());
  const auto policy = ControlJsonChannelPolicy();
  auto session = h->runtime_a->BindChannel("b", channel, policy, [](pp::Roe<std::vector<uint8_t>>) { return true; });
  ASSERT_NE(session, nullptr);

  const std::vector<uint8_t> hi{'h', 'i'};
  EXPECT_TRUE(session->Send(std::span<const uint8_t>(hi)).isOk());
  const std::vector<uint8_t> large(policy.max_message_bytes + 1, 'x');
  const auto too_large = session->Send(std::span<const uint8_t>(large));
  ASSERT_FALSE(too_large.isOk());
  EXPECT_EQ(too_large.error().GetCode(), ChannelSendErr::TooLarge);
  const auto after = session->Send(std::span<const uint8_t>(hi));
  ASSERT_FALSE(after.isOk());
  EXPECT_EQ(after.error().GetCode(), ChannelSendErr::Closed);
}

TEST(HostApiResultsTest, ABurstDialWithNoAddressSaysEndpointNotRegistered) {
  auto h = Harness();
  auto result = std::make_shared<std::optional<BurstDialResult>>();
  h->runtime_a->BurstDial({}, 500ms, [result](BurstDialResult r) { *result = std::move(r); });
  RunUntil(*h, [&] { return result->has_value(); });
  ASSERT_TRUE(result->has_value());
  EXPECT_FALSE((*result)->ok);
  EXPECT_EQ((*result)->code, std::optional(PeerLinkManager::Err::EndpointNotRegistered));
  EXPECT_FALSE((*result)->error.empty()) << "the text stays";
}

TEST(HostApiResultsTest, ABurstDialNobodyAnswersSaysDialTimeoutWhenTheWindowEnds) {
  auto h = Harness();
  pp::adp::IpEndpoint silent = h->addr_b;
  silent.port = static_cast<uint16_t>(silent.port + 1000); // nobody listens there
  const auto ma = pp::amp::FormatAdpMultiaddr(silent, h->peer_id_b);
  ASSERT_TRUE(ma);
  auto result = std::make_shared<std::optional<BurstDialResult>>();
  h->runtime_a->BurstDial({*ma}, 500ms, [result](BurstDialResult r) { *result = std::move(r); });
  RunUntil(*h, [&] { return result->has_value(); });
  ASSERT_TRUE(result->has_value());
  EXPECT_FALSE((*result)->ok);
  EXPECT_EQ((*result)->code, std::optional(PeerLinkManager::Err::DialTimeout));
}

} // namespace
} // namespace pbr::test
