#include "amp/L3/Capability.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/Types.h"
#include "support/amp_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// Step 3e's verbs (docs/HOST_API.md): what a host reached past the surface for — a mux, a PeerLink, the
// Endpoint — asked of AmpRuntime and ChannelSession alone.

// v8: the class itself is AmpRuntime, so a host may forward-declare it.
namespace pp::amp {
class AmpRuntime;
} // namespace pp::amp

namespace amp_test {
namespace {

using namespace std::chrono_literals;
using pp::amp::ChannelOpenErr;
using pp::amp::ChannelOpenRoe;
using pp::amp::ChannelRoe;
using pp::amp::ChannelState;
using pp::amp::ControlJsonChannelPolicy;
using pp::amp::LinkErr;
using pp::amp::LinkHandle;

constexpr const char* kServed = "/test/host-verbs/served/1";

std::unique_ptr<AmpTestHarness> Harness() {
  EXPECT_GE(sodium_init(), 0);
  auto created = AmpTestHarness::Create();
  EXPECT_TRUE(created.isOk());
  return std::move(created.value());
}

/** Drive A (and B unless `b_silent`), moving the virtual clock 10 ms a round, until `done` or `budget_ms`. */
void RunUntil(AmpTestHarness& h, const std::function<bool()>& done, const int64_t budget_ms = 9000,
              const bool b_silent = false) {
  for (int64_t t = 0; t < budget_ms && !done(); t += 10) {
    h.runtime_a->Drive();
    if (!b_silent) {
      h.runtime_b->Drive();
    }
    h.clock->Advance(10);
  }
}

LinkHandle Connect(AmpTestHarness& h) {
  h.runtime_b->SetProtocolHandler(kServed, [](LinkHandle, const std::string&, uint32_t) {});
  EXPECT_TRUE(h.runtime_a->RegisterEndpoint("b", h.ma_b));
  auto ok = std::make_shared<std::optional<bool>>();
  h.runtime_a->EnsureAssociation("b", [ok](pp::amp::LinkRoe r) { *ok = static_cast<bool>(r); });
  RunUntil(h, [&] { return ok->has_value(); });
  EXPECT_EQ(*ok, std::optional<bool>(true));
  const auto link = h.runtime_a->PublishedLinkByDialKey("b");
  EXPECT_TRUE(link.has_value());
  return link.value_or(LinkHandle{});
}

/** Open `protocol` on `link` and wait until the peer took it. */
uint32_t OpenAndAwait(AmpTestHarness& h, const LinkHandle link, const std::string& protocol);

std::optional<ChannelRoe> OpenOn(AmpTestHarness& h, const LinkHandle link, const std::string& protocol) {
  auto result = std::make_shared<std::optional<ChannelRoe>>();
  h.runtime_a->OpenChannel(link, protocol, ControlJsonChannelPolicy(), [result](ChannelRoe r) { *result = r; });
  RunUntil(h, [&] { return result->has_value(); });
  return *result;
}

uint32_t OpenAndAwait(AmpTestHarness& h, const LinkHandle link, const std::string& protocol) {
  const auto opened = OpenOn(h, link, protocol);
  EXPECT_TRUE(opened.has_value() && opened->isOk());
  if (!opened.has_value() || !opened->isOk()) {
    return 0;
  }
  auto result = std::make_shared<std::optional<ChannelOpenRoe>>();
  h.runtime_a->AwaitChannelOpen(link, opened->value(), 5s, [result](ChannelOpenRoe r) { *result = std::move(r); });
  RunUntil(h, [&] { return result->has_value(); });
  EXPECT_TRUE(result->has_value() && (*result)->isOk());
  return opened->value();
}

TEST(HostApiVerbsTest, AChannelOpensOnTheLinkAHandleNames) {
  auto h = Harness();
  const LinkHandle link = Connect(*h);
  const auto opened = OpenOn(*h, link, kServed);
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(opened->isOk()) << opened->error().message;
  auto result = std::make_shared<std::optional<ChannelOpenRoe>>();
  h->runtime_a->AwaitChannelOpen(link, opened->value(), 5s, [result](ChannelOpenRoe r) { *result = std::move(r); });
  RunUntil(*h, [&] { return result->has_value(); });
  ASSERT_TRUE(result->has_value() && (*result)->isOk());
}

TEST(HostApiVerbsTest, AnOpenOnALinkThatIsGoneSaysLinkNotFound) {
  auto h = Harness();
  LinkHandle link = Connect(*h);
  ++link.generation;
  const auto opened = OpenOn(*h, link, kServed);
  ASSERT_TRUE(opened.has_value());
  ASSERT_FALSE(opened->isOk());
  EXPECT_EQ(opened->error().GetCode(), LinkErr::LinkNotFound);
}

// An open nobody waits on any more is not left half-open: AwaitChannelOpen resets it at its deadline.
TEST(HostApiVerbsTest, AnOpenThatTimesOutIsReset) {
  auto h = Harness();
  const LinkHandle link = Connect(*h);
  const auto opened = OpenOn(*h, link, kServed);
  ASSERT_TRUE(opened.has_value() && opened->isOk());
  const uint32_t channel = opened->value();
  EXPECT_EQ(h->runtime_a->GetChannelState(link, channel), std::optional(ChannelState::Opening));

  auto result = std::make_shared<std::optional<ChannelOpenRoe>>();
  h->runtime_a->AwaitChannelOpen(link, channel, 300ms, [result](ChannelOpenRoe r) { *result = std::move(r); });
  RunUntil(*h, [&] { return result->has_value(); }, 2000, /*b_silent=*/true); // B never answers
  ASSERT_TRUE(result->has_value());
  ASSERT_FALSE((*result)->isOk());
  EXPECT_EQ((*result)->error().GetCode(), ChannelOpenErr::Timeout);
  EXPECT_NE(h->runtime_a->GetChannelState(link, channel), std::optional(ChannelState::Opening)) << "reset";
}

TEST(HostApiVerbsTest, APeersConnectedLinksAreListed) {
  auto h = Harness();
  const LinkHandle link = Connect(*h);
  const auto links = h->runtime_a->LinksOfPeer(h->peer_id_b);
  ASSERT_EQ(links.size(), 1u);
  EXPECT_EQ(links[0].handle, link);
  EXPECT_EQ(links[0].peer_id, h->peer_id_b);
  EXPECT_TRUE(h->runtime_a->LinksOfPeer("QmNobody").empty());
  EXPECT_TRUE(h->runtime_a->LinksOfPeer("").empty());
}

TEST(HostApiVerbsTest, VerifyLinkSaysAliveForALiveLinkAndNotForNone) {
  auto h = Harness();
  (void)Connect(*h);
  auto alive = std::make_shared<std::optional<bool>>();
  auto none = std::make_shared<std::optional<bool>>();
  h->runtime_a->VerifyLink("b", 5s, [alive](bool a) { *alive = a; });
  h->runtime_a->VerifyLink("nobody", 5s, [none](bool a) { *none = a; });
  RunUntil(*h, [&] { return alive->has_value() && none->has_value(); });
  EXPECT_EQ(*alive, std::optional<bool>(true));
  EXPECT_EQ(*none, std::optional<bool>(false));
}

// A host's rendezvous park waits on it: told the peer's PeerId once its link is Connected; not after removal.
TEST(HostApiVerbsTest, APeerConnectedListenerHearsThePeerUntilRemoved) {
  auto h = Harness();
  auto heard = std::make_shared<std::vector<std::string>>();
  const auto id = h->runtime_a->AddPeerConnectedListener([heard](const std::string& peer) { heard->push_back(peer); });
  (void)Connect(*h);
  RunUntil(*h, [&] { return !heard->empty(); });
  ASSERT_EQ(heard->size(), 1u);
  EXPECT_EQ((*heard)[0], h->peer_id_b);

  h->runtime_a->RemovePeerConnectedListener(id);
  ASSERT_EQ(h->runtime_a->RequestDropLink("b"), 1u);
  RunUntil(*h, [&] { return h->runtime_a->CountLinks() == 0; });
  auto again = std::make_shared<std::optional<bool>>();
  h->runtime_a->EnsureAssociation("b", [again](pp::amp::LinkRoe r) { *again = r.isOk(); });
  RunUntil(*h, [&] { return again->has_value(); });
  ASSERT_EQ(*again, std::optional<bool>(true));
  RunUntil(*h, [] { return false; }, 200);
  EXPECT_EQ(heard->size(), 1u) << "removed: not told again";
}

TEST(HostApiVerbsTest, APrimerGoesOutWithItsTtl) {
  auto h = Harness();
  ASSERT_TRUE(h->runtime_a->SendPrimer(h->addr_b, 3).isOk());
  ASSERT_EQ(h->io_a->Primed().size(), 1u);
  EXPECT_EQ(h->io_a->Primed()[0].first, h->addr_b);
  EXPECT_EQ(h->io_a->Primed()[0].second, 3);
}

// A burst with options (v7.3): its primers go at once, its burst after the hold, and a link to the peer that lands
// meanwhile — here an ordinary dial — counts as punched: the way through the NATs is the punch's (a host's NAT lab).
TEST(HostApiVerbsTest, ABurstWithOptionsPrimesHoldsAndALinkLandingMeanwhileIsPunched) {
  auto h = Harness();
  ASSERT_TRUE(h->runtime_a->RegisterEndpoint("b", h->ma_b));
  auto burst = std::make_shared<std::optional<pp::amp::BurstDialResult>>();
  pp::amp::BurstDialOptions options;
  options.primer_ttls = {2, 3};
  options.hold = 300ms;
  h->runtime_a->BurstDial({h->ma_b}, 2s, [burst](pp::amp::BurstDialResult r) { *burst = std::move(r); }, options);
  ASSERT_EQ(h->io_a->Primed().size(), 2u) << "one primer per address and TTL, at once";
  EXPECT_EQ(h->io_a->Primed()[0].second, 2);
  EXPECT_EQ(h->io_a->Primed()[1].second, 3);

  auto dialed = std::make_shared<std::optional<bool>>();
  h->runtime_a->EnsureAssociation("b", [dialed](pp::amp::LinkRoe r) { *dialed = r.isOk(); });
  RunUntil(*h, [&] { return dialed->has_value(); }, 250); // inside the hold
  ASSERT_EQ(*dialed, std::optional<bool>(true));
  EXPECT_FALSE(burst->has_value()) << "still holding";
  EXPECT_EQ(h->runtime_a->SnapshotByPeerId(h->peer_id_b).path_kind, pp::amp::LinkPathKind::Punched);

  RunUntil(*h, [&] { return burst->has_value(); });
  ASSERT_TRUE(burst->has_value());
  EXPECT_TRUE((*burst)->ok);
}

// Without options a burst is as it was, and an ordinary dial is direct.
TEST(HostApiVerbsTest, WithoutOptionsNothingIsPrimedAndADialIsDirect) {
  auto h = Harness();
  (void)Connect(*h);
  EXPECT_TRUE(h->io_a->Primed().empty());
  EXPECT_EQ(h->runtime_a->SnapshotByPeerId(h->peer_id_b).path_kind, pp::amp::LinkPathKind::Direct);
}

TEST(HostApiVerbsTest, NowMsIsTheAmpClock) {
  auto h = Harness();
  EXPECT_EQ(h->runtime_a->NowMs(), h->clock->NowMs());
  h->clock->Advance(1234);
  EXPECT_EQ(h->runtime_a->NowMs(), h->clock->NowMs());
}

TEST(HostApiVerbsTest, TheRttObserverHearsEachSample) {
  auto h = Harness();
  auto samples = std::make_shared<uint64_t>(0);
  h->runtime_a->SetRttObserver([samples](int64_t) { ++*samples; });
  const LinkHandle link = Connect(*h);
  (void)OpenOn(*h, link, kServed);
  RunUntil(*h, [] { return false; }, 200);
  const uint64_t counted = h->runtime_a->DatagramStats().rtt_samples;
  EXPECT_GT(counted, 0u);
  EXPECT_EQ(*samples, counted);
}

TEST(HostApiVerbsTest, ABoundChannelsPolicyChanges) {
  auto h = Harness();
  const LinkHandle link = Connect(*h);
  auto policy = ControlJsonChannelPolicy();
  policy.max_message_bytes = 1024; // below the class's ceiling, so a larger one is a real change
  const size_t larger = policy.max_message_bytes * 4;
  const auto noop = [](pp::Roe<std::vector<uint8_t>>) { return true; };

  auto before = h->runtime_a->BindChannel(link, OpenAndAwait(*h, link, kServed), policy, noop);
  ASSERT_NE(before, nullptr);
  EXPECT_EQ(before->Send(std::vector<uint8_t>(larger, 'x')).error().GetCode(), pp::amp::ChannelSendErr::TooLarge);

  auto after = h->runtime_a->BindChannel(link, OpenAndAwait(*h, link, kServed), policy, noop);
  ASSERT_NE(after, nullptr);
  policy.max_message_bytes = larger;
  ASSERT_TRUE(after->SetPolicy(policy).isOk());
  const auto sent = after->Send(std::vector<uint8_t>(larger, 'x'));
  EXPECT_TRUE(sent.isOk()) << "the new policy's limit: " << (sent.isOk() ? "" : sent.error().message);

  after->Close();
  EXPECT_FALSE(after->SetPolicy(policy).isOk()) << "a closed session has no channel to change";
}

// pp-specs traffic-classes phase 2: an uplink rate set while running holds a burst past it, and the runtime drives the
// rest out as the bucket refills (its next due time says when); lifting it lets everything go.
TEST(HostApiVerbsTest, AnUplinkRateHoldsABurstAndTheRuntimeSendsItAsTheBucketRefills) {
  auto h = Harness();
  const LinkHandle link = Connect(*h);
  const auto noop = [](pp::Roe<std::vector<uint8_t>>) { return true; };
  auto session = h->runtime_a->BindChannel(link, OpenAndAwait(*h, link, kServed), ControlJsonChannelPolicy(), noop);
  ASSERT_NE(session, nullptr);
  h->runtime_a->SetUplinkRate(20'000); // 20 kB/s: a 3 kB burst (two packets at least)
  h->runtime_a->Drive();
  const auto before = h->runtime_a->TrafficByClass().Of(pp::amp::TrafficClass::Control);
  for (int i = 0; i < 20; ++i) {
    ASSERT_TRUE(session->Send(std::vector<uint8_t>(1000, 'x')).isOk());
  }
  const auto held = h->runtime_a->TrafficByClass().Of(pp::amp::TrafficClass::Control);
  EXPECT_LT(held.frames - before.frames, 20u) << "past the burst they wait";
  EXPECT_GT(h->runtime_a->NextDueIn(), std::chrono::milliseconds(0)) << "the runtime waits for the bucket";
  RunUntil(*h, [&] {
    return h->runtime_a->TrafficByClass().Of(pp::amp::TrafficClass::Control).frames - before.frames >= 20u;
  });
  const auto after = h->runtime_a->TrafficByClass().Of(pp::amp::TrafficClass::Control);
  EXPECT_EQ(after.frames - before.frames, 20u) << "all went as the bucket refilled";
  EXPECT_GT(after.waited, before.waited);
  EXPECT_GE(after.DelayQuantileMs(0.95), 100) << "paced: about a second for 20 kB";
  h->runtime_a->SetUplinkRate(0);
  h->runtime_a->Drive();
  ASSERT_TRUE(session->Send(std::vector<uint8_t>(1000, 'x')).isOk());
  EXPECT_EQ(h->runtime_a->TrafficByClass().Of(pp::amp::TrafficClass::Control).frames - after.frames, 1u)
      << "no limit: at once";
}

// Receiver reports (v8.2; pp-specs traffic-classes phase 2): both sides offer them, so each reports the other's
// best-effort packets as they arrive; the sender learns which arrived and which were lost.
/**
 * Open a best-effort (call media) channel on `link` from A and send `count` frames, one dropped on the way. A's
 * connection stats just before the frames went (what was sent before them reported already) go to `before`.
 */
void SendBestEffortFrames(AmpTestHarness& h, const LinkHandle link, const int count,
                          std::optional<pp::adp::ConnectionStats>& before) {
  const auto noop = [](pp::Roe<std::vector<uint8_t>>) { return true; };
  auto best_effort = std::make_shared<std::optional<ChannelRoe>>();
  h.runtime_a->OpenChannel(link, kServed, pp::amp::CallMediaChannelPolicy(),
                           [best_effort](ChannelRoe r) { *best_effort = r; });
  RunUntil(h, [&] { return best_effort->has_value(); });
  ASSERT_TRUE(best_effort->has_value() && (*best_effort)->isOk());
  auto session = h.runtime_a->BindChannel(link, (*best_effort)->value(), pp::amp::CallMediaChannelPolicy(), noop);
  ASSERT_NE(session, nullptr);
  RunUntil(h, [] { return false; }, 500);
  before = h.runtime_a->PublishedConnectionStats(link);
  // Back to back, nothing driven between them: the datagram dropped is a frame (not an ack or a report).
  for (int i = 0; i < count; ++i) {
    if (i == count / 2) {
      h.io_a->DropNext(1); // one frame lost on the way
    }
    ASSERT_TRUE(session->Send(std::vector<uint8_t>(200, 'v')).isOk());
  }
}

// Receiver reports (v8.3; pp-specs traffic-classes phase 2): both sides offer them, so each reports the other's
// best-effort packets as they arrive; the sender learns which arrived and which were lost.
TEST(HostApiVerbsTest, BestEffortPacketsAreReportedBackAndALossShows) {
  auto h = Harness();
  const LinkHandle link = Connect(*h);
  std::optional<pp::adp::ConnectionStats> before;
  SendBestEffortFrames(*h, link, 10, before);
  ASSERT_TRUE(before.has_value());
  RunUntil(*h, [&] {
    const auto stats = h->runtime_a->PublishedConnectionStats(link);
    return stats && stats->reported_arrived - before->reported_arrived >= 9;
  });
  const auto after = h->runtime_a->PublishedConnectionStats(link);
  ASSERT_TRUE(after.has_value());
  EXPECT_GT(after->reports_received, before->reports_received);
  EXPECT_EQ(after->reported_arrived - before->reported_arrived, 9u);
  EXPECT_EQ(after->reported_lost - before->reported_lost, 1u);
}

// A peer that does not offer them (before v8.3: the released app and node run Amp 6.1) is never sent a report.
TEST(HostApiVerbsTest, APeerThatDoesNotOfferReportsGetsNone) {
  auto h = Harness();
  pp::amp::CapabilityPayload old;
  old.local_peer_id = h->peer_id_a;
  old.amp_wire = pp::adp::kWireVersion; // and no amp_features, as an offer before v8.3
  auto encoded = pp::amp::CapabilityCodec::Encode(old);
  ASSERT_TRUE(encoded.isOk());
  h->mgr_a().SetCapabilityOfferBytesForTest(*encoded);
  const LinkHandle link = Connect(*h);
  std::optional<pp::adp::ConnectionStats> before;
  SendBestEffortFrames(*h, link, 10, before);
  RunUntil(*h, [] { return false; }, 500);
  const auto stats = h->runtime_a->PublishedConnectionStats(link);
  ASSERT_TRUE(stats.has_value());
  EXPECT_EQ(stats->reports_received, 0u) << "B never reports to a peer that did not offer to read them";
}

/**
 * A sends `frames` Bulk frames of 1 MiB at once (a transfer's chunks in flight) to B, whose socket's receive buffer is
 * `rcvbuf` bytes (0: no limit; Linux's default is 208 KiB, each full datagram charged ~2.3 kB). Returns the virtual
 * ms until B had every byte, or nullopt past `budget_ms`; `drops`: datagrams B's buffer dropped.
 */
std::optional<int64_t> BulkBurstInto(const size_t rcvbuf, const int frames, size_t& drops,
                                     const int64_t budget_ms = 30'000) {
  EXPECT_GE(sodium_init(), 0);
  auto h = std::make_unique<AmpTestHarness>();
  EXPECT_TRUE(AmpTestHarness::Build(*h, AmpTestLinkConfig()).isOk());
  h->hub->SetClock(h->clock);
  const LinkHandle link = Connect(*h);
  auto received = std::make_shared<size_t>(0);
  std::shared_ptr<pp::amp::ChannelSession> served;
  h->runtime_b->SetProtocolHandler(kServed, [&h, &served, received](LinkHandle at, const std::string&, uint32_t id) {
    served =
        h->runtime_b->BindChannel(at, id, pp::amp::BulkChannelPolicy(), [received](pp::Roe<std::vector<uint8_t>> f) {
          if (f) {
            *received += f->size();
          }
          return true;
        });
  });
  auto opened = std::make_shared<std::optional<ChannelRoe>>();
  h->runtime_a->OpenChannel(link, kServed, pp::amp::BulkChannelPolicy(), [opened](ChannelRoe r) { *opened = r; });
  RunUntil(*h, [&] { return opened->has_value(); });
  EXPECT_TRUE(opened->has_value() && (*opened)->isOk());
  auto bulk = h->runtime_a->BindChannel(link, (*opened)->value(), pp::amp::BulkChannelPolicy(),
                                        [](pp::Roe<std::vector<uint8_t>>) { return true; });
  EXPECT_NE(bulk, nullptr);
  RunUntil(*h, [&] {
    return served != nullptr && h->runtime_a->GetChannelState(link, (*opened)->value()) == ChannelState::Open;
  });
  h->io_b->SetReceiveBuffer(rcvbuf, 1100);
  constexpr size_t kChunk = 1024 * 1024;
  for (int i = 0; i < frames; ++i) {
    const auto sent = bulk->Send(std::vector<uint8_t>(kChunk, 'c'), pp::amp::TrafficClass::ForegroundTransfer);
    EXPECT_TRUE(sent.isOk()) << i << " " << (sent.isOk() ? "" : sent.error().message);
  }
  const size_t want = kChunk * static_cast<size_t>(frames);
  const int64_t start = h->clock->NowMs();
  RunUntil(*h, [&] { return *received >= want; }, budget_ms);
  drops = h->io_b->ReceiveBufferDrops();
  if (*received < want) {
    return std::nullopt;
  }
  return h->clock->NowMs() - start;
}

// A Bulk burst into a socket with the OS default receive buffer (208 KiB): the window went out at line rate and
// overflowed it, each loss waited out its own doubling timeout, and a transfer of a few MiB stalled for good while the
// same socket with 8 MiB took milliseconds. The congestion limit and fast retransmit (v9.10) finish it soon.
TEST(HostApiVerbsTest, ABulkBurstIntoASmallReceiveBufferStillFinishesSoon) {
  size_t big_drops = 0;
  const auto big = BulkBurstInto(8 * 1024 * 1024, 4, big_drops);
  ASSERT_TRUE(big.has_value());
  EXPECT_EQ(big_drops, 0u);
  size_t small_drops = 0;
  const auto small = BulkBurstInto(208 * 1024, 4, small_drops);
  ASSERT_TRUE(small.has_value()) << "4 MiB never arrived through a 208 KiB receive buffer; drops=" << small_drops;
  EXPECT_LT(*small, 3 * *big + 500) << "drops=" << small_drops;
}

/**
 * A's uplink a 100 kB/s bottleneck with 0.6 s of queue; A sends call video at 150 kB/s for `seconds`. Returns A's
 * connection stats at the end; `queue_ms` is the queueing delay its last second's frames met at the bottleneck (from
 * the receiver's reports: the controller's reading).
 */
std::optional<pp::adp::ConnectionStats> OverloadedUplink(const bool congestion_control, const int seconds,
                                                         pp::amp::TrafficStats& traffic,
                                                         std::optional<pp::amp::LinkSendBudget>* budget = nullptr) {
  EXPECT_GE(sodium_init(), 0);
  auto h = std::make_unique<AmpTestHarness>();
  pp::amp::PeerLinkConfig config = AmpTestLinkConfig();
  config.congestion_control = congestion_control;
  EXPECT_TRUE(AmpTestHarness::Build(*h, config).isOk());
  h->hub->SetClock(h->clock);
  const LinkHandle link = Connect(*h);
  const auto noop = [](pp::Roe<std::vector<uint8_t>>) { return true; };
  auto opened = std::make_shared<std::optional<ChannelRoe>>();
  h->runtime_a->OpenChannel(link, kServed, pp::amp::CallMediaChannelPolicy(), [opened](ChannelRoe r) { *opened = r; });
  RunUntil(*h, [&] { return opened->has_value(); });
  EXPECT_TRUE(opened->has_value() && (*opened)->isOk());
  auto video = h->runtime_a->BindChannel(link, (*opened)->value(), pp::amp::CallMediaChannelPolicy(), noop);
  EXPECT_NE(video, nullptr);
  RunUntil(*h, [&] {
    return h->runtime_a->GetChannelState(link, (*opened)->value()) == ChannelState::Open; // its open acked
  });
  h->io_a->SetBottleneck(100'000, 60'000);
  for (int t = 0; t < seconds * 100; ++t) { // a 1500 B frame every 10 ms: 150 kB/s
    EXPECT_TRUE(video->Send(std::vector<uint8_t>(1'400, 'v'), pp::amp::TrafficClass::LiveVideo).isOk()) << t;
    h->runtime_a->Drive();
    h->runtime_b->Drive();
    h->clock->Advance(10);
  }
  traffic = h->runtime_a->TrafficByClass();
  if (budget) {
    *budget = h->runtime_a->SendBudget(link);
  }
  return h->runtime_a->PublishedConnectionStats(link);
}

// pp-specs traffic-classes TC006 (v8.4): on an overloaded uplink the controller sees the queue build in the reports,
// limits the path near what the bottleneck carries, and the excess video is dropped at the sender past its deadline —
// the bottleneck's queue stays short. Without it the queue fills (0.6 s) and stays full.
TEST(HostApiVerbsTest, OnAnOverloadedUplinkTheControllerKeepsTheQueueShort) {
  pp::amp::TrafficStats with_traffic;
  std::optional<pp::amp::LinkSendBudget> budget;
  const auto with = OverloadedUplink(true, 10, with_traffic, &budget);
  ASSERT_TRUE(with.has_value());
  EXPECT_GT(with->path_limit_bytes_per_s, 50'000u) << "congestion seen: a limit near what the bottleneck carries";
  EXPECT_LT(with->path_limit_bytes_per_s, 100'000u);
  EXPECT_GE(with->queue_delay_ms, 0);
  EXPECT_LT(with->queue_delay_ms, 150) << "the queue kept short";
  EXPECT_GT(with_traffic.Of(pp::amp::TrafficClass::LiveVideo).deadline_drops, 0u) << "the excess dropped at the sender";
  EXPECT_LT(with->reported_lost, 20u) << "not lost at the bottleneck";
  // What a call's adaptation reads (v8.5): the path's limit, and the facts behind it.
  ASSERT_TRUE(budget.has_value());
  EXPECT_TRUE(budget->congested);
  EXPECT_EQ(budget->bytes_per_s, with->path_limit_bytes_per_s);
  EXPECT_GT(budget->delivered_bytes_per_s, 50'000u);
  EXPECT_EQ(budget->queue_delay_ms, with->queue_delay_ms);

  pp::amp::TrafficStats without_traffic;
  const auto without = OverloadedUplink(false, 10, without_traffic);
  ASSERT_TRUE(without.has_value());
  EXPECT_EQ(without->path_limit_bytes_per_s, 0u);
  EXPECT_GT(without->queue_delay_ms, 300) << "no controller: the bottleneck's queue full";
  EXPECT_GT(without->reported_lost, 100u) << "and what overflows it lost";
}

// A clear link has no limit; the uplink's cap applies to it; a link that is gone has no budget (v8.5).
TEST(HostApiVerbsTest, AClearLinksSendBudgetIsTheUplinksAndAGoneLinkHasNone) {
  auto h = Harness();
  const LinkHandle link = Connect(*h);
  RunUntil(*h, [] { return false; }, 200);
  auto budget = h->runtime_a->SendBudget(link);
  ASSERT_TRUE(budget.has_value());
  EXPECT_FALSE(budget->congested);
  EXPECT_EQ(budget->bytes_per_s, 0u) << "clear, no cap: no limit known";
  h->runtime_a->SetUplinkRate(50'000);
  RunUntil(*h, [] { return false; }, 100);
  budget = h->runtime_a->SendBudget(link);
  ASSERT_TRUE(budget.has_value());
  EXPECT_EQ(budget->bytes_per_s, 50'000u);
  EXPECT_FALSE(budget->congested);
  EXPECT_EQ(h->runtime_a->Guest().SendBudget(link)->bytes_per_s, 50'000u) << "a guest reads the same";
  EXPECT_FALSE(h->runtime_a->SendBudget(LinkHandle{}).has_value());
}

} // namespace
} // namespace amp_test
