#include "amp/L3/ChannelPolicy.h"
#include "amp/link/AmpRuntime.h"
#include "support/amp_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// The host API's return values (docs/HOST_API.md, step 3b): what a host used to reach through Links(), WithLiveLink,
// FindLink, Mux() and GetEndpoint(), asked of AmpRuntime alone. Every test here uses AmpRuntime and nothing below it.

namespace amp_test {
namespace {

using pp::amp::ChannelRoe;
using pp::amp::ChannelState;
using pp::amp::ControlJsonChannelPolicy;
using pp::amp::LinkHandle;
using pp::amp::LinkRoe;

constexpr const char* kProtocol = "/test/host-api/1.0.0";

std::unique_ptr<AmpTestHarness> Harness() {
  EXPECT_GE(sodium_init(), 0);
  auto created = AmpTestHarness::Create();
  EXPECT_TRUE(created.isOk());
  return std::move(created.value());
}

struct DialResult {
  /** True connected, false refused or failed; nullopt when the dial had not finished within the budget. */
  std::optional<bool> ok;
  /** Virtual time it took (the budget when it did not finish). */
  int64_t took_ms = 0;
};

/**
 * A dials B, driving both and moving the virtual clock 10 ms a round, for at most `budget_ms` of virtual time. A dial
 * still in flight when the budget ends completes later, into the shared result, never into this returned frame.
 */
DialResult Dial(AmpTestHarness& h, const int64_t budget_ms = 9000) {
  DialResult out;
  if (!h.runtime_a->RegisterEndpoint("b", h.ma_b)) {
    out.ok = false;
    return out;
  }
  auto answered = std::make_shared<std::optional<bool>>();
  h.runtime_a->EnsureAssociation("b", [answered](LinkRoe r) { *answered = static_cast<bool>(r); });
  while (out.took_ms < budget_ms && !answered->has_value()) {
    h.runtime_a->Drive();
    h.runtime_b->Drive();
    h.clock->Advance(10);
    out.took_ms += 10;
  }
  out.ok = *answered;
  return out;
}

void DriveBoth(AmpTestHarness& h, const int rounds = 50) {
  for (int i = 0; i < rounds; ++i) {
    h.runtime_a->Drive();
    h.runtime_b->Drive();
  }
}

LinkHandle Stale(LinkHandle link) {
  ++link.generation;
  return link;
}

// DhtServer read the asker's key inside WithLiveLink; a host now asks for it by the link's handle.
TEST(HostApiTest, RemoteIdentityIsTheKeyThePeerProvedAndNothingOnceTheLinkIsGone) {
  auto h = Harness();
  ASSERT_EQ(Dial(*h).ok, std::optional<bool>(true));
  const auto link = h->runtime_a->PublishedLinkByDialKey("b");
  ASSERT_TRUE(link.has_value());

  EXPECT_EQ(h->runtime_a->RemoteIdentity(*link), h->bob.ml_dsa_public_key);
  EXPECT_TRUE(h->runtime_a->RemoteIdentity(Stale(*link)).empty()) << "another generation of the link is not this one";

  EXPECT_GT(h->runtime_a->RequestDropLink("b"), 0u);
  DriveBoth(*h);
  EXPECT_TRUE(h->runtime_a->RemoteIdentity(*link).empty()) << "a dropped link has no identity to give";
}

// An inbound-channel handler binds by the handle it is given (channels are numbered per link), and a channel's state
// is asked of the runtime, not read off the link's mux.
TEST(HostApiTest, AChannelBoundOnItsLinkCarriesDataAndReportsItsState) {
  auto h = Harness();
  std::shared_ptr<pp::amp::ChannelSession> served;
  std::vector<uint8_t> received;
  h->runtime_b->SetProtocolHandler(kProtocol, [&](LinkHandle link, const std::string&, uint32_t channel) {
    served =
        h->runtime_b->BindChannel(link, channel, ControlJsonChannelPolicy(), [&](pp::Roe<std::vector<uint8_t>> body) {
          if (body) {
            received = std::move(*body);
          }
          return true;
        });
  });
  ASSERT_EQ(Dial(*h).ok, std::optional<bool>(true));

  std::optional<uint32_t> channel;
  h->runtime_a->OpenChannel("b", kProtocol, ControlJsonChannelPolicy(), [&](ChannelRoe r) {
    ASSERT_TRUE(r.isOk()) << r.error().message;
    channel = r.value();
  });
  h->PumpUntil([&] { return channel.has_value(); });
  ASSERT_TRUE(channel.has_value());
  const auto link = h->runtime_a->PublishedLinkByDialKey("b");
  ASSERT_TRUE(link.has_value());
  h->PumpUntil([&] { return h->runtime_a->GetChannelState(*link, *channel) == ChannelState::Open; });
  ASSERT_EQ(h->runtime_a->GetChannelState(*link, *channel), ChannelState::Open);
  ASSERT_NE(served, nullptr) << "B's handler bound the channel by its link";

  auto ours = h->runtime_a->BindChannel(*link, *channel, ControlJsonChannelPolicy(),
                                        [](pp::Roe<std::vector<uint8_t>>) { return true; });
  ASSERT_NE(ours, nullptr);
  const std::vector<uint8_t> hello = {'h', 'i'};
  ASSERT_TRUE(ours->Send(hello).isOk());
  h->PumpUntil([&] { return received == hello; });
  EXPECT_EQ(received, hello);

  EXPECT_EQ(h->runtime_a->GetChannelState(*link, 0xFFFFu), ChannelState::Closed) << "a channel the link never had";
  EXPECT_FALSE(h->runtime_a->GetChannelState(Stale(*link), *channel).has_value()) << "no such link: no state";
  EXPECT_EQ(h->runtime_a->BindChannel(Stale(*link), *channel, ControlJsonChannelPolicy(),
                                      [](pp::Roe<std::vector<uint8_t>>) { return true; }),
            nullptr);
}

// A host set the gate and read its count through Links(); both are the runtime's now, with the link count.
TEST(HostApiTest, TheAdmissionGateRefusesNewcomersAtOnceAndCountsThem) {
  auto h = Harness();
  EXPECT_EQ(h->runtime_b->CountLinks(), 0u);
  h->runtime_b->SetInboundAdmission([] { return false; });
  const DialResult refused = Dial(*h);
  EXPECT_EQ(refused.ok, std::optional<bool>(false));
  EXPECT_LT(refused.took_ms, 1000) << "refused at once, not at the dial timeout";
  EXPECT_GE(h->runtime_b->InboundRefusedByAdmission(), 1u);
  EXPECT_FALSE(h->runtime_a->IsConnected("b"));

  h->runtime_b->SetInboundAdmission({}); // every newcomer goes on to the handshake
  h->runtime_a->ClearDialBackoff("b");
  EXPECT_EQ(Dial(*h).ok, std::optional<bool>(true));
  EXPECT_GE(h->runtime_a->CountLinks(), 1u);
  EXPECT_GE(h->runtime_b->CountLinks(), 1u);
}

// A relay or node turned accepting on through GetEndpoint(); a node that does not accept is not reached until it does.
TEST(HostApiTest, ANodeThatTakesNoInboundAssociationsIsNotReachedUntilItDoes) {
  auto h = Harness();
  h->runtime_b->SetAcceptInbound(false);
  EXPECT_NE(Dial(*h, 2000).ok, std::optional<bool>(true)) << "no answer from B";
  EXPECT_FALSE(h->runtime_a->IsConnected("b"));
  EXPECT_EQ(h->runtime_b->CountLinks(), 0u);

  h->runtime_b->SetAcceptInbound(true);
  h->runtime_a->ClearDialBackoff("b");
  EXPECT_EQ(Dial(*h).ok, std::optional<bool>(true));
}

// A host set who is told our listen addresses through Links(); the peer sees them in our capability offer or not.
TEST(HostApiTest, ListenAddressesGoOnlyToPeersTheDisclosureRuleAllows) {
  for (const bool tell_b : {false, true}) {
    auto h = Harness();
    h->runtime_a->SetLocalListenMultiaddrs({h->ma_a});
    h->runtime_a->SetListenAddrDisclosure(
        [&, tell_b](const std::string& remote_peer_id) { return tell_b && remote_peer_id == h->peer_id_b; });
    std::optional<pp::amp::CapabilityPayload> seen_by_b;
    h->runtime_b->SetCapabilityHandler(
        [&](LinkHandle, const std::string&, const pp::amp::CapabilityPayload& remote) { seen_by_b = remote; });
    ASSERT_EQ(Dial(*h).ok, std::optional<bool>(true));
    h->PumpUntil([&] { return seen_by_b.has_value(); });
    ASSERT_TRUE(seen_by_b.has_value());
    EXPECT_EQ(seen_by_b->local_peer_id, h->peer_id_a);
    if (tell_b) {
      EXPECT_EQ(seen_by_b->listen_multiaddrs, std::vector<std::string>{h->ma_a});
    } else {
      EXPECT_TRUE(seen_by_b->listen_multiaddrs.empty()) << "a peer the rule leaves out is not told where we listen";
    }
  }
}

// A node's metrics read the socket's counters through GetEndpoint().Stats(); the runtime gives the same numbers.
TEST(HostApiTest, DatagramStatsAreTheSocketsOwnCounters) {
  auto h = Harness();
  ASSERT_EQ(Dial(*h).ok, std::optional<bool>(true));
  DriveBoth(*h);
  const pp::adp::EndpointStats a = h->runtime_a->DatagramStats();
  const pp::adp::EndpointStats b = h->runtime_b->DatagramStats();
  EXPECT_GT(a.tx_datagrams, 0u);
  EXPECT_GT(a.rx_datagrams, 0u);
  EXPECT_GT(b.tx_datagrams, 0u);
  EXPECT_GT(b.rx_datagrams, 0u);
  EXPECT_EQ(a.tx_datagrams, h->ep_a->Stats().tx_datagrams);
  EXPECT_EQ(b.rx_bytes, h->ep_b->Stats().rx_bytes);
}

// Sends are counted by traffic class across the runtime's links (pp-specs traffic-classes TC012): the capability
// offer each side sends on a new link is Control.
TEST(HostApiTest, TrafficByClassCountsEveryLinksSends) {
  auto h = Harness();
  EXPECT_EQ(h->runtime_a->TrafficByClass().Of(pp::amp::TrafficClass::Control).frames, 0u);
  ASSERT_EQ(Dial(*h).ok, std::optional<bool>(true));
  DriveBoth(*h);
  const pp::amp::TrafficStats a = h->runtime_a->TrafficByClass();
  EXPECT_GT(a.Of(pp::amp::TrafficClass::Control).frames, 0u);
  EXPECT_GT(a.Of(pp::amp::TrafficClass::Control).bytes, 0u);
  EXPECT_EQ(a.Of(pp::amp::TrafficClass::Background).frames, 0u);
  EXPECT_GE(a.Of(pp::amp::TrafficClass::Control).DelayQuantileMs(0.5), 0);
  EXPECT_GE(a.Of(pp::amp::TrafficClass::Control).last_sent_ms, 0);
  EXPECT_FALSE(h->runtime_a->TransferBudget(pp::amp::TrafficClass::Background).paused) << "no call, no live session";
}

// The device's traffic policy (TC013): set on the runtime, read back, and its held classes' transfers are paused.
TEST(HostApiTest, ATrafficPolicyIsPublishedAndPausesItsHeldClassesTransfers) {
  auto h = Harness();
  EXPECT_FALSE(h->runtime_a->TrafficPolicyNow().HoldsAny());
  h->runtime_a->SetTrafficPolicy(pp::amp::TrafficPolicy{}.Hold(pp::amp::TrafficClass::Background));
  DriveBoth(*h); // posted to the io lane
  EXPECT_TRUE(h->runtime_a->TrafficPolicyNow().Holds(pp::amp::TrafficClass::Background));
  EXPECT_TRUE(h->runtime_a->TransferBudget(pp::amp::TrafficClass::Background).paused) << "metered: waits";
  EXPECT_FALSE(h->runtime_a->TransferBudget(pp::amp::TrafficClass::ForegroundTransfer).paused);
  h->runtime_a->SetTrafficPolicy({});
  DriveBoth(*h);
  EXPECT_FALSE(h->runtime_a->TransferBudget(pp::amp::TrafficClass::Background).paused) << "let go";
}

// Ordering per channel (v9; pp-specs traffic-classes TC004): a lost packet of one channel no longer holds another
// channel's messages back — they arrive while the lost one waits for its resend — and each channel keeps its order.
TEST(HostApiTest, ALostPacketOnOneChannelDoesNotHoldAnotherBack) {
  auto h = Harness();
  std::vector<std::string> received;
  std::vector<std::shared_ptr<pp::amp::ChannelSession>> served;
  h->runtime_b->SetProtocolHandler(kProtocol, [&](LinkHandle link, const std::string&, uint32_t channel) {
    auto reads_on = ControlJsonChannelPolicy();
    reads_on.read_once = false; // a stream of messages, not one request
    served.push_back(
        h->runtime_b->BindChannel(link, channel, reads_on, [&, channel](pp::Roe<std::vector<uint8_t>> body) {
          if (body) {
            received.push_back(std::to_string(channel) + ":" + std::string(body->begin(), body->end()));
          }
          return true;
        }));
  });
  ASSERT_EQ(Dial(*h).ok, std::optional<bool>(true));
  const auto link = h->runtime_a->PublishedLinkByDialKey("b");
  ASSERT_TRUE(link.has_value());
  std::vector<std::shared_ptr<pp::amp::ChannelSession>> ours;
  std::vector<uint32_t> ids;
  for (int i = 0; i < 2; ++i) {
    std::optional<uint32_t> channel;
    h->runtime_a->OpenChannel("b", kProtocol, ControlJsonChannelPolicy(), [&](ChannelRoe r) { channel = r.value(); });
    h->PumpUntil([&] { return channel && h->runtime_a->GetChannelState(*link, *channel) == ChannelState::Open; });
    ASSERT_TRUE(channel.has_value());
    ids.push_back(*channel);
    ours.push_back(h->runtime_a->BindChannel(*link, *channel, ControlJsonChannelPolicy(),
                                             [](pp::Roe<std::vector<uint8_t>>) { return true; }));
  }
  h->PumpUntil([&] { return served.size() == 2; });
  const std::string first = std::to_string(ids[0]);
  const std::string second = std::to_string(ids[1]);
  h->io_a->DropNext(1); // the first channel's message is lost on the way
  ASSERT_TRUE(ours[0]->Send(std::vector<uint8_t>{'1'}).isOk());
  ASSERT_TRUE(ours[0]->Send(std::vector<uint8_t>{'2'}).isOk());
  ASSERT_TRUE(ours[1]->Send(std::vector<uint8_t>{'x'}).isOk());
  h->runtime_b->Drive(); // before any resend
  EXPECT_EQ(received, (std::vector<std::string>{second + ":x"}))
      << "the second channel's message did not wait for the first's lost one; its 2 waits for its 1";
  for (int i = 0; i < 100 && received.size() < 3; ++i) {
    h->clock->Advance(10); // the resend timer's turn
    h->PumpBoth();
  }
  EXPECT_EQ(received, (std::vector<std::string>{second + ":x", first + ":1", first + ":2"}));
}

} // namespace
} // namespace amp_test
