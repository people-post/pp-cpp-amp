#include "amp/L1/Clock.h"
#include "amp/L1/Endpoint.h"
#include "amp/L1/HmacBinder.h"
#include "amp/L1/LossyDatagramIo.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/L1/WireCodec.h"
#include "amp/link/AmpAdpCarrier.h"
#include "crypto/MlDsa.h"
#include "common/LogText.h"
#include "amp/L3/AmpChannelLimits.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelWire.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpStack.h"
#include "amp/link/DialBook.h"
#include "amp/link/EndpointPump.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/PeerLinkManager.h"
#include "support/amp_test_harness.h"
#include "support/amp_harness_support.h"

#include "amp/link/DualDialElector.h"
#include "amp/L3/ChannelSessionAccess.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

namespace pp::amp {
namespace {

struct PeerLinkFixture {
  std::shared_ptr<adp::VirtualClock> clock;
  std::shared_ptr<adp::MemoryDatagramHub> hub;
  std::shared_ptr<adp::MemoryDatagramIo> io_a;
  std::shared_ptr<adp::MemoryDatagramIo> io_b;
  /** Set when created lossy: drop / reorder on each side's sends (off until the test turns it on). */
  std::shared_ptr<adp::LossyDatagramIo> lossy_a;
  std::shared_ptr<adp::LossyDatagramIo> lossy_b;
  std::unique_ptr<adp::Endpoint> ep_a;
  std::unique_ptr<adp::Endpoint> ep_b;
  adp::IpEndpoint addr_a;
  adp::IpEndpoint addr_b;
  MshIdentity alice;
  MshIdentity bob;
  std::unique_ptr<PeerLinkManager> mgr_a;
  std::unique_ptr<PeerLinkManager> mgr_b;
  std::unique_ptr<EndpointPump> pump_a;
  std::unique_ptr<EndpointPump> pump_b;

  /** `tune` applies to both sides, then `tune_b` to bob's only (a server under test). */
  /** `wrap_b`, if set, wraps bob's datagram IO (a test's filter on what bob sends). */
  static Roe<PeerLinkFixture> Create(
      const bool lossy = false, const std::function<void(PeerLinkConfig&)>& tune = {},
      const std::function<void(PeerLinkConfig&)>& tune_b = {},
      const std::function<std::shared_ptr<adp::DatagramIo>(std::shared_ptr<adp::DatagramIo>)>& wrap_b = {}) {
    PeerLinkFixture f;
    f.clock = std::make_shared<adp::VirtualClock>(1'000'000);
    f.hub = adp::MemoryDatagramIo::MakeHub();
    f.addr_a = adp::IpEndpoint::V4(10, 0, 0, 1, 1000);
    f.addr_b = adp::IpEndpoint::V4(10, 0, 0, 2, 2000);
    f.io_a = std::make_shared<adp::MemoryDatagramIo>(f.hub, f.addr_a);
    f.io_b = std::make_shared<adp::MemoryDatagramIo>(f.hub, f.addr_b);
    if (lossy) {
      f.lossy_a = std::make_shared<adp::LossyDatagramIo>(f.io_a);
      f.lossy_b = std::make_shared<adp::LossyDatagramIo>(f.io_b);
      f.ep_a = std::make_unique<adp::Endpoint>(f.lossy_a, f.clock);
      f.ep_b = std::make_unique<adp::Endpoint>(f.lossy_b, f.clock);
    } else {
      f.ep_a = std::make_unique<adp::Endpoint>(f.io_a, f.clock);
      f.ep_b = std::make_unique<adp::Endpoint>(wrap_b ? wrap_b(f.io_b) : f.io_b, f.clock);
    }
    f.ep_b->SetAcceptEnabled(true);

    auto alice_keys = crypto::MlDsa::GenerateKeyPair();
    auto bob_keys = crypto::MlDsa::GenerateKeyPair();
    if (!alice_keys || !bob_keys) {
      return Error("peer link test: keygen failed");
    }
    f.alice.ml_dsa_secret_key = std::move(alice_keys->secret_key);
    f.alice.ml_dsa_public_key = std::move(alice_keys->public_key);
    f.bob.ml_dsa_secret_key = std::move(bob_keys->secret_key);
    f.bob.ml_dsa_public_key = std::move(bob_keys->public_key);

    // Outbound dials now require the authenticated remote identity to match the expected
    // PeerId (fix: PeerLink no longer rebinds a dial's remote_peer_id_ on mismatch). Map the
    // fixture's fixed dial-key labels to their real identities so existing "QmBob"/"QmAlice"
    // dial keys keep authenticating as themselves.
    PeerLinkConfig config_a;
    config_a.peer_id_from_identity = [bob_pub = f.bob.ml_dsa_public_key](const ByteVector& pk) -> std::string {
      return pk == bob_pub ? "QmBob" : IdentityPublicKeyFingerprint(pk);
    };
    PeerLinkConfig config_b;
    config_b.peer_id_from_identity = [alice_pub = f.alice.ml_dsa_public_key](const ByteVector& pk) -> std::string {
      return pk == alice_pub ? "QmAlice" : IdentityPublicKeyFingerprint(pk);
    };
    if (tune) {
      tune(config_a);
      tune(config_b);
    }
    if (tune_b) {
      tune_b(config_b);
    }
    f.mgr_a = std::make_unique<PeerLinkManager>(*f.ep_a, f.alice, "QmAlice", config_a);
    f.mgr_b = std::make_unique<PeerLinkManager>(*f.ep_b, f.bob, "QmBob", config_b);
    f.pump_a = std::make_unique<EndpointPump>(*f.ep_a, *f.mgr_a);
    f.pump_b = std::make_unique<EndpointPump>(*f.ep_b, *f.mgr_b);
    return f;
  }

  void PumpBoth() {
    pump_a->Pump();
    pump_b->Pump();
    pump_a->Tick();
    pump_b->Tick();
  }

  void PumpUntil(const std::function<bool()>& done, const size_t max_rounds = 500) {
    for (size_t i = 0; i < max_rounds && !done(); ++i) {
      PumpBoth();
    }
  }

  /** Pump with the clock moving `step_ms` a round, until `done` or `budget_ms` has passed; the time it took. */
  int64_t PumpTimed(const std::function<bool()>& done, const int64_t budget_ms, const int64_t step_ms = 10) {
    int64_t elapsed = 0;
    while (elapsed < budget_ms && !done()) {
      PumpBoth();
      clock->Advance(step_ms);
      elapsed += step_ms;
    }
    return elapsed;
  }
};

/** Forwards to `inner`, dropping the first datagram `drop` matches. */
class DropFirstMatchingIo : public adp::DatagramIo {
public:
  DropFirstMatchingIo(std::shared_ptr<adp::DatagramIo> inner, std::function<bool(std::span<const uint8_t>)> drop)
      : inner_(std::move(inner)), drop_(std::move(drop)) {}
  Roe<void> SendTo(const adp::IpEndpoint& peer, std::span<const uint8_t> datagram) override {
    if (!dropped && drop_(datagram)) {
      dropped = true;
      return {};
    }
    return inner_->SendTo(peer, datagram);
  }
  Roe<std::optional<std::pair<adp::IpEndpoint, std::vector<uint8_t>>>> RecvFrom() override {
    return inner_->RecvFrom();
  }
  adp::IpEndpoint LocalEndpoint() const override { return inner_->LocalEndpoint(); }
  bool dropped = false;

private:
  std::shared_ptr<adp::DatagramIo> inner_;
  std::function<bool(std::span<const uint8_t>)> drop_;
};

/** The responder's MSH Finished: the last handshake packet, sent just before it upgrades its HMAC key. */
bool IsMshFinished(const std::span<const uint8_t> datagram) {
  auto pkt = adp::WireCodec::Decode(datagram);
  return pkt && pkt->type == adp::PacketType::PlainReliable && pkt->payload.size() >= 2 &&
         pkt->payload[0] == static_cast<uint8_t>(AmpAdpPayloadKind::Msh) &&
         pkt->payload[1] == static_cast<uint8_t>(MshMessageType::Finished);
}

// Dogfood 2026-11-03: the first two in a group call hardly connected. The hop answers a dial, finishes first and
// upgrades its key; when its Finished was lost, the resend went out under the new key, the dialer still checked the
// pre-session key, and the dial timed out. Lost once, the link must still come up well inside the dial timeout.
TEST(PeerLinkTest, ALostFinishedFromTheAnsweringSideStillConnects) {
  ASSERT_GE(sodium_init(), 0);
  std::shared_ptr<DropFirstMatchingIo> filter;
  auto fixture = PeerLinkFixture::Create(false, {}, {}, [&](std::shared_ptr<adp::DatagramIo> io) {
    filter = std::make_shared<DropFirstMatchingIo>(std::move(io), IsMshFinished);
    return filter;
  });
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  std::optional<bool> associated;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = result.isOk(); });
  const int64_t took = fixture->PumpTimed([&] { return associated.has_value(); }, 8000);
  ASSERT_TRUE(filter->dropped) << "the test never saw bob's Finished";
  ASSERT_TRUE(associated.has_value()) << "the dial never finished";
  EXPECT_TRUE(*associated) << "the dial failed";
  EXPECT_LT(took, 3000) << "connected only after " << took << " ms";
}

/** A long-lived channel that keeps its link hot while open (a call's standby path). */
ChannelPolicy HotChannelPolicy() {
  ChannelPolicy policy = ControlJsonChannelPolicy(std::chrono::milliseconds{0});
  policy.read_once = false;
  policy.keepalive = KeepaliveTier::Hot;
  return policy;
}

constexpr const char* kHotProtocol = "/test/hot/1";

/** A→bob associated, a HotChannelPolicy channel open at both ends (bob binds it with the same policy). */
struct HotChannelLink {
  uint32_t channel_id = 0;
  PeerLink* a = nullptr;
  PeerLink* b = nullptr;
};

std::optional<HotChannelLink> OpenHotChannel(PeerLinkFixture& f) {
  auto bob_addr = FormatAdpMultiaddr(f.addr_b, "QmBob");
  if (!bob_addr || !f.mgr_a->RegisterEndpoint("bob", *bob_addr)) {
    return std::nullopt;
  }
  f.mgr_b->SetProtocolHandler(kHotProtocol, [&f](LinkHandle link, const std::string&, uint32_t ch) {
    f.mgr_b->WithLiveLink(link,
                          [&](PeerLink& inbound) { (void)inbound.Mux()->ApplyChannelPolicy(ch, HotChannelPolicy()); });
  });
  bool associated = false;
  f.mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  f.PumpUntil([&] { return associated && f.mgr_b->FindConnectedInboundLink() != nullptr; });
  std::optional<uint32_t> id;
  f.mgr_a->OpenChannel("bob", kHotProtocol, HotChannelPolicy(), [&](ChannelRoe ch) {
    if (ch.isOk()) {
      id = ch.value();
    }
  });
  f.PumpUntil([&] {
    auto* a = f.mgr_a->FindLink("bob");
    return id && a && a->Mux()->State(*id) == ChannelState::Open;
  });
  HotChannelLink out;
  out.a = f.mgr_a->FindLink("bob");
  out.b = f.mgr_b->FindConnectedInboundLink();
  if (!id || !out.a || !out.b) {
    return std::nullopt;
  }
  out.channel_id = *id;
  return out;
}

// A call's standby path carries nothing until a failover, and a cold link is
// evicted after 5 s of silence. Its channels keep the link hot — at both ends, since both bind them — so it
// survives the silence; the tier goes with the channel.
TEST(PeerLinkTest, AnOpenHotChannelKeepsItsSilentLinkAliveAndTheTierGoesWithIt) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto hot = OpenHotChannel(*fixture);
  ASSERT_TRUE(hot.has_value());
  EXPECT_EQ(hot->a->GetKeepaliveTier(), KeepaliveTier::Hot);
  EXPECT_EQ(hot->b->GetKeepaliveTier(), KeepaliveTier::Hot);
  EXPECT_EQ(hot->a->MarkedKeepaliveTier(), KeepaliveTier::None) << "no product mark: the channel asks";

  const auto a_handle = hot->a->Handle();
  fixture->PumpTimed([] { return false; }, 3 * adp::kAliveTimeoutMs, 100);
  bool a_alive = false;
  fixture->mgr_a->WithLiveLink(a_handle, [&](PeerLink& link) { a_alive = link.Phase() == PeerLinkPhase::Connected; });
  ASSERT_TRUE(a_alive) << "a silent link with a hot channel outlived the cold window";
  auto* b = fixture->mgr_b->FindConnectedInboundLink();
  ASSERT_NE(b, nullptr);
  EXPECT_GT(b->ConnectionOrNull()->LocalKeepaliveIntervalMs(), 0u) << "bob keeps it up too";

  auto* a = fixture->mgr_a->FindLink("bob");
  ASSERT_TRUE(static_cast<bool>(a->Mux()->CloseChannel(hot->channel_id)));
  fixture->PumpTimed([] { return false; }, 300, 100);
  a = fixture->mgr_a->FindLink("bob");
  b = fixture->mgr_b->FindConnectedInboundLink();
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  EXPECT_EQ(a->GetKeepaliveTier(), KeepaliveTier::None);
  EXPECT_EQ(a->ConnectionOrNull()->LocalKeepaliveIntervalMs(), 0u) << "stopped, and told bob";
  EXPECT_EQ(b->ConnectionOrNull()->LocalKeepaliveIntervalMs(), 0u);
  EXPECT_EQ(b->ConnectionOrNull()->PeerKeepaliveIntervalMs(), 0u) << "bob heard A stop";
}

// A link held warm sits quiet for longer than the cold window, as a request kept waiting for its answer does. The
// holder lets go as it sends its last data (the answer, then the channel's close): the link is judged against the cold
// window from that moment, not from the last packet it heard, so what it sent can still be answered. A peer that is
// gone still goes, within one cold window of the let-go, and a hold taken and dropped again adds nothing.
TEST(PeerLinkTest, ALinkLetGoAfterAQuietHoldGetsTheColdWindowFromTheLetGo) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(/*lossy=*/true);
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  fixture->PumpUntil([&] { return associated; });
  ASSERT_TRUE(associated);
  const LinkHandle handle = fixture->mgr_a->FindLink("bob")->Handle();
  std::optional<LinkEvent> dropped;
  int64_t dropped_at = 0;
  fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) {
    if (event.kind == LinkEvent::Kind::Dropped && event.handle == handle) {
      dropped = event;
      dropped_at = fixture->clock->NowMs();
    }
  });
  const auto last_rx = [&] {
    int64_t rx = 0;
    fixture->mgr_a->WithLiveLink(handle, [&](PeerLink& link) { rx = link.ConnectionOrNull()->LastAuthRxMs(); });
    return rx;
  };

  fixture->mgr_a->MarkWarm("bob"); // its keepalive asks for an echo, and bob's is the last packet heard
  fixture->PumpTimed([] { return false; }, 7000, 100);
  ASSERT_FALSE(dropped.has_value()) << "held warm, the quiet link lives";
  ASSERT_GT(fixture->clock->NowMs() - last_rx(), adp::kAliveTimeoutMs) << "quiet longer than the cold window";

  fixture->lossy_b->SetDropRate(1.0); // bob is gone from here on, or its answer is still on the way
  fixture->mgr_a->ClearWarm("bob");
  const int64_t let_go = fixture->clock->NowMs();
  fixture->PumpTimed([] { return false; }, 3000, 100);
  ASSERT_FALSE(dropped.has_value()) << "let go after a quiet hold, the link still has the cold window";

  fixture->mgr_a->MarkWarm("bob"); // taken again, and let go again: nothing heard between
  fixture->PumpTimed([] { return false; }, 500, 100);
  fixture->mgr_a->ClearWarm("bob");
  fixture->PumpTimed([&] { return dropped.has_value(); }, 10000, 100);
  ASSERT_TRUE(dropped.has_value()) << "a peer that is gone still goes";
  EXPECT_EQ(dropped->reason, LinkDropReason::ConnectionDead);
  EXPECT_LE(dropped_at - let_go, adp::kAliveTimeoutMs + 200) << "within one cold window of the first let-go";
  EXPECT_GE(dropped_at - let_go, adp::kAliveTimeoutMs) << "not before it";
}

// A peer reached through a relay rides a nested link over the relay link, and a nested link
// sends no keepalives. The tier wanted of it (chat's warm mark, a call's hot channel) keeps the relay link
// below it up, so a quiet spell after a call does not take the carrier with it; once nothing wants it, the relay
// link is cold again and the carrier goes with it.
TEST(PeerLinkTest, ANestedLinksTierKeepsTheLinkCarryingItAlive) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  fixture->mgr_b->EnableNestedCarrierAccept(true);
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  fixture->PumpUntil([&] { return associated; });
  ASSERT_TRUE(associated);
  std::optional<uint32_t> channel_id;
  fixture->mgr_a->OpenChannel("bob", kAmpCircuitCarrierProtocolId, CircuitCarrierChannelPolicy(), [&](ChannelRoe ch) {
    if (ch.isOk()) {
      channel_id = ch.value();
    }
  });
  fixture->PumpUntil([&] {
    auto* outbound = fixture->mgr_a->FindLink("bob");
    return channel_id && outbound && outbound->Mux() && outbound->Mux()->State(*channel_id) == ChannelState::Open;
  });
  ASSERT_TRUE(channel_id.has_value());
  auto carrier = std::make_shared<ChannelSession>();
  pp::amp::ChannelSessionAccess::Bind(*carrier, *fixture->mgr_a->FindLink("bob")->Mux(), *channel_id,
                                      CircuitCarrierChannelPolicy(), [](Roe<std::vector<uint8_t>>) { return true; });
  bool nested_ok = false;
  fixture->mgr_a->EstablishNestedOverCarrier("nested:bob", carrier, true,
                                             [&](LinkRoe result) { nested_ok = static_cast<bool>(result); });
  carrier.reset();
  fixture->PumpUntil([&] { return nested_ok; });
  ASSERT_TRUE(nested_ok);
  const LinkHandle relay = fixture->mgr_a->FindLink("bob")->Handle();
  const LinkHandle nested = fixture->mgr_a->FindLink("nested:bob")->Handle();
  const auto tier_of = [&](const LinkHandle handle) {
    KeepaliveTier tier = KeepaliveTier::None;
    fixture->mgr_a->WithLiveLink(handle, [&](PeerLink& link) { tier = link.GetKeepaliveTier(); });
    return tier;
  };
  const auto alive = [&](const LinkHandle handle) {
    bool connected = false;
    fixture->mgr_a->WithLiveLink(handle, [&](PeerLink& link) { connected = link.Phase() == PeerLinkPhase::Connected; });
    return connected;
  };

  fixture->mgr_a->MarkWarm("nested:bob"); // chat warms the peer it reaches through the relay
  fixture->PumpTimed([] { return false; }, 3 * adp::kAliveTimeoutMs, 100);
  EXPECT_EQ(tier_of(relay), KeepaliveTier::Warm) << "the relay link keeps the tier of the link it carries";
  ASSERT_TRUE(alive(relay)) << "a quiet relay link carrying a warm peer outlived the cold window";
  ASSERT_TRUE(alive(nested)) << "and so did the carrier";
  uint32_t announced = 0;
  fixture->mgr_a->WithLiveLink(
      relay, [&](PeerLink& link) { announced = link.ConnectionOrNull()->LocalKeepaliveIntervalMs(); });
  EXPECT_GT(announced, 0u) << "its keepalives announce the cadence to the far end";

  fixture->mgr_a->ClearWarm("nested:bob");
  fixture->PumpTimed([] { return false; }, 300, 100);
  EXPECT_EQ(tier_of(relay), KeepaliveTier::None) << "nothing rides it that wants it kept";
  fixture->PumpTimed([&] { return !alive(nested); }, 3 * adp::kAliveTimeoutMs, 100);
  EXPECT_FALSE(alive(relay)) << "a cold relay link dies with its silence";
  EXPECT_FALSE(alive(nested)) << "and takes the carrier with it";
}

// Messaging and calls share links: chat warms a peer, a call's channel makes the same link hot. The call
// ending (its channel closing) leaves chat's warm tier, and chat's ClearWarm leaves the call's hot one.
TEST(PeerLinkTest, ChatsWarmMarkAndACallsHotChannelShareALink) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  fixture->mgr_a->MarkWarm("bob");
  auto hot = OpenHotChannel(*fixture);
  ASSERT_TRUE(hot.has_value());
  EXPECT_EQ(hot->a->MarkedKeepaliveTier(), KeepaliveTier::Warm);
  EXPECT_EQ(hot->a->GetKeepaliveTier(), KeepaliveTier::Hot) << "the higher of the two";

  fixture->mgr_a->ClearWarm("bob");
  EXPECT_EQ(hot->a->GetKeepaliveTier(), KeepaliveTier::Hot) << "a cleared mark leaves the channel's tier";
  fixture->PumpTimed([] { return false; }, 300, 100);
  EXPECT_GT(hot->a->ConnectionOrNull()->LocalKeepaliveIntervalMs(), 0u) << "and its keepalives";

  fixture->mgr_a->MarkWarm("bob");
  ASSERT_TRUE(static_cast<bool>(hot->a->Mux()->CloseChannel(hot->channel_id)));
  fixture->PumpTimed([] { return false; }, 300, 100);
  auto* a = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(a, nullptr);
  EXPECT_EQ(a->GetKeepaliveTier(), KeepaliveTier::Warm) << "the call is over; chat's warm mark stays";
  EXPECT_GT(a->ConnectionOrNull()->LocalKeepaliveIntervalMs(), 0u);
}

TEST(PeerLinkTest, EnsureAssociationOverMemoryIo) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));

  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));

  bool associated = false;
  std::string assoc_error;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) {
    associated = result.isOk();
    if (!associated) {
      assoc_error = result.error().message;
    }
  });

  fixture->PumpUntil([&] { return associated && fixture->mgr_b->FindConnectedInboundLink() != nullptr; });

  EXPECT_TRUE(associated) << assoc_error;
  EXPECT_TRUE(fixture->mgr_a->IsConnected("bob"));
  ASSERT_NE(fixture->mgr_b->FindConnectedInboundLink(), nullptr);
}

/** A host resolver the test answers by hand (as AmpRuntime's would, later, on the io lane). */
struct ManualResolver {
  struct Request {
    std::string host;
    HostFamily family;
    uint16_t port;
    std::function<void(Roe<adp::IpEndpoint>)> done;
  };
  std::vector<Request> requests;

  PeerLinkManager::HostResolveFn fn() {
    return [this](const std::string& host, HostFamily family, uint16_t port,
                  std::function<void(Roe<adp::IpEndpoint>)> done) {
      requests.push_back({host, family, port, std::move(done)});
    };
  }
  /** Answer the oldest request. */
  void answer(Roe<adp::IpEndpoint> result) {
    ASSERT_FALSE(requests.empty());
    auto done = std::move(requests.front().done);
    requests.erase(requests.begin());
    done(std::move(result));
  }
};

// A /dns4 candidate is resolved before it is dialed, off the strand; a dial joins one waiting on
// the resolution; the resolved address is then dialed.
TEST(PeerLinkTest, AHostnameCandidateIsResolvedThenDialed) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", "/dns4/bob.test/udp/2000/adp/2/p2p/QmBob")));

  int answered = 0;
  bool associated = false;
  std::string error;
  auto cb = [&](LinkRoe result) {
    ++answered;
    associated = result.isOk();
    error = associated ? "" : result.error().message;
  };
  fixture->mgr_a->EnsureAssociation("bob", cb);
  fixture->mgr_a->EnsureAssociation("bob", cb); // joins the same resolution
  ASSERT_EQ(resolver.requests.size(), 1u);
  EXPECT_EQ(resolver.requests[0].host, "bob.test");
  EXPECT_EQ(resolver.requests[0].family, HostFamily::V4);
  EXPECT_EQ(resolver.requests[0].port, 2000u);
  fixture->PumpUntil([&] { return answered > 0; }, 20);
  EXPECT_EQ(answered, 0) << "no dial before the name resolves";

  resolver.answer(fixture->addr_b);
  fixture->PumpUntil([&] { return answered == 2; });
  EXPECT_EQ(answered, 2);
  EXPECT_TRUE(associated) << error;
  EXPECT_TRUE(fixture->mgr_a->IsConnected("bob"));
  EXPECT_TRUE(resolver.requests.empty());
}

// A key unregistered while its name resolves ends its dial then: the waiters hear "not registered", and the answer
// that comes later dials nothing.
TEST(PeerLinkTest, AKeyUnregisteredWhileItsNameResolvesEndsItsDial) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", "/dns4/bob.test/udp/2000/adp/2/p2p/QmBob")));
  std::optional<LinkRoe> outcome;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { outcome = std::move(r); });
  ASSERT_EQ(resolver.requests.size(), 1u);

  fixture->mgr_a->UnregisterEndpoint("bob");
  fixture->PumpUntil([&] { return outcome.has_value(); }, 50);
  ASSERT_TRUE(outcome.has_value()) << "the dial's waiter was not answered at the unregister";
  resolver.answer(fixture->addr_b);
  fixture->PumpUntil([] { return false; }, 20);
  ASSERT_FALSE(outcome->isOk());
  EXPECT_EQ(outcome->error().GetCode(), LinkErr::EndpointNotRegistered) << outcome->error().message;
  EXPECT_FALSE(fixture->mgr_a->IsConnected("bob"));
}

// A key whose address an append holds stays through an unregister while its name resolves: the waiting dial goes on at
// once to the held address, and the name's answer that comes later dials nothing.
TEST(PeerLinkTest, AnUnregisterWhileTheNameResolvesDialsTheHeldAddress) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", "/dns4/bob.test/udp/2000/adp/2/p2p/QmBob")));
  const auto formatted = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(formatted));
  const std::string booked = *formatted;
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->AppendEndpoint("bob", booked)));
  std::optional<LinkRoe> outcome;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { outcome = std::move(r); });
  ASSERT_EQ(resolver.requests.size(), 1u) << "the key's own name is dialled first";

  fixture->mgr_a->UnregisterEndpoint("bob");
  fixture->PumpUntil([&] { return outcome.has_value(); });
  ASSERT_TRUE(outcome.has_value()) << "the dial's waiter was not answered";
  EXPECT_TRUE(outcome->isOk()) << outcome->error().message;
  EXPECT_TRUE(fixture->mgr_a->IsConnected("bob"));
  resolver.answer(fixture->addr_b);
  fixture->PumpUntil([] { return false; }, 20);
  EXPECT_TRUE(resolver.requests.empty());
  EXPECT_EQ(fixture->mgr_a->PreferredMultiaddr("bob"), std::optional<std::string>(booked));
}

// An unregister while a name resolves and no dial waits on it begins no dial: the key stays at its held address, and
// the name's answer later dials nothing. (A key's waiting dial ends at an unregister that finds nothing held, and its
// name goes on resolving; an append then keeps the key.)
TEST(PeerLinkTest, AnUnregisterWhileTheNameResolvesWithNoDialWaitingBeginsNone) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("QmBob", "/dns4/bob.test/udp/2000/adp/2/p2p/QmBob")));
  std::optional<LinkRoe> ended;
  fixture->mgr_a->EnsureAssociation("QmBob", [&](LinkRoe r) { ended = std::move(r); });
  ASSERT_EQ(resolver.requests.size(), 1u);
  fixture->mgr_a->UnregisterEndpoint("QmBob"); // nothing held: the dial ends, the name goes on resolving
  fixture->PumpUntil([&] { return ended.has_value(); }, 50);
  ASSERT_TRUE(ended.has_value());

  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("QmBob", "/dns4/bob.test/udp/2000/adp/2/p2p/QmBob")));
  const auto formatted = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(formatted));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->AppendEndpoint("QmBob", *formatted)));
  fixture->mgr_a->UnregisterEndpoint("QmBob"); // the key stays, held, its name still resolving
  fixture->PumpUntil([] { return false; }, 50);
  EXPECT_FALSE(fixture->mgr_a->IsConnected("QmBob")) << "no dial waits: none begins";
  resolver.answer(fixture->addr_b);
  fixture->PumpUntil([] { return false; }, 20);
  EXPECT_FALSE(fixture->mgr_a->IsConnected("QmBob")) << "the name's answer dials nothing";
  EXPECT_EQ(fixture->mgr_a->PreferredMultiaddr("QmBob"), std::optional<std::string>(*formatted));
}

// A dial to the key after that, with no new registration, is answered when the name's address comes: no record, so
// "not registered".
TEST(PeerLinkTest, ADialToAnUnregisteredKeyStillResolvingIsAnsweredNotRegistered) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", "/dns4/bob.test/udp/2000/adp/2/p2p/QmBob")));
  std::optional<LinkRoe> first;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { first = std::move(r); });
  fixture->mgr_a->UnregisterEndpoint("bob");
  fixture->PumpUntil([&] { return first.has_value(); }, 50);
  ASSERT_TRUE(first.has_value());

  std::optional<LinkRoe> second;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { second = std::move(r); });
  resolver.answer(fixture->addr_b);
  fixture->PumpUntil([&] { return second.has_value(); }, 50);
  ASSERT_TRUE(second.has_value()) << "the dial's waiter was never answered";
  ASSERT_FALSE(second->isOk());
  EXPECT_EQ(second->error().GetCode(), LinkErr::EndpointNotRegistered) << second->error().message;
  EXPECT_FALSE(fixture->mgr_a->IsConnected("bob"));
}

// After that, a dial to the key registered again joins the answer still to come, rather than asking again.
TEST(PeerLinkTest, ADialAfterAnUnregisterJoinsTheNameStillResolving) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  const std::string named = "/dns4/bob.test/udp/2000/adp/2/p2p/QmBob";
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", named)));
  std::optional<LinkRoe> first;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { first = std::move(r); });
  fixture->mgr_a->UnregisterEndpoint("bob");
  fixture->PumpUntil([&] { return first.has_value(); }, 50);
  ASSERT_TRUE(first.has_value());

  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", named)));
  std::optional<LinkRoe> second;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { second = std::move(r); });
  EXPECT_EQ(resolver.requests.size(), 1u) << "the name is asked once";
  resolver.answer(fixture->addr_b);
  fixture->PumpUntil([&] { return second.has_value(); });
  ASSERT_TRUE(second.has_value());
  EXPECT_TRUE(second->isOk()) << second->error().message;
  EXPECT_TRUE(fixture->mgr_a->IsConnected("bob"));
}

// A dial that joins a name still asked for after its dial ended starts that dial again for its own work: a yielding one
// opens a yielding link.
TEST(PeerLinkTest, AYieldingDialJoiningANameAfterAnUnregisterOpensAYieldingLink) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  const std::string named = "/dns4/bob.test/udp/2000/adp/2/p2p/QmBob";
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", named)));
  std::optional<LinkRoe> first;
  fixture->mgr_a->EnsureAssociation("bob", LinkWork::Yielding, [&](LinkRoe r) { first = std::move(r); });
  fixture->mgr_a->UnregisterEndpoint("bob");
  fixture->PumpUntil([&] { return first.has_value(); }, 50);
  ASSERT_TRUE(first.has_value());

  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", named)));
  std::optional<LinkRoe> second;
  fixture->mgr_a->EnsureAssociation("bob", LinkWork::Yielding, [&](LinkRoe r) { second = std::move(r); });
  resolver.answer(fixture->addr_b);
  fixture->PumpUntil([&] { return second.has_value(); });
  ASSERT_TRUE(second.has_value());
  ASSERT_TRUE(second->isOk()) << second->error().message;
  const PeerLink* link = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(link, nullptr);
  EXPECT_TRUE(link->IsYielding()) << "only yielding work asked for it";
}

// That dial is under the dial caps as a fresh one is: past them it is refused at once. It takes the place its name's
// resolution holds: a yielding one gives way, so the host's own dials at the cap refuse the host's own joiner.
TEST(PeerLinkTest, ADialJoiningANameAfterItsDialEndedIsRefusedAtTheDialCap) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false, [](PeerLinkConfig& c) { c.max_concurrent_dials = 3; });
  ASSERT_TRUE(static_cast<bool>(fixture));
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  const std::string named = "/dns4/bob.test/udp/2000/adp/2/p2p/QmBob";
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", named)));
  std::optional<LinkRoe> first;
  fixture->mgr_a->EnsureAssociation("bob", LinkWork::Yielding, [&](LinkRoe r) { first = std::move(r); });
  ASSERT_FALSE(first.has_value()) << "a yielding dial starts with every place free";
  fixture->mgr_a->UnregisterEndpoint("bob");
  fixture->PumpUntil([&] { return first.has_value(); }, 50);
  ASSERT_TRUE(first.has_value());

  std::array<std::optional<LinkRoe>, 3> own; // outlives the dials: an abort answers one
  for (size_t i = 0; i < own.size();
       ++i) { // the host's own dials, at the cap: a yielding resolution is not one of them
    const std::string key = "nobody" + std::to_string(i);
    auto nobody = FormatAdpMultiaddr(adp::IpEndpoint::V4(10, 0, 0, static_cast<uint8_t>(9 + i), 2000), "QmNobody");
    ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint(key, *nobody)));
    fixture->mgr_a->EnsureAssociation(key, [&own, i](LinkRoe r) { own[i] = std::move(r); });
    ASSERT_FALSE(own[i].has_value()) << key;
  }
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", named)));
  std::optional<LinkRoe> second;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { second = std::move(r); });
  ASSERT_TRUE(second.has_value()) << "refused at once, not when the name is answered";
  ASSERT_FALSE(second->isOk());
  EXPECT_EQ(second->error().GetCode(), LinkErr::TooManyConcurrentDials);

  // Refused, the resolution's place stays yielding: one of the host's own dials ending frees a place for another.
  fixture->mgr_a->AbortInflightDial("nobody0");
  fixture->PumpBoth();
  auto extra = FormatAdpMultiaddr(adp::IpEndpoint::V4(10, 0, 0, 20, 2000), "QmExtra");
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("extra", *extra)));
  std::optional<LinkRoe> started;
  fixture->mgr_a->EnsureAssociation("extra", [&](LinkRoe r) { started = std::move(r); });
  EXPECT_FALSE(started.has_value()) << (started ? started->error().message : std::string{});
}

// A yielding joiner counts the place as yielding work, whoever's the resolution was: the host's own dials keep every
// place under the cap.
TEST(PeerLinkTest, AYieldingDialRestartingAnOwnDialsNameCountsAsYieldingWork) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false, [](PeerLinkConfig& c) { c.max_concurrent_dials = 3; });
  ASSERT_TRUE(static_cast<bool>(fixture));
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  const std::string named = "/dns4/bob.test/udp/2000/adp/2/p2p/QmBob";
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", named)));
  std::optional<LinkRoe> first;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { first = std::move(r); }); // the host's own
  fixture->mgr_a->UnregisterEndpoint("bob");
  fixture->PumpUntil([&] { return first.has_value(); }, 50);
  ASSERT_TRUE(first.has_value());
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", named)));
  std::optional<LinkRoe> yielding;
  fixture->mgr_a->EnsureAssociation("bob", LinkWork::Yielding, [&](LinkRoe r) { yielding = std::move(r); });
  ASSERT_FALSE(yielding.has_value()) << "every other place free: it starts";
  std::array<std::optional<LinkRoe>, 3> own; // outlives the dials
  for (size_t i = 0; i < own.size(); ++i) {
    const std::string key = "own" + std::to_string(i);
    auto addr = FormatAdpMultiaddr(adp::IpEndpoint::V4(10, 0, 0, static_cast<uint8_t>(9 + i), 2000), "QmOwn");
    ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint(key, *addr)));
    fixture->mgr_a->EnsureAssociation(key, [&own, i](LinkRoe r) { own[i] = std::move(r); });
    EXPECT_FALSE(own[i].has_value()) << key << ": " << (own[i] ? own[i]->error().message : std::string{});
  }
}

// The host's own joiner takes the place its name's own resolution holds: at a cap of one, that resolution's place is
// the joiner's, and the dial goes on.
TEST(PeerLinkTest, ADialJoiningANameAfterItsDialEndedTakesThePlaceItsNameHolds) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false, [](PeerLinkConfig& c) { c.max_concurrent_dials = 1; });
  ASSERT_TRUE(static_cast<bool>(fixture));
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  const std::string named = "/dns4/bob.test/udp/2000/adp/2/p2p/QmBob";
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", named)));
  std::optional<LinkRoe> first;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { first = std::move(r); });
  fixture->mgr_a->UnregisterEndpoint("bob");
  fixture->PumpUntil([&] { return first.has_value(); }, 50);
  ASSERT_TRUE(first.has_value());

  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", named)));
  std::optional<LinkRoe> second;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { second = std::move(r); });
  EXPECT_FALSE(second.has_value()) << "not refused: the place its name holds is its own";
  auto other = FormatAdpMultiaddr(adp::IpEndpoint::V4(10, 0, 0, 10, 2000), "QmOther");
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("other", *other)));
  std::optional<LinkRoe> held;
  fixture->mgr_a->EnsureAssociation("other", [&](LinkRoe r) { held = std::move(r); });
  ASSERT_TRUE(held.has_value()) << "the place is the joiner's now: no other dial takes it";
  EXPECT_EQ(held->error().GetCode(), LinkErr::TooManyConcurrentDials);
  resolver.answer(fixture->addr_b);
  fixture->PumpUntil([&] { return second.has_value(); });
  ASSERT_TRUE(second.has_value());
  EXPECT_TRUE(second->isOk()) << second->error().message;

  auto nobody = FormatAdpMultiaddr(adp::IpEndpoint::V4(10, 0, 0, 9, 2000), "QmNobody");
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("nobody", *nobody)));
  std::optional<LinkRoe> after;
  fixture->mgr_a->EnsureAssociation("nobody", [&](LinkRoe r) { after = std::move(r); });
  EXPECT_FALSE(after.has_value()) << "the place went back with the dial: one place, counted once";
}

// the host's own.
TEST(PeerLinkTest, AYieldingDialJoiningANameWhoseOwnDialGoesOnLeavesItTheHostsOwn) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", "/dns4/bob.test/udp/2000/adp/2/p2p/QmBob")));
  std::optional<LinkRoe> first;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { first = std::move(r); });
  std::optional<LinkRoe> second;
  fixture->mgr_a->EnsureAssociation("bob", LinkWork::Yielding, [&](LinkRoe r) { second = std::move(r); });
  resolver.answer(fixture->addr_b);
  fixture->PumpUntil([&] { return first.has_value() && second.has_value(); });
  ASSERT_TRUE(first.has_value() && second.has_value());
  EXPECT_TRUE(first->isOk()) << first->error().message;
  EXPECT_TRUE(second->isOk()) << second->error().message;
  const PeerLink* link = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(link, nullptr);
  EXPECT_FALSE(link->IsYielding()) << "the host's own dial asked for it first";
}

// ... and a join is under no cap of its own: it is not refused while the dial it joins goes on.
TEST(PeerLinkTest, ADialJoiningANameWhoseDialGoesOnIsNotRefusedAtTheDialCap) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false, [](PeerLinkConfig& c) { c.max_concurrent_dials = 1; });
  ASSERT_TRUE(static_cast<bool>(fixture));
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", "/dns4/bob.test/udp/2000/adp/2/p2p/QmBob")));
  fixture->mgr_a->EnsureAssociation("bob", [](LinkRoe) {}); // its name's resolution: the one place the cap allows
  std::optional<LinkRoe> joined;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { joined = std::move(r); });
  EXPECT_FALSE(joined.has_value()) << "joined, not refused at the cap";
}

// A name that does not resolve fails the candidate like a failed dial: the next candidate, or the
// waiters fail and the key backs off.
TEST(PeerLinkTest, AHostnameThatDoesNotResolveFailsLikeADial) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", "/dns4/gone.test/udp/2000/adp/2/p2p/QmBob")));
  std::optional<LinkRoe> outcome;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { outcome = std::move(r); });
  resolver.answer(Error("amp addr: cannot resolve the host name"));
  fixture->PumpUntil([&] { return outcome.has_value(); });
  ASSERT_TRUE(outcome.has_value());
  ASSERT_FALSE(outcome->isOk());
  EXPECT_NE(outcome->error().message.find("cannot resolve the host name"), std::string::npos)
      << outcome->error().message;

  std::optional<LinkRoe> again;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { again = std::move(r); });
  ASSERT_TRUE(again.has_value());
  EXPECT_NE(again->error().message.find("backoff"), std::string::npos) << again->error().message;
  EXPECT_TRUE(resolver.requests.empty()) << "a backed-off key does not resolve again";
}

// A dial waiting on its name's address is a dial in flight: it holds a place under max_concurrent_dials until the
// answer, as the link it becomes does.
TEST(PeerLinkTest, ADialWaitingOnItsNameHoldsAPlaceAmongTheDials) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false, [](PeerLinkConfig& c) { c.max_concurrent_dials = 2; });
  ASSERT_TRUE(static_cast<bool>(fixture));
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  std::vector<std::optional<LinkRoe>> named(2);
  for (size_t i = 0; i < named.size(); ++i) {
    const std::string key = "named" + std::to_string(i);
    ASSERT_TRUE(static_cast<bool>(
        fixture->mgr_a->RegisterEndpoint(key, "/dns4/n" + std::to_string(i) + ".test/udp/2000/adp/2/p2p/QmN")));
    fixture->mgr_a->EnsureAssociation(key, [&named, i](LinkRoe r) { named[i] = std::move(r); });
  }
  ASSERT_EQ(resolver.requests.size(), 2u);
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  std::optional<LinkRoe> refused;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { refused = std::move(r); });
  ASSERT_TRUE(refused.has_value()) << "refused at once";
  ASSERT_FALSE(refused->isOk());
  EXPECT_EQ(refused->error().GetCode(), LinkErr::TooManyConcurrentDials) << refused->error().message;

  resolver.answer(Error("amp addr: cannot resolve the host name")); // the first gives its place back
  fixture->PumpUntil([&] { return named[0].has_value(); });
  ASSERT_TRUE(named[0].has_value());
  std::optional<LinkRoe> associated;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { associated = std::move(r); });
  fixture->PumpUntil([&] { return associated.has_value(); });
  ASSERT_TRUE(associated.has_value());
  EXPECT_TRUE(associated->isOk()) << associated->error().message;
}

// A name not resolved within dial_timeout fails its candidate as a dial that timed out does, and gives back its
// place; the late answer only keeps the address, for the next dial.
TEST(PeerLinkTest, ANameNotResolvedInTimeFailsItsCandidateAndItsLateAnswerOnlyKeepsTheAddress) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false, [](PeerLinkConfig& c) {
    c.max_concurrent_dials = 1;
    c.dial_timeout = std::chrono::milliseconds(2000);
  });
  ASSERT_TRUE(static_cast<bool>(fixture));
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", "/dns4/bob.test/udp/2000/adp/2/p2p/QmBob")));
  std::optional<LinkRoe> first;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { first = std::move(r); });
  ASSERT_EQ(resolver.requests.size(), 1u);
  for (int i = 0; i < 15 && !first.has_value(); ++i) {
    fixture->clock->Advance(100);
    fixture->PumpBoth();
  }
  EXPECT_FALSE(first.has_value()) << "within dial_timeout the dial waits";
  for (int i = 0; i < 100 && !first.has_value(); ++i) {
    fixture->clock->Advance(100);
    fixture->PumpBoth();
  }
  ASSERT_TRUE(first.has_value()) << "the resolution never ran out of time";
  ASSERT_FALSE(first->isOk());
  EXPECT_EQ(first->error().GetCode(), LinkErr::TransportFailed);
  EXPECT_NE(first->error().message.find("not resolved in time"), std::string::npos) << first->error().message;

  fixture->mgr_a->ClearDialBackoff("bob");
  std::optional<LinkRoe> second;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { second = std::move(r); });
  EXPECT_FALSE(second.has_value()) << "the place came back: a dial starts under a cap of one";
  ASSERT_EQ(resolver.requests.size(), 2u) << "the name asked again";

  resolver.answer(fixture->addr_b); // the first ask's late answer: the dial waits on its own ask
  fixture->PumpBoth();
  EXPECT_FALSE(second.has_value()) << "the late answer started nothing";
  EXPECT_FALSE(fixture->mgr_a->IsConnected("bob"));
  resolver.answer(Error("amp addr: cannot resolve the host name"));
  fixture->PumpUntil([&] { return second.has_value(); });
  ASSERT_TRUE(second.has_value());
  EXPECT_FALSE(second->isOk()) << "its own ask's answer ends the dial";

  fixture->mgr_a->ClearDialBackoff("bob");
  std::optional<LinkRoe> third;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { third = std::move(r); });
  EXPECT_TRUE(resolver.requests.empty()) << "the late answer's address is dialed: no new ask";
  fixture->PumpUntil([&] { return third.has_value(); });
  ASSERT_TRUE(third.has_value());
  EXPECT_TRUE(third->isOk()) << third->error().message;
}

// A yielding dial waiting on its name counts as yielding work: the host's own dials still have every place.
TEST(PeerLinkTest, AYieldingDialWaitingOnItsNameLeavesTheHostsOwnDialsTheirPlaces) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false, [](PeerLinkConfig& c) { c.max_concurrent_dials = 3; });
  ASSERT_TRUE(static_cast<bool>(fixture));
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("y", "/dns4/y.test/udp/2000/adp/2/p2p/QmY")));
  std::optional<LinkRoe> yielding;
  fixture->mgr_a->EnsureAssociation("y", LinkWork::Yielding, [&](LinkRoe r) { yielding = std::move(r); });
  ASSERT_FALSE(yielding.has_value()) << "a yielding dial starts with every place free";
  ASSERT_EQ(resolver.requests.size(), 1u);
  std::vector<std::optional<LinkRoe>> own(4);
  for (size_t i = 0; i < own.size(); ++i) {
    const std::string key = "own" + std::to_string(i);
    ASSERT_TRUE(static_cast<bool>(
        fixture->mgr_a->RegisterEndpoint(key, "/dns4/o" + std::to_string(i) + ".test/udp/2000/adp/2/p2p/QmO")));
    fixture->mgr_a->EnsureAssociation(key, [&own, i](LinkRoe r) { own[i] = std::move(r); });
  }
  for (size_t i = 0; i < 3; ++i) {
    EXPECT_FALSE(own[i].has_value()) << "own dial " << i << " started";
  }
  ASSERT_TRUE(own[3].has_value()) << "the fourth is past the cap";
  EXPECT_EQ(own[3]->error().GetCode(), LinkErr::TooManyConcurrentDials);
}

/** An address of its own for booked key `i`, where nobody answers. */
std::string BookedAddress(const size_t i) {
  auto ma =
      FormatAdpMultiaddr(adp::IpEndpoint::V4(10, 9, static_cast<uint8_t>(i / 256), static_cast<uint8_t>(i % 256), 2000),
                         "QmK" + std::to_string(i));
  return ma ? *ma : std::string{};
}

void BookKey(PeerLinkFixture& f, const std::string& key, const size_t i, const AddressProof proof) {
  ASSERT_TRUE(static_cast<bool>(f.mgr_a->RegisterEndpoint(key, BookedAddress(i), proof))) << key;
}

// A full dial book takes a new key in place of the key used least recently; the key that left is not known.
TEST(PeerLinkTest, AFullDialBookLetsTheKeyUsedLeastRecentlyGo) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false, [](PeerLinkConfig& c) {
    c.max_links = 2;
    c.max_concurrent_dials = 1;
    c.dial_book_room = 2; // six keys: 2 links + 2 x 1 dial + 2
  });
  ASSERT_TRUE(static_cast<bool>(fixture));
  for (size_t i = 0; i < 6; ++i) {
    BookKey(*fixture, "k" + std::to_string(i), i, AddressProof::Unproven);
  }
  BookKey(*fixture, "k0", 0, AddressProof::Unproven); // registered again: k1 is the least recently used
  BookKey(*fixture, "k6", 6, AddressProof::Unproven);
  const DialBook& book = fixture->mgr_a->Book();
  EXPECT_EQ(book.Size(), 6u);
  EXPECT_FALSE(book.Contains("k1")) << "the key used least recently went";
  for (const char* kept : {"k0", "k2", "k3", "k4", "k5", "k6"}) {
    EXPECT_TRUE(book.Contains(kept)) << kept;
  }
  EXPECT_EQ(fixture->mgr_a->CapStats().dial_keys_let_go, 1u);
  EXPECT_FALSE(fixture->mgr_a->GetLinkSnapshot("k1").has_endpoint);
  std::optional<LinkRoe> dial;
  fixture->mgr_a->EnsureAssociation("k1", [&](LinkRoe r) { dial = std::move(r); });
  ASSERT_TRUE(dial.has_value());
  ASSERT_FALSE(dial->isOk());
  EXPECT_EQ(dial->error().GetCode(), LinkErr::EndpointNotRegistered);

  ASSERT_FALSE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("k7", "not a multiaddr")));
  ASSERT_FALSE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("k7", {"not a multiaddr"})));
  EXPECT_EQ(book.Size(), 6u);
  EXPECT_TRUE(book.Contains("k2")) << "a refused registration lets no key go";

  // Every way a key is booked makes room the same way.
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("k7", {BookedAddress(7)}, AddressProof::Unproven)));
  EXPECT_FALSE(book.Contains("k2"));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpointProvedAsFor("k8", BookedAddress(8), "k8")));
  EXPECT_FALSE(book.Contains("k3"));
  EXPECT_EQ(book.Size(), 6u);
  EXPECT_EQ(fixture->mgr_a->CapStats().dial_keys_let_go, 3u);
}

// AppendEndpoint takes no key's place: a new key in a full book is refused, and every key stays.
TEST(PeerLinkTest, AnAppendToANewKeyInAFullDialBookIsRefused) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false, [](PeerLinkConfig& c) {
    c.max_links = 2;
    c.max_concurrent_dials = 1;
    c.dial_book_room = 2; // six keys: 2 links + 2 x 1 dial + 2
  });
  ASSERT_TRUE(static_cast<bool>(fixture));
  for (size_t i = 0; i < 6; ++i) {
    BookKey(*fixture, "k" + std::to_string(i), i, AddressProof::Unproven);
  }
  const DialBook& book = fixture->mgr_a->Book();
  (void)fixture->mgr_a->TakeLinkStateChanged();
  const auto refused = fixture->mgr_a->AppendEndpoint("QmK6", BookedAddress(6));
  ASSERT_FALSE(static_cast<bool>(refused));
  EXPECT_FALSE(fixture->mgr_a->TakeLinkStateChanged()) << "refused: nothing to publish";
  EXPECT_NE(refused.error().message.find("dial book full"), std::string::npos) << refused.error().message;
  EXPECT_EQ(book.Size(), 6u);
  for (size_t i = 0; i < 6; ++i) {
    EXPECT_TRUE(book.Contains("k" + std::to_string(i))) << i;
  }
  EXPECT_EQ(fixture->mgr_a->CapStats().dial_keys_let_go, 0u);
  EXPECT_EQ(fixture->mgr_a->CapStats().dial_keys_refused, 1u) << "counted as a refused key";
  // A key the book holds takes one behind, full or not.
  const auto added = fixture->mgr_a->AppendEndpoint("k0", "/ip4/10.9.9.9/udp/2000/adp/2/p2p/QmK0");
  ASSERT_TRUE(static_cast<bool>(added)) << added.error().message;
  EXPECT_TRUE(*added);
  EXPECT_TRUE(fixture->mgr_a->TakeLinkStateChanged()) << "an address added: the view is published again";
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->AppendEndpoint("k0", "/ip4/10.9.9.9/udp/2000/adp/2/p2p/QmK0")));
  EXPECT_FALSE(fixture->mgr_a->TakeLinkStateChanged()) << "held already: nothing changed";
  EXPECT_TRUE(fixture->mgr_a->RemoveEndpoint("k0", "/ip4/10.9.9.9/udp/2000/adp/2/p2p/QmK0"));
  EXPECT_TRUE(fixture->mgr_a->TakeLinkStateChanged()) << "taken back";
  EXPECT_FALSE(fixture->mgr_a->RemoveEndpoint("k0", "/ip4/10.9.9.9/udp/2000/adp/2/p2p/QmK0"));
  EXPECT_FALSE(fixture->mgr_a->TakeLinkStateChanged()) << "nothing taken back";
}

// KeepEndpoint of an appended address publishes the view again at the end of the turn; one that keeps nothing does not.
TEST(PeerLinkTest, AKeptAddressIsPublishedAndNothingKeptIsNot) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false);
  ASSERT_TRUE(static_cast<bool>(fixture));
  const std::string booked = "/ip4/10.9.9.9/udp/2000/adp/2/p2p/QmK0";
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->AppendEndpoint("QmK0", booked)));
  (void)fixture->mgr_a->TakeLinkStateChanged();
  EXPECT_FALSE(fixture->mgr_a->KeepEndpoint("QmK0", "/ip4/10.9.9.8/udp/2000/adp/2/p2p/QmK0"));
  EXPECT_FALSE(fixture->mgr_a->TakeLinkStateChanged()) << "nothing kept: nothing to publish";
  EXPECT_TRUE(fixture->mgr_a->KeepEndpoint("QmK0", booked));
  EXPECT_TRUE(fixture->mgr_a->TakeLinkStateChanged()) << "kept: the view is published again";
  EXPECT_EQ(fixture->mgr_a->HeldMultiaddr("QmK0"), std::optional<std::string>(booked));
}

// A full book letting a key go takes the whole key, its appended addresses with it: nothing of it is left for its
// RemoveEndpoint to take back.
TEST(PeerLinkTest, AFullDialBookLetsAKeyGoWithItsAppendedAddresses) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false, [](PeerLinkConfig& c) {
    c.max_links = 2;
    c.max_concurrent_dials = 1;
    c.dial_book_room = 2; // six keys: 2 links + 2 x 1 dial + 2
  });
  ASSERT_TRUE(static_cast<bool>(fixture));
  for (size_t i = 0; i < 6; ++i) {
    BookKey(*fixture, "QmK" + std::to_string(i), i, AddressProof::Unproven);
  }
  const std::string booked = "/ip4/10.9.9.9/udp/2000/adp/2/p2p/QmK0";
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->AppendEndpoint("QmK0", booked)));
  BookKey(*fixture, "QmK6", 6, AddressProof::Unproven); // QmK0 is the least recently used
  const DialBook& book = fixture->mgr_a->Book();
  EXPECT_FALSE(book.Contains("QmK0")) << "the whole key went";
  EXPECT_EQ(fixture->mgr_a->PreferredMultiaddr("QmK0"), std::nullopt);
  EXPECT_FALSE(fixture->mgr_a->RemoveEndpoint("QmK0", booked)) << "nothing left to take back";
}

// UnregisterEndpoint through the manager forgets the key's own addresses and its last error, and publishes the view
// again: an appended address stays, dialled next, and the backoff with it; with none appended the key goes.
TEST(PeerLinkTest, AnUnregisterLeavesTheAppendedAddressesAndTheBackoff) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false);
  ASSERT_TRUE(static_cast<bool>(fixture));
  PeerLinkManager& mgr = *fixture->mgr_a;
  const std::string own = "/ip4/10.9.0.1/udp/2000/adp/2/p2p/QmK0";
  const std::string booked = "/ip4/10.9.9.9/udp/2000/adp/2/p2p/QmK0";
  ASSERT_TRUE(static_cast<bool>(mgr.RegisterEndpoint("QmK0", own, AddressProof::Unproven)));
  ASSERT_TRUE(static_cast<bool>(mgr.AppendEndpoint("QmK0", booked)));
  mgr.Book().ArmBackoff("QmK0");
  (void)mgr.TakeLinkStateChanged();
  mgr.UnregisterEndpoint("QmK0");
  EXPECT_TRUE(mgr.TakeLinkStateChanged()) << "published again";
  EXPECT_EQ(mgr.PreferredMultiaddr("QmK0"), std::optional<std::string>(booked)) << "dialled next";
  EXPECT_EQ(mgr.HeldMultiaddr("QmK0"), std::nullopt) << "no address of its own";
  EXPECT_FALSE(mgr.GetLinkSnapshot("QmK0").has_own_endpoint);
  EXPECT_TRUE(mgr.GetLinkSnapshot("QmK0").has_endpoint);
  EXPECT_TRUE(mgr.Book().BackoffRemaining("QmK0", std::chrono::steady_clock::now()).has_value()) << "the backoff stays";
  EXPECT_TRUE(mgr.RemoveEndpoint("QmK0", booked)) << "still its booking's to take back";
  EXPECT_FALSE(mgr.Book().Contains("QmK0")) << "the last one: the key goes";

  ASSERT_TRUE(static_cast<bool>(mgr.RegisterEndpoint("QmK1", own, AddressProof::Unproven)));
  mgr.Book().ArmBackoff("QmK1");
  mgr.UnregisterEndpoint("QmK1");
  EXPECT_FALSE(mgr.Book().Contains("QmK1")) << "none appended: the key goes";
  EXPECT_FALSE(mgr.Book().BackoffRemaining("QmK1", std::chrono::steady_clock::now()).has_value()) << "with its backoff";
}

// A peer named by three records: its own id holding an appended address alone, and two alias keys each holding an
// address of its own, booked in either order. HeldMultiaddr answers an alias's address, the same live and as
// published, whichever order the book holds the records in (both orders are seen).
TEST(PeerLinkTest, APeerNamedByManyRecordsIsHeldAtAnAliasLiveAndAsPublished) {
  ASSERT_GE(sodium_init(), 0);
  const std::string booked = "/ip4/192.0.2.1/udp/1/adp/2/p2p/QmBob";
  const std::string first = "/ip4/10.0.3.1/udp/1/adp/2/p2p/QmBob";
  const std::string second = "/ip4/10.0.3.2/udp/1/adp/2/p2p/QmBob";
  bool peer_record_before_an_alias = false;
  bool an_alias_before_peer_record = false;
  for (int i = 0; i < 16; ++i) {
    auto fixture = PeerLinkFixture::Create(false);
    ASSERT_TRUE(static_cast<bool>(fixture));
    PeerLinkManager& mgr = *fixture->mgr_a;
    const std::string alias_a = "alias-a" + std::to_string(i);
    const std::string alias_b = "alias-b" + std::to_string(i);
    if (i % 2 == 0) {
      ASSERT_TRUE(static_cast<bool>(mgr.AppendEndpoint("QmBob", booked)));
    }
    ASSERT_TRUE(static_cast<bool>(mgr.RegisterEndpoint(alias_a, first, AddressProof::Unproven)));
    ASSERT_TRUE(static_cast<bool>(mgr.RegisterEndpoint(alias_b, second, AddressProof::Unproven)));
    if (i % 2 == 1) {
      ASSERT_TRUE(static_cast<bool>(mgr.AppendEndpoint("QmBob", booked))); // booked last: another place in the book
    }
    const auto live = mgr.HeldMultiaddr("QmBob");
    ASSERT_TRUE(live.has_value()) << i;
    EXPECT_TRUE(*live == first || *live == second) << i << ": " << *live;
    EXPECT_EQ(mgr.BuildLinkStateView().HeldMultiaddr("QmBob"), live) << i << ": published as live";
    EXPECT_EQ(mgr.PreferredMultiaddr("QmBob"), std::optional<std::string>(booked)) << i;
    bool seen_alias = false;
    for (const auto& [key, rec] : mgr.Book().Endpoints()) {
      if (key == "QmBob") {
        (seen_alias ? an_alias_before_peer_record : peer_record_before_an_alias) = true;
        break;
      }
      seen_alias = seen_alias || key == alias_a || key == alias_b;
    }
  }
  EXPECT_TRUE(peer_record_before_an_alias) << "the order the live read must pass over";
  EXPECT_TRUE(an_alias_before_peer_record);
}

// Through AmpRuntime: an address appended behind leaves the one dialled first; taken back, the book is as it was.
TEST(AmpRuntimeDriveTest, AnAddressAppendedBehindAndTakenBackLeavesTheBookAsItWas) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);
  AmpRuntime& rt = *harness->runtime_a;
  const std::string behind = "/ip4/192.0.2.1/udp/1/adp/2/p2p/" + harness->peer_id_b;
  ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoint(harness->peer_id_b, harness->ma_b)));
  const auto added = rt.AppendEndpoint(harness->peer_id_b, behind);
  ASSERT_TRUE(static_cast<bool>(added)) << added.error().message;
  EXPECT_TRUE(*added);
  EXPECT_EQ(rt.GetLinkSnapshot(harness->peer_id_b).multiaddr, harness->ma_b) << "the first still dialled first";
  EXPECT_FALSE(static_cast<bool>(rt.AppendEndpoint("", behind))) << "an empty key";
  EXPECT_FALSE(static_cast<bool>(rt.AppendEndpoint(harness->peer_id_b, ""))) << "an empty address";
  EXPECT_TRUE(rt.RemoveEndpoint(harness->peer_id_b, behind));
  EXPECT_FALSE(rt.RemoveEndpoint(harness->peer_id_b, behind)) << "taken back once";
  EXPECT_FALSE(rt.RemoveEndpoint(harness->peer_id_b, harness->ma_b)) << "proved (the host's own word)";
  EXPECT_EQ(rt.GetLinkSnapshot(harness->peer_id_b).multiaddr, harness->ma_b);

  ASSERT_TRUE(static_cast<bool>(rt.AppendEndpoint("QmNobody", "/ip4/192.0.2.2/udp/1/adp/2/p2p/QmNobody")));
  EXPECT_TRUE(rt.GetLinkSnapshot("QmNobody").has_endpoint) << "the only one of a key that had none";
  EXPECT_TRUE(rt.RemoveEndpoint("QmNobody", "/ip4/192.0.2.2/udp/1/adp/2/p2p/QmNobody"));
  EXPECT_FALSE(rt.GetLinkSnapshot("QmNobody").has_endpoint) << "the key went with it";
}

// Through AmpRuntime and its guest: HeldMultiaddr passes over an address appended alone, which PreferredMultiaddr
// answers; a peer id whose own key holds appended addresses alone answers with another key's that names it; a kept
// address is held.
TEST(AmpRuntimeDriveTest, TheHeldAddressIsNeverOneAppendedAlone) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);
  AmpRuntime& rt = *harness->runtime_a;
  const auto guest = rt.Guest();
  const std::string& peer = harness->peer_id_b;
  const std::string booked = "/ip4/192.0.2.1/udp/1/adp/2/p2p/" + peer;
  ASSERT_TRUE(static_cast<bool>(rt.AppendEndpoint(peer, booked)));
  EXPECT_EQ(rt.PreferredMultiaddr(peer), std::optional<std::string>(booked));
  EXPECT_EQ(rt.HeldMultiaddr(peer), std::nullopt);
  EXPECT_EQ(guest.HeldMultiaddr(peer), std::nullopt);

  ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoint("b", harness->ma_b)));
  EXPECT_EQ(rt.PreferredMultiaddr(peer), std::optional<std::string>(booked)) << "the peer id's own key";
  EXPECT_EQ(rt.HeldMultiaddr(peer), std::optional<std::string>(harness->ma_b)) << "another key's that names the peer";
  EXPECT_EQ(guest.HeldMultiaddr(peer), rt.HeldMultiaddr(peer));
  EXPECT_EQ(rt.HeldMultiaddr("b"), std::optional<std::string>(harness->ma_b));

  EXPECT_TRUE(rt.KeepEndpoint(peer, booked));
  EXPECT_EQ(rt.HeldMultiaddr(peer), std::optional<std::string>(booked)) << "kept: the peer id's own key holds it";
  EXPECT_FALSE(rt.RemoveEndpoint(peer, booked)) << "kept";
  EXPECT_FALSE(rt.KeepEndpoint(peer, booked)) << "kept once";
  EXPECT_EQ(rt.HeldMultiaddr("nobody"), std::nullopt);
  EXPECT_EQ(rt.HeldMultiaddr(""), std::nullopt);
}

// Through AmpRuntime: a forget (UnregisterEndpoint) and a list (RegisterEndpoints) leave an appended address behind
// what the key holds as its own; HeldMultiaddr and has_own_endpoint answer the key's own through each, and only the
// address's RemoveEndpoint takes it.
TEST(AmpRuntimeDriveTest, AnAppendedAddressLeavesOnlyByItsOwnEnd) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);
  AmpRuntime& rt = *harness->runtime_a;
  const std::string& peer = harness->peer_id_b;
  const std::string hint = "/ip4/192.0.2.9/udp/1/adp/2/p2p/" + peer;
  const std::string booked = "/ip4/192.0.2.1/udp/1/adp/2/p2p/" + peer;
  ASSERT_TRUE(static_cast<bool>(rt.AppendEndpoint(peer, booked)));
  ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoint(peer, hint, AddressProof::Unproven)));
  EXPECT_EQ(rt.HeldMultiaddr(peer), std::optional<std::string>(hint));
  EXPECT_TRUE(rt.GetLinkSnapshot(peer).has_own_endpoint);
  rt.UnregisterEndpoint(peer); // the hint failed
  EXPECT_EQ(rt.PreferredMultiaddr(peer), std::optional<std::string>(booked)) << "the booked address stays";
  EXPECT_EQ(rt.HeldMultiaddr(peer), std::nullopt);
  EXPECT_FALSE(rt.GetLinkSnapshot(peer).has_own_endpoint);

  ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoints(peer, {harness->ma_b}, AddressProof::Unproven)));
  EXPECT_EQ(rt.PreferredMultiaddr(peer), std::optional<std::string>(harness->ma_b)) << "the list first";
  EXPECT_EQ(rt.HeldMultiaddr(peer), std::optional<std::string>(harness->ma_b));
  EXPECT_TRUE(rt.GetLinkSnapshot(peer).has_own_endpoint);
  EXPECT_TRUE(rt.RemoveEndpoint(peer, booked)) << "behind the list, still its booking's";
  EXPECT_EQ(rt.PreferredMultiaddr(peer), std::optional<std::string>(harness->ma_b));
  EXPECT_FALSE(rt.RemoveEndpoint(peer, booked)) << "taken back once";
}

// has_own_endpoint reads the key's own record alone: a PeerId key with an address appended alone says false, though an
// alias key naming the peer holds one of its own (HeldMultiaddr answers that one); a kept address makes it true.
TEST(AmpRuntimeDriveTest, AKeyHoldsItsOwnEndpointOnlyByItsOwnRecord) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);
  AmpRuntime& rt = *harness->runtime_a;
  const std::string& peer = harness->peer_id_b;
  const std::string booked = "/ip4/192.0.2.1/udp/1/adp/2/p2p/" + peer;
  ASSERT_TRUE(static_cast<bool>(rt.AppendEndpoint(peer, booked)));
  ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoint("b", harness->ma_b)));
  EXPECT_EQ(rt.HeldMultiaddr(peer), std::optional<std::string>(harness->ma_b)) << "the alias's";
  EXPECT_TRUE(rt.GetLinkSnapshot(peer).has_endpoint) << "booked";
  EXPECT_FALSE(rt.GetLinkSnapshot(peer).has_own_endpoint) << "appended alone";
  EXPECT_FALSE(rt.SnapshotByDialKey(peer).base.has_own_endpoint);
  EXPECT_FALSE(rt.Guest().GetLinkSnapshot(peer).has_own_endpoint);
  EXPECT_TRUE(rt.GetLinkSnapshot("b").has_own_endpoint);
  EXPECT_TRUE(rt.SnapshotByDialKey("b").base.has_own_endpoint);
  ASSERT_TRUE(static_cast<bool>(rt.AppendEndpoint("b", "/ip4/192.0.2.3/udp/1/adp/2/p2p/" + peer)));
  EXPECT_TRUE(rt.GetLinkSnapshot("b").has_own_endpoint) << "its own address and an appended one";
  EXPECT_FALSE(rt.GetLinkSnapshot("nobody").has_own_endpoint);
  EXPECT_FALSE(rt.GetLinkSnapshot("nobody").has_endpoint);

  ASSERT_TRUE(rt.KeepEndpoint(peer, booked));
  EXPECT_TRUE(rt.GetLinkSnapshot(peer).has_own_endpoint) << "kept";
  EXPECT_TRUE(rt.SnapshotByDialKey(peer).base.has_own_endpoint);
}

// A key with no proved address goes before one with: of each kind, the one used least recently.
TEST(PeerLinkTest, AFullDialBookLetsAKeyWithNoProvedAddressGoFirst) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false, [](PeerLinkConfig& c) {
    c.max_links = 2;
    c.max_concurrent_dials = 1;
    c.dial_book_room = 2; // six keys: 2 links + 2 x 1 dial + 2
  });
  ASSERT_TRUE(static_cast<bool>(fixture));
  const DialBook& book = fixture->mgr_a->Book();
  BookKey(*fixture, "p0", 0, AddressProof::Proved);
  for (size_t i = 1; i < 6; ++i) {
    BookKey(*fixture, "u" + std::to_string(i), i, AddressProof::Unproven);
  }
  for (size_t i = 1; i < 6; ++i) { // each new key takes the oldest unproved one's place, never p0's
    BookKey(*fixture, "q" + std::to_string(i), 10 + i, AddressProof::Proved);
    EXPECT_TRUE(book.Contains("p0")) << "after q" << i;
    EXPECT_FALSE(book.Contains("u" + std::to_string(i))) << "after q" << i;
    if (i < 5) {
      EXPECT_TRUE(book.Contains("u" + std::to_string(i + 1))) << "after q" << i;
    }
  }
  BookKey(*fixture, "q6", 16, AddressProof::Proved); // every key proved: the least recently used goes
  EXPECT_FALSE(book.Contains("p0"));
  EXPECT_TRUE(book.Contains("q1"));
  EXPECT_EQ(book.Size(), 6u);
}

// A key a dial of this host's connected is used then: it outlasts keys registered after it was.
TEST(PeerLinkTest, AKeyIsUsedWhenADialConnectsIt) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false, [](PeerLinkConfig& c) {
    c.max_links = 2;
    c.max_concurrent_dials = 1;
    c.dial_book_room = 2; // six keys: 2 links + 2 x 1 dial + 2
  });
  ASSERT_TRUE(static_cast<bool>(fixture));
  const DialBook& book = fixture->mgr_a->Book();
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr, AddressProof::Unproven)));
  for (size_t i = 1; i < 5; ++i) { // proved, as bob's address is once a dial connects it: only use tells them apart
    BookKey(*fixture, "k" + std::to_string(i), i, AddressProof::Proved);
  }
  std::optional<LinkRoe> associated;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { associated = std::move(r); });
  fixture->PumpUntil([&] { return associated.has_value(); });
  ASSERT_TRUE(associated.has_value() && associated->isOk());
  ASSERT_GT(fixture->mgr_a->RequestDropLink("bob"), 0u);
  fixture->PumpUntil([&] { return !fixture->mgr_a->IsConnected("bob"); });
  ASSERT_FALSE(fixture->mgr_a->IsConnected("bob"));
  BookKey(*fixture, "k5", 5, AddressProof::Proved);
  BookKey(*fixture, "k6", 6, AddressProof::Proved);
  EXPECT_TRUE(book.Contains("bob")) << "connected after k1 was registered";
  EXPECT_FALSE(book.Contains("k1"));
}

// The book keeps a key with a Connected link, a dial in flight or its name being asked for; when it must keep every
// key, a new one is refused and the book stays as it was.
TEST(PeerLinkTest, AFullDialBookKeepsTheKeysInUseAndRefusesANewOneWhenItMustKeepThemAll) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false, [](PeerLinkConfig& c) {
    c.max_links = 2;
    c.max_concurrent_dials = 2;
    c.dial_book_room = 1;
  });
  ASSERT_TRUE(static_cast<bool>(fixture));
  const DialBook& book = fixture->mgr_a->Book();
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr, AddressProof::Unproven)));
  std::optional<LinkRoe> associated;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { associated = std::move(r); });
  fixture->PumpUntil([&] { return associated.has_value(); });
  ASSERT_TRUE(associated.has_value() && associated->isOk());
  ASSERT_TRUE(static_cast<bool>(
      fixture->mgr_a->RegisterEndpoint("name", "/dns4/n.test/udp/2000/adp/2/p2p/QmN", AddressProof::Unproven)));
  fixture->mgr_a->EnsureAssociation("name", [](LinkRoe) {});
  ASSERT_EQ(resolver.requests.size(), 1u);
  BookKey(*fixture, "dial", 1, AddressProof::Unproven);
  fixture->mgr_a->EnsureAssociation("dial", [](LinkRoe) {});
  fixture->PumpBoth(); // the clock stands still: the dial stays in flight
  // The caps lowered past what the keys in use hold (0 links + 2 x 1 dial + 1: three keys), so that every key is in
  // use at a full book, as in a short window before the next Tick.
  PeerLinkConfig& config = fixture->mgr_a->Book().Config();
  config.max_links = 0;
  config.max_concurrent_dials = 1;
  ASSERT_EQ(fixture->mgr_a->Book().KeyCap(), 3u);

  const auto refused = fixture->mgr_a->RegisterEndpoint("new", BookedAddress(2), AddressProof::Unproven);
  ASSERT_FALSE(static_cast<bool>(refused));
  EXPECT_EQ(refused.error().message, "amp link: dial book full");
  EXPECT_EQ(fixture->mgr_a->CapStats().dial_keys_refused, 1u);
  EXPECT_EQ(fixture->mgr_a->CapStats().dial_keys_let_go, 0u);
  for (const char* kept : {"bob", "name", "dial"}) {
    EXPECT_TRUE(book.Contains(kept)) << kept;
  }
  EXPECT_FALSE(book.Contains("new"));
  fixture->mgr_a->AbortInflightDial("name"); // no waiters now; the name is still asked for
  EXPECT_FALSE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("new", BookedAddress(2), AddressProof::Unproven)))
      << "a key whose name is being asked for stays";
  EXPECT_TRUE(book.Contains("name"));
  EXPECT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr))) << "a booked key needs no room";

  ASSERT_GT(fixture->mgr_a->RequestDropLink("bob"), 0u);
  fixture->PumpUntil([&] { return !fixture->mgr_a->IsConnected("bob"); });
  ASSERT_FALSE(fixture->mgr_a->IsConnected("bob"));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("new", BookedAddress(2), AddressProof::Unproven)));
  EXPECT_FALSE(book.Contains("bob")) << "its link gone, the key in use least recently went";
  EXPECT_TRUE(book.Contains("name"));
  EXPECT_TRUE(book.Contains("dial"));
}

// A link under a key that is not Connected, with no dial in flight under the key (a dual dial's loser waiting for the
// next Tick), does not keep it: a full book lets the key go.
TEST(PeerLinkTest, AFullDialBookLetsAKeyGoWhoseLinkIsNotConnected) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false, [](PeerLinkConfig& c) {
    c.max_links = 2;
    c.max_concurrent_dials = 1;
    c.dial_book_room = 1; // five keys
  });
  ASSERT_TRUE(static_cast<bool>(fixture));
  const DialBook& book = fixture->mgr_a->Book();
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  std::optional<LinkRoe> associated;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { associated = std::move(r); });
  fixture->PumpUntil([&] { return associated.has_value(); });
  ASSERT_TRUE(associated.has_value() && associated->isOk());
  for (size_t i = 1; i < 5; ++i) { // used after bob's dial connected: the book is full
    BookKey(*fixture, "k" + std::to_string(i), i, AddressProof::Proved);
  }
  ASSERT_EQ(book.Size(), fixture->mgr_a->Book().KeyCap());
  PeerLink* link = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(link, nullptr);
  link->DemoteForScheduledDrop(); // as a dual dial's loss leaves it until the next Tick
  ASSERT_NE(link->Phase(), PeerLinkPhase::Connected);
  ASSERT_EQ(fixture->mgr_a->FindLink("bob"), link) << "still under its key";

  BookKey(*fixture, "new", 5, AddressProof::Proved);
  EXPECT_FALSE(book.Contains("bob")) << "a link not Connected keeps no key";
  EXPECT_TRUE(book.Contains("k1"));
  EXPECT_TRUE(book.Contains("new"));
}

// A key that leaves takes its backoff and last error with it: registered again, it dials at once.
TEST(PeerLinkTest, AKeyThatLeavesTheBookTakesItsBackoffAndLastErrorWithIt) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", "/dns4/gone.test/udp/2000/adp/2/p2p/QmBob")));
  std::optional<LinkRoe> failed;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { failed = std::move(r); });
  resolver.answer(Error("amp addr: cannot resolve the host name"));
  fixture->PumpUntil([&] { return failed.has_value(); });
  ASSERT_TRUE(failed.has_value() && !failed->isOk());
  ASSERT_EQ(fixture->mgr_a->GetLinkSnapshot("bob").phase, PeerLinkPhase::Backoff);
  ASSERT_FALSE(fixture->mgr_a->GetLinkSnapshot("bob").detail.empty());

  fixture->mgr_a->UnregisterEndpoint("bob");
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", "/dns4/gone.test/udp/2000/adp/2/p2p/QmBob")));
  const auto snap = fixture->mgr_a->GetLinkSnapshot("bob");
  EXPECT_EQ(snap.phase, PeerLinkPhase::Idle) << "no backoff came back";
  EXPECT_TRUE(snap.detail.empty()) << "no last error came back: " << snap.detail;

  // Its name's address goes too: registered again, the name is asked for again.
  std::optional<LinkRoe> connected;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { connected = std::move(r); });
  resolver.answer(fixture->addr_b);
  fixture->PumpUntil([&] { return connected.has_value(); });
  ASSERT_TRUE(connected.has_value() && connected->isOk());
  ASSERT_GT(fixture->mgr_a->RequestDropLink("bob"), 0u);
  fixture->PumpUntil([&] { return !fixture->mgr_a->IsConnected("bob"); });
  fixture->mgr_a->UnregisterEndpoint("bob");
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", "/dns4/gone.test/udp/2000/adp/2/p2p/QmBob")));
  fixture->mgr_a->EnsureAssociation("bob", [](LinkRoe) {});
  EXPECT_EQ(resolver.requests.size(), 1u) << "asked for again";
}

// RemoveEndpoint of a key's only address is as UnregisterEndpoint: its last error goes, and a dial waiting on its
// name's address is answered "not registered".
TEST(PeerLinkTest, RemovingAKeysOnlyAddressTakesItsLastErrorAndEndsItsDial) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  const std::string gone = "/dns4/gone.test/udp/2000/adp/2/p2p/QmBob";
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->AppendEndpoint("QmBob", gone)));
  std::optional<LinkRoe> failed;
  fixture->mgr_a->EnsureAssociation("QmBob", [&](LinkRoe r) { failed = std::move(r); });
  resolver.answer(Error("amp addr: cannot resolve the host name"));
  fixture->PumpUntil([&] { return failed.has_value(); });
  ASSERT_TRUE(failed.has_value() && !failed->isOk());
  ASSERT_FALSE(fixture->mgr_a->GetLinkSnapshot("QmBob").detail.empty());
  EXPECT_TRUE(fixture->mgr_a->RemoveEndpoint("QmBob", gone));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->AppendEndpoint("QmBob", gone)));
  EXPECT_TRUE(fixture->mgr_a->GetLinkSnapshot("QmBob").detail.empty()) << "no last error came back";

  std::optional<LinkRoe> waiting;
  fixture->mgr_a->EnsureAssociation("QmBob", [&](LinkRoe r) { waiting = std::move(r); });
  ASSERT_EQ(resolver.requests.size(), 1u);
  EXPECT_TRUE(fixture->mgr_a->RemoveEndpoint("QmBob", gone));
  fixture->PumpUntil([&] { return waiting.has_value(); }, 50);
  ASSERT_TRUE(waiting.has_value()) << "the dial's waiter was not answered at the remove";
  ASSERT_FALSE(waiting->isOk());
  EXPECT_EQ(waiting->error().GetCode(), LinkErr::EndpointNotRegistered) << waiting->error().message;
}

// A dial to a resolved name that fails drops the address: the host may have moved, so the next
// dial asks the resolver again rather than reusing it until the TTL ends.
TEST(PeerLinkTest, AFailedDialResolvesTheHostnameAgain) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture =
      PeerLinkFixture::Create(false, [](PeerLinkConfig& c) { c.dial_failure_backoff = std::chrono::milliseconds(0); });
  ASSERT_TRUE(static_cast<bool>(fixture));
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", "/dns4/bob.test/udp/2000/adp/2/p2p/QmBob")));
  std::optional<LinkRoe> first;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { first = std::move(r); });
  resolver.answer(adp::IpEndpoint::V4(10, 0, 0, 9, 2000)); // where bob was: nobody answers
  for (int i = 0; i < 200 && !first.has_value(); ++i) {
    fixture->clock->Advance(100);
    fixture->PumpBoth();
  }
  ASSERT_TRUE(first.has_value());
  EXPECT_FALSE(first->isOk());

  std::optional<LinkRoe> second;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { second = std::move(r); });
  ASSERT_EQ(resolver.requests.size(), 1u) << "resolved again after the failed dial";
  resolver.answer(fixture->addr_b); // bob moved
  fixture->PumpUntil([&] { return second.has_value(); });
  ASSERT_TRUE(second.has_value());
  EXPECT_TRUE(second->isOk()) << second->error().message;
}

// A key's dial backoff starts small and doubles with each failure in a row, up to the cap,
// jittered so a herd refused together does not come back together; a success starts it over.
TEST(DialBookTest, TheBackoffGrowsWithFailuresInARowAndJitters) {
  PeerLinkConfig config;
  config.dial_failure_backoff_initial = std::chrono::milliseconds(1000);
  config.dial_failure_backoff = std::chrono::milliseconds(8000);
  DialBook book(config);
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("k", "/ip4/10.0.0.1/udp/2000/adp/2/p2p/QmK")));
  auto remaining = [&]() {
    return book.BackoffRemaining("k", std::chrono::steady_clock::now()).value_or(std::chrono::milliseconds(0)).count();
  };
  const std::pair<int64_t, int64_t> expected[] = {{1000, 1}, {2000, 2}, {4000, 3}, {8000, 4}, {8000, 5}};
  for (const auto& [base, failures] : expected) {
    book.ArmBackoff("k");
    const int64_t left = remaining();
    EXPECT_GE(left, base * 8 / 10 - 50) << failures << " failure(s)";
    EXPECT_LE(left, base * 12 / 10) << failures << " failure(s)";
  }
  book.ClearBackoff("k");
  book.ArmBackoff("k");
  EXPECT_LE(remaining(), 1200) << "starts small again";

  std::set<int64_t> spread;
  for (int i = 0; i < 20; ++i) {
    DialBook fresh(config);
    ASSERT_TRUE(static_cast<bool>(fresh.RegisterEndpoint("k", "/ip4/10.0.0.1/udp/2000/adp/2/p2p/QmK")));
    fresh.ArmBackoff("k");
    spread.insert(fresh.BackoffRemaining("k", std::chrono::steady_clock::now()).value().count() / 10);
  }
  EXPECT_GT(spread.size(), 3u) << "jittered";
}

// The book's generation rises with each change a published view shows, and only then.
TEST(DialBookTest, TheGenerationRisesWithEachChangeAViewShows) {
  DialBook book(PeerLinkConfig{});
  const std::string ma1 = "/ip4/10.0.0.1/udp/2000/adp/2/p2p/QmBob";
  const std::string ma2 = "/ip4/10.0.0.2/udp/2000/adp/2/p2p/QmBob";
  uint64_t seen = book.Generation();
  const auto rose = [&]() {
    const bool up = book.Generation() > seen;
    seen = book.Generation();
    return up;
  };
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("k", ma1)));
  EXPECT_TRUE(rose()) << "a key booked";
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("k", ma1)));
  EXPECT_FALSE(rose()) << "the same address again";
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoints("k", {ma1})));
  EXPECT_FALSE(rose()) << "the same list again";
  book.ArmBackoff("k", LinkWork::Yielding);
  EXPECT_FALSE(rose()) << "a yielding backoff: the view shows the host's own only";
  book.ClearBackoff("k");
  EXPECT_FALSE(rose()) << "no own backoff went";
  book.ArmBackoff("k");
  EXPECT_TRUE(rose()) << "an own backoff armed";
  book.ClearBackoff("k");
  EXPECT_TRUE(rose()) << "an own backoff ended";
  book.ArmBackoff("k");
  (void)rose();
  book.EraseExpiredBackoff("k", std::chrono::steady_clock::now() + std::chrono::hours(1));
  EXPECT_TRUE(rose()) << "an own backoff ran out";
  book.ArmBackoff("k");
  (void)rose();
  book.ClearAllBackoff();
  EXPECT_TRUE(rose()) << "every backoff ended";
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoints("k", {ma1, ma2})));
  EXPECT_FALSE(rose()) << "a candidate added behind the active address";
  EXPECT_TRUE(book.AdvanceDialCandidate("k", {ma1}));
  EXPECT_TRUE(rose()) << "the active address moved";
  book.ResetDialIndex("k");
  EXPECT_TRUE(rose()) << "back to the first";
  book.ResetDialIndex("k");
  EXPECT_FALSE(rose()) << "already there";
  book.PromoteDialWinner("k", ma2);
  EXPECT_TRUE(rose()) << "the winner leads";
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("k", ma1)));
  EXPECT_TRUE(rose()) << "a new active address";
  const std::string ma3 = "/ip4/10.0.0.3/udp/2000/adp/2/p2p/QmBob";
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint("k", ma3)));
  EXPECT_FALSE(rose()) << "an address appended behind";
  ASSERT_TRUE(book.RemoveEndpoint("k", ma3));
  EXPECT_FALSE(rose()) << "an appended address taken back, not dialled next";
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint("k", ma3)));
  ASSERT_TRUE(book.AdvanceDialCandidate("k", {ma1}));
  ASSERT_TRUE(book.AdvanceDialCandidate("k", {ma1, ma2}));
  ASSERT_EQ(book.Find("k")->multiaddr, ma3);
  (void)rose();
  ASSERT_TRUE(book.RemoveEndpoint("k", ma3));
  EXPECT_TRUE(rose()) << "the address dialled next taken back: the first is again";
  book.UnregisterEndpoint("k");
  EXPECT_TRUE(rose()) << "the key gone";
  book.UnregisterEndpoint("k");
  EXPECT_FALSE(rose()) << "nothing to forget";
  book.ArmBackoff("k");
  EXPECT_FALSE(rose()) << "a key not booked: no backoff to show";
  EXPECT_FALSE(book.BackoffUntil("k", std::chrono::steady_clock::now()).has_value()) << "nor one kept";
}

// A node whose link table is full (nothing idle to evict) refuses at once, and the dialer
// takes the refusal like a TCP reset — not at its 8 s dial timeout.
TEST(PeerLinkTest, AFullTableRefusesADialerAtOnce) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false, {}, [](PeerLinkConfig& c) { c.max_links = 0; });
  ASSERT_TRUE(static_cast<bool>(fixture));
  ASSERT_TRUE(
      static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *FormatAdpMultiaddr(fixture->addr_b, "QmBob"))));
  std::optional<LinkRoe> result;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { result = std::move(r); });
  const int64_t took = fixture->PumpTimed([&] { return result.has_value(); }, 9000);
  ASSERT_TRUE(result.has_value());
  ASSERT_FALSE(result->isOk());
  EXPECT_NE(result->error().message.find("refused"), std::string::npos) << result->error().message;
  EXPECT_LT(took, 1000) << "refused at once, not at the dial timeout";
}

/** Bob as a node of wire v3: every datagram it receives is answered with version negotiation, none reaches its endpoint. */
class OtherWireVersionIo final : public adp::DatagramIo {
public:
  explicit OtherWireVersionIo(std::shared_ptr<adp::DatagramIo> inner) : inner_(std::move(inner)) {}
  Roe<void> SendTo(const adp::IpEndpoint& peer, std::span<const uint8_t> datagram) override {
    return inner_->SendTo(peer, datagram);
  }
  Roe<std::optional<std::pair<adp::IpEndpoint, std::vector<uint8_t>>>> RecvFrom() override {
    while (true) {
      auto got = inner_->RecvFrom();
      if (!got || !got->has_value()) {
        return got;
      }
      static constexpr uint8_t kV3[] = {3};
      (void)inner_->SendTo((*got)->first, adp::WireCodec::EncodeVersionNegotiation((*got)->second, kV3));
    }
  }
  adp::IpEndpoint LocalEndpoint() const override { return inner_->LocalEndpoint(); }

private:
  std::shared_ptr<adp::DatagramIo> inner_;
};

// A dialer whose peer speaks another wire version stops at its version negotiation reply, not at the dial
// timeout, and the attempt is a version mismatch (what the product's node ranking reads).
TEST(PeerLinkTest, ADialToAnotherWireVersionFailsAtOnceAsAVersionMismatch) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false, {}, {}, [](std::shared_ptr<adp::DatagramIo> io) {
    return std::make_shared<OtherWireVersionIo>(std::move(io));
  });
  ASSERT_TRUE(static_cast<bool>(fixture));
  std::vector<LinkEvent> events;
  fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& e) { events.push_back(e); });
  ASSERT_TRUE(
      static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *FormatAdpMultiaddr(fixture->addr_b, "QmBob"))));
  std::optional<LinkRoe> result;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { result = std::move(r); });
  const int64_t took = fixture->PumpTimed([&] { return result.has_value(); }, 9000);
  ASSERT_TRUE(result.has_value());
  ASSERT_FALSE(result->isOk());
  EXPECT_EQ(result->error().GetCode(), LinkErr::VersionMismatch) << result->error().message;
  EXPECT_NE(result->error().message.find("wire v3"), std::string::npos) << result->error().message;
  EXPECT_LT(took, 1000) << "at once, not at the dial timeout";
  fixture->PumpTimed([] { return false; }, 50);
  const bool reported = std::any_of(events.begin(), events.end(),
                                    [](const LinkEvent& e) { return e.reason == LinkDropReason::VersionMismatch; });
  EXPECT_TRUE(reported) << "the link event names the mismatch";
}

// A hello lost (or dropped by a full backlog) is resent on a doubling interval, like a SYN.
TEST(PeerLinkTest, TheDialerResendsItsHelloOnADoublingInterval) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(/*lossy=*/true);
  ASSERT_TRUE(static_cast<bool>(fixture));
  ASSERT_TRUE(
      static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *FormatAdpMultiaddr(fixture->addr_b, "QmBob"))));
  fixture->lossy_a->DropNext(8); // the dial's first sends: the old cap (two resends, 50 ms apart) gave up
  std::optional<LinkRoe> result;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { result = std::move(r); });
  const int64_t took = fixture->PumpTimed([&] { return result.has_value(); }, 8000);
  ASSERT_TRUE(result.has_value());
  EXPECT_TRUE(result->isOk()) << result->error().message;
  EXPECT_GE(took, 50 + 100 + 200 + 400) << "the resends wait longer each time";
}

// A full handshake backlog drops the hello silently — no refusal; the dialer keeps resending.
TEST(PeerLinkTest, AFullBacklogDropsTheHelloSilently) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false, {}, [](PeerLinkConfig& c) { c.max_pending_inbound = 0; });
  ASSERT_TRUE(static_cast<bool>(fixture));
  ASSERT_TRUE(
      static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *FormatAdpMultiaddr(fixture->addr_b, "QmBob"))));
  std::optional<LinkRoe> result;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { result = std::move(r); });
  fixture->PumpTimed([&] { return result.has_value(); }, 2000);
  EXPECT_FALSE(result.has_value()) << "not refused: " << (result ? result->error().message : "");
  fixture->PumpTimed([&] { return result.has_value(); }, 9000);
  ASSERT_TRUE(result.has_value());
  EXPECT_NE(result->error().message.find("dial timeout"), std::string::npos) << result->error().message;
}

// Another client on the fixture's network, with its own identity and address, that dials bob.
struct OtherClient {
  std::shared_ptr<adp::MemoryDatagramIo> io;
  std::unique_ptr<adp::Endpoint> ep;
  std::unique_ptr<PeerLinkManager> mgr;
  std::unique_ptr<EndpointPump> pump;

  static std::unique_ptr<OtherClient> Make(PeerLinkFixture& fixture, const uint8_t host, const std::string& name) {
    auto keys = crypto::MlDsa::GenerateKeyPair();
    if (!keys) {
      return nullptr;
    }
    MshIdentity identity;
    identity.ml_dsa_secret_key = std::move(keys->secret_key);
    identity.ml_dsa_public_key = std::move(keys->public_key);
    auto client = std::make_unique<OtherClient>();
    client->io = std::make_shared<adp::MemoryDatagramIo>(fixture.hub, adp::IpEndpoint::V4(10, 0, 0, host, 3000));
    client->ep = std::make_unique<adp::Endpoint>(client->io, fixture.clock);
    PeerLinkConfig config;
    config.peer_id_from_identity = [bob_pub = fixture.bob.ml_dsa_public_key](const ByteVector& pk) -> std::string {
      return pk == bob_pub ? "QmBob" : IdentityPublicKeyFingerprint(pk);
    };
    client->mgr = std::make_unique<PeerLinkManager>(*client->ep, identity, name, config);
    client->pump = std::make_unique<EndpointPump>(*client->ep, *client->mgr);
    return client;
  }
};

// A full table makes room by closing its longest-idle inbound link (its peer is told).
TEST(PeerLinkTest, AFullTableEvictsItsLongestIdleInboundLink) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false, {}, [](PeerLinkConfig& c) { c.max_links = 1; });
  ASSERT_TRUE(static_cast<bool>(fixture));
  const std::string bob = *FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  auto carol = OtherClient::Make(*fixture, 3, "QmCarol");
  ASSERT_TRUE(carol);
  PeerLinkManager& mgr_c = *carol->mgr;
  auto pumpAll = [&](const std::function<bool()>& done, int64_t budget_ms) {
    for (int64_t t = 0; t < budget_ms && !done(); t += 10) {
      fixture->PumpBoth();
      carol->pump->Pump();
      carol->pump->Tick();
      fixture->clock->Advance(10);
    }
  };

  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", bob)));
  std::optional<LinkRoe> alice;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { alice = std::move(r); });
  pumpAll([&] { return alice.has_value(); }, 2000);
  ASSERT_TRUE(alice.has_value() && alice->isOk());
  pumpAll([] { return false; }, PeerLinkManager::kMinIdleForEvictionMs + 200); // alice falls idle

  std::vector<LinkDropReason> dropped;
  fixture->mgr_b->AddLinkEventListener([&](const LinkEvent& e) {
    if (e.kind == LinkEvent::Kind::Dropped) {
      dropped.push_back(e.reason);
    }
  });
  ASSERT_TRUE(static_cast<bool>(mgr_c.RegisterEndpoint("bob", bob)));
  std::optional<LinkRoe> carolDial;
  mgr_c.EnsureAssociation("bob", [&](LinkRoe r) { carolDial = std::move(r); });
  pumpAll([&] { return carolDial.has_value(); }, 3000);
  ASSERT_TRUE(carolDial.has_value());
  EXPECT_TRUE(carolDial->isOk()) << carolDial->error().message;
  pumpAll([&] { return !fixture->mgr_a->IsConnected("bob"); }, 2000);
  EXPECT_FALSE(fixture->mgr_a->IsConnected("bob")) << "alice's idle link was closed to make room, and she was told";
  EXPECT_EQ(fixture->mgr_b->CountLinks(), 1u);
  EXPECT_EQ(dropped, std::vector<LinkDropReason>{LinkDropReason::IdleEvicted}) << "the drop says why";
}

// A link this side let go of a moment ago is not idle, however long it was quiet under the hold before: the answer
// sent as the hold ends may still be on its way out. A newcomer at a full table in that second is refused, the answer
// arrives, and the link is taken only once it has been quiet kMinIdleForEvictionMs since the let-go.
TEST(PeerLinkTest, AnAnswerSentAsTheHoldEndsArrivesWhenANewcomerDialsAFullTable) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(/*lossy=*/true, {}, [](PeerLinkConfig& c) { c.max_links = 1; });
  ASSERT_TRUE(static_cast<bool>(fixture));
  const std::string bob = *FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  auto carol = OtherClient::Make(*fixture, 3, "QmCarol");
  auto dave = OtherClient::Make(*fixture, 4, "QmDave");
  ASSERT_TRUE(carol && dave);
  auto pumpAll = [&](const std::function<bool()>& done, int64_t budget_ms) {
    for (int64_t t = 0; t < budget_ms && !done(); t += 10) {
      fixture->PumpBoth();
      for (OtherClient* c : {carol.get(), dave.get()}) {
        c->pump->Pump();
        c->pump->Tick();
      }
      fixture->clock->Advance(10);
    }
  };
  const auto dial_bob = [&](OtherClient& client) {
    EXPECT_TRUE(static_cast<bool>(client.mgr->RegisterEndpoint("bob", bob)));
    std::optional<LinkRoe> result;
    client.mgr->EnsureAssociation("bob", [&](LinkRoe r) { result = std::move(r); });
    pumpAll([&] { return result.has_value(); }, 3000);
    return result.has_value() && result->isOk();
  };
  std::optional<uint32_t> asked; // bob's side of alice's ask
  fixture->mgr_b->SetProtocolHandler("/test/ask/1.0.0",
                                     [&](LinkHandle, const std::string&, uint32_t ch) { asked = ch; });

  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", bob)));
  std::optional<ChannelRoe> opened;
  fixture->mgr_a->OpenChannel("bob", "/test/ask/1.0.0", ControlJsonChannelPolicy(std::chrono::seconds(60)),
                              [&](ChannelRoe ch) { opened = ch; });
  pumpAll([&] { return opened.has_value() && asked.has_value(); }, 3000);
  ASSERT_TRUE(opened && *opened && asked);
  std::vector<uint8_t> answer;
  fixture->mgr_a->FindLink("bob")->Mux()->SetDataHandler(opened->value(),
                                                         [&](uint32_t, std::vector<uint8_t> data) { answer = data; });
  fixture->mgr_b->MarkWarm(
      "QmAlice"); // bob holds alice's link while it works: its warm cadence is long, so it is quiet
  pumpAll([] { return false; }, 3 * PeerLinkManager::kMinIdleForEvictionMs);
  PeerLink* held = fixture->mgr_b->FindLink("QmAlice");
  ASSERT_NE(held, nullptr);
  ASSERT_GT(fixture->clock->NowMs() - held->ConnectionOrNull()->LastAuthRxMs(), PeerLinkManager::kMinIdleForEvictionMs)
      << "quiet under the hold";

  // The answer goes as the hold ends, and its first send is lost: it is still queued when the newcomer dials in.
  fixture->lossy_b->SetDropRate(1.0);
  const std::vector<uint8_t> sent = {'a', 'n', 's'};
  ASSERT_TRUE(static_cast<bool>(held->Mux()->SendData(*asked, sent)));
  ASSERT_TRUE(static_cast<bool>(held->Mux()->CloseChannel(*asked)));
  fixture->mgr_b->ClearWarm("QmAlice");
  pumpAll([] { return false; }, 20);
  fixture->lossy_b->SetDropRate(0.0);
  ASSERT_TRUE(answer.empty());
  EXPECT_FALSE(dial_bob(*carol)) << "a link let go a moment ago is not idle";
  pumpAll([&] { return !answer.empty(); }, 2000);
  EXPECT_EQ(answer, sent) << "the answer arrives";
  EXPECT_TRUE(fixture->mgr_a->IsConnected("bob"));

  pumpAll([] { return false; }, PeerLinkManager::kMinIdleForEvictionMs + 200);
  EXPECT_TRUE(dial_bob(*dave)) << "quiet since then, it is idle now and makes room";
  pumpAll([&] { return !fixture->mgr_a->IsConnected("bob"); }, 2000);
  EXPECT_FALSE(fixture->mgr_a->IsConnected("bob"));
}

TEST(PeerLinkTest, OpenChannelDataRoundTrip) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));

  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  // Bob serves the protocol (links refuse opens nobody handles).
  std::vector<uint8_t> received;
  fixture->mgr_b->SetProtocolHandler("/test/chat/1.0.0", [&](LinkHandle, const std::string&, uint32_t ch) {
    auto* inbound = fixture->mgr_b->FindConnectedInboundLink();
    ASSERT_NE(inbound, nullptr);
    inbound->Mux()->SetDataHandler(ch, [&](uint32_t, std::vector<uint8_t> payload) { received = std::move(payload); });
  });

  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  fixture->PumpUntil([&] { return associated && fixture->mgr_b->FindConnectedInboundLink() != nullptr; });
  ASSERT_TRUE(associated);

  uint32_t channel_id = 0;
  bool channel_done = false;
  std::optional<uint32_t> channel_id_result;
  std::string channel_error;
  fixture->mgr_a->OpenChannel("bob", "/test/chat/1.0.0", ControlJsonChannelPolicy(), [&](ChannelRoe ch) {
    if (ch.isOk()) {
      channel_id_result = ch.value();
    } else {
      channel_error = ch.error().message;
    }
    channel_done = true;
  });
  fixture->PumpUntil([&] { return channel_done; });
  ASSERT_TRUE(channel_id_result.has_value()) << channel_error;
  channel_id = *channel_id_result;

  fixture->PumpUntil([&] {
    auto* outbound = fixture->mgr_a->FindLink("bob");
    return outbound && outbound->Mux() && outbound->Mux()->State(channel_id) == ChannelState::Open;
  });

  auto* outbound = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(outbound, nullptr);
  const std::vector<uint8_t> msg = {'h', 'i'};
  ASSERT_TRUE(static_cast<bool>(outbound->Mux()->SendData(channel_id, msg)));
  fixture->PumpBoth();
  EXPECT_EQ(received, msg);
}

// A peer that does not serve a protocol refuses the open: the opener's WhenChannelOpen fails at
// once instead of seeing an "open" channel whose requests vanish until its own timeout.
TEST(PeerLinkTest, UnservedProtocolOpenIsRefusedPromptly) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  fixture->mgr_b->SetRefuseUnhandledOpens(true);
  bool served_called = false;
  fixture->mgr_b->SetProtocolHandler("/served/1",
                                     [&](LinkHandle, const std::string&, uint32_t) { served_called = true; });
  std::vector<ChannelOpenEvent> opens_a;
  std::vector<ChannelOpenEvent> opens_b;
  fixture->mgr_a->AddChannelOpenListener([&](const ChannelOpenEvent& event) { opens_a.push_back(event); });
  fixture->mgr_b->AddChannelOpenListener([&](const ChannelOpenEvent& event) { opens_b.push_back(event); });

  const auto open_and_wait = [&](const std::string& protocol) -> std::optional<bool> {
    std::optional<uint32_t> id;
    bool done = false;
    fixture->mgr_a->OpenChannel("bob", protocol, ControlJsonChannelPolicy(), [&](ChannelRoe ch) {
      if (ch.isOk()) {
        id = ch.value();
      }
      done = true;
    });
    fixture->PumpUntil([&] { return done; });
    if (!id) {
      return std::nullopt;
    }
    std::optional<bool> opened;
    fixture->mgr_a->WhenChannelOpenIn("bob", *id, std::chrono::seconds(30), [&](bool ok) { opened = ok; });
    // Far fewer rounds than the 30 s deadline: only a refusal (or an open) settles this.
    fixture->PumpUntil([&] { return opened.has_value(); }, 200);
    return opened;
  };

  const auto unserved = open_and_wait("/not-served/1");
  ASSERT_TRUE(unserved.has_value()) << "waited for the deadline instead of failing on the refusal";
  EXPECT_FALSE(*unserved);
  const auto served = open_and_wait("/served/1");
  ASSERT_TRUE(served.has_value());
  EXPECT_TRUE(*served);
  EXPECT_TRUE(served_called);
  EXPECT_NE(fixture->mgr_a->FindLink("bob"), nullptr) << "a refused channel does not cost the link";

  // v9.12: the channel opens each side was told — every one A opened; on B only the one a handler took.
  fixture->PumpBoth();
  ASSERT_EQ(opens_a.size(), 2u);
  EXPECT_EQ(opens_a[0].protocol_id, "/not-served/1");
  EXPECT_EQ(opens_a[1].protocol_id, "/served/1");
  EXPECT_TRUE(opens_a[1].outbound);
  EXPECT_FALSE(opens_a[1].peer_id.empty());
  ASSERT_EQ(opens_b.size(), 1u) << "the refused open is not told";
  EXPECT_EQ(opens_b[0].protocol_id, "/served/1");
  EXPECT_FALSE(opens_b[0].outbound);
  EXPECT_FALSE(opens_b[0].peer_id.empty());
}

// A channel opened on one link is awaited on that link: it opens there, and the link's drop fails
// the wait at once (a call leg opened on the relay carrier while a dial holds the key).
TEST(PeerLinkTest, WhenChannelOpenOnLinkFollowsTheBoundLink) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  fixture->mgr_b->SetProtocolHandler("/served/1", [](LinkHandle, const std::string&, uint32_t) {});
  bool linked = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { linked = r.isOk(); });
  fixture->PumpUntil([&] { return linked; });
  ASSERT_TRUE(linked);
  PeerLink* link = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(link, nullptr);
  const LinkHandle handle = link->Handle();

  const auto open_on_link = [&]() -> std::optional<uint32_t> {
    std::optional<uint32_t> id;
    bool done = false;
    fixture->mgr_a->OpenChannelOnLink(*link, "/served/1", ControlJsonChannelPolicy(), [&](ChannelRoe ch) {
      if (ch.isOk()) {
        id = ch.value();
      }
      done = true;
    });
    fixture->PumpUntil([&] { return done; });
    return id;
  };
  const int64_t far = fixture->mgr_a->GetEndpoint().GetClock().NowMs() + 30000;

  const auto first = open_on_link();
  ASSERT_TRUE(first.has_value());
  std::optional<bool> opened;
  fixture->mgr_a->WhenChannelOpenOnLink(handle, *first, far, [&](bool ok) { opened = ok; });
  fixture->PumpUntil([&] { return opened.has_value(); }, 200);
  ASSERT_TRUE(opened.has_value());
  EXPECT_TRUE(*opened);

  // A handle whose link is gone (same id, a later generation: never live) — the drop case.
  const auto second = open_on_link();
  ASSERT_TRUE(second.has_value());
  const LinkHandle gone{handle.id, handle.generation + 1};
  std::optional<bool> dropped_wait;
  fixture->mgr_a->WhenChannelOpenOnLink(gone, *second, far, [&](bool ok) { dropped_wait = ok; });
  fixture->PumpUntil([&] { return dropped_wait.has_value(); }, 200);
  ASSERT_TRUE(dropped_wait.has_value()) << "waited for the deadline after the bound link dropped";
  EXPECT_FALSE(*dropped_wait);
}

// Dogfood SIGSEGV: far end resets the carrier while the nested handshake is in flight. The failure
// runs inside the nested link's carrier closed-callback → establish_cb_; the drop must be deferred to
// Tick, not free the PeerLink (and the running callbacks) synchronously.
TEST(PeerLinkTest, NestedCarrierResetDuringHandshakeDefersDrop) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));

  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));

  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  fixture->PumpUntil([&] { return associated && fixture->mgr_b->FindConnectedInboundLink() != nullptr; });
  ASSERT_TRUE(associated);

  std::optional<uint32_t> channel_id;
  fixture->mgr_a->OpenChannel("bob", "/pp-test/carrier/1.0.0", CircuitCarrierChannelPolicy(), [&](ChannelRoe ch) {
    if (ch.isOk()) {
      channel_id = ch.value();
    }
  });
  fixture->PumpUntil([&] {
    auto* outbound = fixture->mgr_a->FindLink("bob");
    return channel_id && outbound && outbound->Mux() && outbound->Mux()->State(*channel_id) == ChannelState::Open;
  });
  ASSERT_TRUE(channel_id.has_value());

  auto* outbound = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(outbound, nullptr);
  auto carrier = std::make_shared<ChannelSession>();
  pp::amp::ChannelSessionAccess::Bind(*carrier, *outbound->Mux(), *channel_id, CircuitCarrierChannelPolicy(),
                                      [](Roe<std::vector<uint8_t>>) { return true; });

  std::vector<LinkEvent> events;
  fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) { events.push_back(event); });

  // Bob never answers the nested handshake, so it stays Handshaking until the reset lands.
  std::optional<LinkRoe> nested;
  fixture->mgr_a->EstablishNestedOverCarrier("nested:bob", carrier, true, [&](LinkRoe result) { nested = result; });
  carrier.reset();
  auto* nested_link = fixture->mgr_a->FindLink("nested:bob");
  ASSERT_NE(nested_link, nullptr);
  EXPECT_EQ(nested_link->Phase(), PeerLinkPhase::Handshaking);

  auto* inbound = fixture->mgr_b->FindConnectedInboundLink();
  ASSERT_NE(inbound, nullptr);
  ASSERT_TRUE(static_cast<bool>(inbound->Mux()->ResetChannel(*channel_id)));
  fixture->pump_b->Pump();
  fixture->pump_a->Pump();

  ASSERT_TRUE(nested.has_value());
  EXPECT_FALSE(nested->isOk());
  // Still present until Tick drains the scheduled drop.
  EXPECT_NE(fixture->mgr_a->FindLink("nested:bob"), nullptr);

  fixture->pump_a->Tick();
  EXPECT_EQ(fixture->mgr_a->FindLink("nested:bob"), nullptr);
  EXPECT_TRUE(fixture->mgr_a->IsConnected("bob"));

  ASSERT_EQ(events.size(), 1u);
  EXPECT_EQ(events[0].kind, LinkEvent::Kind::Dropped);
  EXPECT_EQ(events[0].dial_key, "nested:bob");
  EXPECT_EQ(events[0].transport, TransportClass::Carrier);
  EXPECT_EQ(events[0].reason, LinkDropReason::CarrierClosed);
  EXPECT_FALSE(events[0].was_connected);
}

// Per-link figures: an ADP link reports its own association; a carrier-backed (nested) link reports
// the association of the link carrying it.
TEST(PeerLinkTest, LinkConnectionStatsFollowACarrierDownToItsAssociation) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));

  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  fixture->PumpUntil([&] { return associated && fixture->mgr_b->FindConnectedInboundLink() != nullptr; });
  ASSERT_TRUE(associated);

  auto* outbound = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(outbound, nullptr);
  const auto direct = fixture->mgr_a->LinkConnectionStats(outbound->Handle());
  ASSERT_TRUE(direct.has_value());
  EXPECT_GT(direct->reliable_sent, 0u) << "the handshake went out Reliable";

  std::optional<uint32_t> channel_id;
  fixture->mgr_a->OpenChannel("bob", "/pp-test/carrier/1.0.0", CircuitCarrierChannelPolicy(), [&](ChannelRoe ch) {
    if (ch.isOk()) {
      channel_id = ch.value();
    }
  });
  fixture->PumpUntil([&] {
    auto* link = fixture->mgr_a->FindLink("bob");
    return channel_id && link && link->Mux() && link->Mux()->State(*channel_id) == ChannelState::Open;
  });
  ASSERT_TRUE(channel_id.has_value());
  outbound = fixture->mgr_a->FindLink("bob");
  auto carrier = std::make_shared<ChannelSession>();
  pp::amp::ChannelSessionAccess::Bind(*carrier, *outbound->Mux(), *channel_id, CircuitCarrierChannelPolicy(),
                                      [](Roe<std::vector<uint8_t>>) { return true; });
  fixture->mgr_a->EstablishNestedOverCarrier("nested:bob", carrier, true, [](LinkRoe) {});
  auto* nested = fixture->mgr_a->FindLink("nested:bob");
  ASSERT_NE(nested, nullptr);
  ASSERT_TRUE(nested->IsCarrierBacked());

  const auto via_carrier = fixture->mgr_a->LinkConnectionStats(nested->Handle());
  const auto underneath = fixture->mgr_a->LinkConnectionStats(outbound->Handle());
  ASSERT_TRUE(via_carrier.has_value());
  ASSERT_TRUE(underneath.has_value());
  EXPECT_EQ(via_carrier->reliable_sent, underneath->reliable_sent);
  EXPECT_EQ(via_carrier->rtt_samples, underneath->rtt_samples);

  EXPECT_FALSE(fixture->mgr_a->LinkConnectionStats(LinkHandle{}).has_value());
}

// Regression: a nested handshake the peer never answers must time out like any other dial
// (previously excluded from the dial_timeout sweep entirely, so it stayed Handshaking forever).
TEST(PeerLinkTest, NestedHandshakeTimesOutWhenPeerNeverAnswers) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));

  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));

  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  fixture->PumpUntil([&] { return associated && fixture->mgr_b->FindConnectedInboundLink() != nullptr; });
  ASSERT_TRUE(associated);

  std::optional<uint32_t> channel_id;
  fixture->mgr_a->OpenChannel("bob", "/pp-test/carrier/1.0.0", CircuitCarrierChannelPolicy(), [&](ChannelRoe ch) {
    if (ch.isOk()) {
      channel_id = ch.value();
    }
  });
  fixture->PumpUntil([&] {
    auto* outbound = fixture->mgr_a->FindLink("bob");
    return channel_id && outbound && outbound->Mux() && outbound->Mux()->State(*channel_id) == ChannelState::Open;
  });
  ASSERT_TRUE(channel_id.has_value());

  auto* outbound = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(outbound, nullptr);
  auto carrier = std::make_shared<ChannelSession>();
  pp::amp::ChannelSessionAccess::Bind(*carrier, *outbound->Mux(), *channel_id, CircuitCarrierChannelPolicy(),
                                      [](Roe<std::vector<uint8_t>>) { return true; });

  // Bob never answers the nested handshake: it stays Handshaking indefinitely on its own.
  std::optional<LinkRoe> nested;
  fixture->mgr_a->EstablishNestedOverCarrier("nested:bob", carrier, true, [&](LinkRoe result) { nested = result; });
  carrier.reset();
  ASSERT_NE(fixture->mgr_a->FindLink("nested:bob"), nullptr);
  EXPECT_FALSE(nested.has_value());

  fixture->clock->Advance(8'100); // past PeerLinkConfig's default dial_timeout (8s)
  fixture->pump_a->Tick();

  ASSERT_TRUE(nested.has_value());
  EXPECT_FALSE(nested->isOk());
  // FinishNestedCarrier's DropLink is deferred to the next Tick (see
  // NestedCarrierResetDuringHandshakeDefersDrop for why).
  fixture->pump_a->Tick();
  EXPECT_EQ(fixture->mgr_a->FindLink("nested:bob"), nullptr);
}

// A nested handshake under a peer's id, whose record still has untried addresses, keeps the full
// dial budget. It used to get the short per-candidate one (800 ms), which ran out before the first answer on two
// long legs through a relay (a US <-> China call): every relayed call between the two phones failed.
TEST(PeerLinkTest, NestedHandshakeKeepsTheFullDialBudgetWhenThePeerHasUntriedAddresses) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  fixture->PumpUntil([&] { return associated && fixture->mgr_b->FindConnectedInboundLink() != nullptr; });
  ASSERT_TRUE(associated);
  std::optional<uint32_t> channel_id;
  fixture->mgr_a->OpenChannel("bob", "/pp-test/carrier/1.0.0", CircuitCarrierChannelPolicy(), [&](ChannelRoe ch) {
    if (ch.isOk()) {
      channel_id = ch.value();
    }
  });
  fixture->PumpUntil([&] {
    auto* outbound = fixture->mgr_a->FindLink("bob");
    return channel_id && outbound && outbound->Mux() && outbound->Mux()->State(*channel_id) == ChannelState::Open;
  });
  ASSERT_TRUE(channel_id.has_value());
  auto* outbound = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(outbound, nullptr);
  auto carrier = std::make_shared<ChannelSession>();
  pp::amp::ChannelSessionAccess::Bind(*carrier, *outbound->Mux(), *channel_id, CircuitCarrierChannelPolicy(),
                                      [](Roe<std::vector<uint8_t>>) { return true; });

  // The peer's id has two direct addresses on record, neither tried: the short budget would apply to an ADP dial.
  const std::string key = "QmTarget";
  auto dead1 = FormatAdpMultiaddr(adp::IpEndpoint::V4(10, 9, 9, 1, 901), key);
  auto dead2 = FormatAdpMultiaddr(adp::IpEndpoint::V4(10, 9, 9, 2, 902), key);
  ASSERT_TRUE(dead1 && dead2);
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints(key, {*dead1, *dead2})));

  // The nested handshake gets no answer yet (bob does not accept nested carriers): only the budget can end it.
  std::optional<LinkRoe> nested;
  fixture->mgr_a->EstablishNestedOverCarrier(key, carrier, true, [&](LinkRoe result) { nested = result; });
  auto* link = fixture->mgr_a->FindLink(key);
  ASSERT_NE(link, nullptr);
  ASSERT_TRUE(link->IsCarrierBacked());
  fixture->clock->Advance(fixture->mgr_a->Book().Config().dial_attempt_timeout.count() + 200);
  fixture->pump_a->Tick();
  EXPECT_FALSE(nested.has_value()) << "past the per-candidate budget: a nested handshake is not a candidate";

  fixture->clock->Advance(8'100); // past the full dial_timeout (8 s)
  fixture->pump_a->Tick();
  ASSERT_TRUE(nested.has_value());
  EXPECT_FALSE(nested->isOk());
  fixture->pump_a->Tick();
}

// A drop scheduled for a failed link must not hit the link that took
// its dial key before Tick — and the failed one, no longer holding a key, must still be dropped.
TEST(PeerLinkTest, ScheduledDropHitsTheFailedLinkNotItsReplacement) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  fixture->PumpUntil([&] { return associated && fixture->mgr_b->FindConnectedInboundLink() != nullptr; });
  ASSERT_TRUE(associated);
  const LinkHandle outer_b = fixture->mgr_b->FindConnectedInboundLink()->Handle();

  const auto open_carrier = [&]() -> std::shared_ptr<ChannelSession> {
    std::optional<uint32_t> channel_id;
    fixture->mgr_a->OpenChannel("bob", "/pp-test/carrier/1.0.0", CircuitCarrierChannelPolicy(), [&](ChannelRoe ch) {
      if (ch.isOk()) {
        channel_id = ch.value();
      }
    });
    fixture->PumpUntil([&] {
      auto* outbound = fixture->mgr_a->FindLink("bob");
      return channel_id && outbound && outbound->Mux() && outbound->Mux()->State(*channel_id) == ChannelState::Open;
    });
    if (!channel_id) {
      return nullptr;
    }
    auto carrier = std::make_shared<ChannelSession>();
    pp::amp::ChannelSessionAccess::Bind(*carrier, *fixture->mgr_a->FindLink("bob")->Mux(), *channel_id,
                                        CircuitCarrierChannelPolicy(), [](Roe<std::vector<uint8_t>>) { return true; });
    return carrier;
  };

  // Both carriers up front: opening one pumps (and Ticks), which would drain the drop too early.
  auto first_carrier = open_carrier();
  ASSERT_NE(first_carrier, nullptr);
  auto second_carrier = open_carrier();
  ASSERT_NE(second_carrier, nullptr);
  // First nested attempt (never answered), then its carrier resets: failed, drop scheduled.
  const uint32_t first_channel = first_carrier->ChannelId();
  fixture->mgr_a->EstablishNestedOverCarrier("nested:bob", first_carrier, true, [](LinkRoe) {});
  first_carrier.reset();
  const LinkHandle first = fixture->mgr_a->FindLink("nested:bob")->Handle();
  ASSERT_TRUE(
      fixture->mgr_b->WithLiveLink(outer_b, [&](PeerLink& link) { (void)link.Mux()->ResetChannel(first_channel); }));
  fixture->pump_b->Pump();
  fixture->pump_a->Pump();

  // Before Tick drains that drop, a new attempt takes the same key.
  fixture->mgr_a->EstablishNestedOverCarrier("nested:bob", second_carrier, true, [](LinkRoe) {});
  auto* replacement = fixture->mgr_a->FindLink("nested:bob");
  ASSERT_NE(replacement, nullptr);
  const LinkHandle second = replacement->Handle();
  ASSERT_NE(second.id, first.id);

  fixture->pump_a->Tick();
  EXPECT_FALSE(fixture->mgr_a->WithLiveLink(first, [](PeerLink&) {})) << "the failed link is gone, not orphaned";
  EXPECT_TRUE(fixture->mgr_a->WithLiveLink(second, [](PeerLink&) {})) << "its replacement survives the drop";
  auto* now = fixture->mgr_a->FindLink("nested:bob");
  ASSERT_NE(now, nullptr);
  EXPECT_EQ(now->Id(), second.id);
}

// A cold dual-NAT reach: the circuit reach aborts the direct ADP dial to the target's PeerId and
// establishes the nested link under that same key (A024: both may exist). The aborted ADP link's
// drop is still pending when the nested link takes the key: at Tick it must hit the ADP link — not
// "whatever holds the key" — and must not take the key's index with it.
TEST(PeerLinkTest, FailedAdpDialUnderASharedKeyLeavesTheNestedLinkAlone) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  fixture->mgr_b->EnableNestedCarrierAccept(true);
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  fixture->PumpUntil([&] { return associated; });
  ASSERT_TRUE(associated);

  // Shared key: an ADP dial to an address that never answers (the NAT'd target) …
  const std::string key = "QmTarget";
  auto dead = FormatAdpMultiaddr(adp::IpEndpoint::V4(10, 9, 9, 9, 999), "QmTarget");
  ASSERT_TRUE(static_cast<bool>(dead));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint(key, *dead)));
  std::optional<bool> adp_ok;
  fixture->mgr_a->EnsureAssociation(key, [&](LinkRoe result) { adp_ok = static_cast<bool>(result); });
  auto* adp_link = fixture->mgr_a->FindLink(key);
  ASSERT_NE(adp_link, nullptr);
  const LinkHandle adp_handle = adp_link->Handle();
  fixture->mgr_a->AbortInflightDial(key); // failed; its drop waits for Tick
  ASSERT_TRUE(fixture->mgr_a->WithLiveLink(adp_handle, [](PeerLink&) {}));

  // … and, meanwhile, the nested link over a carrier under the same key.
  std::optional<uint32_t> channel_id;
  fixture->mgr_a->OpenChannel("bob", kAmpCircuitCarrierProtocolId, CircuitCarrierChannelPolicy(), [&](ChannelRoe ch) {
    if (ch.isOk()) {
      channel_id = ch.value();
    }
  });
  const auto carrier_open = [&] {
    auto* outbound = fixture->mgr_a->FindLink("bob");
    return channel_id && outbound && outbound->Mux() && outbound->Mux()->State(*channel_id) == ChannelState::Open;
  };
  for (int i = 0; i < 40 && !carrier_open(); ++i) { // Pump only: a Tick would drain the ADP drop now
    fixture->pump_a->Pump();
    fixture->pump_b->Pump();
  }
  ASSERT_TRUE(carrier_open());
  ASSERT_TRUE(channel_id.has_value());
  auto carrier = std::make_shared<ChannelSession>();
  pp::amp::ChannelSessionAccess::Bind(*carrier, *fixture->mgr_a->FindLink("bob")->Mux(), *channel_id,
                                      CircuitCarrierChannelPolicy(), [](Roe<std::vector<uint8_t>>) { return true; });
  bool nested_ok = false;
  fixture->mgr_a->EstablishNestedOverCarrier(key, carrier, true,
                                             [&](LinkRoe result) { nested_ok = static_cast<bool>(result); });
  auto* nested_link = fixture->mgr_a->FindLink(key);
  ASSERT_NE(nested_link, nullptr);
  ASSERT_TRUE(nested_link->IsCarrierBacked());
  const LinkHandle nested_handle = nested_link->Handle();
  ASSERT_TRUE(fixture->mgr_a->WithLiveLink(adp_handle, [](PeerLink&) {})) << "drop still pending";

  fixture->pump_a->Tick(); // drains the aborted dial's drop while the nested link holds the key
  EXPECT_FALSE(fixture->mgr_a->WithLiveLink(adp_handle, [](PeerLink&) {})) << "the aborted dial is gone";
  EXPECT_TRUE(fixture->mgr_a->WithLiveLink(nested_handle, [](PeerLink&) {})) << "the nested link survives";
  fixture->PumpUntil([&] { return nested_ok; });
  EXPECT_TRUE(nested_ok) << "and completes";
  auto* holder = fixture->mgr_a->FindLink(key);
  ASSERT_NE(holder, nullptr) << "the key still names the nested link";
  EXPECT_TRUE(holder->IsCarrierBacked());
}

// A024: a nested establish to a key must not wait on an ADP dial under the same key. Hard lab
// (B-HARD-CALL-NAT-COLD): a cold ADP dial to the NAT'd answerer ran its full dial timeout and the
// nested link over the relay — which would answer at once — failed with it.
TEST(PeerLinkTest, NestedEstablishDoesNotWaitOnAnAdpDialUnderTheSameKey) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  fixture->mgr_b->EnableNestedCarrierAccept(true);
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  fixture->PumpUntil([&] { return associated; });
  ASSERT_TRUE(associated);

  // An ADP dial to an address that never answers stays Handshaking …
  const std::string key = "QmTarget";
  auto dead = FormatAdpMultiaddr(adp::IpEndpoint::V4(10, 9, 9, 9, 999), "QmTarget");
  ASSERT_TRUE(static_cast<bool>(dead));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint(key, *dead)));
  std::optional<bool> adp_ok;
  fixture->mgr_a->EnsureAssociation(key, [&](LinkRoe result) { adp_ok = static_cast<bool>(result); });
  auto* adp_link = fixture->mgr_a->FindLink(key);
  ASSERT_NE(adp_link, nullptr);
  const LinkHandle adp_handle = adp_link->Handle();

  // … while the nested link over a carrier to the same key is established.
  std::optional<uint32_t> channel_id;
  fixture->mgr_a->OpenChannel("bob", kAmpCircuitCarrierProtocolId, CircuitCarrierChannelPolicy(), [&](ChannelRoe ch) {
    if (ch.isOk()) {
      channel_id = ch.value();
    }
  });
  fixture->PumpUntil([&] {
    auto* outbound = fixture->mgr_a->FindLink("bob");
    return channel_id && outbound && outbound->Mux() && outbound->Mux()->State(*channel_id) == ChannelState::Open;
  });
  ASSERT_TRUE(channel_id.has_value());
  auto carrier = std::make_shared<ChannelSession>();
  pp::amp::ChannelSessionAccess::Bind(*carrier, *fixture->mgr_a->FindLink("bob")->Mux(), *channel_id,
                                      CircuitCarrierChannelPolicy(), [](Roe<std::vector<uint8_t>>) { return true; });
  std::optional<bool> nested_ok;
  fixture->mgr_a->EstablishNestedOverCarrier(key, carrier, true,
                                             [&](LinkRoe result) { nested_ok = static_cast<bool>(result); });
  fixture->PumpUntil([&] { return nested_ok.has_value(); });

  ASSERT_TRUE(nested_ok.has_value()) << "the nested handshake finished on its own, not with the ADP dial";
  EXPECT_TRUE(*nested_ok);
  EXPECT_FALSE(adp_ok.has_value()) << "the ADP dial's waiter waits for the ADP dial";
  EXPECT_TRUE(fixture->mgr_a->WithLiveLink(adp_handle, [](PeerLink& link) {
    EXPECT_EQ(link.Phase(), PeerLinkPhase::Handshaking);
  })) << "and that dial is still in flight";
}

/** Associate A→B and bring up a Connected nested link over a carrier channel (B accepts). */
struct ConnectedNested {
  uint32_t carrier_channel = 0;
  LinkHandle outer_b; // B's end of the outer (ADP) link carrying the carrier
  std::string nested_key = "nested:bob";
};

std::optional<ConnectedNested> BringUpConnectedNested(PeerLinkFixture& f,
                                                      const std::string& nested_key = "nested:bob") {
  f.mgr_b->EnableNestedCarrierAccept(true);
  auto bob_addr = FormatAdpMultiaddr(f.addr_b, "QmBob");
  if (!bob_addr || !f.mgr_a->RegisterEndpoint("bob", *bob_addr)) {
    return std::nullopt;
  }
  bool associated = false;
  f.mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  f.PumpUntil([&] { return associated && f.mgr_b->FindConnectedInboundLink() != nullptr; });
  if (!associated) {
    return std::nullopt;
  }
  const LinkHandle outer_b = f.mgr_b->FindConnectedInboundLink()->Handle();
  std::optional<uint32_t> channel_id;
  f.mgr_a->OpenChannel("bob", kAmpCircuitCarrierProtocolId, CircuitCarrierChannelPolicy(), [&](ChannelRoe ch) {
    if (ch.isOk()) {
      channel_id = ch.value();
    }
  });
  f.PumpUntil([&] {
    auto* outbound = f.mgr_a->FindLink("bob");
    return channel_id && outbound && outbound->Mux() && outbound->Mux()->State(*channel_id) == ChannelState::Open;
  });
  if (!channel_id) {
    return std::nullopt;
  }
  auto carrier = std::make_shared<ChannelSession>();
  pp::amp::ChannelSessionAccess::Bind(*carrier, *f.mgr_a->FindLink("bob")->Mux(), *channel_id,
                                      CircuitCarrierChannelPolicy(), [](Roe<std::vector<uint8_t>>) { return true; });
  ConnectedNested out;
  out.carrier_channel = *channel_id;
  out.outer_b = outer_b;
  out.nested_key = nested_key;
  bool nested_ok = false;
  f.mgr_a->EstablishNestedOverCarrier(out.nested_key, carrier, true,
                                      [&](LinkRoe result) { nested_ok = static_cast<bool>(result); });
  f.PumpUntil([&] { return nested_ok; });
  if (!nested_ok) {
    return std::nullopt;
  }
  return out;
}

/** The carrier-backed link on A under `key`, if any. */
PeerLink* FindNestedLink(PeerLinkFixture& f, const std::string& key) {
  auto* link = f.mgr_a->FindLink(key);
  return link && link->IsCarrierBacked() ? link : nullptr;
}

/** Pump both sides while virtual time moves, so resend timers fire. */
void PumpAdvancing(PeerLinkFixture& f, const std::function<bool()>& done, const int rounds = 2000,
                   const int64_t step_ms = 10) {
  for (int i = 0; i < rounds && !done(); ++i) {
    f.clock->Advance(step_ms);
    f.PumpBoth();
  }
}

/**
 * PumpAdvancing for a lossy fixture: each round also releases what the reorder windows hold, so
 * datagrams are reordered within a round (10 ms) but never parked until later traffic pushes them
 * out — a quiet link would otherwise hold its last few datagrams indefinitely.
 */
void PumpLossy(PeerLinkFixture& f, const std::function<bool()>& done, const int rounds = 2000) {
  for (int i = 0; i < rounds && !done(); ++i) {
    f.clock->Advance(10);
    f.PumpBoth();
    f.lossy_a->FlushReorder();
    f.lossy_b->FlushReorder();
  }
}

/** Reliable channel on A's nested link to B; B records every message it gets. */
struct NestedReliableChannel {
  uint32_t channel_id = 0;
  std::shared_ptr<std::vector<std::string>> received = std::make_shared<std::vector<std::string>>();
  /** B's end of the nested link (the channel's open handler names it). */
  std::shared_ptr<LinkHandle> nested_b = std::make_shared<LinkHandle>();
};

constexpr const char* kNestedReliableProtocol = "/test/nested-reliable/1";

ChannelPolicy NestedReliablePolicy() {
  ChannelPolicy policy = ControlJsonChannelPolicy();
  policy.read_once = false;
  return policy;
}

std::optional<NestedReliableChannel> OpenNestedReliableChannel(PeerLinkFixture& f, const std::string& nested_key) {
  NestedReliableChannel out;
  f.mgr_b->SetProtocolHandler(kNestedReliableProtocol, [&f, received = out.received, nested_b = out.nested_b](
                                                           LinkHandle link, const std::string&, uint32_t ch) {
    *nested_b = link;
    f.mgr_b->WithLiveLink(link, [&](PeerLink& nested_b) {
      nested_b.Mux()->SetDataHandler(ch, [received](uint32_t, std::vector<uint8_t> payload) {
        received->emplace_back(payload.begin(), payload.end());
      });
    });
  });
  std::optional<uint32_t> id;
  // On the nested link itself: by its key, an open takes the direct link to the same peer (v8).
  auto* nested_link = FindNestedLink(f, nested_key);
  if (!nested_link) {
    return std::nullopt;
  }
  f.mgr_a->OpenChannelOnLink(*nested_link, kNestedReliableProtocol, NestedReliablePolicy(), [&](ChannelRoe ch) {
    if (ch.isOk()) {
      id = ch.value();
    }
  });
  PumpAdvancing(f, [&] {
    auto* nested = FindNestedLink(f, nested_key);
    return id && nested && nested->Mux()->State(*id) == ChannelState::Open;
  });
  if (!id) {
    return std::nullopt;
  }
  out.channel_id = *id;
  return out;
}

// A029 H1: once connected, both ends' associations seal their data with the session's keys.
TEST(PeerLinkTest, AConnectedLinkSealsItsDataAtBothEnds) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto nested = BringUpConnectedNested(*fixture);
  ASSERT_TRUE(nested.has_value());
  auto* outer_a = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(outer_a, nullptr);
  ASSERT_NE(outer_a->ConnectionOrNull(), nullptr);
  EXPECT_TRUE(outer_a->ConnectionOrNull()->Sealing());
  bool b_seals = false;
  fixture->mgr_b->WithLiveLink(nested->outer_b, [&](PeerLink& link) {
    b_seals = link.ConnectionOrNull() && link.ConnectionOrNull()->Sealing();
  });
  EXPECT_TRUE(b_seals);
}

// A029 H1: a nested link's largest packet (its frame budget, sealed, in the lane's wrapper) rides one DATA frame of
// the outer link whole — before, a full 900 B frame was fragmented again by the outer mux.
TEST(PeerLinkTest, ANestedLinksLargestPacketFitsOneOuterFrame) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto nested = BringUpConnectedNested(*fixture);
  ASSERT_TRUE(nested.has_value());
  auto* nested_a = FindNestedLink(*fixture, nested->nested_key);
  auto* outer_a = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(nested_a, nullptr);
  ASSERT_NE(outer_a, nullptr);
  const size_t inner_packet =
      kCarrierLaneHeaderBytes + kCarrierSealedHeaderBytes + nested_a->Mux()->MaxFrameBytes() + adp::kPacketTagBytes;
  EXPECT_EQ(inner_packet, outer_a->Mux()->MaxFrameBytes() - kChannelHeaderBytes);
  EXPECT_GT(nested_a->Mux()->MaxFrameBytes(), 1100u);
}

// A029 H1: a nested link's inner packets carry their own numbers, and a hop between the ends that replays one is
// turned away — on a best-effort channel nothing above would notice the duplicate.
TEST(PeerLinkTest, ANestedLinkTurnsAwayAReplayedInnerPacket) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto nested = BringUpConnectedNested(*fixture);
  ASSERT_TRUE(nested.has_value());
  constexpr const char* kProtocol = "/test/nested-media/1";
  auto received = std::make_shared<std::vector<std::string>>();
  fixture->mgr_b->SetProtocolHandler(kProtocol, [&, received](LinkHandle link, const std::string&, uint32_t ch) {
    fixture->mgr_b->WithLiveLink(link, [&](PeerLink& nested_b) {
      nested_b.Mux()->SetDataHandler(ch, [received](uint32_t, std::vector<uint8_t> payload) {
        received->emplace_back(payload.begin(), payload.end());
      });
    });
  });
  std::optional<uint32_t> id;
  // On the nested link itself: by its key, an open takes the direct link to the same peer (v8).
  auto* nested_link = FindNestedLink(*fixture, nested->nested_key);
  ASSERT_NE(nested_link, nullptr);
  fixture->mgr_a->OpenChannelOnLink(*nested_link, kProtocol, CallMediaChannelPolicy(), [&](ChannelRoe ch) {
    if (ch.isOk()) {
      id = ch.value();
    }
  });
  PumpAdvancing(*fixture, [&] {
    auto* link = FindNestedLink(*fixture, nested->nested_key);
    return id && link && link->Mux()->State(*id) == ChannelState::Open;
  });
  ASSERT_TRUE(id.has_value());

  // One genuine inner packet, sealed by A's nested session under a fresh number, sent twice on the carrier.
  auto* nested_a = FindNestedLink(*fixture, nested->nested_key);
  ASSERT_NE(nested_a, nullptr);
  ChannelFrame frame;
  frame.header.frame_type = ChannelFrameType::Data;
  frame.header.channel_id = *id;
  frame.payload = {'o', 'n', 'c', 'e'};
  auto encoded = ChannelWire::Encode(frame);
  ASSERT_TRUE(static_cast<bool>(encoded));
  const auto header = AmpAdpCarrier::EncodeSealedHeader(/*reliable=*/false, 100000);
  std::vector<uint8_t> wire(header.begin(), header.end());
  ASSERT_TRUE(static_cast<bool>(
      nested_a->GetSession()->SealPacket(adp::PacketSpace::CarrierBestEffort, 100000, header, *encoded, wire)));
  auto* outer_a = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(outer_a, nullptr);
  for (int copy = 0; copy < 2; ++copy) {
    ASSERT_TRUE(static_cast<bool>(outer_a->Mux()->SendData(nested->carrier_channel, wire)));
    PumpAdvancing(*fixture, [] { return false; }, 20);
  }
  EXPECT_EQ(*received, std::vector<std::string>{"once"});
}

// Reliable delivery over a nested link (ADR_LINK_PLANE §11): the relay splices a best-effort
// carrier, so without the lane one lost or reordered frame wedged a Reliable channel for good
// (call control / chat / hello over a relay — lab `delay 120ms 30ms`).
TEST(PeerLinkTest, NestedReliableChannelSurvivesLossAndReorderingOnTheCarrier) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(/*lossy=*/true);
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto nested = BringUpConnectedNested(*fixture);
  ASSERT_TRUE(nested.has_value());
  auto channel = OpenNestedReliableChannel(*fixture, nested->nested_key);
  ASSERT_TRUE(channel.has_value());
  auto* nested_a = FindNestedLink(*fixture, nested->nested_key);
  ASSERT_NE(nested_a, nullptr);

  // The outer link is hot, as a relay link holding a circuit is in the product, and both ends have
  // heard each other's cadence before the loss starts (liveness window 5/2 × cadence): what is
  // tested is the lane, not a cold outer link timing out.
  fixture->mgr_a->MarkHot("bob");
  fixture->mgr_b->MarkHot("QmAlice");
  for (int i = 0; i < 20; ++i) {
    fixture->clock->Advance(10);
    fixture->PumpBoth();
  }
  for (auto* lossy : {fixture->lossy_a.get(), fixture->lossy_b.get()}) {
    lossy->SetRngSeed(11);
    lossy->SetDropRate(0.2);
    lossy->SetReorderWindow(3);
  }
  std::vector<std::string> sent;
  for (int i = 0; i < 40; ++i) {
    sent.push_back("msg-" + std::to_string(i));
    auto* link = FindNestedLink(*fixture, nested->nested_key);
    ASSERT_NE(link, nullptr);
    const std::vector<uint8_t> bytes(sent.back().begin(), sent.back().end());
    ASSERT_TRUE(static_cast<bool>(link->Mux()->SendData(channel->channel_id, bytes))) << i;
    fixture->clock->Advance(5);
    fixture->PumpBoth();
  }
  PumpLossy(*fixture, [&] { return channel->received->size() >= sent.size(); });
  EXPECT_EQ(*channel->received, sent) << "every message, once, in order";
  auto* link = FindNestedLink(*fixture, nested->nested_key);
  ASSERT_NE(link, nullptr) << "the link survived";
  EXPECT_FALSE(link->CarrierLaneFailed());
}

// A nested handshake over a lossy carrier comes up. The carrier is BestEffort and nothing below
// resends a handshake message: one lost message used to end the handshake at its dial budget (two lossy long legs
// through a relay). The initiator resends its last message on a timer; the responder answers a repeat by resending
// its reply, its Finished included once it is Connected.
TEST(PeerLinkTest, NestedHandshakeOverALossyCarrierResendsUntilItComesUp) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(/*lossy=*/true);
  ASSERT_TRUE(static_cast<bool>(fixture));
  fixture->mgr_b->EnableNestedCarrierAccept(true);
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(bob_addr && fixture->mgr_a->RegisterEndpoint("bob", *bob_addr));
  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = result.isOk(); });
  fixture->PumpUntil([&] { return associated && fixture->mgr_b->FindConnectedInboundLink() != nullptr; });
  ASSERT_TRUE(associated);
  std::optional<uint32_t> channel_id;
  fixture->mgr_a->OpenChannel("bob", kAmpCircuitCarrierProtocolId, CircuitCarrierChannelPolicy(), [&](ChannelRoe ch) {
    if (ch.isOk()) {
      channel_id = ch.value();
    }
  });
  fixture->PumpUntil([&] {
    auto* outbound = fixture->mgr_a->FindLink("bob");
    return channel_id && outbound && outbound->Mux() && outbound->Mux()->State(*channel_id) == ChannelState::Open;
  });
  ASSERT_TRUE(channel_id.has_value());
  // A relay link holding a circuit is hot in the product; both ends hear each other's cadence before the loss.
  fixture->mgr_a->MarkHot("bob");
  fixture->mgr_b->MarkHot("QmAlice");
  for (int i = 0; i < 20; ++i) {
    fixture->clock->Advance(10);
    fixture->PumpBoth();
  }
  auto carrier = std::make_shared<ChannelSession>();
  pp::amp::ChannelSessionAccess::Bind(*carrier, *fixture->mgr_a->FindLink("bob")->Mux(), *channel_id,
                                      CircuitCarrierChannelPolicy(), [](Roe<std::vector<uint8_t>>) { return true; });
  for (auto* lossy : {fixture->lossy_a.get(), fixture->lossy_b.get()}) {
    lossy->SetRngSeed(11);
    lossy->SetDropRate(0.1);
  }
  std::optional<bool> nested_ok;
  fixture->mgr_a->EstablishNestedOverCarrier("nested:bob", carrier, true,
                                             [&](LinkRoe result) { nested_ok = result.isOk(); });
  // Within the dial budget (8 s).
  PumpAdvancing(*fixture, [&] { return nested_ok.has_value(); }, 790);
  ASSERT_TRUE(nested_ok.has_value()) << "the handshake neither came up nor failed in 7.9 s";
  EXPECT_TRUE(*nested_ok);
}

// A nested handshake comes up while the outer link's uplink runs at the path controller's floor (16 KiB/s). Its
// messages go as bursts of pieces (ML-DSA keys and signatures); sent in the call carrier's class (LiveVideo: 100 ms
// deadline), each burst's tail was dropped waiting for the uplink, every resend lost the same tail, and the link
// never came up (a circuit to a node whose lane had stalled 8 s). Handshake pieces go as Control.
TEST(PeerLinkTest, NestedHandshakeComesUpWhileTheUplinkRunsAtItsFloor) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  fixture->mgr_b->EnableNestedCarrierAccept(true);
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(bob_addr && fixture->mgr_a->RegisterEndpoint("bob", *bob_addr));
  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = result.isOk(); });
  fixture->PumpUntil([&] { return associated && fixture->mgr_b->FindConnectedInboundLink() != nullptr; });
  ASSERT_TRUE(associated);
  std::optional<uint32_t> channel_id;
  fixture->mgr_a->OpenChannel("bob", kAmpCircuitCarrierProtocolId, CircuitCarrierChannelPolicy(), [&](ChannelRoe ch) {
    if (ch.isOk()) {
      channel_id = ch.value();
    }
  });
  fixture->PumpUntil([&] {
    auto* outbound = fixture->mgr_a->FindLink("bob");
    return channel_id && outbound && outbound->Mux() && outbound->Mux()->State(*channel_id) == ChannelState::Open;
  });
  ASSERT_TRUE(channel_id.has_value());
  for (auto* mgr : {fixture->mgr_a.get(), fixture->mgr_b.get()}) {
    mgr->SetUplinkRate(16 * 1024); // PathRateController::kMinBytesPerS
  }
  auto carrier = std::make_shared<ChannelSession>();
  pp::amp::ChannelSessionAccess::Bind(*carrier, *fixture->mgr_a->FindLink("bob")->Mux(), *channel_id,
                                      CircuitCarrierChannelPolicy(), [](Roe<std::vector<uint8_t>>) { return true; });
  std::optional<bool> nested_ok;
  fixture->mgr_a->EstablishNestedOverCarrier("nested:bob", carrier, true,
                                             [&](LinkRoe result) { nested_ok = result.isOk(); });
  // Within the dial budget (8 s).
  PumpAdvancing(*fixture, [&] { return nested_ok.has_value(); }, 790);
  ASSERT_TRUE(nested_ok.has_value()) << "the handshake neither came up nor failed in 7.9 s";
  EXPECT_TRUE(*nested_ok);
}

// The relay stops forwarding while both outer links stay up: no resend of a reliable frame gets
// through, so the end-to-end path is dead — the nested link is dropped (connection-dead) instead
// of holding a wedged channel while its carrier looks fine.
TEST(PeerLinkTest, NestedLinkIsDroppedWhenItsReliableLaneGivesUp) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto nested = BringUpConnectedNested(*fixture);
  ASSERT_TRUE(nested.has_value());
  auto channel = OpenNestedReliableChannel(*fixture, nested->nested_key);
  ASSERT_TRUE(channel.has_value());
  auto* nested_a = FindNestedLink(*fixture, nested->nested_key);
  ASSERT_NE(nested_a, nullptr);
  const LinkHandle handle = nested_a->Handle();
  // Outer links stay alive (keepalives both ways) …
  fixture->mgr_a->MarkHot("bob");
  fixture->mgr_b->MarkHot("QmAlice");
  // … while B's end of the carrier silently swallows everything (a relay that stopped splicing).
  ASSERT_TRUE(fixture->mgr_b->WithLiveLink(*channel->nested_b, [](PeerLink& nested_b) {
    nested_b.Carrier()->SetFrameHandler([](Roe<std::vector<uint8_t>>) { return true; });
  }));
  std::vector<LinkEvent> events;
  fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) { events.push_back(event); });

  const std::vector<uint8_t> bytes = {'x'};
  ASSERT_TRUE(static_cast<bool>(nested_a->Mux()->SendData(channel->channel_id, bytes)));
  PumpAdvancing(*fixture, [&] { return !fixture->mgr_a->WithLiveLink(handle, [](PeerLink&) {}); }, 6000);
  EXPECT_FALSE(fixture->mgr_a->WithLiveLink(handle, [](PeerLink&) {}));
  EXPECT_TRUE(fixture->mgr_a->IsConnected("bob")) << "the outer link is fine";
  fixture->PumpBoth(); // listeners run off-strand
  bool dead = false;
  for (const auto& event : events) {
    dead |= event.kind == LinkEvent::Kind::Dropped && event.handle == handle &&
            event.reason == LinkDropReason::ConnectionDead;
  }
  EXPECT_TRUE(dead);
}

// A ConnectionDead drop says whether silence meant anything: a cold link (no keepalives) times out
// when idle — its peer may be fine — while a kept-alive link went silent with its echoes unanswered.
TEST(PeerLinkTest, ADroppedLinkReportsTheKeepaliveCadenceItRanAt) {
  ASSERT_GE(sodium_init(), 0);
  for (const bool hot : {false, true}) {
    // The window's drop (ConnectionDead): unanswered keepalives not probed, which would find the peer sooner.
    auto fixture = PeerLinkFixture::Create(
        /*lossy=*/false, [](PeerLinkConfig& config) { config.probe_unanswered_sends = false; });
    ASSERT_TRUE(static_cast<bool>(fixture));
    auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
    ASSERT_TRUE(static_cast<bool>(bob_addr));
    ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
    bool associated = false;
    fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
    fixture->PumpUntil([&] { return associated; });
    ASSERT_TRUE(associated);
    if (hot) {
      fixture->mgr_a->MarkHot("bob");
      PumpAdvancing(*fixture, [] { return false; }, 20); // the cadence is announced and echoed
    }
    std::vector<LinkEvent> dropped;
    fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) {
      if (event.kind == LinkEvent::Kind::Dropped && event.reason == LinkDropReason::ConnectionDead) {
        dropped.push_back(event);
      }
    });
    // Bob goes silent: only A runs from here.
    for (int i = 0; i < 6000 && dropped.empty(); ++i) {
      fixture->clock->Advance(10);
      fixture->pump_a->Pump();
      fixture->pump_a->Tick();
    }
    ASSERT_EQ(dropped.size(), 1u) << (hot ? "hot" : "cold");
    EXPECT_TRUE(dropped[0].was_connected);
    if (hot) {
      EXPECT_GT(dropped[0].keepalive_interval_ms, 0u) << "its echo requests went unanswered";
    } else {
      EXPECT_EQ(dropped[0].keepalive_interval_ms, 0u) << "an idle link timing out";
    }
  }
}

// A024: an ADP and a nested link to one peer coexist; asking for a transport class gets that one.
TEST(PeerLinkTest, ConnectedLinkByPeerIdHonoursTheTransportClass) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto nested = BringUpConnectedNested(*fixture);
  ASSERT_TRUE(nested.has_value());
  auto* nested_a = FindNestedLink(*fixture, nested->nested_key);
  ASSERT_NE(nested_a, nullptr);
  const std::string bob = nested_a->RemotePeerId();
  ASSERT_FALSE(bob.empty());
  auto* adp = fixture->mgr_a->FindConnectedLinkByPeerId(bob, TransportClass::Adp);
  auto* carrier = fixture->mgr_a->FindConnectedLinkByPeerId(bob, TransportClass::Carrier);
  ASSERT_NE(adp, nullptr);
  ASSERT_NE(carrier, nullptr);
  EXPECT_FALSE(adp->IsCarrierBacked());
  EXPECT_TRUE(carrier->IsCarrierBacked());
  EXPECT_EQ(carrier, nested_a);
  EXPECT_EQ(fixture->mgr_a->FindConnectedLinkByPeerId("QmNobody", TransportClass::Adp), nullptr);
}

// A024: a nested link comes up under a key whose ADP link is already Connected — a call on a
// direct link that wants a relayed one beside it. It used to report OK at once (the key was
// "connected") without building the nested link, orphaning the carrier.
TEST(PeerLinkTest, NestedLinkComesUpBesideAConnectedAdpLinkUnderTheSameKey) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto nested = BringUpConnectedNested(*fixture, /*nested_key=*/"bob"); // same key as the ADP link
  ASSERT_TRUE(nested.has_value());
  auto* adp = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(adp, nullptr);
  const std::string bob = adp->RemotePeerId().empty() ? std::string("QmBob") : adp->RemotePeerId();
  auto* carrier = fixture->mgr_a->FindConnectedLinkByPeerId(bob, TransportClass::Carrier);
  auto* direct = fixture->mgr_a->FindConnectedLinkByPeerId(bob, TransportClass::Adp);
  ASSERT_NE(carrier, nullptr) << "the nested link exists";
  ASSERT_NE(direct, nullptr) << "and the ADP link is still there";
  EXPECT_TRUE(carrier->IsCarrierBacked());
  EXPECT_FALSE(direct->IsCarrierBacked());
}

/** A peer of its own on the fixture's network: a relay, or alice again from another address. */
struct NetworkParty {
  adp::IpEndpoint addr;
  std::shared_ptr<adp::MemoryDatagramIo> io;
  std::unique_ptr<adp::Endpoint> ep;
  std::unique_ptr<PeerLinkManager> mgr;
  std::unique_ptr<EndpointPump> pump;

  static std::unique_ptr<NetworkParty> Make(PeerLinkFixture& f, const uint8_t host, const MshIdentity& identity,
                                            const std::string& peer_id,
                                            std::function<std::string(const ByteVector&)> peer_id_of) {
    auto party = std::make_unique<NetworkParty>();
    party->addr = adp::IpEndpoint::V4(10, 0, 0, host, 4000);
    party->io = std::make_shared<adp::MemoryDatagramIo>(f.hub, party->addr);
    party->ep = std::make_unique<adp::Endpoint>(party->io, f.clock);
    party->ep->SetAcceptEnabled(true);
    PeerLinkConfig config;
    config.peer_id_from_identity = std::move(peer_id_of);
    party->mgr = std::make_unique<PeerLinkManager>(*party->ep, identity, peer_id, config);
    party->pump = std::make_unique<EndpointPump>(*party->ep, *party->mgr);
    return party;
  }
};

/**
 * The fixture's alice and bob, a relay, and alice again from another address (her identity on a new socket). Bob's
 * relayed (nested) link to alice goes through the relay, which passes each message on between bob's carrier and
 * alice's.
 */
struct RelayedNetwork {
  std::optional<PeerLinkFixture> fixture;
  std::unique_ptr<NetworkParty> relay;
  std::unique_ptr<NetworkParty> alice_again;
  /** While set, PumpAll leaves alice again alone: a dial to her stays under way. */
  bool hold_alice_again = false;

  /** `tune` applies to alice's and bob's managers. Null (with a failure) when it cannot be made. */
  static std::unique_ptr<RelayedNetwork> Make(const std::function<void(PeerLinkConfig&)>& tune = {}) {
    auto relay_keys = crypto::MlDsa::GenerateKeyPair();
    EXPECT_TRUE(static_cast<bool>(relay_keys));
    if (!relay_keys) {
      return nullptr;
    }
    MshIdentity relay_identity;
    relay_identity.ml_dsa_secret_key = std::move(relay_keys->secret_key);
    relay_identity.ml_dsa_public_key = std::move(relay_keys->public_key);
    const ByteVector relay_pub = relay_identity.ml_dsa_public_key;
    auto created = PeerLinkFixture::Create(false, [relay_pub, tune](PeerLinkConfig& c) {
      c.peer_id_from_identity = [inner = c.peer_id_from_identity, relay_pub](const ByteVector& pk) -> std::string {
        return pk == relay_pub ? std::string("QmRelay") : inner(pk);
      };
      if (tune) {
        tune(c);
      }
    });
    EXPECT_TRUE(static_cast<bool>(created));
    if (!created) {
      return nullptr;
    }
    auto net = std::make_unique<RelayedNetwork>();
    net->fixture.emplace(std::move(*created));
    PeerLinkFixture& f = *net->fixture;
    f.ep_a->SetAcceptEnabled(true);
    const auto names = [alice = f.alice.ml_dsa_public_key, bob = f.bob.ml_dsa_public_key,
                        relay_pub](const ByteVector& pk) -> std::string {
      if (pk == alice) {
        return "QmAlice";
      }
      if (pk == bob) {
        return "QmBob";
      }
      return pk == relay_pub ? std::string("QmRelay") : IdentityPublicKeyFingerprint(pk);
    };
    net->relay = NetworkParty::Make(f, 3, relay_identity, "QmRelay", names);
    net->alice_again = NetworkParty::Make(f, 4, f.alice, "QmAlice", names);
    return net;
  }

  PeerLinkFixture& F() { return *fixture; }

  void PumpAll(const std::function<bool()>& done, const int rounds = 2000) {
    for (int i = 0; i < rounds && !done(); ++i) {
      F().clock->Advance(10);
      F().PumpBoth();
      relay->pump->Pump();
      relay->pump->Tick();
      if (!hold_alice_again) {
        alice_again->pump->Pump();
        alice_again->pump->Tick();
      }
    }
  }

  /** `key` registered at `to` for `peer_id` on `from`, then associated: whether it connected. */
  bool Associate(PeerLinkManager& from, const std::string& key, const adp::IpEndpoint& to, const std::string& peer_id) {
    auto addr = FormatAdpMultiaddr(to, peer_id);
    if (!addr || !from.RegisterEndpoint(key, *addr)) {
      return false;
    }
    auto result = std::make_shared<std::optional<LinkRoe>>();
    from.EnsureAssociation(key, [result](LinkRoe r) { *result = std::move(r); });
    PumpAll([&] { return result->has_value(); });
    return result->has_value() && (*result)->isOk();
  }

  std::optional<uint32_t> OpenCarrier(PeerLinkManager& from, const std::string& key) {
    auto id = std::make_shared<std::optional<uint32_t>>();
    from.OpenChannel(key, kAmpCircuitCarrierProtocolId, CircuitCarrierChannelPolicy(), [id](const ChannelRoe& ch) {
      if (ch.isOk()) {
        *id = ch.value();
      }
    });
    PumpAll([&] {
      auto* link = from.FindLink(key);
      return id->has_value() && link && link->Mux() && link->Mux()->State(**id) == ChannelState::Open;
    });
    return *id;
  }

  /** The relayed link: bob's carrier to the relay, which passes each message on to alice's and back. */
  bool BringUpRelayed() {
    PeerLinkFixture& f = F();
    f.mgr_a->EnableNestedCarrierAccept(true);
    if (!Associate(*f.mgr_b, "relay", relay->addr, "QmRelay") ||
        !Associate(*relay->mgr, "alice", f.addr_a, "QmAlice")) {
      return false;
    }
    const auto alice_channel = OpenCarrier(*relay->mgr, "alice");
    if (!alice_channel) {
      return false;
    }
    PeerLinkManager& r = *relay->mgr;
    const LinkHandle alice_leg = r.FindLink("alice")->Handle();
    r.SetProtocolHandler(kAmpCircuitCarrierProtocolId, [&r, alice_leg, to_alice = *alice_channel](
                                                           const LinkHandle bob_leg, const std::string&,
                                                           const uint32_t to_bob) {
      const auto pass = [&r](const LinkHandle leg, const uint32_t channel) {
        return [&r, leg, channel](uint32_t, std::vector<uint8_t> payload) {
          r.WithLiveLink(leg, [&](PeerLink& link) { (void)link.Mux()->SendData(channel, std::move(payload)); });
        };
      };
      r.WithLiveLink(bob_leg, [&](PeerLink& link) { link.Mux()->SetDataHandler(to_bob, pass(alice_leg, to_alice)); });
      r.WithLiveLink(alice_leg, [&](PeerLink& link) { link.Mux()->SetDataHandler(to_alice, pass(bob_leg, to_bob)); });
    });
    const auto bob_channel = OpenCarrier(*f.mgr_b, "relay");
    if (!bob_channel) {
      return false;
    }
    auto carrier = std::make_shared<ChannelSession>();
    ChannelSessionAccess::Bind(*carrier, *f.mgr_b->FindLink("relay")->Mux(), *bob_channel,
                               CircuitCarrierChannelPolicy(), [](Roe<std::vector<uint8_t>>) { return true; });
    auto nested = std::make_shared<std::optional<bool>>();
    f.mgr_b->EstablishNestedOverCarrier("relay:alice", carrier, true,
                                        [nested](LinkRoe result) { *nested = result.isOk(); });
    PumpAll([&] { return nested->has_value(); });
    return nested->value_or(false);
  }

  /** Bob's Connected links to alice of `transport`, in the order his link table walks them. */
  std::vector<LinkHandle> LinksToAlice(const TransportClass transport) const {
    std::vector<LinkHandle> handles;
    for (const auto& link : fixture->mgr_b->LinksOfPeer("QmAlice")) {
      if (link.transport == transport) {
        handles.push_back(link.handle);
      }
    }
    return handles;
  }
};

/**
 * Bob holds a direct link and a relayed (nested, through a relay) link to alice, made in the order `relayed_first`
 * names; then alice dials bob again from another address (a new socket after a network change). Bob elects between
 * his two direct links: one stays, the other goes with DualDialLost, and the relayed link stays.
 * `carried_walked_first`: bob's link table walked the relayed link before the first direct one while the new link was
 * in it.
 */
void ElectANewDirectLinkBesideARelayedOne(const bool relayed_first, bool& carried_walked_first) {
  auto net = RelayedNetwork::Make();
  ASSERT_NE(net, nullptr);
  PeerLinkFixture& f = net->F();
  const auto bring_up_direct = [&] { return net->Associate(*f.mgr_b, "alice", f.addr_a, "QmAlice"); };
  if (relayed_first) {
    ASSERT_TRUE(net->BringUpRelayed());
    ASSERT_TRUE(bring_up_direct());
  } else {
    ASSERT_TRUE(bring_up_direct());
    ASSERT_TRUE(net->BringUpRelayed());
  }

  const auto relayed = net->LinksToAlice(TransportClass::Carrier);
  const auto direct = net->LinksToAlice(TransportClass::Adp);
  ASSERT_EQ(relayed.size(), 1u);
  ASSERT_EQ(direct.size(), 1u);

  auto dropped = std::make_shared<std::vector<LinkDropReason>>();
  f.mgr_b->AddLinkEventListener([dropped](const LinkEvent& e) {
    if (e.kind == LinkEvent::Kind::Dropped && e.peer_id == "QmAlice") {
      dropped->push_back(e.reason);
    }
  });
  // Alice dials bob from her new address. While her new link is in bob's table and not yet Connected, read the order
  // his table walks his two links to her in: the order the new link's election search walks them in.
  const size_t links_before = f.mgr_b->CountLinks();
  std::vector<TransportClass> walk;
  auto bob_addr = FormatAdpMultiaddr(f.addr_b, "QmBob");
  ASSERT_TRUE(bob_addr && net->alice_again->mgr->RegisterEndpoint("bob", *bob_addr));
  auto dialed = std::make_shared<std::optional<LinkRoe>>();
  net->alice_again->mgr->EnsureAssociation("bob", [dialed](LinkRoe r) { *dialed = std::move(r); });
  net->PumpAll([&] {
    const auto links = f.mgr_b->LinksOfPeer("QmAlice");
    const auto is_one_of_the_two = [&](const LinkSnapshotEx& link) {
      return link.handle == relayed.front() || link.handle == direct.front();
    };
    if (f.mgr_b->CountLinks() > links_before && links.size() == 2 &&
        std::all_of(links.begin(), links.end(), is_one_of_the_two)) {
      walk = {links[0].transport, links[1].transport};
    }
    return dialed->has_value();
  });
  ASSERT_TRUE(dialed->has_value()) << "alice's new dial reached bob";
  ASSERT_EQ(walk.size(), 2u) << "the new link was in bob's table beside his two links to alice";
  carried_walked_first = walk.front() == TransportClass::Carrier;

  net->PumpAll([&] { return net->LinksToAlice(TransportClass::Adp).size() == 1 && !dropped->empty(); }, 300);
  EXPECT_EQ(net->LinksToAlice(TransportClass::Adp).size(), 1u)
      << "one direct link to alice is left (the relayed link was walked " << (carried_walked_first ? "first" : "second")
      << ")";
  EXPECT_EQ(net->LinksToAlice(TransportClass::Carrier), relayed) << "the relayed link stays";
  EXPECT_EQ(*dropped, std::vector<LinkDropReason>{LinkDropReason::DualDialLost}) << "the loser goes as a dual dial";
}

// A026 with A024: a new direct link to a peer is elected against the peer's direct link, not passed by because a
// relayed link to the peer is there too, whatever order the link table walks them in. Both creation orders run, and at
// least one must have the table walk the relayed link before the direct one, so the case that matters is seen on every
// standard library.
TEST(PeerLinkTest, ANewDirectLinkIsElectedAgainstTheDirectOneBesideARelayedLink) {
  ASSERT_GE(sodium_init(), 0);
  bool carried_walked_first_once = false;
  for (const bool relayed_first : {false, true}) {
    SCOPED_TRACE(relayed_first ? "the relayed link made first" : "the direct link made first");
    bool carried_walked_first = false;
    ElectANewDirectLinkBesideARelayedOne(relayed_first, carried_walked_first);
    ASSERT_FALSE(HasFatalFailure());
    carried_walked_first_once = carried_walked_first_once || carried_walked_first;
  }
  EXPECT_TRUE(carried_walked_first_once) << "in one of the two orders the table walked the relayed link first";
}

/** Dials held under way: no attempt times out while a test holds one. */
void LongDials(PeerLinkConfig& c) {
  c.dial_timeout = std::chrono::milliseconds(60'000);
  c.dial_attempt_timeout = std::chrono::milliseconds(60'000);
}

/**
 * Bob dials alice at two addresses at once, her own ("alice") and alice again's ("alice2"), one PeerId, beside his
 * relayed link to her, made before the dials or after "alice" connects. "alice2" connects last and loses the election
 * to "alice" (bob's outbound link keeps its place): its waiter hears success, and its dial key goes to the direct
 * winner, not the relayed link. `carried_walked_first`: bob's link table walks the relayed link before the winner.
 */
void ALostDirectDialsKeyGoesToTheDirectWinner(const bool relayed_first, bool& carried_walked_first) {
  auto net = RelayedNetwork::Make(LongDials);
  ASSERT_NE(net, nullptr);
  PeerLinkFixture& f = net->F();
  if (relayed_first) {
    ASSERT_TRUE(net->BringUpRelayed());
  }
  auto alice_addr = FormatAdpMultiaddr(f.addr_a, "QmAlice");
  auto again_addr = FormatAdpMultiaddr(net->alice_again->addr, "QmAlice");
  ASSERT_TRUE(alice_addr && f.mgr_b->RegisterEndpoint("alice", *alice_addr));
  ASSERT_TRUE(again_addr && f.mgr_b->RegisterEndpoint("alice2", *again_addr));
  net->hold_alice_again = true;
  std::optional<bool> lost_ok;
  f.mgr_b->EnsureAssociation("alice2", [&](LinkRoe r) { lost_ok = r.isOk(); });
  std::optional<bool> won_ok;
  f.mgr_b->EnsureAssociation("alice", [&](LinkRoe r) { won_ok = r.isOk(); });
  net->PumpAll([&] { return won_ok.has_value(); });
  ASSERT_EQ(won_ok, std::optional<bool>(true));
  if (!relayed_first) {
    ASSERT_TRUE(net->BringUpRelayed());
  }
  ASSERT_FALSE(lost_ok.has_value()) << "the dial to alice again is still under way";
  const auto relayed = net->LinksToAlice(TransportClass::Carrier);
  const auto winner = net->LinksToAlice(TransportClass::Adp);
  ASSERT_EQ(relayed.size(), 1u);
  ASSERT_EQ(winner.size(), 1u);

  net->hold_alice_again = false;
  const auto settled = [&] {
    const auto* holder = f.mgr_b->FindLink("alice2");
    return lost_ok.has_value() && net->LinksToAlice(TransportClass::Adp).size() == 1 && holder &&
           holder->Phase() == PeerLinkPhase::Connected;
  };
  net->PumpAll(settled, 500);
  ASSERT_TRUE(lost_ok.has_value());
  EXPECT_TRUE(*lost_ok) << "the lost dial succeeded, on the direct winner";
  EXPECT_EQ(net->LinksToAlice(TransportClass::Adp), winner) << "the first direct link won the election";
  EXPECT_EQ(net->LinksToAlice(TransportClass::Carrier), relayed) << "the relayed link stays";
  const auto links = f.mgr_b->LinksOfPeer("QmAlice");
  ASSERT_EQ(links.size(), 2u);
  carried_walked_first = links.front().transport == TransportClass::Carrier;
  const auto* holder = f.mgr_b->FindLink("alice2");
  ASSERT_NE(holder, nullptr) << "the lost dial's key names a link";
  EXPECT_EQ(holder->Handle(), winner.front()) << "the key goes to the direct winner (the relayed link was walked "
                                              << (carried_walked_first ? "first" : "second") << ")";
  EXPECT_FALSE(holder->IsCarrierBacked());
}

// A026 with A024: a direct dial that loses the election to the peer's direct link succeeds on that link, and its key
// goes to it, never to a relayed link to the peer beside it, whatever order the link table walks them in. Both creation
// orders run, and at least one must have the table walk the relayed link first.
TEST(PeerLinkTest, ALostDirectDialsKeyGoesToTheDirectWinnerBesideARelayedLink) {
  ASSERT_GE(sodium_init(), 0);
  bool carried_walked_first_once = false;
  for (const bool relayed_first : {false, true}) {
    SCOPED_TRACE(relayed_first ? "the relayed link made first" : "the direct winner made first");
    bool carried_walked_first = false;
    ALostDirectDialsKeyGoesToTheDirectWinner(relayed_first, carried_walked_first);
    ASSERT_FALSE(HasFatalFailure());
    carried_walked_first_once = carried_walked_first_once || carried_walked_first;
  }
  EXPECT_TRUE(carried_walked_first_once) << "in one of the two orders the table walked the relayed link first";
}

/**
 * Bob's relayed link to alice is his only Connected link to her, and his direct dial to alice again ("alice2", one
 * PeerId) is under way: `act` is done to it. The relayed link is the only one a lookup by PeerId can find, in any
 * order the link table walks. The dial's waiter's result, the dial's key holder and bob's DialFailed events are read.
 */
struct DialBesideOnlyARelayedLink {
  std::unique_ptr<RelayedNetwork> net;
  std::optional<LinkRoe> result;
  int dial_failed = 0;
  LinkHandle dial;
  LinkHandle relayed;
};

void StartADirectDialBesideOnlyARelayedLink(DialBesideOnlyARelayedLink& t) {
  t.net = RelayedNetwork::Make(LongDials);
  ASSERT_NE(t.net, nullptr);
  PeerLinkFixture& f = t.net->F();
  ASSERT_TRUE(t.net->BringUpRelayed());
  ASSERT_EQ(t.net->LinksToAlice(TransportClass::Adp).size(), 0u);
  ASSERT_EQ(t.net->LinksToAlice(TransportClass::Carrier).size(), 1u);
  t.relayed = t.net->LinksToAlice(TransportClass::Carrier).front();
  f.mgr_b->AddLinkEventListener([&t](const LinkEvent& e) {
    if (e.kind == LinkEvent::Kind::DialFailed && e.dial_key == "alice2") {
      ++t.dial_failed;
    }
  });
  auto again_addr = FormatAdpMultiaddr(t.net->alice_again->addr, "QmAlice");
  ASSERT_TRUE(again_addr && f.mgr_b->RegisterEndpoint("alice2", *again_addr));
  t.net->hold_alice_again = true;
  f.mgr_b->EnsureAssociation("alice2", [&t](LinkRoe r) { t.result = std::move(r); });
  t.net->PumpAll([] { return false; }, 5);
  const auto* dialing = f.mgr_b->FindLink("alice2");
  ASSERT_NE(dialing, nullptr);
  ASSERT_FALSE(dialing->IsCarrierBacked());
  ASSERT_TRUE(dialing->DialUnderWay());
  ASSERT_FALSE(t.result.has_value());
  t.dial = dialing->Handle();
}

// A direct dial dropped as a dual dial's loser (the manager's own port for a lost election) while the peer's only
// Connected link is relayed ends as any dropped dial does: its waiter hears the failure, naming the drop, with no
// backoff and no DialFailed. A relayed link never stands for a direct dial's success.
TEST(PeerLinkTest, ADirectDialDroppedBesideOnlyARelayedLinkFails) {
  ASSERT_GE(sodium_init(), 0);
  DialBesideOnlyARelayedLink t;
  StartADirectDialBesideOnlyARelayedLink(t);
  ASSERT_FALSE(HasFatalFailure());
  PeerLinkFixture& f = t.net->F();
  f.mgr_b->MakeHostPorts().schedule_drop(t.dial);
  t.net->PumpAll([&] { return t.result.has_value(); }, 50);
  ASSERT_TRUE(t.result.has_value()) << "the dropped dial's waiter is told";
  ASSERT_FALSE(t.result->isOk()) << "not success on the relayed link";
  EXPECT_NE(t.result->error().message.find("the dial's link was dropped"), std::string::npos)
      << t.result->error().message;
  EXPECT_EQ(t.dial_failed, 0) << "as any dropped dial: no DialFailed";
  EXPECT_FALSE(f.mgr_b->Book().InBackoff("alice2", std::chrono::steady_clock::now())) << "and no backoff";
  EXPECT_EQ(f.mgr_b->Book().ConcurrentDials(), 0u) << "the dial gave back its place";
  EXPECT_EQ(t.net->LinksToAlice(TransportClass::Carrier), std::vector<LinkHandle>{t.relayed})
      << "the relayed link stays";
}

// A lost direct dial's key adopted while the peer's only Connected link is relayed stays with the direct dial under
// way under it: no relayed link takes it (and so ends the dial as succeeded). The dial goes on and succeeds when its
// own handshake completes.
TEST(PeerLinkTest, ADirectDialsKeyIsNotTakenByARelayedLink) {
  ASSERT_GE(sodium_init(), 0);
  DialBesideOnlyARelayedLink t;
  StartADirectDialBesideOnlyARelayedLink(t);
  ASSERT_FALSE(HasFatalFailure());
  PeerLinkFixture& f = t.net->F();
  f.mgr_b->MakeHostPorts().schedule_adopt_alias("QmAlice", "alice2", TransportClass::Adp);
  t.net->PumpAll([] { return false; }, 5);
  EXPECT_FALSE(t.result.has_value()) << "the dial is still under way";
  const auto* holder = f.mgr_b->FindLink("alice2");
  ASSERT_NE(holder, nullptr);
  EXPECT_EQ(holder->Handle(), t.dial) << "the key names the dial, not the relayed link";

  t.net->hold_alice_again = false;
  t.net->PumpAll([&] { return t.result.has_value(); });
  ASSERT_TRUE(t.result.has_value());
  EXPECT_TRUE(t.result->isOk()) << "the dial succeeded on its own link";
  EXPECT_EQ(t.net->LinksToAlice(TransportClass::Adp), std::vector<LinkHandle>{t.dial});
}

// A Connected nested link whose carrier closes used to drop to Backoff
// and linger there forever — Tick only evicted Connected carrier links. It must be dropped with
// reason CarrierClosed.
TEST(PeerLinkTest, ConnectedNestedLinkIsDroppedWhenItsCarrierCloses) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto nested = BringUpConnectedNested(*fixture);
  ASSERT_TRUE(nested.has_value());
  auto* nested_link = FindNestedLink(*fixture, nested->nested_key);
  ASSERT_NE(nested_link, nullptr);
  ASSERT_EQ(nested_link->Phase(), PeerLinkPhase::Connected);
  const LinkHandle nested_handle = nested_link->Handle();

  std::vector<LinkEvent> events;
  fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) { events.push_back(event); });
  // B's outer (ADP) link carries the carrier channel; its nested inbound link is another link.
  bool reset = false;
  ASSERT_TRUE(fixture->mgr_b->WithLiveLink(nested->outer_b, [&](PeerLink& outer_b) {
    reset = !outer_b.IsCarrierBacked() && static_cast<bool>(outer_b.Mux()->ResetChannel(nested->carrier_channel));
  }));
  ASSERT_TRUE(reset);
  for (int i = 0; i < 5; ++i) {
    fixture->PumpBoth();
  }

  EXPECT_FALSE(fixture->mgr_a->WithLiveLink(nested_handle, [](PeerLink&) {})) << "no Backoff linger";
  bool dropped = false;
  for (const auto& event : events) {
    if (event.kind == LinkEvent::Kind::Dropped && event.reason == LinkDropReason::CarrierClosed &&
        event.was_connected) {
      dropped = true;
    }
  }
  EXPECT_TRUE(dropped) << "one Dropped(CarrierClosed) for the connected nested link";
  EXPECT_NE(fixture->mgr_a->FindLink("bob"), nullptr) << "the outer link is untouched";
}

/** Another carrier channel from A to B on the outer link, bound at A (a second bridge through the same hop). */
std::shared_ptr<ChannelSession> OpenCarrierChannel(PeerLinkFixture& f) {
  std::optional<uint32_t> channel_id;
  f.mgr_a->OpenChannel("bob", kAmpCircuitCarrierProtocolId, CircuitCarrierChannelPolicy(), [&](ChannelRoe ch) {
    if (ch.isOk()) {
      channel_id = ch.value();
    }
  });
  PumpAdvancing(f, [&] {
    auto* outbound = f.mgr_a->FindLink("bob");
    return channel_id && outbound && outbound->Mux() && outbound->Mux()->State(*channel_id) == ChannelState::Open;
  });
  if (!channel_id) {
    return nullptr;
  }
  auto carrier = std::make_shared<ChannelSession>();
  pp::amp::ChannelSessionAccess::Bind(*carrier, *f.mgr_a->FindLink("bob")->Mux(), *channel_id,
                                      CircuitCarrierChannelPolicy(), [](Roe<std::vector<uint8_t>>) { return true; });
  return carrier;
}

/** A tier-1 carrier joined to A's nested link: both ends say so. */
std::shared_ptr<ChannelSession> JoinTierCarrier(PeerLinkFixture& f, const ConnectedNested& nested,
                                                const NestedReliableChannel& channel, const TrafficTier tier) {
  PumpAdvancing(f,
                [&] { return f.mgr_a->NestedPeerTakesCarrierTiers(nested.nested_key) == std::optional<bool>(true); });
  auto carrier = OpenCarrierChannel(f);
  if (!carrier || !f.mgr_a->AddTierCarrier(nested.nested_key, tier, carrier)) {
    return nullptr;
  }
  bool b_joined = false;
  PumpAdvancing(f, [&] {
    auto* nested_a = FindNestedLink(f, nested.nested_key);
    f.mgr_b->WithLiveLink(*channel.nested_b, [&](PeerLink& link) { b_joined = link.TierCarrierJoined(tier); });
    return nested_a && nested_a->TierCarrierJoined(tier) && b_joined;
  });
  return b_joined ? carrier : nullptr;
}

// Carriers per tier (pp-specs traffic-classes TC008; v9.2): a second carrier through the same hop joins the nested link
// for tier 1, and from then that tier's frames ride it — the hop can forward them first — while the rest stay on the
// first carrier.
TEST(PeerLinkTest, ATierCarrierJoinsAndCarriesItsTierOnly) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto nested = BringUpConnectedNested(*fixture);
  ASSERT_TRUE(nested.has_value());
  auto channel = OpenNestedReliableChannel(*fixture, nested->nested_key); // Control: tier 1
  ASSERT_TRUE(channel.has_value());
  auto tier1 = JoinTierCarrier(*fixture, *nested, *channel, TrafficTier::Immediate);
  ASSERT_NE(tier1, nullptr);
  auto* nested_a = FindNestedLink(*fixture, nested->nested_key);
  ASSERT_NE(nested_a, nullptr);
  EXPECT_FALSE(nested_a->TierCarrierJoined(TrafficTier::Leftover));
  const uint64_t first_before = nested_a->CarrierFramesSent(TrafficTier::Shared);
  const uint64_t tier1_before = nested_a->CarrierFramesSent(TrafficTier::Immediate);

  std::vector<std::string> sent;
  for (int i = 0; i < 10; ++i) {
    sent.push_back("ctl-" + std::to_string(i));
    const std::vector<uint8_t> bytes(sent.back().begin(), sent.back().end());
    ASSERT_TRUE(
        static_cast<bool>(FindNestedLink(*fixture, nested->nested_key)->Mux()->SendData(channel->channel_id, bytes)));
  }
  PumpAdvancing(*fixture, [&] { return channel->received->size() >= sent.size(); });
  EXPECT_EQ(*channel->received, sent);
  nested_a = FindNestedLink(*fixture, nested->nested_key);
  ASSERT_NE(nested_a, nullptr);
  EXPECT_GE(nested_a->CarrierFramesSent(TrafficTier::Immediate) - tier1_before, sent.size());
  EXPECT_EQ(nested_a->CarrierFramesSent(TrafficTier::Shared), first_before) << "tier 1 left the first carrier";
}

// A tier carrier that ends takes nothing with it: what it sent and had no ack for goes through the first carrier (in
// the tier's packet spaces, which the peer reads on any carrier), and the tier rides the first again.
TEST(PeerLinkTest, ATierCarrierThatEndsLeavesItsUnackedFramesToTheFirst) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(/*lossy=*/true);
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto nested = BringUpConnectedNested(*fixture);
  ASSERT_TRUE(nested.has_value());
  auto channel = OpenNestedReliableChannel(*fixture, nested->nested_key);
  ASSERT_TRUE(channel.has_value());
  auto tier1 = JoinTierCarrier(*fixture, *nested, *channel, TrafficTier::Immediate);
  ASSERT_NE(tier1, nullptr);

  fixture->lossy_a->SetDropRate(1.0); // what A sends now is lost
  std::vector<std::string> sent;
  for (int i = 0; i < 5; ++i) {
    sent.push_back("lost-" + std::to_string(i));
    const std::vector<uint8_t> bytes(sent.back().begin(), sent.back().end());
    ASSERT_TRUE(
        static_cast<bool>(FindNestedLink(*fixture, nested->nested_key)->Mux()->SendData(channel->channel_id, bytes)));
  }
  fixture->PumpBoth();
  fixture->lossy_a->SetDropRate(0.0);
  tier1->Close(); // the hop's bridge for tier 1 went
  auto* nested_a = FindNestedLink(*fixture, nested->nested_key);
  ASSERT_NE(nested_a, nullptr);
  EXPECT_FALSE(nested_a->TierCarrierJoined(TrafficTier::Immediate));
  PumpAdvancing(*fixture, [&] { return channel->received->size() >= sent.size(); });
  EXPECT_EQ(*channel->received, sent) << "each once, in order";
  nested_a = FindNestedLink(*fixture, nested->nested_key);
  ASSERT_NE(nested_a, nullptr) << "the link stays";
  EXPECT_EQ(nested_a->Phase(), PeerLinkPhase::Connected);
}

// The link owns its tier carriers: when it goes, they are closed (the hop's bridges end with it).
TEST(PeerLinkTest, ANestedLinkThatGoesClosesItsTierCarriers) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto nested = BringUpConnectedNested(*fixture);
  ASSERT_TRUE(nested.has_value());
  auto channel = OpenNestedReliableChannel(*fixture, nested->nested_key);
  ASSERT_TRUE(channel.has_value());
  auto tier3 = JoinTierCarrier(*fixture, *nested, *channel, TrafficTier::Leftover);
  ASSERT_NE(tier3, nullptr);
  const uint32_t tier3_channel = tier3->ChannelId();
  // Its first carrier goes (the hop reset it): the link is dropped, and its tier carrier with it.
  bool reset = false;
  ASSERT_TRUE(fixture->mgr_b->WithLiveLink(nested->outer_b, [&](PeerLink& outer_b) {
    reset = static_cast<bool>(outer_b.Mux()->ResetChannel(nested->carrier_channel));
  }));
  ASSERT_TRUE(reset);
  PumpAdvancing(*fixture, [&] { return FindNestedLink(*fixture, nested->nested_key) == nullptr; }, 100);
  ASSERT_EQ(FindNestedLink(*fixture, nested->nested_key), nullptr);
  auto* outer_a = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(outer_a, nullptr);
  EXPECT_NE(outer_a->Mux()->State(tier3_channel), ChannelState::Open) << "closed on the outer link, not just forgotten";
}

// A Join the peer cannot open (not sealed with its link's keys) joins nothing: the carrier is closed.
TEST(PeerLinkTest, AJoinNoLinkCanOpenIsClosed) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto nested = BringUpConnectedNested(*fixture);
  ASSERT_TRUE(nested.has_value());
  auto carrier = OpenCarrierChannel(*fixture);
  ASSERT_NE(carrier, nullptr);
  const auto header = AmpAdpCarrier::EncodeJoinHeader(TrafficTier::Immediate);
  std::vector<uint8_t> forged(header.begin(), header.end());
  forged.resize(forged.size() + adp::kPacketTagBytes, 0x42);
  ASSERT_TRUE(static_cast<bool>(carrier->Send(forged)));
  PumpAdvancing(*fixture, [&] { return carrier->IsClosed(); }, 200);
  EXPECT_TRUE(carrier->IsClosed());
  auto* nested_a = FindNestedLink(*fixture, nested->nested_key);
  ASSERT_NE(nested_a, nullptr);
  EXPECT_EQ(nested_a->Phase(), PeerLinkPhase::Connected) << "the nested link is untouched";
}

// The dialing end adds a tier carrier only for a peer whose offer names carriers per tier (an older peer would not
// read the Join).
TEST(PeerLinkTest, ATierCarrierIsRefusedForAPeerThatTakesNone) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto nested = BringUpConnectedNested(*fixture);
  ASSERT_TRUE(nested.has_value());
  PumpAdvancing(*fixture, [&] {
    return fixture->mgr_a->NestedPeerTakesCarrierTiers(nested->nested_key) == std::optional<bool>(true);
  });
  auto* nested_a = FindNestedLink(*fixture, nested->nested_key);
  ASSERT_NE(nested_a, nullptr);
  nested_a->ApplyRemoteCapability(CapabilityPayload{}); // as an older peer offers
  EXPECT_EQ(fixture->mgr_a->NestedPeerTakesCarrierTiers(nested->nested_key), std::optional<bool>(false));
  auto carrier = OpenCarrierChannel(*fixture);
  ASSERT_NE(carrier, nullptr);
  EXPECT_FALSE(static_cast<bool>(fixture->mgr_a->AddTierCarrier(nested->nested_key, TrafficTier::Immediate, carrier)));
  EXPECT_FALSE(static_cast<bool>(fixture->mgr_a->AddTierCarrier(nested->nested_key, TrafficTier::Shared, carrier)));
}

// An inbound link whose handshake failed stayed in Backoff under its
// `inbound:` key until something displaced it. It must be dropped (HandshakeFailed).
TEST(PeerLinkTest, InboundLinkIsDroppedWhenItsHandshakeFails) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  // A signs with a secret key that does not match the public key it presents: B's verify fails.
  MshIdentity forged = fixture->alice;
  forged.ml_dsa_public_key = fixture->bob.ml_dsa_public_key;
  fixture->pump_a.reset();
  fixture->mgr_a = std::make_unique<PeerLinkManager>(*fixture->ep_a, forged, "QmAlice");
  fixture->pump_a = std::make_unique<EndpointPump>(*fixture->ep_a, *fixture->mgr_a);

  std::vector<LinkEvent> events_b;
  fixture->mgr_b->AddLinkEventListener([&](const LinkEvent& event) { events_b.push_back(event); });
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  std::optional<bool> associated;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  const auto inbound_failed = [&] {
    for (const auto& event : events_b) {
      if (event.kind == LinkEvent::Kind::Dropped && !event.was_connected &&
          event.reason == LinkDropReason::HandshakeFailed) {
        return true;
      }
    }
    return false;
  };
  fixture->PumpUntil(inbound_failed, 200);
  EXPECT_TRUE(inbound_failed()) << "B drops the inbound link its handshake failed on";
  EXPECT_EQ(fixture->mgr_b->FindConnectedInboundLink(), nullptr);
}

// Snapshot fields: kind (Direct / Punched / Carrier), the live remote endpoint, RX age, and a carrier link's carrier.
TEST(PeerLinkTest, SnapshotReportsPathKindRemoteAndRxAge) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto nested = BringUpConnectedNested(*fixture);
  ASSERT_TRUE(nested.has_value());

  fixture->clock->Advance(300);
  const auto direct = fixture->mgr_a->GetSnapshotByDialKey("bob");
  EXPECT_EQ(direct.path_kind, LinkPathKind::Direct) << "dialed, not punched";
  ASSERT_TRUE(direct.remote.has_value());
  EXPECT_EQ(*direct.remote, fixture->addr_b);
  EXPECT_GE(direct.last_rx_age_ms, 300);

  EXPECT_FALSE(direct.carrier_remote.has_value());

  const auto carrier = fixture->mgr_a->GetSnapshotByDialKey(nested->nested_key);
  EXPECT_EQ(carrier.path_kind, LinkPathKind::Carrier);
  EXPECT_FALSE(carrier.remote.has_value());
  ASSERT_TRUE(carrier.carrier_remote.has_value()) << "the far side of the link its carrier channel is on";
  EXPECT_EQ(*carrier.carrier_remote, fixture->addr_b);

  // The side that accepted the nested link: the far side of the link the carrier came in on.
  bool seen_inbound = false;
  for (const LinkSnapshotEx& link : fixture->mgr_b->LinksOfPeer("QmAlice")) {
    if (link.path_kind != LinkPathKind::Carrier) {
      EXPECT_FALSE(link.carrier_remote.has_value());
      continue;
    }
    seen_inbound = true;
    ASSERT_TRUE(link.carrier_remote.has_value());
    EXPECT_EQ(*link.carrier_remote, fixture->addr_a);
  }
  EXPECT_TRUE(seen_inbound);
}

// The OS reports no route to the peer — drop the link at
// once (TransportFailed) instead of after the liveness window, so a redial can pick another path.
TEST(PeerLinkTest, LinkIsDroppedAtOnceWhenTheOsReportsThePeerUnreachable) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  fixture->PumpUntil([&] { return associated; });
  ASSERT_TRUE(associated);
  std::vector<LinkEvent> events;
  fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) { events.push_back(event); });

  fixture->io_a->SetUnreachable(fixture->addr_b, true);
  std::optional<ChannelRoe> opened; // any send on the link hits the route error
  fixture->mgr_a->OpenChannel("bob", "/pp-test/any/1.0.0", ControlJsonChannelPolicy(),
                              [&](ChannelRoe ch) { opened = std::move(ch); });
  fixture->pump_a->Pump();
  fixture->pump_a->Tick(); // no clock advance: well inside the liveness window

  EXPECT_EQ(fixture->mgr_a->FindLink("bob"), nullptr);
  bool dropped = false;
  for (const auto& event : events) {
    dropped = dropped || (event.kind == LinkEvent::Kind::Dropped && event.reason == LinkDropReason::TransportFailed);
  }
  EXPECT_TRUE(dropped);
}

// A dial whose hello, queued in a corked round (AmpRuntime::Drive corks each), finds no route at the flush fails
// its dial at the next walk: its waiter is told and its slot freed. Evicted without finishing, the dial leaked its
// slot and its waiters; a few network changes later every dial was "too many concurrent dials" (an app lab: a
// group call on the road, 2026-11-11).
TEST(PeerLinkTest, ADialWhoseCorkedHelloFindsNoRouteFails) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  fixture->io_a->SetUnreachable(fixture->addr_b, true);

  std::optional<LinkRoe> done;
  fixture->ep_a->CorkSends();
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { done = std::move(result); });
  EXPECT_FALSE(done.has_value()) << "the hello is queued, not sent";
  fixture->ep_a->FlushSends();
  fixture->pump_a->Tick();
  ASSERT_TRUE(done.has_value()) << "the dial was never finished";
  EXPECT_FALSE(static_cast<bool>(*done));
}

// A host warms a peer before dialing it (chat foreground); the tier must not be lost.
// A host drops a link it knows is stale; both ends evict it, reason "requested".
TEST(PeerLinkTest, RequestDropLinkEvictsBothEnds) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  fixture->PumpUntil([&] { return associated && fixture->mgr_b->FindConnectedInboundLink() != nullptr; });
  ASSERT_TRUE(associated);
  const std::string bob_peer_id = fixture->mgr_a->FindLink("bob")->RemotePeerId();

  std::vector<LinkEvent> dropped;
  fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) {
    if (event.kind == LinkEvent::Kind::Dropped) {
      dropped.push_back(event);
    }
  });
  // By PeerId (what the call bridge knows), not the dial alias.
  EXPECT_EQ(fixture->mgr_a->RequestDropLink(bob_peer_id), 1u);
  EXPECT_TRUE(fixture->mgr_a->IsConnected("bob")) << "scheduled, not inline";
  fixture->PumpBoth();
  EXPECT_FALSE(fixture->mgr_a->IsConnected("bob"));
  ASSERT_EQ(dropped.size(), 1u);
  EXPECT_EQ(dropped[0].reason, LinkDropReason::Requested);
  fixture->PumpUntil([&] { return fixture->mgr_b->FindConnectedInboundLink() == nullptr; });
  EXPECT_EQ(fixture->mgr_b->FindConnectedInboundLink(), nullptr) << "peer evicts on our Close";
  EXPECT_EQ(fixture->mgr_a->RequestDropLink("nobody"), 0u);
}

// Shutdown tells every peer: the far side evicts on our Close at once — no clock advance, so not its
// alive timeout — instead of holding a dead link that counts against its max_links.
TEST(PeerLinkTest, CloseAllLinksEvictsThePeerAtOnce) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  fixture->PumpUntil([&] { return associated && fixture->mgr_b->FindConnectedInboundLink() != nullptr; });
  ASSERT_TRUE(associated);

  std::vector<LinkEvent> dropped;
  fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) {
    if (event.kind == LinkEvent::Kind::Dropped) {
      dropped.push_back(event);
    }
  });
  EXPECT_EQ(fixture->mgr_a->CloseAllLinks(), 1u);
  EXPECT_FALSE(fixture->mgr_a->IsConnected("bob")) << "inline, not at the next Tick";
  const int64_t before = fixture->clock->NowMs();
  for (int i = 0; i < 20 && fixture->mgr_b->FindConnectedInboundLink() != nullptr; ++i) {
    fixture->pump_b->Pump();
    fixture->pump_b->Tick();
  }
  EXPECT_EQ(fixture->clock->NowMs(), before);
  EXPECT_EQ(fixture->mgr_b->FindConnectedInboundLink(), nullptr) << "peer evicts on our Close";
  fixture->pump_a->Pump(); // deliver the posted drop event
  ASSERT_EQ(dropped.size(), 1u);
  EXPECT_EQ(dropped[0].reason, LinkDropReason::LocalShutdown);
  EXPECT_EQ(fixture->mgr_a->CloseAllLinks(), 0u);
}

// A server at max_links refuses new peers; a client that stops must free its slot so the next one
// gets in (back-to-back client runs filled a relay's 48 links and new dials timed
// out until the dead links aged out).
TEST(PeerLinkTest, ServerAtMaxLinksAdmitsANewPeerOnceTheLastOneClosed) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false, [](PeerLinkConfig& config) { config.max_links = 1; });
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  bool first = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { first = static_cast<bool>(result); });
  fixture->PumpUntil([&] { return first && fixture->mgr_b->FindConnectedInboundLink() != nullptr; });
  ASSERT_TRUE(first);
  fixture->mgr_a->CloseAllLinks(); // the first client exits; its Close reaches bob in the same
                                   // Pump as carol's handshake below

  // A second client from another address and identity.
  auto io_c = std::make_shared<adp::MemoryDatagramIo>(fixture->hub, adp::IpEndpoint::V4(10, 0, 0, 3, 3000));
  adp::Endpoint ep_c(io_c, fixture->clock);
  auto carol_keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(static_cast<bool>(carol_keys));
  MshIdentity carol;
  carol.ml_dsa_secret_key = std::move(carol_keys->secret_key);
  carol.ml_dsa_public_key = std::move(carol_keys->public_key);
  PeerLinkConfig config_c;
  config_c.peer_id_from_identity = [bob_pub = fixture->bob.ml_dsa_public_key](const ByteVector& pk) -> std::string {
    return pk == bob_pub ? "QmBob" : IdentityPublicKeyFingerprint(pk);
  };
  PeerLinkManager mgr_c(ep_c, carol, "QmCarol", config_c);
  EndpointPump pump_c(ep_c, mgr_c);
  ASSERT_TRUE(static_cast<bool>(mgr_c.RegisterEndpoint("bob", *bob_addr)));
  bool second = false;
  mgr_c.EnsureAssociation("bob", [&](LinkRoe result) { second = static_cast<bool>(result); });
  for (int i = 0; i < 200 && !second; ++i) {
    pump_c.Pump();
    fixture->pump_b->Pump();
    pump_c.Tick();
    fixture->pump_b->Tick();
  }
  EXPECT_TRUE(second) << "the stopped client's slot must be free without waiting out its alive timeout";
}

// The admission gate refuses a newcomer before any handshake work: its dial fails at once as a refusal (a busy host
// keeps its CPU for the links it has). Once the gate opens, the same peer gets in.
TEST(PeerLinkTest, TheAdmissionGateRefusesANewcomerBeforeTheHandshake) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false);
  ASSERT_TRUE(static_cast<bool>(fixture));
  bool admit = false;
  fixture->mgr_b->SetInboundAdmission([&admit] { return admit; });
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  std::optional<bool> first;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { first = static_cast<bool>(result); });
  fixture->PumpUntil([&] { return first.has_value(); });
  ASSERT_TRUE(first.has_value()) << "a refused dial ends at once, not at its timeout";
  EXPECT_FALSE(*first);
  EXPECT_GE(fixture->mgr_b->InboundRefusedByAdmission(), 1u);
  EXPECT_EQ(fixture->mgr_b->FindConnectedInboundLink(), nullptr);

  admit = true;
  fixture->mgr_a->ClearDialBackoff("bob"); // the refusal started a dial backoff (steady clock, from 1 s)
  std::optional<bool> second;
  std::string second_error;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) {
    second = static_cast<bool>(result);
    if (!result) {
      second_error = result.error().message;
    }
  });
  fixture->PumpUntil([&] { return second.has_value() && fixture->mgr_b->FindConnectedInboundLink() != nullptr; });
  EXPECT_TRUE(second.value_or(false)) << "an open gate lets the same peer in: " << second_error;
}

// A dropped link destroys its mux: channel sessions bound to it must hear "link-dropped" and forget
// the mux — they used to keep a dangling pointer and write / unbind through it (UAF, SIGSEGV).
TEST(PeerLinkTest, DroppedLinkClosesItsChannelSessions) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  fixture->mgr_b->SetProtocolHandler("/served/1", [](LinkHandle, const std::string&, uint32_t) {});
  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  fixture->PumpUntil([&] { return associated && fixture->mgr_b->FindConnectedInboundLink() != nullptr; });
  ASSERT_TRUE(associated);

  std::optional<uint32_t> id;
  fixture->mgr_a->OpenChannel("bob", "/served/1", ControlJsonChannelPolicy(), [&](ChannelRoe ch) {
    if (ch.isOk()) {
      id = ch.value();
    }
  });
  fixture->PumpUntil([&] {
    auto* link = fixture->mgr_a->FindLink("bob");
    return id && link && link->Mux() && link->Mux()->State(*id) == ChannelState::Open;
  });
  ASSERT_TRUE(id.has_value());
  std::string closed_reason;
  auto session = fixture->mgr_a->BindChannel(
      "bob", *id, ControlJsonChannelPolicy(), [](Roe<std::vector<uint8_t>>) { return true; },
      [&](const ChannelEnd& end) { closed_reason = end.text; });
  ASSERT_NE(session, nullptr);

  const std::string bob_peer_id = fixture->mgr_a->FindLink("bob")->RemotePeerId();
  ASSERT_EQ(fixture->mgr_a->RequestDropLink(bob_peer_id), 1u);
  fixture->PumpBoth();
  ASSERT_FALSE(fixture->mgr_a->IsConnected("bob"));
  EXPECT_EQ(closed_reason, ChannelMux::kLinkDroppedReason);
  EXPECT_TRUE(session->IsClosed());
  EXPECT_FALSE(session->Send({1, 2, 3}).isOk()) << "no write through the destroyed mux";
  EXPECT_EQ(pp::amp::ChannelSessionAccess::Mux(*session), nullptr) << "the session forgot the destroyed mux";
  session.reset(); // destruction must not unbind through the destroyed mux either
}

// An inbound-channel handler binds on the link the channel came in on (its handle), not on whatever link
// the peer's id resolves to: with two links to one peer the id names the other one.
TEST(PeerLinkTest, InboundHandlerBindsOnTheLinkItsChannelCameIn) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  std::shared_ptr<ChannelSession> served;
  std::string got;
  LinkHandle inbound_link;
  fixture->mgr_b->SetProtocolHandler("/served/1", [&](LinkHandle link, const std::string&, uint32_t channel_id) {
    inbound_link = link;
    served = fixture->mgr_b->BindChannelOnLink(link, channel_id, ControlJsonChannelPolicy(),
                                               [&](Roe<std::vector<uint8_t>> frame) {
                                                 if (frame) {
                                                   got.assign(frame->begin(), frame->end());
                                                 }
                                                 return true;
                                               });
  });
  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  fixture->PumpUntil([&] { return associated; });
  ASSERT_TRUE(associated);
  std::optional<uint32_t> id;
  fixture->mgr_a->OpenChannel("bob", "/served/1", ControlJsonChannelPolicy(), [&](ChannelRoe ch) {
    if (ch.isOk()) {
      id = ch.value();
    }
  });
  fixture->PumpUntil([&] {
    auto* outbound = fixture->mgr_a->FindLink("bob");
    return id && served != nullptr && outbound && outbound->Mux() && outbound->Mux()->State(*id) == ChannelState::Open;
  });
  ASSERT_NE(served, nullptr) << "bound on the inbound link by its handle";
  auto client = fixture->mgr_a->BindChannel("bob", *id, ControlJsonChannelPolicy(),
                                            [](Roe<std::vector<uint8_t>>) { return true; });
  ASSERT_NE(client, nullptr);
  const std::string hello = "{\"hello\":1}";
  ASSERT_TRUE(client->Send(std::vector<uint8_t>(hello.begin(), hello.end())).isOk());
  fixture->PumpUntil([&] { return !got.empty(); });
  EXPECT_EQ(got, hello);

  LinkHandle stale = inbound_link;
  stale.generation += 1;
  EXPECT_EQ(fixture->mgr_b->BindChannelOnLink(stale, *id, ControlJsonChannelPolicy(),
                                              [](Roe<std::vector<uint8_t>>) { return true; }),
            nullptr)
      << "a handle that names no live link binds nothing";
}

// BurstDial leaves amp:burst:* records in the DialBook; inbound adopt must not take them as the new
// link's alias (dogfooding, 2026-09-24: an aborted punch key named a relay carrier link).
TEST(PeerLinkTest, InboundAdoptSkipsEphemeralBurstAlias) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  fixture->PumpUntil([&] { return associated && fixture->mgr_b->FindConnectedInboundLink() != nullptr; });
  ASSERT_TRUE(associated);
  const std::string alice_id = fixture->mgr_b->FindConnectedInboundLink()->RemotePeerId();
  ASSERT_FALSE(alice_id.empty());

  // Drop, then leave an aborted-punch style record for Alice in Bob's book.
  ASSERT_EQ(fixture->mgr_a->RequestDropLink("bob"), 1u);
  fixture->PumpUntil([&] { return fixture->mgr_b->FindConnectedInboundLink() == nullptr; });
  auto alice_ma = FormatAdpMultiaddr(fixture->addr_a, alice_id);
  ASSERT_TRUE(static_cast<bool>(alice_ma));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_b->RegisterEndpoint(
      std::string(kBurstDialKeyPrefix) + "0:" + pp::logging::LogId(alice_id), *alice_ma)));

  associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  fixture->PumpUntil([&] { return associated && fixture->mgr_b->FindConnectedInboundLink() != nullptr; });
  ASSERT_TRUE(associated);
  auto* inbound = fixture->mgr_b->FindConnectedInboundLink();
  ASSERT_NE(inbound, nullptr);
  EXPECT_FALSE(IsEphemeralDialKey(inbound->PeerKey())) << inbound->PeerKey();
}

TEST(PeerLinkTest, MarkWarmBeforeAssociationAppliesOnConnect) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  fixture->mgr_a->MarkWarm("bob");
  ASSERT_EQ(fixture->mgr_a->FindLink("bob"), nullptr);

  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  fixture->PumpUntil([&] { return associated; });
  ASSERT_TRUE(associated);
  auto* link = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(link, nullptr);
  EXPECT_EQ(link->GetKeepaliveTier(), KeepaliveTier::Warm);
}

TEST(PeerLinkTest, LinkEventsConnectedThenDeadDrop) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));

  std::vector<LinkEvent> events_a;
  std::vector<LinkEvent> events_b;
  fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) { events_a.push_back(event); });
  const auto id_b = fixture->mgr_b->AddLinkEventListener([&](const LinkEvent& event) { events_b.push_back(event); });

  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  fixture->PumpUntil([&] { return associated && fixture->mgr_b->FindConnectedInboundLink() != nullptr; });
  ASSERT_TRUE(associated);

  ASSERT_EQ(events_a.size(), 1u);
  EXPECT_EQ(events_a[0].kind, LinkEvent::Kind::Connected);
  EXPECT_EQ(events_a[0].dial_key, "bob");
  EXPECT_TRUE(events_a[0].outbound);
  EXPECT_EQ(events_a[0].transport, TransportClass::Adp);
  EXPECT_FALSE(events_a[0].peer_id.empty());
  ASSERT_TRUE(events_a[0].remote.has_value());
  EXPECT_EQ(*events_a[0].remote, fixture->addr_b);
  ASSERT_EQ(events_b.size(), 1u);
  EXPECT_EQ(events_b[0].kind, LinkEvent::Kind::Connected);
  EXPECT_FALSE(events_b[0].outbound);
  EXPECT_FALSE(events_a[0].unasked) << "an outbound link is never unasked";
  EXPECT_TRUE(events_b[0].unasked) << "b's socket had sent nothing to a: a reached it unasked";
  // Inbound dial key = "inbound:" + assoc id as lowercase hex (was '0'+nibble → ":;<=>?").
  ASSERT_EQ(events_b[0].dial_key.size(), std::string("inbound:").size() + 2 * adp::kAssocIdBytes);
  EXPECT_EQ(events_b[0].dial_key.rfind("inbound:", 0), 0u);
  EXPECT_EQ(events_b[0].dial_key.find_first_not_of("0123456789abcdef", 8), std::string::npos) << events_b[0].dial_key;
  fixture->mgr_b->RemoveLinkEventListener(id_b);

  // Cold link, no traffic past kAliveTimeoutMs → Tick evicts it as dead.
  fixture->clock->Advance(adp::kAliveTimeoutMs + 1000);
  fixture->pump_a->Tick();
  ASSERT_EQ(events_a.size(), 2u);
  EXPECT_EQ(events_a[1].kind, LinkEvent::Kind::Dropped);
  EXPECT_EQ(events_a[1].reason, LinkDropReason::ConnectionDead);
  EXPECT_TRUE(events_a[1].was_connected);
  EXPECT_EQ(events_a[1].handle, events_a[0].handle);
  EXPECT_GE(events_a[1].last_rx_age_ms, adp::kAliveTimeoutMs);
  EXPECT_EQ(events_b.size(), 1u) << "removed listener must not fire";
}

namespace {

/** A hot A→B link on a lossy fixture (losses off). Returns A's link handle. */
LinkHandle ConnectHotLink(PeerLinkFixture& f) {
  auto bob_addr = FormatAdpMultiaddr(f.addr_b, "QmBob");
  EXPECT_TRUE(static_cast<bool>(bob_addr));
  EXPECT_TRUE(static_cast<bool>(f.mgr_a->RegisterEndpoint("bob", *bob_addr)));
  bool associated = false;
  f.mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  f.PumpUntil([&] { return associated && f.mgr_b->FindConnectedInboundLink() != nullptr; });
  EXPECT_TRUE(associated);
  f.mgr_a->MarkHot("bob");
  for (int i = 0; i < 10; ++i) { // settle: nothing of the handshake still in flight
    f.clock->Advance(100);
    f.PumpBoth();
  }
  auto* link = f.mgr_a->FindLink("bob");
  EXPECT_NE(link, nullptr);
  return link ? link->Handle() : LinkHandle{};
}

/** A best-effort channel from alice to bob on the hot link (media rides one): its id, once open. */
std::optional<uint32_t> OpenBestEffort(PeerLinkFixture& f) {
  std::optional<uint32_t> channel;
  bool done = false;
  f.mgr_a->OpenChannel("bob", "/test/media/1.0.0", CallMediaChannelPolicy(), [&](ChannelRoe ch) {
    if (ch.isOk()) {
      channel = ch.value();
    }
    done = true;
  });
  f.PumpUntil([&] {
    auto* link = f.mgr_a->FindLink("bob");
    return done && (!channel || (link && link->Mux() && link->Mux()->State(*channel) == ChannelState::Open));
  });
  return channel;
}

/** Alice sends a frame every 100 ms for `ms`; how long it ran before the link to bob dropped (or `ms` + 100). */
int SendUntilDropped(PeerLinkFixture& f, const uint32_t channel, const LinkHandle handle, const int ms,
                     std::vector<LinkEvent>& events) {
  int elapsed = 0;
  for (; elapsed <= ms; elapsed += 100) {
    for (const auto& event : events) {
      if (event.kind == LinkEvent::Kind::Dropped && event.handle == handle) {
        return elapsed;
      }
    }
    if (auto* link = f.mgr_a->FindLink("bob"); link && link->Mux()) {
      (void)link->Mux()->SendData(channel, std::vector<uint8_t>(200, 7));
    }
    f.clock->Advance(100);
    f.PumpBoth();
  }
  return elapsed;
}

} // namespace

// A network change probes every ADP link; one whose peer no longer answers is evicted after the
// grace (2 s) — not after its hot liveness window (50 s here).
TEST(PeerLinkTest, NetworkChangeEvictsASilentLinkWithinTheGrace) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(/*lossy=*/true);
  ASSERT_TRUE(static_cast<bool>(fixture));
  const LinkHandle handle = ConnectHotLink(*fixture);
  std::vector<LinkEvent> events;
  fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) { events.push_back(event); });

  fixture->lossy_b->SetDropRate(1.0); // B's replies no longer reach A
  // Without a network change, 10 s of silence is well inside the hot window.
  for (int i = 0; i < 20; ++i) {
    fixture->clock->Advance(500);
    fixture->PumpBoth();
  }
  ASSERT_NE(fixture->mgr_a->FindLink("bob"), nullptr) << "hot link survives 10 s of silence";

  EXPECT_EQ(fixture->mgr_a->OnNetworkChanged(), 1u);
  bool dropped = false;
  int elapsed_ms = 0;
  for (; elapsed_ms <= 3000 && !dropped; elapsed_ms += 100) {
    fixture->clock->Advance(100);
    fixture->PumpBoth();
    for (const auto& event : events) {
      dropped = dropped || (event.kind == LinkEvent::Kind::Dropped && event.handle == handle);
    }
  }
  ASSERT_TRUE(dropped) << "evicted within the grace";
  EXPECT_GE(elapsed_ms, 2000);
  EXPECT_LE(elapsed_ms, 2200);
  EXPECT_EQ(events.back().reason, LinkDropReason::NetworkChanged);
  EXPECT_STREQ(LinkDropReasonName(events.back().reason), "network-changed");
}

// A link whose peer answers the probe stays; it is no longer suspect.
TEST(PeerLinkTest, NetworkChangeKeepsALinkThatAnswers) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(/*lossy=*/true);
  ASSERT_TRUE(static_cast<bool>(fixture));
  const LinkHandle handle = ConnectHotLink(*fixture);

  EXPECT_EQ(fixture->mgr_a->OnNetworkChanged(), 1u);
  auto* link = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(link, nullptr);
  EXPECT_NE(link->SuspectSinceMs(), 0);
  for (int i = 0; i < 40; ++i) { // 4 s: twice the grace
    fixture->clock->Advance(100);
    fixture->PumpBoth();
  }
  link = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(link, nullptr) << "the peer echoed the probe";
  EXPECT_EQ(link->Handle(), handle);
  EXPECT_EQ(link->SuspectSinceMs(), 0);
  EXPECT_EQ(link->Phase(), PeerLinkPhase::Connected);
}

// Only the probe's echo clears suspicion: a lost first probe is resent within the grace.
TEST(PeerLinkTest, NetworkChangeResendsALostProbe) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(/*lossy=*/true);
  ASSERT_TRUE(static_cast<bool>(fixture));
  ConnectHotLink(*fixture);

  fixture->lossy_a->SetDropRate(1.0); // the first probe is lost
  EXPECT_EQ(fixture->mgr_a->OnNetworkChanged(), 1u);
  fixture->clock->Advance(100);
  fixture->PumpBoth();
  fixture->lossy_a->SetDropRate(0.0);
  for (int i = 0; i < 40; ++i) {
    fixture->clock->Advance(100);
    fixture->PumpBoth();
  }
  auto* link = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(link, nullptr) << "a resent probe got through";
  EXPECT_EQ(link->SuspectSinceMs(), 0);
}

// A link that sends and hears nothing back, whatever its tier, is probed after the unanswered-send window (15 s) and
// evicted as Unresponsive after the grace (2 s) — a peer that vanished while a relay forwards to it is let go in ~17 s,
// not after the hot window (50 s).
TEST(PeerLinkTest, AHotLinkWhoseSendsGoUnansweredIsEvictedAfterTheWindowAndTheGrace) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(/*lossy=*/true);
  ASSERT_TRUE(static_cast<bool>(fixture));
  const LinkHandle handle = ConnectHotLink(*fixture);
  const auto channel = OpenBestEffort(*fixture);
  ASSERT_TRUE(channel.has_value());
  std::vector<LinkEvent> events;
  fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) { events.push_back(event); });

  fixture->lossy_b->SetDropRate(1.0); // bob vanished: nothing of his reaches alice
  const int dropped_after = SendUntilDropped(*fixture, *channel, handle, 30000, events);
  EXPECT_GE(dropped_after, 15000 + 2000) << "not before the window and the grace";
  EXPECT_LE(dropped_after, 15000 + 2000 + 400);
  ASSERT_FALSE(events.empty());
  EXPECT_EQ(events.back().reason, LinkDropReason::Unresponsive);
}

// A peer that only receives keeps the link: it answers what it is sent (its receiver reports, or the probe's echo).
TEST(PeerLinkTest, ALinkThatSendsToALivePeerThatOnlyReceivesIsKept) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(/*lossy=*/true);
  ASSERT_TRUE(static_cast<bool>(fixture));
  const LinkHandle handle = ConnectHotLink(*fixture);
  const auto channel = OpenBestEffort(*fixture);
  ASSERT_TRUE(channel.has_value());
  std::vector<LinkEvent> events;
  fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) { events.push_back(event); });
  EXPECT_GT(SendUntilDropped(*fixture, *channel, handle, 30000, events), 30000) << "kept for 30 s of sending";
  auto* link = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(link, nullptr);
  EXPECT_EQ(link->Handle(), handle);
}

// An idle link's keepalive asks for an echo, so it is a send that expects an answer: a peer that let the link go (or
// vanished) is found within the unanswered-send window after the next keepalive, not after the tier's liveness window
// (5/2 × the cadence: 50 s hot, 150 s warm). A lab found a warm device behind a carrier's NAT half-linked for its whole
// window after its peer dropped it.
TEST(PeerLinkTest, AnIdleLinkWhoseKeepalivesGoUnansweredIsEvictedAsUnresponsive) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(/*lossy=*/true);
  ASSERT_TRUE(static_cast<bool>(fixture));
  const LinkHandle handle = ConnectHotLink(*fixture);
  std::vector<LinkEvent> events;
  fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) { events.push_back(event); });

  fixture->lossy_b->SetDropRate(1.0); // bob is gone: nothing of his reaches alice
  bool dropped = false;
  int elapsed_ms = 0;
  for (; elapsed_ms <= 60000 && !dropped; elapsed_ms += 100) {
    fixture->clock->Advance(100);
    fixture->PumpBoth();
    for (const auto& event : events) {
      dropped = dropped || (event.kind == LinkEvent::Kind::Dropped && event.handle == handle);
    }
  }
  ASSERT_TRUE(dropped);
  EXPECT_LE(elapsed_ms, 20000 + 15000 + 2000 + 400) << "the next keepalive, the window and the grace";
  EXPECT_LT(elapsed_ms, 50000) << "before the hot liveness window";
  EXPECT_EQ(events.back().reason, LinkDropReason::Unresponsive);
}

// An idle link to a live peer is kept: each keepalive's echo answers it.
TEST(PeerLinkTest, AnIdleLinkToALivePeerIsKept) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(/*lossy=*/true);
  ASSERT_TRUE(static_cast<bool>(fixture));
  const LinkHandle handle = ConnectHotLink(*fixture);
  for (int i = 0; i < 1200; ++i) { // 120 s: six keepalives
    fixture->clock->Advance(100);
    fixture->PumpBoth();
  }
  auto* link = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(link, nullptr);
  EXPECT_EQ(link->Handle(), handle);
  EXPECT_EQ(link->SuspectSinceMs(), 0);
}

// The window is the link's config (PeerLinkConfig::unanswered_send_window): shorter frees a vanished peer sooner.
TEST(PeerLinkTest, TheUnansweredSendWindowIsTunable) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(
      /*lossy=*/true, [](PeerLinkConfig& config) { config.unanswered_send_window = std::chrono::milliseconds{5000}; });
  ASSERT_TRUE(static_cast<bool>(fixture));
  const LinkHandle handle = ConnectHotLink(*fixture);
  const auto channel = OpenBestEffort(*fixture);
  ASSERT_TRUE(channel.has_value());
  std::vector<LinkEvent> events;
  fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) { events.push_back(event); });
  fixture->lossy_b->SetDropRate(1.0);
  const int dropped_after = SendUntilDropped(*fixture, *channel, handle, 20000, events);
  EXPECT_GE(dropped_after, 5000 + 2000);
  EXPECT_LE(dropped_after, 5000 + 2000 + 400);
}

// The sender's own network gone for 8 s while it sends (a tunnel, a slow handover): inside the window, the link rides
// through and carries on once the network is back — no redial, at either end.
TEST(PeerLinkTest, AShortOutageWhileSendingIsRiddenThrough) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(/*lossy=*/true);
  ASSERT_TRUE(static_cast<bool>(fixture));
  const LinkHandle handle = ConnectHotLink(*fixture);
  const auto channel = OpenBestEffort(*fixture);
  ASSERT_TRUE(channel.has_value());
  std::vector<LinkEvent> events;
  fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) { events.push_back(event); });
  fixture->lossy_a->SetDropRate(1.0); // nothing either way for 8 s
  fixture->lossy_b->SetDropRate(1.0);
  EXPECT_GT(SendUntilDropped(*fixture, *channel, handle, 8000, events), 8000) << "kept through the outage";
  fixture->lossy_a->SetDropRate(0.0);
  fixture->lossy_b->SetDropRate(0.0);
  EXPECT_GT(SendUntilDropped(*fixture, *channel, handle, 20000, events), 20000) << "and after it";
  auto* link = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(link, nullptr);
  EXPECT_EQ(link->Handle(), handle);
  EXPECT_NE(fixture->mgr_b->FindConnectedInboundLink(), nullptr) << "bob kept his end too";
}

// Off (PeerLinkConfig::probe_unanswered_sends): a hot link keeps its own window, as before.
TEST(PeerLinkTest, UnansweredSendsAreNotProbedWhenTurnedOff) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture =
      PeerLinkFixture::Create(/*lossy=*/true, [](PeerLinkConfig& config) { config.probe_unanswered_sends = false; });
  ASSERT_TRUE(static_cast<bool>(fixture));
  const LinkHandle handle = ConnectHotLink(*fixture);
  const auto channel = OpenBestEffort(*fixture);
  ASSERT_TRUE(channel.has_value());
  std::vector<LinkEvent> events;
  fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) { events.push_back(event); });
  fixture->lossy_b->SetDropRate(1.0);
  EXPECT_GT(SendUntilDropped(*fixture, *channel, handle, 30000, events), 30000) << "inside the hot window";
}

// VerifyLink: a link whose peer is gone is evicted as Unresponsive within the grace, and the
// caller hears `false` — instead of trusting it until its liveness window ends.
TEST(PeerLinkTest, VerifyLinkEvictsASilentLinkAndSaysSo) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(/*lossy=*/true);
  ASSERT_TRUE(static_cast<bool>(fixture));
  const LinkHandle handle = ConnectHotLink(*fixture);
  std::vector<LinkEvent> events;
  fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) { events.push_back(event); });

  fixture->lossy_b->SetDropRate(1.0); // B is gone
  for (int i = 0; i < 10; ++i) {      // 5 s of silence: still Connected (hot window)
    fixture->clock->Advance(500);
    fixture->PumpBoth();
  }
  std::optional<bool> alive;
  fixture->mgr_a->VerifyLink("bob", std::chrono::milliseconds(3000), [&](bool ok) { alive = ok; });
  int elapsed_ms = 0;
  for (; elapsed_ms <= 3000 && !alive; elapsed_ms += 100) {
    fixture->clock->Advance(100);
    fixture->PumpBoth();
  }
  ASSERT_TRUE(alive.has_value()) << "answered within the grace";
  EXPECT_FALSE(*alive);
  EXPECT_LE(elapsed_ms, 2200);
  ASSERT_FALSE(events.empty());
  EXPECT_EQ(events.back().handle, handle);
  EXPECT_EQ(events.back().reason, LinkDropReason::Unresponsive);
  EXPECT_STREQ(LinkDropReasonName(events.back().reason), "unresponsive");
}

// A link heard from lately answers at once; a quiet one that echoes the probe answers true and stays.
TEST(PeerLinkTest, VerifyLinkKeepsALinkThatAnswers) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(/*lossy=*/true);
  ASSERT_TRUE(static_cast<bool>(fixture));
  const LinkHandle handle = ConnectHotLink(*fixture);

  std::optional<bool> recent;
  fixture->mgr_a->VerifyLink("bob", std::chrono::seconds(60), [&](bool ok) { recent = ok; });
  fixture->PumpBoth();
  ASSERT_TRUE(recent.has_value()) << "heard from within the window: no probe needed";
  EXPECT_TRUE(*recent);

  std::optional<bool> probed;
  fixture->mgr_a->VerifyLink("bob", std::chrono::milliseconds(0), [&](bool ok) { probed = ok; });
  for (int i = 0; i < 20 && !probed; ++i) {
    fixture->clock->Advance(100);
    fixture->PumpBoth();
  }
  ASSERT_TRUE(probed.has_value());
  EXPECT_TRUE(*probed);
  auto* link = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(link, nullptr);
  EXPECT_EQ(link->Handle(), handle);
  EXPECT_EQ(link->SuspectSinceMs(), 0);

  std::optional<bool> none;
  fixture->mgr_a->VerifyLink("nobody", std::chrono::milliseconds(0), [&](bool ok) { none = ok; });
  fixture->PumpBoth();
  ASSERT_TRUE(none.has_value());
  EXPECT_FALSE(*none) << "no Connected link";
}

TEST(AmpRuntimeTest, PumpDrivesAssociationRoundTrip) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created));
  auto harness = std::move(*created);

  ASSERT_TRUE(static_cast<bool>(harness->mgr_a().RegisterEndpoint("b", harness->ma_b)));
  ASSERT_TRUE(static_cast<bool>(harness->mgr_b().RegisterEndpoint("a", harness->ma_a)));

  bool associated = false;
  harness->mgr_a().EnsureAssociation("b", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  harness->PumpUntil([&] {
    return associated && harness->mgr_a().IsConnected("b") && harness->mgr_b().FindLinkByPeerId(harness->peer_id_a);
  });

  EXPECT_TRUE(associated);
  EXPECT_TRUE(harness->mgr_a().IsConnected("b"));
  auto* inbound_on_b = harness->mgr_b().FindLinkByPeerId(harness->peer_id_a);
  ASSERT_NE(inbound_on_b, nullptr);
  EXPECT_EQ(inbound_on_b->RemotePeerId(), harness->peer_id_a);
  EXPECT_EQ(inbound_on_b->PeerKey(), "a");
}

// Stopping a runtime is a goodbye, not a silence: the peer drops our link without waiting it out.
// The walks (io ticks, the link and connection sweeps) run on the housekeeping cadence, not every round: a walk
// per round cost a busy node its links times its datagram rate (a stress lab, 2026-11-07). 0: every round.
TEST(AmpRuntimeTest, HousekeepingRunsOnItsCadenceNotEveryRound) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created));
  auto harness = std::move(*created);
  int ticks = 0;
  const auto id = harness->runtime_a->AddIoTick([&ticks] { ++ticks; });
  for (int i = 0; i < 50; ++i) {
    harness->runtime_a->Pump();
  }
  EXPECT_EQ(ticks, 1) << "fifty rounds within one interval: one walk";
  harness->clock->Advance(kDefaultHousekeepingInterval.count());
  harness->runtime_a->Pump();
  EXPECT_EQ(ticks, 2) << "the next interval: the next walk";
  harness->runtime_a->SetHousekeepingInterval(std::chrono::milliseconds{0});
  for (int i = 0; i < 5; ++i) {
    harness->runtime_a->Pump();
  }
  EXPECT_EQ(ticks, 7) << "0: every round";
  harness->runtime_a->RemoveIoTick(id);
}

// A Connected link whose connection closed is gone after one round, not at the next housekeeping walk (50 ms): a dial
// in between took the dead link and failed with "send on closed connection" (a host's
// redial after its peer silently dropped the link).
TEST(AmpRuntimeTest, AClosedConnectionsLinkGoesAtOnce) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created));
  auto harness = std::move(*created);
  ASSERT_TRUE(static_cast<bool>(harness->mgr_a().RegisterEndpoint("b", harness->ma_b)));
  bool associated = false;
  harness->mgr_a().EnsureAssociation("b", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  harness->PumpUntil([&] { return associated; });
  ASSERT_TRUE(associated);
  auto* link = harness->mgr_a().FindLink("b");
  ASSERT_NE(link, nullptr);
  ASSERT_NE(link->ConnectionOrNull(), nullptr);
  harness->clock->Advance(kDefaultHousekeepingInterval.count()); // a walk just ran: the next is 50 ms away
  harness->PumpBoth();
  link->ConnectionOrNull()->Close();
  harness->runtime_a->Pump();
  harness->runtime_a->Tick();
  EXPECT_EQ(harness->mgr_a().FindLink("b"), nullptr) << "the closed link is still there until the next walk";
}

TEST(AmpRuntimeTest, StopClosesEveryLinkAndThePeerEvicts) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created));
  auto harness = std::move(*created);
  ASSERT_TRUE(static_cast<bool>(harness->mgr_a().RegisterEndpoint("b", harness->ma_b)));
  bool associated = false;
  harness->mgr_a().EnsureAssociation("b", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  harness->PumpUntil([&] { return associated && harness->mgr_b().FindLinkByPeerId(harness->peer_id_a); });
  ASSERT_NE(harness->mgr_b().FindLinkByPeerId(harness->peer_id_a), nullptr);

  harness->runtime_a->Stop();
  EXPECT_FALSE(harness->mgr_a().IsConnected("b"));
  // Twenty housekeeping rounds (the sweep that evicts a closed link runs on its cadence, not every round).
  for (int i = 0; i < 20 && harness->mgr_b().FindLinkByPeerId(harness->peer_id_a); ++i) {
    harness->clock->Advance(kDefaultHousekeepingInterval.count());
    harness->runtime_b->Pump();
    harness->runtime_b->Tick();
  }
  EXPECT_EQ(harness->mgr_b().FindLinkByPeerId(harness->peer_id_a), nullptr);
}

TEST(PeerLinkTest, InboundLinkRekeysToRegisteredAlias) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created));
  auto harness = std::move(*created);

  amp_test::AmpTestHarness& h = *harness;

  ASSERT_TRUE(static_cast<bool>(h.mgr_a().RegisterEndpoint("b", h.ma_b)));
  ASSERT_TRUE(static_cast<bool>(h.mgr_b().RegisterEndpoint("a", h.ma_a)));

  bool associated = false;
  h.mgr_a().EnsureAssociation("b", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  h.PumpUntil([&] { return associated; });
  ASSERT_TRUE(associated);

  auto* outbound = h.mgr_a().FindLink("b");
  ASSERT_NE(outbound, nullptr);
  EXPECT_EQ(outbound->RemotePeerId(), h.peer_id_b);

  auto* inbound = h.mgr_b().FindLink("a");
  ASSERT_NE(inbound, nullptr);
  EXPECT_EQ(inbound->RemotePeerId(), h.peer_id_a);
  EXPECT_FALSE(inbound->IsOutbound());

  EXPECT_EQ(h.mgr_b().FindLinkByPeerId(h.peer_id_a), inbound);
  EXPECT_EQ(h.mgr_a().FindLinkByPeerId(h.peer_id_b), outbound);
}

TEST(PeerLinkTest, CapabilityExchangeAfterAssociation) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created));
  auto harness = std::move(*created);
  amp_test::AmpTestHarness& h = *harness;

  h.mgr_a().SetLocalListenMultiaddrs({h.ma_a});
  h.mgr_a().SetAdvertisedProtocols({"/test/chat/1.0.0", "/test/circuit-relay/1.0.0"});
  h.mgr_b().SetLocalListenMultiaddrs({h.ma_b});
  h.mgr_b().SetAdvertisedProtocols({"/test/chat/1.0.0", "/test/media-relay/1.0.0"});

  int caps_a = 0;
  int caps_b = 0;
  CapabilityPayload seen_on_a;
  CapabilityPayload seen_on_b;
  h.mgr_a().SetCapabilityHandler([&](LinkHandle, const std::string&, const CapabilityPayload& remote) {
    ++caps_a;
    seen_on_a = remote;
  });
  h.mgr_b().SetCapabilityHandler([&](LinkHandle, const std::string&, const CapabilityPayload& remote) {
    ++caps_b;
    seen_on_b = remote;
  });

  ASSERT_TRUE(static_cast<bool>(h.mgr_a().RegisterEndpoint("b", h.ma_b)));
  ASSERT_TRUE(static_cast<bool>(h.mgr_b().RegisterEndpoint("a", h.ma_a)));

  bool associated = false;
  h.mgr_a().EnsureAssociation("b", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  h.PumpUntil([&] {
    return associated && caps_a > 0 && caps_b > 0 && h.mgr_a().FindLink("b") &&
           h.mgr_a().FindLink("b")->RemoteCapability() && h.mgr_b().FindLink("a") &&
           h.mgr_b().FindLink("a")->RemoteCapability();
  });

  ASSERT_TRUE(associated);
  EXPECT_EQ(caps_a, 1);
  EXPECT_EQ(caps_b, 1);

  auto* outbound = h.mgr_a().FindLink("b");
  ASSERT_NE(outbound, nullptr);
  ASSERT_NE(outbound->RemoteCapability(), nullptr);
  EXPECT_EQ(outbound->RemoteCapability()->local_peer_id, h.peer_id_b);
  EXPECT_EQ(outbound->RemoteCapability()->listen_multiaddrs, std::vector<std::string>{h.ma_b});
  EXPECT_EQ(outbound->RemoteCapability()->protocols,
            (std::vector<std::string>{"/test/chat/1.0.0", "/test/media-relay/1.0.0"}));

  auto* inbound = h.mgr_b().FindLink("a");
  ASSERT_NE(inbound, nullptr);
  ASSERT_NE(inbound->RemoteCapability(), nullptr);
  EXPECT_EQ(inbound->RemoteCapability()->local_peer_id, h.peer_id_a);
  EXPECT_EQ(inbound->RemoteCapability()->listen_multiaddrs, std::vector<std::string>{h.ma_a});
  EXPECT_EQ(inbound->RemoteCapability()->protocols,
            (std::vector<std::string>{"/test/chat/1.0.0", "/test/circuit-relay/1.0.0"}));

  EXPECT_EQ(seen_on_a.local_peer_id, h.peer_id_b);
  EXPECT_EQ(seen_on_b.local_peer_id, h.peer_id_a);
}

// Each side's capability offer tells the other its wire version, node version and features, and the product
// reads it by PeerId while the link is up.
TEST(PeerLinkTest, EachSideLearnsTheOthersVersionAndFeaturesOverChannelZero) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created));
  auto harness = std::move(*created);
  amp_test::AmpTestHarness& h = *harness;
  h.mgr_a().SetAdvertisedNodeInfo("4.1.0", {"hop_data_lane"});
  h.mgr_b().SetAdvertisedNodeInfo("4.2.0", {});

  ASSERT_TRUE(static_cast<bool>(h.mgr_a().RegisterEndpoint("b", h.ma_b)));
  bool associated = false;
  h.mgr_a().EnsureAssociation("b", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  h.PumpUntil(
      [&] { return associated && h.mgr_a().RemoteCapability(h.peer_id_b) && h.mgr_b().RemoteCapability(h.peer_id_a); });
  ASSERT_TRUE(associated);

  const auto on_a = h.mgr_a().RemoteCapability(h.peer_id_b);
  ASSERT_TRUE(on_a.has_value()) << "the dialer learned the responder's";
  EXPECT_EQ(on_a->amp_wire, adp::kWireVersion);
  EXPECT_EQ(on_a->node_version, "4.2.0");
  EXPECT_TRUE(on_a->features.empty());
  const auto on_b = h.mgr_b().RemoteCapability(h.peer_id_a);
  ASSERT_TRUE(on_b.has_value()) << "the responder learned the dialer's";
  EXPECT_EQ(on_b->node_version, "4.1.0");
  EXPECT_EQ(on_b->features, std::vector<std::string>{"hop_data_lane"});
  EXPECT_FALSE(h.mgr_a().RemoteCapability("QmNobody").has_value());
}

// An application's address-disclosure policy: ch0 carries our listen multiaddrs only to peers it
// allows; the rest of the capability (PeerId, protocols) goes to everyone.
TEST(PeerLinkTest, CapabilityOmitsListenAddrsForPeersTheDisclosurePolicyRefuses) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created));
  amp_test::AmpTestHarness& h = **created;
  h.mgr_a().SetLocalListenMultiaddrs({h.ma_a});
  h.mgr_b().SetLocalListenMultiaddrs({h.ma_b});
  h.mgr_a().SetAdvertisedProtocols({"/test/chat/1.0.0"});
  std::vector<std::string> asked;
  h.mgr_a().SetListenAddrDisclosure([&](const std::string& remote_peer_id) {
    asked.push_back(remote_peer_id);
    return false; // B may not learn A's addresses
  });
  ASSERT_TRUE(static_cast<bool>(h.mgr_a().RegisterEndpoint("b", h.ma_b)));

  bool associated = false;
  h.mgr_a().EnsureAssociation("b", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  h.PumpUntil([&] {
    auto* a_link = h.mgr_a().FindLink("b");
    auto* b_link = h.mgr_b().FindConnectedInboundLink();
    return associated && a_link && a_link->RemoteCapability() && b_link && b_link->RemoteCapability();
  });
  ASSERT_TRUE(associated);

  auto* on_b = h.mgr_b().FindConnectedInboundLink();
  ASSERT_NE(on_b, nullptr);
  ASSERT_NE(on_b->RemoteCapability(), nullptr);
  EXPECT_EQ(on_b->RemoteCapability()->local_peer_id, h.peer_id_a);
  EXPECT_TRUE(on_b->RemoteCapability()->listen_multiaddrs.empty()) << "B learned A's addresses over ch0";
  EXPECT_EQ(on_b->RemoteCapability()->protocols, std::vector<std::string>{"/test/chat/1.0.0"});
  EXPECT_EQ(asked, std::vector<std::string>{h.peer_id_b}) << "asked once, with the authenticated PeerId";

  auto* on_a = h.mgr_a().FindLink("b");
  ASSERT_NE(on_a, nullptr);
  EXPECT_EQ(on_a->RemoteCapability()->listen_multiaddrs, std::vector<std::string>{h.ma_b})
      << "B has no policy: it still shares";
}

TEST(PeerLinkTest, CapabilityIngestEnablesPeerIdDial) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created));
  auto harness = std::move(*created);
  amp_test::AmpTestHarness& h = *harness;

  // Only A knows how to dial B initially; B learns A's listen addr from ch0.
  h.mgr_a().SetLocalListenMultiaddrs({h.ma_a});
  h.mgr_b().SetLocalListenMultiaddrs({h.ma_b});
  h.ep_a->SetAcceptEnabled(true);

  ASSERT_TRUE(static_cast<bool>(h.mgr_a().RegisterEndpoint("b", h.ma_b)));
  // Intentionally do not RegisterEndpoint(peer_id_a) on B before caps.

  bool associated = false;
  h.mgr_a().EnsureAssociation("b", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  h.PumpUntil([&] {
    return associated && h.mgr_b().PreferredMultiaddr(h.peer_id_a).has_value() &&
           h.mgr_a().PreferredMultiaddr(h.peer_id_b).has_value();
  });
  ASSERT_TRUE(associated);

  auto learned_a = h.mgr_b().PreferredMultiaddr(h.peer_id_a);
  ASSERT_TRUE(learned_a.has_value());
  EXPECT_EQ(*learned_a, h.ma_a);

  auto learned_b = h.mgr_a().PreferredMultiaddr(h.peer_id_b);
  ASSERT_TRUE(learned_b.has_value());
  EXPECT_EQ(*learned_b, h.ma_b);

  // B can now EnsureAssociation by authenticated PeerId without a prior alias registration.
  bool b_assoc = false;
  std::string b_err;
  h.mgr_b().EnsureAssociation(h.peer_id_a, [&](LinkRoe result) {
    b_assoc = static_cast<bool>(result);
    if (!result) {
      b_err = result.error().message;
    }
  });
  h.PumpUntil([&] { return b_assoc || !b_err.empty(); });
  // Already connected via inbound adopt/rekey — EnsureAssociation should succeed immediately.
  EXPECT_TRUE(b_assoc) << b_err;
  EXPECT_TRUE(h.mgr_b().IsConnected(h.peer_id_a));
}

// A026's glare rule (the higher PeerId keeps its outbound link) settles two links set up at once, both alive. A
// silent existing link is no glare: the peer that dialed again lost it (restarted, a new socket), and its new session
// wins. The stale outbound link once kept a restarted caller's every redial out until its liveness window ended, so
// the call could not connect (an app lab: a caller restarting mid call, 2026-11-11).
TEST(DualDialElectorTest, GlareKeepsTheHigherPeersOutboundLinkButASilentLinkLoses) {
  using Facts = DualDialElector::Facts;
  const auto wins = [](const bool existing_out, const bool candidate_out, const bool above, const bool silent) {
    Facts facts;
    facts.existing_outbound = existing_out;
    facts.candidate_outbound = candidate_out;
    facts.local_above_remote = above;
    facts.existing_silent = silent;
    return DualDialElector::CandidateWins(facts);
  };
  // Glare, both alive.
  EXPECT_FALSE(wins(true, false, true, false)) << "the higher peer keeps its outbound link";
  EXPECT_TRUE(wins(false, true, true, false)) << "the higher peer's new outbound replaces an inbound";
  EXPECT_TRUE(wins(true, false, false, false)) << "the lower peer yields its outbound to the higher's dial";
  EXPECT_FALSE(wins(false, true, false, false)) << "the lower peer keeps the higher's inbound";
  EXPECT_TRUE(wins(false, false, true, false)) << "two inbound: the newer";
  EXPECT_TRUE(wins(false, false, false, false)) << "two inbound: the newer";
  // A silent existing link loses whatever the glare rule says.
  for (const bool existing_out : {false, true}) {
    for (const bool candidate_out : {false, true}) {
      for (const bool above : {false, true}) {
        EXPECT_TRUE(wins(existing_out, candidate_out, above, true))
            << "existing_out=" << existing_out << " candidate_out=" << candidate_out << " above=" << above;
      }
    }
  }
}

TEST(PeerLinkTest, DualDialElectsOneConnectedLinkPerPeerId) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created));
  auto harness = std::move(*created);
  amp_test::AmpTestHarness& h = *harness;

  // Both peers accept so simultaneous A↔B dials can complete.
  h.ep_a->SetAcceptEnabled(true);
  h.ep_b->SetAcceptEnabled(true);

  ASSERT_TRUE(static_cast<bool>(h.mgr_a().RegisterEndpoint("b", h.ma_b)));
  ASSERT_TRUE(static_cast<bool>(h.mgr_b().RegisterEndpoint("a", h.ma_a)));

  bool assoc_a = false;
  bool assoc_b = false;
  int done_a = 0;
  int done_b = 0;
  std::string err_a;
  std::string err_b;
  h.mgr_a().EnsureAssociation("b", [&](LinkRoe result) {
    assoc_a = result.isOk();
    if (!assoc_a) {
      err_a = result.error().message;
    }
    ++done_a;
  });
  h.mgr_b().EnsureAssociation("a", [&](LinkRoe result) {
    assoc_b = result.isOk();
    if (!assoc_b) {
      err_b = result.error().message;
    }
    ++done_b;
  });

  h.PumpUntil([&] {
    return done_a > 0 && done_b > 0 && h.mgr_a().CountConnectedLinksForPeerId(h.peer_id_b) == 1 &&
           h.mgr_b().CountConnectedLinksForPeerId(h.peer_id_a) == 1 &&
           h.mgr_a().FindLinkByPeerId(h.peer_id_b) != nullptr && h.mgr_b().FindLinkByPeerId(h.peer_id_a) != nullptr;
  });

  EXPECT_EQ(done_a, 1);
  EXPECT_EQ(done_b, 1);
  EXPECT_TRUE(assoc_a) << err_a;
  EXPECT_TRUE(assoc_b) << err_b;
  EXPECT_EQ(h.mgr_a().CountConnectedLinksForPeerId(h.peer_id_b), 1u);
  EXPECT_EQ(h.mgr_b().CountConnectedLinksForPeerId(h.peer_id_a), 1u);

  auto* link_a = h.mgr_a().FindLinkByPeerId(h.peer_id_b);
  auto* link_b = h.mgr_b().FindLinkByPeerId(h.peer_id_a);
  ASSERT_NE(link_a, nullptr);
  ASSERT_NE(link_b, nullptr);
  EXPECT_EQ(link_a->Phase(), PeerLinkPhase::Connected);
  EXPECT_EQ(link_b->Phase(), PeerLinkPhase::Connected);

  // FindLinkByPeerId remains stable across extra pumps (alias may already be dial key).
  for (int i = 0; i < 10; ++i) {
    h.PumpBoth();
  }
  EXPECT_EQ(h.mgr_a().FindLinkByPeerId(h.peer_id_b), link_a);
  EXPECT_EQ(h.mgr_b().FindLinkByPeerId(h.peer_id_a), link_b);
  EXPECT_EQ(h.mgr_a().CountConnectedLinksForPeerId(h.peer_id_b), 1u);
  EXPECT_EQ(h.mgr_b().CountConnectedLinksForPeerId(h.peer_id_a), 1u);
  EXPECT_TRUE(h.mgr_a().IsConnected("b"));
  EXPECT_TRUE(h.mgr_b().IsConnected("a"));
}

TEST(AmpStackTest, CreateAndAssociateViaStacks) {
  ASSERT_GE(sodium_init(), 0);

  auto clock = std::make_shared<adp::VirtualClock>(1'000'000);
  auto hub = adp::MemoryDatagramIo::MakeHub();
  const auto addr_a = adp::IpEndpoint::V4(10, 0, 0, 1, 1000);
  const auto addr_b = adp::IpEndpoint::V4(10, 0, 0, 2, 2000);
  auto io_a = std::make_shared<adp::MemoryDatagramIo>(hub, addr_a);
  auto io_b = std::make_shared<adp::MemoryDatagramIo>(hub, addr_b);

  auto alice_keys = crypto::MlDsa::GenerateKeyPair();
  auto bob_keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(static_cast<bool>(alice_keys));
  ASSERT_TRUE(static_cast<bool>(bob_keys));

  MshIdentity alice;
  alice.ml_dsa_secret_key = std::move(alice_keys->secret_key);
  alice.ml_dsa_public_key = std::move(alice_keys->public_key);
  MshIdentity bob;
  bob.ml_dsa_secret_key = std::move(bob_keys->secret_key);
  bob.ml_dsa_public_key = std::move(bob_keys->public_key);

  auto peer_a = amp_test::DeriveTestPeerId(alice.ml_dsa_public_key);
  auto peer_b = amp_test::DeriveTestPeerId(bob.ml_dsa_public_key);
  ASSERT_TRUE(static_cast<bool>(peer_a));
  ASSERT_TRUE(static_cast<bool>(peer_b));

  AmpStack::Config cfg_a;
  cfg_a.identity = alice;
  cfg_a.local_peer_id = *peer_a;
  cfg_a.link_config = amp_test::AmpTestLinkConfig();
  AmpStack::Config cfg_b;
  cfg_b.identity = bob;
  cfg_b.local_peer_id = *peer_b;
  cfg_b.link_config = amp_test::AmpTestLinkConfig();

  auto stack_a = AmpStack::Create(io_a, clock, cfg_a);
  auto stack_b = AmpStack::Create(io_b, clock, cfg_b);
  ASSERT_TRUE(static_cast<bool>(stack_a));
  ASSERT_TRUE(static_cast<bool>(stack_b));
  (*stack_a)->Start();
  (*stack_b)->Start();
  (*stack_b)->Runtime().SetAcceptInbound(true);

  auto ma_b = FormatAdpMultiaddr(addr_b, *peer_b);
  ASSERT_TRUE(static_cast<bool>(ma_b));
  ASSERT_TRUE(static_cast<bool>((*stack_a)->Runtime().RegisterEndpoint("b", *ma_b)));

  bool associated = false;
  (*stack_a)->Runtime().EnsureAssociation("b", [&](LinkRoe result) { associated = static_cast<bool>(result); });
  for (size_t i = 0; i < 500 && !associated; ++i) {
    (*stack_a)->Pump();
    (*stack_b)->Pump();
    (*stack_a)->Tick();
    (*stack_b)->Tick();
  }
  EXPECT_TRUE(associated);
  EXPECT_TRUE((*stack_a)->Runtime().IsConnected("b"));
}

TEST(PeerLinkTest, EnsureAssociationOverMemoryIoIpv6) {
  ASSERT_GE(sodium_init(), 0);

  auto clock = std::make_shared<adp::VirtualClock>(1'000'000);
  auto hub = adp::MemoryDatagramIo::MakeHub();
  // Distinct documentation-prefix globals so Format/Parse round-trip is non-loopback.
  std::array<uint8_t, 16> bytes_a{};
  bytes_a[0] = 0x20;
  bytes_a[1] = 0x01;
  bytes_a[2] = 0x0d;
  bytes_a[3] = 0xb8;
  bytes_a[15] = 0x01;
  std::array<uint8_t, 16> bytes_b = bytes_a;
  bytes_b[15] = 0x02;
  const auto addr_a = adp::IpEndpoint::V6(bytes_a, 1000);
  const auto addr_b = adp::IpEndpoint::V6(bytes_b, 2000);

  auto io_a = std::make_shared<adp::MemoryDatagramIo>(hub, addr_a);
  auto io_b = std::make_shared<adp::MemoryDatagramIo>(hub, addr_b);
  auto ep_a = std::make_unique<adp::Endpoint>(io_a, clock);
  auto ep_b = std::make_unique<adp::Endpoint>(io_b, clock);
  ep_b->SetAcceptEnabled(true);

  auto alice_keys = crypto::MlDsa::GenerateKeyPair();
  auto bob_keys = crypto::MlDsa::GenerateKeyPair();
  ASSERT_TRUE(static_cast<bool>(alice_keys));
  ASSERT_TRUE(static_cast<bool>(bob_keys));
  MshIdentity alice;
  MshIdentity bob;
  alice.ml_dsa_secret_key = std::move(alice_keys->secret_key);
  alice.ml_dsa_public_key = std::move(alice_keys->public_key);
  bob.ml_dsa_secret_key = std::move(bob_keys->secret_key);
  bob.ml_dsa_public_key = std::move(bob_keys->public_key);

  PeerLinkConfig config_a;
  config_a.peer_id_from_identity = [bob_pub = bob.ml_dsa_public_key](const ByteVector& pk) -> std::string {
    return pk == bob_pub ? "QmBob6" : IdentityPublicKeyFingerprint(pk);
  };
  PeerLinkManager mgr_a(*ep_a, alice, "QmAlice6", config_a);
  PeerLinkManager mgr_b(*ep_b, bob, "QmBob6");
  EndpointPump pump_a(*ep_a, mgr_a);
  EndpointPump pump_b(*ep_b, mgr_b);

  auto bob_addr = FormatAdpMultiaddr(addr_b, "QmBob6");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  EXPECT_NE(bob_addr->find("/ip6/"), std::string::npos);
  ASSERT_TRUE(static_cast<bool>(mgr_a.RegisterEndpoint("bob", *bob_addr)));

  bool associated = false;
  std::string assoc_error;
  mgr_a.EnsureAssociation("bob", [&](LinkRoe result) {
    associated = result.isOk();
    if (!associated) {
      assoc_error = result.error().message;
    }
  });

  for (size_t i = 0; i < 500 && !(associated && mgr_b.FindConnectedInboundLink() != nullptr); ++i) {
    pump_a.Pump();
    pump_b.Pump();
    pump_a.Tick();
    pump_b.Tick();
  }

  EXPECT_TRUE(associated) << assoc_error;
  EXPECT_TRUE(mgr_a.IsConnected("bob"));
  ASSERT_NE(mgr_b.FindConnectedInboundLink(), nullptr);
}

TEST(DialBookTest, RegisterEndpointsKeepsOrderedCandidates) {
  DialBook book({});
  const std::string peer = "QmCand";
  const std::string bad = "/ip4/10.0.0.99/udp/1/adp/2/p2p/" + peer;
  const std::string good = "/ip4/10.0.0.1/udp/2/adp/2/p2p/" + peer;
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoints("k", {bad, good})));
  ASSERT_EQ(book.Find("k")->candidates.size(), 2u);
  EXPECT_EQ(book.Find("k")->multiaddr, bad);
  EXPECT_TRUE(book.AdvanceDialCandidate("k", {bad}));
  EXPECT_EQ(book.Find("k")->multiaddr, good);
  EXPECT_FALSE(book.AdvanceDialCandidate("k", {bad, good}));
  book.PromoteDialWinner("k", good);
  EXPECT_EQ(book.Find("k")->multiaddr, good);
  EXPECT_EQ(book.Find("k")->candidates.front(), good);
}

// The candidates replaced while one was dialled: its failure makes the new list's first candidate the active one.
TEST(DialBookTest, AFailureAfterAReplacedListGoesToItsFirstCandidate) {
  DialBook book({});
  const std::string peer = "QmCand";
  const std::string old_address = "/ip4/10.0.0.99/udp/1/adp/2/p2p/" + peer;
  const std::string first = "/ip4/10.0.0.1/udp/2/adp/2/p2p/" + peer;
  const std::string second = "/ip4/10.0.0.2/udp/3/adp/2/p2p/" + peer;
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoints("k", {old_address})));
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoints("k", {first, second})));
  EXPECT_TRUE(book.AdvanceDialCandidate("k", {old_address}));
  EXPECT_EQ(book.Find("k")->multiaddr, first);
  EXPECT_TRUE(book.AdvanceDialCandidate("k", {old_address, first}));
  EXPECT_EQ(book.Find("k")->multiaddr, second);
  EXPECT_FALSE(book.AdvanceDialCandidate("k", {old_address, first, second}));
}

// A list registered while a dial is out: the dial goes on to its first candidate not yet tried, wherever the list
// places the addresses tried. Every candidate tried ends the walk.
TEST(DialBookTest, AFailureGoesOnToTheFirstCandidateNotYetTried) {
  DialBook book({});
  const std::string peer = "QmCand";
  const std::string a = "/ip4/10.0.0.1/udp/1/adp/2/p2p/" + peer;
  const std::string b = "/ip4/10.0.0.2/udp/2/adp/2/p2p/" + peer;
  const std::string c = "/ip4/10.0.0.3/udp/3/adp/2/p2p/" + peer;
  const std::string d = "/ip4/10.0.0.4/udp/4/adp/2/p2p/" + peer;
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoints("k", {a, b, c})));
  ASSERT_TRUE(book.AdvanceDialCandidate("k", {a}));
  ASSERT_EQ(book.Find("k")->multiaddr, b);
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoints("k", {a, b, c}))); // the same list again, while b is dialled
  EXPECT_TRUE(book.AdvanceDialCandidate("k", {a, b}));
  EXPECT_EQ(book.Find("k")->multiaddr, c) << "b is not dialled twice, a not again";
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoints("k", {d, c}))); // the one dialled last, a new one first
  EXPECT_TRUE(book.AdvanceDialCandidate("k", {a, b, c}));
  EXPECT_EQ(book.Find("k")->multiaddr, d) << "the new first, not tried";
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoints("k", {c, a}))); // every one tried
  EXPECT_FALSE(book.AdvanceDialCandidate("k", {a, b, c, d}));
}

// A failed address the list names in another form: the dial goes on after it.
// AppendEndpoint: behind the candidates, unproven; the active address, the dial index, the backoff and the key's last
// use stay.
TEST(DialBookTest, AnAppendedAddressGoesBehindAndChangesNothingElse) {
  DialBook book({});
  const std::string peer = "QmCand";
  const std::string a = "/ip4/10.0.0.1/udp/1/adp/2/p2p/" + peer;
  const std::string b = "/ip4/10.0.0.2/udp/2/adp/2/p2p/" + peer;
  const std::string c = "/ip4/10.0.0.3/udp/3/adp/2/p2p/" + peer;
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoints("k", {a, b})));
  book.ArmBackoff("k");
  const auto used = book.Find("k")->used;
  const auto added = book.AppendEndpoint("k", c);
  ASSERT_TRUE(static_cast<bool>(added)) << added.error().message;
  EXPECT_TRUE(*added);
  EXPECT_EQ(book.Find("k")->candidates, (std::vector<std::string>{a, b, c}));
  EXPECT_EQ(book.Find("k")->multiaddr, a) << "the first still dialled first";
  EXPECT_EQ(book.Find("k")->dial_index, 0u);
  EXPECT_TRUE(book.BackoffRemaining("k", std::chrono::steady_clock::now()).has_value()) << "the backoff stays";
  EXPECT_EQ(book.Find("k")->used, used) << "not counted as a use";
  EXPECT_FALSE(book.IsProved("k", c)) << "unproven";
  // A dial under way goes on where it was, then to the appended address last.
  ASSERT_TRUE(book.AdvanceDialCandidate("k", {a}));
  ASSERT_EQ(book.Find("k")->multiaddr, b);
  const std::string d = "/ip4/10.0.0.4/udp/4/adp/2/p2p/" + peer;
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint("k", d)));
  EXPECT_EQ(book.Find("k")->multiaddr, b) << "the dial under way stays";
  EXPECT_TRUE(book.AdvanceDialCandidate("k", {a, b}));
  EXPECT_EQ(book.Find("k")->multiaddr, c);
  EXPECT_TRUE(book.AdvanceDialCandidate("k", {a, b, c}));
  EXPECT_EQ(book.Find("k")->multiaddr, d);
}

// AppendEndpoint on a key the book has not, the PeerId the address names: the only one.
TEST(DialBookTest, AnAddressAppendedToNoKeyIsItsOnlyOne) {
  DialBook book({});
  const std::string c = "/ip4/10.0.0.3/udp/3/adp/2/p2p/QmCand";
  const auto added = book.AppendEndpoint("QmCand", c);
  ASSERT_TRUE(static_cast<bool>(added)) << added.error().message;
  EXPECT_TRUE(*added);
  ASSERT_NE(book.Find("QmCand"), nullptr);
  EXPECT_EQ(book.Find("QmCand")->candidates, (std::vector<std::string>{c}));
  EXPECT_EQ(book.Find("QmCand")->multiaddr, c);
  EXPECT_EQ(book.Find("QmCand")->peer_id, "QmCand");
  EXPECT_FALSE(book.IsProved("QmCand", c));
}

// AppendEndpoint of an address the key holds as its own, in whichever form: held once, where it stands, still its own;
// nothing added to the candidates.
TEST(DialBookTest, AnAddressTheKeyHoldsAsItsOwnIsHeldOnceWhereItStands) {
  DialBook book({});
  const std::string a = "/ip4/10.0.0.1/udp/1/adp/2/p2p/QmCand";
  const std::string mapped = "/ip6/::ffff:10.0.0.1/udp/1/adp/2/p2p/QmCand";
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("k", a, AddressProof::Unproven)));
  for (const std::string& again : {a, mapped}) {
    const auto added = book.AppendEndpoint("k", again);
    ASSERT_TRUE(static_cast<bool>(added)) << again;
    EXPECT_EQ(*added, again == a) << again << ": held by the first, in either form";
  }
  EXPECT_EQ(book.Find("k")->candidates, (std::vector<std::string>{a}));
  EXPECT_EQ(book.Find("k")->holds, (std::vector<std::string>{a}));
  EXPECT_TRUE(book.Find("k")->appended.empty()) << "the key's own";
}

// What AppendEndpoint refuses, changing nothing: an empty key or address, one that does not parse, names no peer id or
// another than the key's, and a key whose candidates are full.
TEST(DialBookTest, AnAppendRefusesWhatItCannotBookBehind) {
  DialBook book({});
  const std::string a = "/ip4/10.0.0.1/udp/1/adp/2/p2p/QmCand";
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("k", a)));
  EXPECT_FALSE(static_cast<bool>(book.AppendEndpoint("", a))) << "an empty key";
  EXPECT_EQ(book.Find(""), nullptr);
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("", a))); // the book itself holds one; a caller refuses it
  EXPECT_FALSE(static_cast<bool>(book.AppendEndpoint("", "/ip4/10.0.0.5/udp/5/adp/2/p2p/QmCand"))) << "held, empty";
  EXPECT_EQ(book.Find("")->candidates, (std::vector<std::string>{a}));
  book.UnregisterEndpoint("");
  EXPECT_FALSE(static_cast<bool>(book.AppendEndpoint("k", ""))) << "an empty address";
  EXPECT_FALSE(static_cast<bool>(book.AppendEndpoint("k", "not a multiaddr")));
  EXPECT_FALSE(static_cast<bool>(book.AppendEndpoint("k", "/ip4/10.0.0.2/udp/2/adp/2"))) << "names no peer id";
  EXPECT_FALSE(static_cast<bool>(book.AppendEndpoint("k", "/ip4/10.0.0.2/udp/2/adp/2/p2p/QmOther")))
      << "names another peer";
  EXPECT_EQ(book.Find("k")->candidates, (std::vector<std::string>{a}));
  for (size_t i = 1; i < DialBook::kMaxCandidatesPerKey; ++i) {
    ASSERT_TRUE(
        static_cast<bool>(book.AppendEndpoint("k", "/ip4/10.0.1." + std::to_string(i) + "/udp/1/adp/2/p2p/QmCand")))
        << i;
  }
  ASSERT_EQ(book.Find("k")->candidates.size(), DialBook::kMaxCandidatesPerKey);
  EXPECT_FALSE(static_cast<bool>(book.AppendEndpoint("k", "/ip4/10.0.2.1/udp/1/adp/2/p2p/QmCand"))) << "full";
  EXPECT_EQ(book.Find("k")->candidates.size(), DialBook::kMaxCandidatesPerKey);
  EXPECT_EQ(book.Find("k")->candidates.front(), a) << "none let go for it";
}

// RemoveEndpoint takes back an appended address: the list as before it; the backoff and the key's last use stay.
TEST(DialBookTest, ARemovedAddressLeavesTheListAsItWas) {
  DialBook book({});
  const std::string peer = "QmCand";
  const std::string a = "/ip4/10.0.0.1/udp/1/adp/2/p2p/" + peer;
  const std::string b = "/ip4/10.0.0.2/udp/2/adp/2/p2p/" + peer;
  const std::string c = "/ip4/10.0.0.3/udp/3/adp/2/p2p/" + peer;
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoints("k", {a, b})));
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint("k", c)));
  book.ArmBackoff("k");
  const auto used = book.Find("k")->used;
  EXPECT_FALSE(book.RemoveEndpoint("k", "/ip4/10.0.0.9/udp/9/adp/2/p2p/" + peer)) << "not held";
  EXPECT_FALSE(book.RemoveEndpoint("other", c)) << "no such key";
  EXPECT_FALSE(book.RemoveEndpoint("", c)) << "an empty key";
  EXPECT_FALSE(book.RemoveEndpoint("k", "")) << "an empty address";
  EXPECT_FALSE(book.RemoveEndpoint("k", a)) << "registered, not appended";
  EXPECT_TRUE(book.RemoveEndpoint("k", "/ip6/::ffff:10.0.0.3/udp/3/adp/2/p2p/" + peer)) << "in another form";
  EXPECT_EQ(book.Find("k")->candidates, (std::vector<std::string>{a, b}));
  EXPECT_EQ(book.Find("k")->multiaddr, a);
  EXPECT_TRUE(book.BackoffRemaining("k", std::chrono::steady_clock::now()).has_value()) << "the backoff stays";
  EXPECT_EQ(book.Find("k")->used, used);
}

// RemoveEndpoint of an appended address registered since (put in front meanwhile), or proved since, drops its hold and
// leaves it, the key's own; a second finds no hold.
TEST(DialBookTest, ARemoveOfAnAddressRegisteredOrProvedSinceDropsItsHoldAndLeavesIt) {
  DialBook book({});
  const std::string peer = "QmCand";
  const std::string a = "/ip4/10.0.0.1/udp/1/adp/2/p2p/" + peer;
  const std::string c = "/ip4/10.0.0.3/udp/3/adp/2/p2p/" + peer;
  const std::string d = "/ip4/10.0.0.4/udp/4/adp/2/p2p/" + peer;
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("k", a, AddressProof::Unproven)));
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint("k", c)));
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("k", c, AddressProof::Unproven))); // in front meanwhile
  EXPECT_TRUE(book.RemoveEndpoint("k", c)) << "registered since: its hold dropped";
  EXPECT_FALSE(book.RemoveEndpoint("k", c)) << "no hold left";
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint("k", d)));
  const std::string mapped_d = "/ip6/::ffff:10.0.0.4/udp/4/adp/2/p2p/" + peer;
  book.PromoteDialWinner("k", mapped_d); // a dial of this host's completed there, in its mapped form: proved
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("k", c, AddressProof::Unproven)));
  ASSERT_TRUE(book.IsProvedAddress("k", d));
  EXPECT_TRUE(book.RemoveEndpoint("k", d)) << "proved, in another form: its hold dropped";
  EXPECT_FALSE(book.RemoveEndpoint("k", mapped_d)) << "no hold left";
  EXPECT_EQ(book.Find("k")->candidates, (std::vector<std::string>{c, mapped_d, a}));
}

// RemoveEndpoint of the address dialled next: the first is dialled next again. Of the key's only one: the key goes.
TEST(DialBookTest, ARemovedActiveAddressGivesTheFirstBackAndTheOnlyOneTakesItsKey) {
  DialBook book({});
  const std::string peer = "QmCand";
  const std::string a = "/ip4/10.0.0.1/udp/1/adp/2/p2p/" + peer;
  const std::string c = "/ip4/10.0.0.3/udp/3/adp/2/p2p/" + peer;
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("k", a, AddressProof::Unproven)));
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint("k", c)));
  ASSERT_TRUE(book.AdvanceDialCandidate("k", {a}));
  ASSERT_EQ(book.Find("k")->multiaddr, c);
  EXPECT_TRUE(book.RemoveEndpoint("k", c));
  EXPECT_EQ(book.Find("k")->candidates, (std::vector<std::string>{a}));
  EXPECT_EQ(book.Find("k")->multiaddr, a);
  EXPECT_EQ(book.Find("k")->dial_index, 0u);

  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, c)));
  EXPECT_TRUE(book.RemoveEndpoint(peer, c));
  EXPECT_FALSE(book.Contains(peer)) << "the key goes with its only address";
}

// An append to a key the book has not: refused when the address names no peer id; taken, the key is the one used last
// and the book's generation rises (a published view shows it).
TEST(DialBookTest, AnAppendToANewKeyNamesItsPeerAndIsTheOneUsedLast) {
  DialBook book({});
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("old", "/ip4/10.0.0.1/udp/1/adp/2/p2p/QmOld")));
  EXPECT_FALSE(static_cast<bool>(book.AppendEndpoint("QmNew", "/ip4/10.0.0.2/udp/2/adp/2"))) << "names no peer id";
  EXPECT_FALSE(book.Contains("QmNew"));
  const uint64_t generation = book.Generation();
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint("QmNew", "/ip4/10.0.0.2/udp/2/adp/2/p2p/QmNew")));
  EXPECT_EQ(book.Find("QmNew")->peer_id, "QmNew");
  EXPECT_GT(book.Generation(), generation);
  EXPECT_GT(book.Find("QmNew")->used, book.Find("old")->used);
}

// RemoveEndpoint of an address before the one dialled next leaves that one dialled next; of the one dialled next, in
// the middle, gives the first back (not the one after it).
TEST(DialBookTest, ARemovedAddressLeavesTheOneDialledNextOrGivesTheFirstBack) {
  DialBook book({});
  const std::string peer = "QmCand";
  const std::string a = "/ip4/10.0.0.1/udp/1/adp/2/p2p/" + peer;
  const std::string b = "/ip4/10.0.0.2/udp/2/adp/2/p2p/" + peer;
  const std::string c = "/ip4/10.0.0.3/udp/3/adp/2/p2p/" + peer;
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("k", a, AddressProof::Unproven)));
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint("k", b)));
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint("k", c)));
  ASSERT_TRUE(book.AdvanceDialCandidate("k", {a}));
  ASSERT_TRUE(book.AdvanceDialCandidate("k", {a, b}));
  ASSERT_EQ(book.Find("k")->multiaddr, c);
  EXPECT_TRUE(book.RemoveEndpoint("k", b));
  EXPECT_EQ(book.Find("k")->multiaddr, c) << "the one dialled next stays";
  EXPECT_EQ(book.Find("k")->dial_index, 1u);

  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint("k", b))); // a, c, b
  ASSERT_EQ(book.Find("k")->candidates, (std::vector<std::string>{a, c, b}));
  EXPECT_TRUE(book.RemoveEndpoint("k", c));
  EXPECT_EQ(book.Find("k")->multiaddr, a) << "the first again, not the one after it";
  EXPECT_EQ(book.Find("k")->dial_index, 0u);
}

// HeldAddress passes over an appended address: the active one when it is the key's own, else the key's first own one;
// none for a key with appended addresses alone, until one is registered.
TEST(DialBookTest, TheHeldAddressPassesOverAnAppendedOne) {
  DialBook book({});
  const std::string peer = "QmCand";
  const std::string a = "/ip4/10.0.0.1/udp/1/adp/2/p2p/" + peer;
  const std::string b = "/ip4/10.0.0.2/udp/2/adp/2/p2p/" + peer;
  const std::string c = "/ip4/10.0.0.3/udp/3/adp/2/p2p/" + peer;
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoints("k", {a, b}, AddressProof::Unproven)));
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint("k", c)));
  EXPECT_EQ(DialBook::HeldAddress(*book.Find("k")), a);
  ASSERT_TRUE(book.AdvanceDialCandidate("k", {a}));
  EXPECT_EQ(DialBook::HeldAddress(*book.Find("k")), b) << "the active one, the key's own";
  ASSERT_TRUE(book.AdvanceDialCandidate("k", {a, b}));
  ASSERT_EQ(book.Find("k")->multiaddr, c);
  EXPECT_EQ(DialBook::HeldAddress(*book.Find("k")), a) << "a dial at an appended one: the first of the key's own";

  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, c)));
  EXPECT_EQ(DialBook::HeldAddress(*book.Find(peer)), std::nullopt) << "appended alone";
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoints(peer, {c}, AddressProof::Unproven)));
  EXPECT_EQ(DialBook::HeldAddress(*book.Find(peer)), c) << "registered since";
}

// KeepEndpoint takes an appended address's mark, in whichever form it is named: the key's own from then on, and
// RemoveEndpoint takes it back no more. The list, the dial index and the backoff stay; nothing else is kept.
TEST(DialBookTest, AKeptAddressIsTheKeysOwnWhereItStands) {
  DialBook book({});
  const std::string peer = "QmCand";
  const std::string a = "/ip4/10.0.0.1/udp/1/adp/2/p2p/" + peer;
  const std::string c = "/ip4/10.0.0.3/udp/3/adp/2/p2p/" + peer;
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("k", a, AddressProof::Unproven)));
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint("k", c)));
  ASSERT_TRUE(book.AdvanceDialCandidate("k", {a}));
  ASSERT_EQ(book.Find("k")->multiaddr, c);
  book.ArmBackoff("k");
  EXPECT_FALSE(book.KeepEndpoint("k", a)) << "registered, not appended";
  EXPECT_FALSE(book.KeepEndpoint("other", c)) << "no such key";
  EXPECT_FALSE(book.KeepEndpoint("", c)) << "an empty key";
  EXPECT_FALSE(book.KeepEndpoint("k", "")) << "an empty address";
  EXPECT_FALSE(book.KeepEndpoint("k", "/ip4/10.0.0.9/udp/9/adp/2/p2p/" + peer)) << "not held";
  const uint64_t generation = book.Generation();
  EXPECT_TRUE(book.KeepEndpoint("k", "/ip6/::ffff:10.0.0.3/udp/3/adp/2/p2p/" + peer)) << "in another form";
  EXPECT_GT(book.Generation(), generation) << "a published view shows it";
  EXPECT_EQ(book.Find("k")->candidates, (std::vector<std::string>{a, c}));
  EXPECT_EQ(book.Find("k")->dial_index, 1u);
  EXPECT_TRUE(book.BackoffRemaining("k", std::chrono::steady_clock::now()).has_value()) << "the backoff stays";
  EXPECT_FALSE(book.IsProved("k", c)) << "kept, not proved";
  EXPECT_EQ(DialBook::HeldAddress(*book.Find("k")), c);
  EXPECT_FALSE(book.RemoveEndpoint("k", c)) << "kept";
  EXPECT_FALSE(book.KeepEndpoint("k", c)) << "kept once";
}

// An appended address the list let go (a registration in front of a full list) is not kept: nothing held there.
TEST(DialBookTest, AnAppendedAddressTheListLetGoIsNotKept) {
  DialBook book({});
  const std::string peer = "QmCand";
  const auto address = [&](const size_t i) { return "/ip4/10.0.1." + std::to_string(i) + "/udp/1/adp/2/p2p/" + peer; };
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("k", address(0), AddressProof::Unproven)));
  for (size_t i = 1; i < DialBook::kMaxCandidatesPerKey; ++i) {
    ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint("k", address(i)))) << i;
  }
  const std::string last = address(DialBook::kMaxCandidatesPerKey - 1);
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("k", "/ip4/10.0.2.1/udp/1/adp/2/p2p/" + peer)));
  ASSERT_EQ(book.Find("k")->candidates.size(), DialBook::kMaxCandidatesPerKey);
  ASSERT_NE(book.Find("k")->candidates.back(), last) << "let go";
  const uint64_t generation = book.Generation();
  EXPECT_FALSE(book.KeepEndpoint("k", last));
  EXPECT_EQ(book.Generation(), generation);
  EXPECT_TRUE(book.KeepEndpoint("k", address(1))) << "one the list holds";
}

// ForgetOwn keeps what AppendEndpoint added, marked, in its order, the first dialled next: the key's own addresses,
// its proved ones and nothing else go; its backoff and last use stay. Each appended address is then its own
// RemoveEndpoint's, and the last takes the key.
TEST(DialBookTest, AForgetOfTheKeysOwnKeepsItsAppendedAddresses) {
  const std::string peer = "QmCand";
  const std::string a = "/ip4/10.0.0.1/udp/1/adp/2/p2p/" + peer;
  const std::string b = "/ip4/10.0.0.2/udp/2/adp/2/p2p/" + peer;
  const std::string c = "/ip4/10.0.0.3/udp/3/adp/2/p2p/" + peer;
  const std::string d = "/ip4/10.0.0.4/udp/4/adp/2/p2p/" + peer;
  for (const bool two : {false, true}) {
    DialBook book({});
    ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoints(peer, {a, b}))) << two;
    ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, c))) << two;
    if (two) {
      ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, d)));
    }
    ASSERT_TRUE(book.AdvanceDialCandidate(peer, {a}));
    book.ArmBackoff(peer);
    const auto used = book.Find(peer)->used;
    const uint64_t generation = book.Generation();
    EXPECT_TRUE(book.ForgetOwn(peer)) << two;
    const auto kept = two ? std::vector<std::string>{c, d} : std::vector<std::string>{c};
    ASSERT_NE(book.Find(peer), nullptr) << two;
    EXPECT_EQ(book.Find(peer)->candidates, kept) << two;
    EXPECT_EQ(book.Find(peer)->appended, kept) << two << ": still marked";
    EXPECT_EQ(book.Find(peer)->multiaddr, c) << two << ": the first dialled next";
    EXPECT_EQ(book.Find(peer)->dial_index, 0u) << two;
    EXPECT_TRUE(book.Find(peer)->proved.empty()) << two;
    EXPECT_EQ(DialBook::HeldAddress(*book.Find(peer)), std::nullopt) << two;
    EXPECT_TRUE(book.BackoffRemaining(peer, std::chrono::steady_clock::now()).has_value()) << two << ": backoff stays";
    EXPECT_EQ(book.Find(peer)->used, used) << two;
    EXPECT_GT(book.Generation(), generation) << two << ": a published view shows it";
    if (two) {
      EXPECT_TRUE(book.RemoveEndpoint(peer, d));
      EXPECT_EQ(book.Find(peer)->candidates, std::vector<std::string>{c});
    }
    EXPECT_TRUE(book.RemoveEndpoint(peer, c)) << two;
    EXPECT_FALSE(book.Contains(peer)) << two << ": the last takes the key";
  }
}

// One address both booked and registered, in either order: a forget of the key's own leaves it, held by its append,
// and its RemoveEndpoint then takes it and the key.
TEST(DialBookTest, AnAddressBookedAndRegisteredStaysThroughAForget) {
  const std::string peer = "QmCand";
  const std::string x = "/ip4/10.0.0.9/udp/9/adp/2/p2p/" + peer;
  for (const bool booked_first : {true, false}) {
    DialBook book({});
    if (booked_first) {
      ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, x)));
      ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint(peer, x, AddressProof::Unproven)));
    } else {
      ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint(peer, x, AddressProof::Unproven)));
      ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, x)));
    }
    EXPECT_EQ(DialBook::HeldAddress(*book.Find(peer)), x) << booked_first << ": the key's own";
    (void)book.ForgetOwn(peer);
    EXPECT_TRUE(book.Contains(peer)) << booked_first << ": still held by its append";
    if (!book.Contains(peer)) {
      continue;
    }
    EXPECT_EQ(book.Find(peer)->multiaddr, x) << booked_first;
    EXPECT_EQ(DialBook::HeldAddress(*book.Find(peer)), std::nullopt) << booked_first << ": no longer the key's own";
    EXPECT_TRUE(book.RemoveEndpoint(peer, x)) << booked_first;
    EXPECT_FALSE(book.Contains(peer)) << booked_first;
  }
}

// One address X, held by an append, against each writer and remover of the book, in both orders where both exist
// (v10.4): whether X is a candidate, the key's own, held, where it stands, and what each call answers. The key holds
// its own address O first; `O2` is another of its own. Eviction: PeerLinkTest.AFullDialBookLetsAKeyGoWithItsAppended-
// Addresses. The 16-cut and the other-PeerId list: DialBookTest.AListKeepsAppendedAddressesOnlyWhileThereIsRoom and
// DialBookTest.ARegistrationCutsTheLastHeldOnlyAddressFirst.
TEST(DialBookTest, AnAddressHeldByAnAppendAgainstEachWriterAndRemover) {
  const std::string peer = "QmCand";
  const std::string o = "/ip4/10.0.0.1/udp/1/adp/2/p2p/" + peer;
  const std::string o2 = "/ip4/10.0.0.2/udp/2/adp/2/p2p/" + peer;
  const std::string x = "/ip4/10.0.0.9/udp/9/adp/2/p2p/" + peer;
  struct Want {
    bool candidate = true;
    bool own = false;
    bool held = true;
    int place = -1; // -1: not a candidate
    std::vector<bool> answers;
  };
  struct Cell {
    std::string name;
    std::function<std::vector<bool>(DialBook&)> calls; // the answers of the calls the cell names
    Want want;
  };
  const auto append = [&](DialBook& book) { return book.AppendEndpoint(peer, x).valueOr(false); };
  const auto registered = [&](DialBook& book) { (void)book.RegisterEndpoint(peer, x, AddressProof::Unproven); };
  const std::vector<Cell> cells = {
      {"append", [&](DialBook& b) { return std::vector<bool>{append(b)}; }, {true, false, true, 1, {true}}},
      {"append, register",
       [&](DialBook& b) {
         const bool a = append(b);
         registered(b);
         return std::vector<bool>{a};
       },
       {true, true, true, 0, {true}}},
      {"register, append",
       [&](DialBook& b) {
         registered(b);
         return std::vector<bool>{append(b)};
       },
       {true, true, true, 0, {true}}},
      {"append, list naming it",
       [&](DialBook& b) {
         const bool a = append(b);
         (void)b.RegisterEndpoints(peer, {x, o2}, AddressProof::Unproven);
         return std::vector<bool>{a};
       },
       {true, true, true, 0, {true}}},
      {"list naming it, append",
       [&](DialBook& b) {
         (void)b.RegisterEndpoints(peer, {x, o2}, AddressProof::Unproven);
         return std::vector<bool>{append(b)};
       },
       {true, true, true, 0, {true}}},
      {"append, list not naming it",
       [&](DialBook& b) {
         const bool a = append(b);
         (void)b.RegisterEndpoints(peer, {o2}, AddressProof::Unproven);
         return std::vector<bool>{a};
       },
       {true, false, true, 1, {true}}},
      {"append, the peer names it",
       [&](DialBook& b) {
         const bool a = append(b);
         b.IngestRemoteAddrs(peer, {x});
         return std::vector<bool>{a};
       },
       {true, true, true, 1, {true}}},
      {"append, the peer names another",
       [&](DialBook& b) {
         const bool a = append(b);
         b.IngestRemoteAddrs(peer, {o2});
         return std::vector<bool>{a};
       },
       {true, false, true, 2, {true}}},
      {"the peer names it, append",
       [&](DialBook& b) {
         b.IngestRemoteAddrs(peer, {x});
         return std::vector<bool>{append(b)};
       },
       {true, true, true, 1, {true}}},
      {"append, proved",
       [&](DialBook& b) {
         const bool a = append(b);
         b.PromoteDialWinner(peer, x);
         return std::vector<bool>{a};
       },
       {true, true, true, 0, {true}}},
      {"proved, append",
       [&](DialBook& b) {
         b.PromoteDialWinner(peer, x);
         return std::vector<bool>{append(b)};
       },
       {true, true, true, 0, {true}}},
      {"append, keep",
       [&](DialBook& b) {
         const bool a = append(b);
         return std::vector<bool>{a, b.KeepEndpoint(peer, x)};
       },
       {true, true, false, 1, {true, true}}},
      {"register, append, keep",
       [&](DialBook& b) {
         registered(b);
         const bool a = append(b);
         return std::vector<bool>{a, b.KeepEndpoint(peer, x)};
       },
       {true, true, false, 0, {true, true}}},
      {"register, keep (no hold)",
       [&](DialBook& b) {
         registered(b);
         return std::vector<bool>{b.KeepEndpoint(peer, x)};
       },
       {true, true, false, 0, {false}}},
      {"append, remove",
       [&](DialBook& b) {
         const bool a = append(b);
         return std::vector<bool>{a, b.RemoveEndpoint(peer, x)};
       },
       {false, false, false, -1, {true, true}}},
      {"append, remove, remove",
       [&](DialBook& b) {
         const bool a = append(b);
         const bool r = b.RemoveEndpoint(peer, x);
         return std::vector<bool>{a, r, b.RemoveEndpoint(peer, x)};
       },
       {false, false, false, -1, {true, true, false}}},
      {"register, append, remove",
       [&](DialBook& b) {
         registered(b);
         const bool a = append(b);
         return std::vector<bool>{a, b.RemoveEndpoint(peer, x)};
       },
       {true, true, false, 0, {true, true}}},
      {"append, register, remove",
       [&](DialBook& b) {
         const bool a = append(b);
         registered(b);
         return std::vector<bool>{a, b.RemoveEndpoint(peer, x)};
       },
       {true, true, false, 0, {true, true}}},
      {"append, forget",
       [&](DialBook& b) {
         const bool a = append(b);
         return std::vector<bool>{a, b.ForgetOwn(peer)};
       },
       {true, false, true, 0, {true, true}}},
      {"append, register, forget",
       [&](DialBook& b) {
         const bool a = append(b);
         registered(b);
         return std::vector<bool>{a, b.ForgetOwn(peer)};
       },
       {true, false, true, 0, {true, true}}},
      {"register, append, forget",
       [&](DialBook& b) {
         registered(b);
         const bool a = append(b);
         return std::vector<bool>{a, b.ForgetOwn(peer)};
       },
       {true, false, true, 0, {true, true}}},
      {"append, proved, forget",
       [&](DialBook& b) {
         const bool a = append(b);
         b.PromoteDialWinner(peer, x);
         return std::vector<bool>{a, b.ForgetOwn(peer)};
       },
       {true, false, true, 0, {true, true}}},
      {"append, forget, remove",
       [&](DialBook& b) {
         const bool a = append(b);
         const bool f = b.ForgetOwn(peer);
         return std::vector<bool>{a, f, b.RemoveEndpoint(peer, x)};
       },
       {false, false, false, -1, {true, true, true}}},
  };
  for (const Cell& cell : cells) {
    DialBook book({});
    ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint(peer, o, AddressProof::Unproven))) << cell.name;
    EXPECT_EQ(cell.calls(book), cell.want.answers) << cell.name;
    const auto* rec = book.Find(peer);
    const auto& candidates = rec ? rec->candidates : std::vector<std::string>{};
    const auto at = std::find(candidates.begin(), candidates.end(), x);
    const bool candidate = at != candidates.end();
    EXPECT_EQ(candidate, cell.want.candidate) << cell.name;
    EXPECT_EQ(candidate ? static_cast<int>(at - candidates.begin()) : -1, cell.want.place) << cell.name;
    const auto has = [&](const std::vector<std::string>& list) {
      return rec && std::find(list.begin(), list.end(), x) != list.end();
    };
    EXPECT_EQ(candidate && !has(rec->appended), cell.want.own) << cell.name;
    EXPECT_EQ(rec && has(rec->holds), cell.want.held) << cell.name;
    if (rec && candidate) {
      EXPECT_EQ(DialBook::HeldAddress(*rec) == x, cell.want.own && (rec->multiaddr == x || at == candidates.begin()))
          << cell.name << ": HeldAddress reads the key's own only";
    }
    if (cell.name == "append, proved, forget") {
      EXPECT_FALSE(book.IsProvedAddress(peer, x)) << "the proof goes with the key's own";
    }
  }
}

// A hold on an address the key has takes no room: with 16 candidates, an append on one of them sets the hold there,
// and the address stays the key's own.
TEST(DialBookTest, AHoldOnAnAddressTheKeyHasTakesNoRoom) {
  DialBook book({});
  const std::string peer = "QmCand";
  const auto at = [&](const int i) { return "/ip4/10.0.4." + std::to_string(i) + "/udp/1/adp/2/p2p/" + peer; };
  for (int i = 0; i < static_cast<int>(DialBook::kMaxCandidatesPerKey); ++i) {
    ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint(peer, at(i), AddressProof::Unproven))) << i;
  }
  ASSERT_EQ(book.Find(peer)->candidates.size(), DialBook::kMaxCandidatesPerKey);
  const auto held = book.AppendEndpoint(peer, at(3));
  ASSERT_TRUE(static_cast<bool>(held)) << held.error().message;
  EXPECT_TRUE(*held);
  EXPECT_EQ(book.Find(peer)->holds, std::vector<std::string>{at(3)});
  EXPECT_TRUE(book.Find(peer)->appended.empty()) << "still the key's own";
  EXPECT_FALSE(static_cast<bool>(book.AppendEndpoint(peer, at(100)))) << "a new address finds no room";
}

// The forget drops the key's own name's resolution, as the whole key's forget does: the name registered again is
// resolved again, though the key stayed for a held address.
TEST(DialBookTest, AForgetDropsTheNamesResolution) {
  DialBook book({});
  const std::string peer = "QmBob";
  const std::string name = "/dns4/bob.test/udp/2000/adp/2/p2p/" + peer;
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint(peer, name, AddressProof::Unproven)));
  ASSERT_TRUE(book.NeedsResolution(peer));
  book.SetResolution(name, adp::IpEndpoint::V4(10, 0, 5, 1, 2000));
  ASSERT_FALSE(book.NeedsResolution(peer));
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, "/ip4/10.0.5.2/udp/2000/adp/2/p2p/" + peer)));
  ASSERT_TRUE(book.ForgetOwn(peer));
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint(peer, name, AddressProof::Unproven)));
  EXPECT_TRUE(book.NeedsResolution(peer)) << "resolved again";
}

// A registration or a proof past the key's 16 candidates cuts the last held-only address first, then the last of the
// key's own; the cut one's hold goes with it, and its RemoveEndpoint finds nothing.
TEST(DialBookTest, ARegistrationCutsTheLastHeldOnlyAddressFirst) {
  const std::string peer = "QmCand";
  const auto at = [&](const int i) { return "/ip4/10.0.3." + std::to_string(i) + "/udp/1/adp/2/p2p/" + peer; };
  const std::vector<std::pair<std::string, std::function<void(DialBook&, const std::string&)>>> ways = {
      {"registered",
       [](DialBook& book, const std::string& ma) {
         ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("QmCand", ma, AddressProof::Unproven)));
       }},
      {"proved", [](DialBook& book, const std::string& ma) { book.PromoteDialWinner("QmCand", ma); }},
  };
  for (const auto& [way, add] : ways) {
    DialBook book({});
    ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint(peer, at(0), AddressProof::Unproven)));
    ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, at(100)))); // held only
    ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, at(101))));
    ASSERT_TRUE(book.KeepEndpoint(peer, at(101))); // the key's own, behind the held-only one
    for (int i = 1; i < static_cast<int>(DialBook::kMaxCandidatesPerKey) - 2; ++i) {
      ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint(peer, at(i), AddressProof::Unproven))) << way << i;
    }
    ASSERT_EQ(book.Find(peer)->candidates.size(), DialBook::kMaxCandidatesPerKey) << way;
    ASSERT_EQ(book.Find(peer)->candidates[DialBook::kMaxCandidatesPerKey - 2], at(100)) << way;
    add(book, at(50));
    const auto& candidates = book.Find(peer)->candidates;
    EXPECT_EQ(candidates.size(), DialBook::kMaxCandidatesPerKey) << way;
    EXPECT_EQ(candidates.front(), at(50)) << way;
    EXPECT_EQ(std::find(candidates.begin(), candidates.end(), at(100)), candidates.end())
        << way << ": the held-only went";
    EXPECT_EQ(candidates.back(), at(101)) << way << ": the key's own stayed";
    EXPECT_TRUE(book.Find(peer)->holds.empty()) << way << ": its hold with it";
    EXPECT_TRUE(book.Find(peer)->appended.empty()) << way;
    EXPECT_FALSE(book.RemoveEndpoint(peer, at(100))) << way;
    add(book, at(51));
    EXPECT_EQ(book.Find(peer)->candidates.size(), DialBook::kMaxCandidatesPerKey) << way;
    EXPECT_EQ(book.Find(peer)->candidates.back(), at(0)) << way << ": none held only: the last of the key's own went";
  }
}

// ForgetOwn of a key with nothing held, or whose appended address was kept since (the hold went), takes the key with
// its backoff, as UnregisterEndpoint.
TEST(DialBookTest, AForgetOfAKeyWithNothingAppendedTakesTheKey) {
  const std::string peer = "QmCand";
  const std::string a = "/ip4/10.0.0.1/udp/1/adp/2/p2p/" + peer;
  const std::string c = "/ip4/10.0.0.3/udp/3/adp/2/p2p/" + peer;
  const std::vector<std::pair<std::string, std::function<void(DialBook&)>>> ways = {
      {"nothing appended", [](DialBook&) {}},
      {"kept", [&](DialBook& book) { ASSERT_TRUE(book.KeepEndpoint(peer, c)); }},
  };
  for (const auto& [way, then] : ways) {
    DialBook book({});
    ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint(peer, a, AddressProof::Unproven))) << way;
    if (way != "nothing appended") {
      ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, c))) << way;
    }
    then(book);
    book.ArmBackoff(peer);
    EXPECT_FALSE(book.ForgetOwn(peer)) << way;
    EXPECT_FALSE(book.Contains(peer)) << way;
    EXPECT_FALSE(book.BackoffRemaining(peer, std::chrono::steady_clock::now()).has_value()) << way;
  }
}

// A list puts the key's own first: an appended address it does not name stays behind it, still marked, in its order;
// one it names is the key's own, its mark gone. A later forget leaves the one still marked.
TEST(DialBookTest, AListKeepsTheAppendedAddressesItDoesNotNameBehindIt) {
  DialBook book({});
  const std::string peer = "QmCand";
  const auto at = [&](const int i) { return "/ip4/10.0.0." + std::to_string(i) + "/udp/1/adp/2/p2p/" + peer; };
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint(peer, at(1), AddressProof::Unproven)));
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, at(3))));
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, at(4))));
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, at(5))));
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoints(peer, {at(2), at(4)}, AddressProof::Unproven)));
  EXPECT_EQ(book.Find(peer)->candidates, (std::vector<std::string>{at(2), at(4), at(3), at(5)}));
  EXPECT_EQ(book.Find(peer)->appended, (std::vector<std::string>{at(3), at(5)}));
  EXPECT_EQ(book.Find(peer)->multiaddr, at(2)) << "the list's first dialled first";
  EXPECT_EQ(DialBook::HeldAddress(*book.Find(peer)), at(2));
  EXPECT_EQ(book.Find(peer)->holds, (std::vector<std::string>{at(3), at(4), at(5)})) << "each still held";
  EXPECT_TRUE(book.RemoveEndpoint(peer, at(5)));
  EXPECT_EQ(book.Find(peer)->candidates, (std::vector<std::string>{at(2), at(4), at(3)}));
  EXPECT_TRUE(book.ForgetOwn(peer));
  EXPECT_EQ(book.Find(peer)->candidates, (std::vector<std::string>{at(4), at(3)})) << "the held ones, in their order";
  EXPECT_TRUE(book.RemoveEndpoint(peer, at(4)));
  EXPECT_TRUE(book.RemoveEndpoint(peer, at(3)));
  EXPECT_FALSE(book.Contains(peer));
}

// The candidates' limit (kMaxCandidatesPerKey) puts the list first: held-only addresses stay behind it in their order
// while there is room, and one that finds none goes with its hold. A list naming another peer than the one held keeps
// none: the held address goes, and its RemoveEndpoint finds nothing.
TEST(DialBookTest, AListKeepsAppendedAddressesOnlyWhileThereIsRoom) {
  DialBook book({});
  const std::string peer = "QmCand";
  const auto at = [&](const int i) { return "/ip4/10.0.1." + std::to_string(i) + "/udp/1/adp/2/p2p/" + peer; };
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint(peer, at(0), AddressProof::Unproven)));
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, at(100))));
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, at(101))));
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, at(102))));
  std::vector<std::string> list;
  for (int i = 1; i < static_cast<int>(DialBook::kMaxCandidatesPerKey) - 1; ++i) {
    list.push_back(at(i));
  }
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoints(peer, list, AddressProof::Unproven)));
  ASSERT_EQ(book.Find(peer)->candidates.size(), DialBook::kMaxCandidatesPerKey);
  EXPECT_EQ(book.Find(peer)->candidates[DialBook::kMaxCandidatesPerKey - 2], at(100));
  EXPECT_EQ(book.Find(peer)->candidates.back(), at(101));
  EXPECT_EQ(book.Find(peer)->appended, (std::vector<std::string>{at(100), at(101)}));
  EXPECT_EQ(book.Find(peer)->holds, (std::vector<std::string>{at(100), at(101)}));
  EXPECT_FALSE(book.RemoveEndpoint(peer, at(102))) << "no room: it went with its hold";
  EXPECT_TRUE(book.RemoveEndpoint(peer, at(101)));

  DialBook alias({});
  const std::string other = "/ip4/10.0.2.1/udp/1/adp/2/p2p/QmOther";
  ASSERT_TRUE(static_cast<bool>(alias.RegisterEndpoint("k", at(0), AddressProof::Unproven)));
  ASSERT_TRUE(static_cast<bool>(alias.AppendEndpoint("k", at(100))));
  ASSERT_TRUE(static_cast<bool>(alias.RegisterEndpoints("k", {other}, AddressProof::Unproven)));
  EXPECT_EQ(alias.Find("k")->candidates, std::vector<std::string>{other}) << "another peer's list";
  EXPECT_TRUE(alias.Find("k")->appended.empty());
  EXPECT_TRUE(alias.Find("k")->holds.empty());
  EXPECT_FALSE(alias.RemoveEndpoint("k", at(100)));
}

// Each way an appended address's mark goes with the address dialled unchanged raises the book's generation: a
// published view shows the address held.
TEST(DialBookTest, AMarkThatGoesRaisesTheGeneration) {
  const std::string peer = "QmCand";
  const std::string c = "/ip4/10.0.0.3/udp/3/adp/2/p2p/" + peer;
  const std::vector<std::pair<std::string, std::function<void(DialBook&)>>> ways = {
      {"registered", [&](DialBook& book) { (void)book.RegisterEndpoint(peer, c, AddressProof::Unproven); }},
      {"registered as the list",
       [&](DialBook& book) { (void)book.RegisterEndpoints(peer, {c}, AddressProof::Unproven); }},
      {"proved", [&](DialBook& book) { book.PromoteDialWinner(peer, c); }},
      {"the peer's own", [&](DialBook& book) { book.IngestRemoteAddrs(peer, {c}); }},
      {"kept", [&](DialBook& book) { (void)book.KeepEndpoint(peer, c); }},
  };
  for (const auto& [way, take_mark] : ways) {
    DialBook book({});
    ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, c))) << way;
    ASSERT_EQ(DialBook::HeldAddress(*book.Find(peer)), std::nullopt) << way;
    const uint64_t generation = book.Generation();
    take_mark(book);
    ASSERT_EQ(book.Find(peer)->multiaddr, c) << way;
    EXPECT_EQ(DialBook::HeldAddress(*book.Find(peer)), c) << way;
    EXPECT_GT(book.Generation(), generation) << way;
  }
}

// RemoveEndpoint takes back what AppendEndpoint added, wherever it stands: two appends to a key the book had not,
// taken back in either order, leave no key.
TEST(DialBookTest, AnAppendedAddressIsTakenBackWhereverItStands) {
  DialBook book({});
  const std::string peer = "QmCand";
  const std::string a1 = "/ip4/10.0.0.1/udp/1/adp/2/p2p/" + peer;
  const std::string a2 = "/ip4/10.0.0.2/udp/2/adp/2/p2p/" + peer;
  for (const bool first_back : {true, false}) {
    ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, a1)));
    ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, a2)));
    ASSERT_EQ(book.Find(peer)->candidates, (std::vector<std::string>{a1, a2}));
    EXPECT_TRUE(book.RemoveEndpoint(peer, first_back ? a1 : a2)) << first_back;
    EXPECT_EQ(book.Find(peer)->multiaddr, first_back ? a2 : a1) << "the one left is dialled";
    EXPECT_TRUE(book.RemoveEndpoint(peer, first_back ? a2 : a1)) << first_back;
    EXPECT_FALSE(book.Contains(peer)) << "both taken back: the key is gone";
  }
}

// An appended address the key's owner registers since is its owner's word: by RegisterEndpoint, by a list, or named in
// the peer's own addresses, its RemoveEndpoint drops the hold and the address stays. One the peer's addresses do not
// name stays held only, behind them, and its RemoveEndpoint takes it.
TEST(DialBookTest, AnAppendedAddressRegisteredSinceStaysAtItsRemove) {
  DialBook book({});
  const std::string peer = "QmCand";
  const auto at = [&](const int i) {
    return "/ip4/10.0.0." + std::to_string(i) + "/udp/" + std::to_string(i) + "/adp/2/p2p/" + peer;
  };
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint(peer, at(1), AddressProof::Unproven)));
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, at(2))));
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, at(3))));
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint(peer, at(2), AddressProof::Unproven)));
  EXPECT_TRUE(book.RemoveEndpoint(peer, at(2))) << "registered by RegisterEndpoint: its hold dropped";
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoints(peer, {at(1), at(3)}, AddressProof::Unproven)));
  EXPECT_TRUE(book.RemoveEndpoint(peer, at(3))) << "registered in a list: its hold dropped";
  EXPECT_FALSE(book.RemoveEndpoint(peer, at(1))) << "registered, never appended";
  ASSERT_EQ(book.Find(peer)->candidates, (std::vector<std::string>{at(1), at(3)})) << "both stay, the key's own";

  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, at(4))));
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, at(5))));
  book.IngestRemoteAddrs(peer, {at(5), at(6)});
  ASSERT_EQ(book.Find(peer)->candidates, (std::vector<std::string>{at(1), at(3), at(5), at(6), at(4)}))
      << "the key's own and the peer's, then the one held only";
  EXPECT_TRUE(book.RemoveEndpoint(peer, at(5))) << "named in the peer's own addresses: its hold dropped";
  EXPECT_TRUE(book.RemoveEndpoint(peer, at(4))) << "held only, and the peer did not name it";
  EXPECT_EQ(book.Find(peer)->candidates, (std::vector<std::string>{at(1), at(3), at(5), at(6)}));
}

// The marks stay within the list: an appended address a registration pushes off the end of the key's candidates
// leaves no mark once the next append comes.
TEST(DialBookTest, TheAppendedMarksStayWithinTheList) {
  DialBook book({});
  const std::string peer = "QmCand";
  const auto at = [&](const int i) { return "/ip4/10.1.0." + std::to_string(i) + "/udp/1/adp/2/p2p/" + peer; };
  std::vector<std::string> registered;
  for (int i = 0; i < static_cast<int>(DialBook::kMaxCandidatesPerKey) - 2; ++i) {
    registered.push_back(at(i));
  }
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoints(peer, registered, AddressProof::Unproven)));
  const std::string x = at(100);
  const std::string y = at(101);
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, x)));
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, y)));                                 // the list is full
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint(peer, at(102), AddressProof::Unproven))); // pushes y off
  ASSERT_EQ(book.Find(peer)->candidates.back(), x);
  ASSERT_TRUE(book.RemoveEndpoint(peer, x));
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, at(103))));
  EXPECT_EQ(book.Find(peer)->appended, (std::vector<std::string>{at(103)})) << "y's mark went with it";
  EXPECT_FALSE(book.RemoveEndpoint(peer, y)) << "not held";
}

// The peer's own addresses take an appended address's mark only where the ingest takes that address as the peer's
// word: one it refuses there (link-local, loopback) is still taken back.
TEST(DialBookTest, AnAppendedAddressTheIngestRefusesIsStillTakenBack) {
  DialBook book({});
  const std::string peer = "QmCand";
  const std::string held = "/ip4/10.0.0.1/udp/1/adp/2/p2p/" + peer;
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint(peer, held, AddressProof::Unproven)));
  for (const std::string& refused :
       {"/ip4/169.254.1.1/udp/1/adp/2/p2p/" + peer, "/ip4/127.0.0.1/udp/2/adp/2/p2p/" + peer}) {
    ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, refused))) << refused;
    book.IngestRemoteAddrs(peer, {refused});
    const auto& candidates = book.Find(peer)->candidates;
    ASSERT_NE(std::find(candidates.begin(), candidates.end(), refused), candidates.end()) << "still held: " << refused;
    EXPECT_TRUE(book.RemoveEndpoint(peer, refused)) << "not the peer's word the ingest takes: " << refused;
  }
  EXPECT_EQ(book.Find(peer)->candidates, (std::vector<std::string>{held}));
}

// A key the book has not takes an appended address only as the PeerId that address names: another new key is
// refused, and no record is made for it.
TEST(DialBookTest, ANewKeyTakesAnAppendOnlyAsThePeerItNames) {
  DialBook book({});
  const std::string c = "/ip4/10.0.0.3/udp/3/adp/2/p2p/QmCand";
  EXPECT_FALSE(static_cast<bool>(book.AppendEndpoint("k", c))) << "a new key, not the PeerId";
  EXPECT_FALSE(static_cast<bool>(book.AppendEndpoint("QmOther", c))) << "another PeerId";
  EXPECT_EQ(book.Size(), 0u);
  const auto added = book.AppendEndpoint("QmCand", c);
  ASSERT_TRUE(static_cast<bool>(added)) << added.error().message;
  EXPECT_TRUE(*added);
}

// Taking back the key's only address takes the key with its backoff: appended again, it is dialled at once.
TEST(DialBookTest, TakingBackTheOnlyAddressTakesTheKeysBackoff) {
  DialBook book({});
  const std::string peer = "QmCand";
  const std::string a = "/ip4/10.0.0.1/udp/1/adp/2/p2p/" + peer;
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, a)));
  book.ArmBackoff(peer);
  ASSERT_TRUE(book.BackoffRemaining(peer, std::chrono::steady_clock::now()).has_value());
  EXPECT_TRUE(book.RemoveEndpoint(peer, a));
  ASSERT_TRUE(static_cast<bool>(book.AppendEndpoint(peer, a)));
  EXPECT_FALSE(book.BackoffRemaining(peer, std::chrono::steady_clock::now()).has_value()) << "no backoff came back";
}

TEST(DialBookTest, AFailureGoesOnAfterItsAddressInAnotherForm) {
  DialBook book({});
  const std::string peer = "QmCand";
  const std::string v4 = "/ip4/10.0.0.1/udp/1/adp/2/p2p/" + peer;
  const std::string mapped = "/ip6/::ffff:10.0.0.1/udp/1/adp/2/p2p/" + peer;
  const std::string other = "/ip4/10.0.0.2/udp/2/adp/2/p2p/" + peer;
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoints("k", {mapped, other})));
  EXPECT_TRUE(book.AdvanceDialCandidate("k", {v4})) << "the list names v4 as its mapped form";
  EXPECT_EQ(book.Find("k")->multiaddr, other);
  EXPECT_FALSE(book.AdvanceDialCandidate("k", {v4, other}));
}

// A list names each address once, in the first form given; a promoted form takes the place of the others.
TEST(DialBookTest, AListNamesEachAddressOnce) {
  DialBook book({});
  const std::string peer = "QmCand";
  const std::string v4 = "/ip4/10.0.0.1/udp/1/adp/2/p2p/" + peer;
  const std::string mapped = "/ip6/::ffff:10.0.0.1/udp/1/adp/2/p2p/" + peer;
  const std::string other = "/ip4/10.0.0.2/udp/2/adp/2/p2p/" + peer;
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoints("k", {v4, other, mapped})));
  EXPECT_EQ(book.Find("k")->candidates, (std::vector<std::string>{v4, other}));
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("k", mapped)));
  EXPECT_EQ(book.Find("k")->candidates, (std::vector<std::string>{mapped, other}));
  book.PromoteDialWinner("k", v4);
  EXPECT_EQ(book.Find("k")->candidates, (std::vector<std::string>{v4, other}));
}

// A list that names one address twice, another between: failing each candidate as it is dialled ends the walk.
TEST(DialBookTest, AWalkEndsWhenAListNamesOneAddressTwice) {
  DialBook book({});
  const std::string peer = "QmCand";
  const std::string v4 = "/ip4/10.0.0.1/udp/1/adp/2/p2p/" + peer;
  const std::string other = "/ip4/10.0.0.2/udp/2/adp/2/p2p/" + peer;
  const std::string mapped = "/ip6/::ffff:10.0.0.1/udp/1/adp/2/p2p/" + peer;
  const std::string host = "/dns4/relay.example/udp/3/adp/2/p2p/" + peer;
  const std::string host_upper = "/dns4/RELAY.example/udp/3/adp/2/p2p/" + peer;
  for (const auto& list :
       {std::vector<std::string>{v4, other, mapped}, std::vector<std::string>{host, other, host_upper}}) {
    ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoints("k", list)));
    int steps = 0;
    std::vector<std::string> tried{book.Find("k")->multiaddr};
    while (steps < 4 && book.AdvanceDialCandidate("k", tried)) {
      tried.push_back(book.Find("k")->multiaddr);
      ++steps;
    }
    EXPECT_EQ(steps, 1) << list.front() << ": the walk goes on past the list";
  }
}

TEST(DialBookTest, RegisterEndpointPromotesWithoutDroppingPrior) {
  DialBook book({});
  const std::string peer = "QmProm";
  const std::string a = "/ip4/10.0.0.1/udp/1/adp/2/p2p/" + peer;
  const std::string b = "/ip4/10.0.0.2/udp/2/adp/2/p2p/" + peer;
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("k", a)));
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("k", b)));
  ASSERT_EQ(book.Find("k")->candidates.size(), 2u);
  EXPECT_EQ(book.Find("k")->multiaddr, b);
  EXPECT_EQ(book.Find("k")->candidates[1], a);
}

// Regression: a peer's self-reported listen_multiaddrs (IngestRemoteAddrs) must not repoint an
// already-authenticated record's peer_id — a /p2p/<id> disagreeing with the authenticated id is
// dropped, not adopted.
TEST(DialBookTest, IngestRemoteAddrsDropsMismatchedPeerId) {
  DialBook book({});
  const std::string real_peer = "QmReal";
  const std::string spoofed_peer = "QmSpoofed";
  const std::string consistent = "/ip4/10.0.1.1/udp/1/adp/2/p2p/" + real_peer;
  const std::string consistent2 = "/ip4/10.0.1.3/udp/3/adp/2/p2p/" + real_peer;
  const std::string spoofed = "/ip4/10.0.1.2/udp/2/adp/2/p2p/" + spoofed_peer;

  book.IngestRemoteAddrs(real_peer, {spoofed, consistent, consistent2});

  const auto* rec = book.Find(real_peer);
  ASSERT_NE(rec, nullptr);
  EXPECT_EQ(rec->peer_id, real_peer);
  for (const auto& candidate : rec->candidates) {
    EXPECT_NE(candidate, spoofed) << "mismatched /p2p/ candidate must be discarded";
  }
  EXPECT_EQ(rec->candidates.size(), 2u);
}

// A peer's self-reported link-local / loopback / unspecified addresses are only
// meaningful on its own host or link. Ingested, a stale one (a Mac's old USB-tether 169.254
// address) became the first dial candidate and every call-media dial timed out on it.
TEST(DialBookTest, IngestRemoteAddrsDropsUndialableAddresses) {
  DialBook book({});
  const std::string peer = "QmReal";
  const std::string link_local_v4 = "/ip4/169.254.132.227/udp/55777/adp/2/p2p/" + peer;
  const std::string link_local_v6 = "/ip6/fe80::1/udp/55777/adp/2/p2p/" + peer;
  const std::string loopback = "/ip4/127.0.0.1/udp/55777/adp/2/p2p/" + peer;
  const std::string unspecified = "/ip4/0.0.0.0/udp/55777/adp/2/p2p/" + peer;
  const std::string lan = "/ip4/192.168.1.20/udp/55777/adp/2/p2p/" + peer;
  const std::string global_v6 = "/ip6/2001:db8::20/udp/55777/adp/2/p2p/" + peer;

  book.IngestRemoteAddrs(peer, {link_local_v4, link_local_v6, loopback, unspecified, lan, global_v6});

  const auto* rec = book.Find(peer);
  ASSERT_NE(rec, nullptr);
  EXPECT_EQ(rec->candidates, (std::vector<std::string>{lan, global_v6}));

  DialBook only_undialable({});
  only_undialable.IngestRemoteAddrs(peer, {link_local_v4, loopback});
  EXPECT_EQ(only_undialable.Find(peer), nullptr) << "nothing dialable: no record";
}

// On a Mac: a dial still in flight under a peer's PeerId key must not hide
// another Connected link to that peer — IsConnected falls back to the PeerId lookup.
TEST(PeerLinkTest, IsConnectedSeesAConnectedLinkPastAPendingDialUnderTheKey) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  const std::string key = "QmBob";
  auto dead = FormatAdpMultiaddr(adp::IpEndpoint::V4(10, 9, 9, 1, 901), key);
  ASSERT_TRUE(static_cast<bool>(dead));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint(key, *dead)));
  fixture->mgr_a->EnsureAssociation(key, [](LinkRoe) {});
  ASSERT_NE(fixture->mgr_a->FindLink(key), nullptr) << "the dial holds the key";

  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = result.isOk(); });
  for (int i = 0; i < 200 && !associated; ++i) {
    fixture->pump_a->Pump();
    fixture->pump_b->Pump();
  }
  ASSERT_TRUE(associated);
  ASSERT_NE(fixture->mgr_a->FindLink(key)->Phase(), PeerLinkPhase::Connected) << "the key still names the dial";
  EXPECT_TRUE(fixture->mgr_a->IsConnected(key));
}

// Peer lookup is not dial state: with a dead dial holding the peer's key and another link to the
// peer Connected, OpenChannel / WhenChannelOpen / BindChannel / snapshots all use the live link, and
// the dial keeps the key (no redial of the stale candidates per channel).
TEST(PeerLinkTest, PeerLookupsResolvePastADialHoldingTheKey) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  const std::string key = "QmBob";
  auto dead = FormatAdpMultiaddr(adp::IpEndpoint::V4(10, 9, 9, 1, 901), key);
  ASSERT_TRUE(static_cast<bool>(dead));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint(key, *dead)));
  fixture->mgr_a->EnsureAssociation(key, [](LinkRoe) {});
  PeerLink* dial = fixture->mgr_a->FindLink(key);
  ASSERT_NE(dial, nullptr);
  const LinkHandle dial_handle = dial->Handle();

  fixture->mgr_b->SetProtocolHandler("/served/1", [](LinkHandle, const std::string&, uint32_t) {});
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = result.isOk(); });
  for (int i = 0; i < 200 && !associated; ++i) { // Pump only: keep the dead dial pending
    fixture->pump_a->Pump();
    fixture->pump_b->Pump();
  }
  ASSERT_TRUE(associated);
  PeerLink* live = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(live, nullptr);
  ASSERT_EQ(fixture->mgr_a->FindLink(key)->Handle(), dial_handle);

  EXPECT_EQ(fixture->mgr_a->ResolveConnectedLink(key), live);
  EXPECT_EQ(fixture->mgr_a->GetLinkSnapshot(key).phase, PeerLinkPhase::Connected);

  std::optional<uint32_t> channel_id;
  bool opened_cb = false;
  fixture->mgr_a->OpenChannel(key, "/served/1", ControlJsonChannelPolicy(), [&](ChannelRoe ch) {
    if (ch.isOk()) {
      channel_id = ch.value();
    }
    opened_cb = true;
  });
  for (int i = 0; i < 50 && !opened_cb; ++i) {
    fixture->pump_a->Pump();
    fixture->pump_b->Pump();
  }
  ASSERT_TRUE(channel_id.has_value()) << "OpenChannel waited on the dead dial";
  std::optional<bool> open;
  fixture->mgr_a->WhenChannelOpenIn(key, *channel_id, std::chrono::seconds(30), [&](bool ok) { open = ok; });
  for (int i = 0; i < 200 && !open.has_value(); ++i) {
    fixture->pump_a->Pump();
    fixture->pump_b->Pump();
    fixture->mgr_a->Tick();
  }
  ASSERT_TRUE(open.has_value());
  EXPECT_TRUE(*open);
  EXPECT_NE(fixture->mgr_a->BindChannel(key, *channel_id, ControlJsonChannelPolicy(), {}), nullptr);
  ASSERT_NE(fixture->mgr_a->FindLink(key), nullptr);
  EXPECT_EQ(fixture->mgr_a->FindLink(key)->Handle(), dial_handle) << "dial state stays on the key";
}

// On a phone: the reach dials a peer's PeerId key, pivots to a relay, and the
// nested carrier link takes that key (A024). The ADP dial's first candidate then times out and its
// queued retry must not dial over the Connected carrier — it used to take the key and, failing,
// erase it, so every call-media OpenChannel re-dialed the stale candidates.
TEST(PeerLinkTest, CandidateRetryDoesNotDialOverAConnectedCarrierUnderTheKey) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  fixture->mgr_b->EnableNestedCarrierAccept(true);
  fixture->mgr_a->Book().Config().dial_attempt_timeout = std::chrono::milliseconds(30);
  fixture->mgr_a->Book().Config().dial_timeout = std::chrono::milliseconds(5000);

  // The reach's direct dial: two dead candidates under the PeerId key.
  const std::string key = "QmBob";
  auto dead1 = FormatAdpMultiaddr(adp::IpEndpoint::V4(10, 9, 9, 1, 901), key);
  auto dead2 = FormatAdpMultiaddr(adp::IpEndpoint::V4(10, 9, 9, 2, 902), key);
  ASSERT_TRUE(dead1 && dead2);
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints(key, {*dead1, *dead2})));
  std::optional<bool> dial_ok;
  fixture->mgr_a->EnsureAssociation(key, [&](LinkRoe result) { dial_ok = result.isOk(); });

  // The relay: a link to bob under another key, and a carrier channel over it.
  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = result.isOk(); });
  for (int i = 0; i < 200 && !associated; ++i) { // Pump only: keep the dead dial's first attempt pending
    fixture->pump_a->Pump();
    fixture->pump_b->Pump();
  }
  ASSERT_TRUE(associated);
  std::optional<uint32_t> channel_id;
  fixture->mgr_a->OpenChannel("bob", kAmpCircuitCarrierProtocolId, CircuitCarrierChannelPolicy(), [&](ChannelRoe ch) {
    if (ch.isOk()) {
      channel_id = ch.value();
    }
  });
  const auto carrier_open = [&] {
    auto* outbound = fixture->mgr_a->FindLink("bob");
    return channel_id && outbound && outbound->Mux() && outbound->Mux()->State(*channel_id) == ChannelState::Open;
  };
  for (int i = 0; i < 40 && !carrier_open(); ++i) {
    fixture->pump_a->Pump();
    fixture->pump_b->Pump();
  }
  ASSERT_TRUE(carrier_open());
  auto carrier = std::make_shared<ChannelSession>();
  pp::amp::ChannelSessionAccess::Bind(*carrier, *fixture->mgr_a->FindLink("bob")->Mux(), *channel_id,
                                      CircuitCarrierChannelPolicy(), [](Roe<std::vector<uint8_t>>) { return true; });
  bool nested_ok = false;
  fixture->mgr_a->EstablishNestedOverCarrier(key, carrier, true, [&](LinkRoe result) { nested_ok = result.isOk(); });
  for (int i = 0; i < 200 && !nested_ok; ++i) {
    fixture->pump_a->Pump();
    fixture->pump_b->Pump();
  }
  ASSERT_TRUE(nested_ok);
  ASSERT_TRUE(fixture->mgr_a->FindLink(key)->IsCarrierBacked()) << "the carrier holds the key";

  // The dead dial's first attempt times out; its candidate retry runs at the next Tick.
  for (int i = 0; i < 50; ++i) {
    fixture->clock->Advance(10);
    fixture->PumpBoth();
  }
  auto* holder = fixture->mgr_a->FindLink(key);
  ASSERT_NE(holder, nullptr) << "the key must still name a link";
  EXPECT_TRUE(holder->IsCarrierBacked()) << "the retry did not take the key";
  EXPECT_EQ(holder->Phase(), PeerLinkPhase::Connected);
  EXPECT_TRUE(fixture->mgr_a->IsConnected(key));
  ASSERT_TRUE(dial_ok.has_value()) << "the reach's association completed";
  EXPECT_TRUE(*dial_ok) << "on the Connected carrier, not a failed re-dial";
}

TEST(PeerLinkTest, EnsureAssociationFallsBackToSecondCandidate) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));

  auto good = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(good));
  const std::string blackhole = "/ip4/203.0.113.1/udp/59999/adp/2/p2p/QmBob";
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", {blackhole, *good})));

  fixture->mgr_a->Book().Config().dial_attempt_timeout = std::chrono::milliseconds(30);
  fixture->mgr_a->Book().Config().dial_timeout = std::chrono::milliseconds(5000);

  bool associated = false;
  std::string assoc_error;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) {
    associated = result.isOk();
    if (!associated) {
      assoc_error = result.error().message;
    }
  });

  for (size_t i = 0; i < 2000 && !associated; ++i) {
    fixture->PumpBoth();
    fixture->clock->Advance(5);
  }

  EXPECT_TRUE(associated) << assoc_error;
  EXPECT_TRUE(fixture->mgr_a->IsConnected("bob"));
}

// A dial that completes at an address appended alone proves it: the key holds it as its own from then on.
TEST(PeerLinkTest, AnAppendedAddressADialProvesIsHeld) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto good = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(good));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->AppendEndpoint("QmBob", *good)));
  ASSERT_EQ(fixture->mgr_a->HeldMultiaddr("QmBob"), std::nullopt);
  EXPECT_FALSE(fixture->mgr_a->GetLinkSnapshot("QmBob").has_own_endpoint) << "appended alone";
  std::optional<bool> associated;
  fixture->mgr_a->EnsureAssociation("QmBob", [&](LinkRoe result) { associated = result.isOk(); });
  for (size_t i = 0; i < 2000 && !associated; ++i) {
    fixture->PumpBoth();
    fixture->clock->Advance(5);
  }
  ASSERT_TRUE(associated.value_or(false));
  EXPECT_EQ(fixture->mgr_a->HeldMultiaddr("QmBob"), std::optional<std::string>(*good)) << "proved";
  EXPECT_TRUE(fixture->mgr_a->GetLinkSnapshot("QmBob").has_own_endpoint) << "proved";
  EXPECT_TRUE(fixture->mgr_a->GetSnapshotByPeerId("QmBob").base.has_own_endpoint) << "its link's key";
  EXPECT_TRUE(fixture->mgr_a->RemoveEndpoint("QmBob", *good)) << "proved: its hold dropped";
  EXPECT_EQ(fixture->mgr_a->HeldMultiaddr("QmBob"), std::optional<std::string>(*good)) << "the key's own: it stays";
}

// A dial at an appended address, and one that fails there: HeldMultiaddr answers the key's own address throughout.
TEST(PeerLinkTest, ADialAtAnAppendedAddressLeavesTheHeldOne) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  const std::string own = "/ip4/203.0.113.1/udp/59999/adp/2/p2p/QmBob";
  const std::string booked = "/ip4/203.0.113.2/udp/59999/adp/2/p2p/QmBob";
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", {own}, AddressProof::Unproven)));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->AppendEndpoint("bob", booked)));
  fixture->mgr_a->Book().Config().dial_attempt_timeout = std::chrono::milliseconds(30);
  fixture->mgr_a->Book().Config().dial_timeout = std::chrono::milliseconds(300);
  std::optional<bool> associated;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = result.isOk(); });
  bool at_booked = false;
  for (size_t i = 0; i < 2000 && !associated; ++i) {
    fixture->PumpBoth();
    fixture->clock->Advance(5);
    if (!at_booked && fixture->mgr_a->Book().Find("bob")->multiaddr == booked) {
      at_booked = true;
      EXPECT_EQ(fixture->mgr_a->PreferredMultiaddr("bob"), std::optional<std::string>(booked)) << "dialled now";
      EXPECT_EQ(fixture->mgr_a->HeldMultiaddr("bob"), std::optional<std::string>(own)) << "the key's own";
      EXPECT_TRUE(fixture->mgr_a->GetLinkSnapshot("bob").has_own_endpoint);
    }
  }
  EXPECT_TRUE(at_booked) << "the dial went on to the appended address";
  ASSERT_TRUE(associated.has_value());
  EXPECT_FALSE(*associated);
  EXPECT_EQ(fixture->mgr_a->HeldMultiaddr("bob"), std::optional<std::string>(own)) << "failed there";
  EXPECT_FALSE(fixture->mgr_a->IsConnected("bob"));
}

// The peer's address is replaced while a dial to its old one is under way: when that dial fails, the same association
// goes on to the new address instead of failing.
TEST(PeerLinkTest, EnsureAssociationDialsTheAddressRegisteredDuringItsDial) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));

  auto good = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(good));
  const std::string blackhole = "/ip4/203.0.113.1/udp/59999/adp/2/p2p/QmBob";
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", {blackhole})));
  fixture->mgr_a->Book().Config().dial_attempt_timeout = std::chrono::milliseconds(30);
  fixture->mgr_a->Book().Config().dial_timeout = std::chrono::milliseconds(300);

  std::optional<bool> associated;
  std::string assoc_error;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) {
    associated = result.isOk();
    if (!result) {
      assoc_error = result.error().message;
    }
  });
  for (int i = 0; i < 10; ++i) {
    fixture->PumpBoth();
    fixture->clock->Advance(5);
  }
  ASSERT_FALSE(associated.has_value()) << "the dial to the old address is still under way";
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", {*good})));

  for (size_t i = 0; i < 2000 && !associated; ++i) {
    fixture->PumpBoth();
    fixture->clock->Advance(5);
  }
  ASSERT_TRUE(associated.has_value());
  EXPECT_TRUE(*associated) << assoc_error;
  EXPECT_TRUE(fixture->mgr_a->IsConnected("bob"));
}

// A list registered while a dial to bob's silent address is out keeps that address but puts bob's own first: when the
// silent attempt ends, the dial goes on to bob's own address, untried in this dial, and reaches him. No DialFailed: the
// dial did not miss every candidate.
TEST(PeerLinkTest, AListRegisteredDuringADialThatKeepsItsAddressBehindIsWalkedFromItsFirstUntriedCandidate) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto good = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(good));
  const std::string silent = "/ip4/203.0.113.1/udp/59999/adp/2/p2p/QmBob";
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", {silent}, AddressProof::Unproven)));
  fixture->mgr_a->Book().Config().dial_attempt_timeout = std::chrono::milliseconds(30);
  fixture->mgr_a->Book().Config().dial_timeout = std::chrono::milliseconds(300);
  std::vector<LinkEvent> events;
  fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) { events.push_back(event); });
  std::optional<bool> associated;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = result.isOk(); });
  for (int i = 0; i < 2; ++i) {
    fixture->PumpBoth();
    fixture->clock->Advance(5);
  }
  ASSERT_FALSE(associated.has_value()) << "the dial to the silent address is out";
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", {*good, silent}, AddressProof::Unproven)));
  for (size_t i = 0; i < 2000 && !associated; ++i) {
    fixture->PumpBoth();
    fixture->clock->Advance(5);
  }
  ASSERT_TRUE(associated.has_value());
  EXPECT_TRUE(*associated);
  EXPECT_EQ(fixture->mgr_a->Book().Find("bob")->multiaddr, *good);
  fixture->PumpBoth();
  for (const LinkEvent& event : events) {
    EXPECT_NE(event.kind, LinkEvent::Kind::DialFailed) << "the dial reached bob";
  }
}

// Lists of one new silent address each, registered again and again while a dial to bob is out: the dial goes to each
// address once and ends, as a full miss, at its most attempts (PeerLinkManager::kMaxAttemptsPerDial), with one
// DialFailed, however many more lists come; and by the time one list of that many silent addresses takes. Fed fast,
// each attempt has an untried address after it (the short budget) and the count ends the dial; fed slower than the
// short budget, each attempt is the last of its list when it starts (the full budget) and the time ends it.
TEST(PeerLinkTest, ADialFedNewListsWhileItIsOutEndsAtItsMostAttemptsAndByOneFullListsTime) {
  ASSERT_GE(sodium_init(), 0);
  for (const int every_ms : {10, 50}) {
    auto fixture = PeerLinkFixture::Create();
    ASSERT_TRUE(static_cast<bool>(fixture));
    fixture->mgr_a->Book().Config().dial_attempt_timeout = std::chrono::milliseconds(30);
    fixture->mgr_a->Book().Config().dial_timeout = std::chrono::milliseconds(300);
    std::vector<LinkEvent> events;
    fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) { events.push_back(event); });
    const auto silent = [](const int i) {
      return "/ip4/203.0.113." + std::to_string(1 + i) + "/udp/59999/adp/2/p2p/QmBob";
    };
    ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", {silent(0)}, AddressProof::Unproven)));
    std::optional<bool> associated;
    const int64_t started = fixture->clock->NowMs();
    fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = result.isOk(); });
    int lists = 1;
    const int ticks = every_ms / 5;
    for (size_t i = 0; i < 20000 && !associated; ++i) {
      fixture->PumpBoth();
      fixture->clock->Advance(5);
      if (static_cast<int>(i % ticks) == ticks - 1 && lists < 250) { // each list names one address not named before
        ASSERT_TRUE(
            static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", {silent(lists)}, AddressProof::Unproven)));
        ++lists;
      }
    }
    ASSERT_TRUE(associated.has_value()) << every_ms;
    EXPECT_FALSE(*associated) << every_ms;
    fixture->PumpBoth();
    std::vector<adp::IpEndpoint> attempts;
    int failed = 0;
    for (const LinkEvent& event : events) {
      if (event.kind == LinkEvent::Kind::Dropped && !event.was_connected && event.remote) {
        EXPECT_EQ(std::count(attempts.begin(), attempts.end(), *event.remote), 0) << every_ms << ": each address once";
        attempts.push_back(*event.remote);
      } else if (event.kind == LinkEvent::Kind::DialFailed) {
        ++failed;
      }
    }
    EXPECT_EQ(failed, 1) << every_ms;
    // No longer than one list of that many silent addresses: the short budget for each but the last, the full one for
    // that (the sweep notices each end within a tick of the pump loop, 5 ms). Whichever comes first ends it: its most
    // attempts (lists every 10 ms: each attempt ends at the short budget), or that time (lists every 50 ms: an attempt
    // at the last candidate waits for the next list, and no candidate begins at the dial's end).
    const int64_t one_full_list = 300 + static_cast<int64_t>(PeerLinkManager::kMaxAttemptsPerDial - 1) * 30;
    const int64_t took = fixture->clock->NowMs() - started;
    EXPECT_LE(took, one_full_list + 5 * static_cast<int64_t>(attempts.size())) << every_ms;
    EXPECT_LE(attempts.size(), PeerLinkManager::kMaxAttemptsPerDial) << every_ms;
    if (every_ms == 10) {
      EXPECT_EQ(attempts.size(), PeerLinkManager::kMaxAttemptsPerDial) << "its most attempts first";
    } else {
      EXPECT_GE(took, one_full_list) << "its end first, at " << attempts.size() << " attempts";
    }
  }
}

// With the short budget off (dial_attempt_timeout 0), each candidate has the full budget: a list of two silent
// addresses takes two full budgets. Lists of one new silent address each, fed while the dial is out, end it at its
// most attempts and by that many full budgets.
TEST(PeerLinkTest, WithTheShortBudgetOffEachCandidateHasTheFullBudgetAndADialEndsByThatManyFullBudgets) {
  ASSERT_GE(sodium_init(), 0);
  const auto silent = [](const int i) {
    return "/ip4/203.0.113." + std::to_string(1 + i) + "/udp/59999/adp/2/p2p/QmBob";
  };
  for (const bool fed : {false, true}) {
    auto fixture = PeerLinkFixture::Create();
    ASSERT_TRUE(static_cast<bool>(fixture));
    fixture->mgr_a->Book().Config().dial_attempt_timeout = std::chrono::milliseconds(0);
    fixture->mgr_a->Book().Config().dial_timeout = std::chrono::milliseconds(300);
    std::vector<LinkEvent> events;
    fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) { events.push_back(event); });
    const std::vector<std::string> first =
        fed ? std::vector<std::string>{silent(0)} : std::vector<std::string>{silent(0), silent(1)};
    ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", first, AddressProof::Unproven)));
    std::optional<bool> associated;
    const int64_t started = fixture->clock->NowMs();
    fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = result.isOk(); });
    int lists = 1;
    for (size_t i = 0; i < 20000 && !associated; ++i) {
      fixture->PumpBoth();
      fixture->clock->Advance(5);
      if (fed && i % 10 == 9 && lists < 250) { // a new list every 50 ms, each naming one address not named before
        ASSERT_TRUE(
            static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", {silent(lists)}, AddressProof::Unproven)));
        ++lists;
      }
    }
    ASSERT_TRUE(associated.has_value()) << fed;
    EXPECT_FALSE(*associated) << fed;
    fixture->PumpBoth();
    size_t attempts = 0;
    for (const LinkEvent& event : events) {
      attempts += event.kind == LinkEvent::Kind::Dropped && !event.was_connected && event.remote ? 1 : 0;
    }
    const int64_t took = fixture->clock->NowMs() - started;
    const size_t expected = fed ? PeerLinkManager::kMaxAttemptsPerDial : 2;
    EXPECT_EQ(attempts, expected) << fed;
    EXPECT_GE(took, 300 * static_cast<int64_t>(expected)) << fed << ": the full budget for each";
    // Each attempt's end is seen within a tick, and its next attempt begins at the tick after (5 ms each).
    EXPECT_LE(took, 300 * static_cast<int64_t>(expected) + 10 * static_cast<int64_t>(expected)) << fed;
  }
}

// A dial to a silent address, then a list naming bob's own address first and the silent one behind it while it is out,
// and bob slow to answer (his lane busy past the short budget): the attempt at bob's address has no untried candidate
// after it (the silent one was tried), so it keeps the full budget, and the dial reaches him.
TEST(PeerLinkTest, APeerSlowToAnswerAtTheLastUntriedCandidateOfALaterListKeepsTheFullBudget) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto good = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(good));
  const std::string silent = "/ip4/203.0.113.1/udp/59999/adp/2/p2p/QmBob";
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", {silent}, AddressProof::Unproven)));
  fixture->mgr_a->Book().Config().dial_attempt_timeout = std::chrono::milliseconds(30);
  fixture->mgr_a->Book().Config().dial_timeout = std::chrono::milliseconds(300);
  std::optional<bool> associated;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = result.isOk(); });
  for (int i = 0; i < 2; ++i) {
    fixture->PumpBoth();
    fixture->clock->Advance(5);
  }
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", {*good, silent}, AddressProof::Unproven)));
  for (int i = 0; i < 24 && !associated; ++i) { // bob reads nothing for 120 ms: past the short budget, within the full
    fixture->pump_a->Pump();
    fixture->pump_a->Tick();
    fixture->clock->Advance(5);
  }
  for (size_t i = 0; i < 2000 && !associated; ++i) {
    fixture->PumpBoth();
    fixture->clock->Advance(5);
  }
  ASSERT_TRUE(associated.has_value());
  EXPECT_TRUE(*associated);
  EXPECT_EQ(fixture->mgr_a->Book().Find("bob")->multiaddr, *good);
}

// What a dial tried goes with it: after a full miss, the next dial goes to the first candidate again, then the next.
// A dial whose list changes to one new name while each lookup is out goes to each name once and ends at its most
// attempts, with no failure on the way: each answer finds the list changed and the dial goes on to its new name.
TEST(PeerLinkTest, ADialFedANewNameWhileEachLookupIsOutEndsAtItsMostAttempts) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  const auto name = [](const size_t i) { return "/dns4/bob" + std::to_string(i) + ".test/udp/2000/adp/2/p2p/QmBob"; };
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", {name(0)})));
  std::optional<LinkRoe> outcome;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { outcome = std::move(result); });
  std::vector<std::string> asked;
  for (size_t i = 1; i <= 3 * PeerLinkManager::kMaxAttemptsPerDial && !outcome; ++i) {
    ASSERT_EQ(resolver.requests.size(), 1u) << "one lookup out at a time";
    asked.push_back(resolver.requests.front().host);
    ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", {name(i)})));
    resolver.answer(adp::IpEndpoint::V4(203, 0, 113, static_cast<uint8_t>(i % 250 + 1), 2000));
    fixture->PumpBoth();
  }
  fixture->PumpUntil([&] { return outcome.has_value(); }, 20);
  ASSERT_TRUE(outcome.has_value()) << "the dial did not end; names looked up: " << asked.size();
  EXPECT_FALSE(outcome->isOk());
  ASSERT_EQ(asked.size(), PeerLinkManager::kMaxAttemptsPerDial);
  for (size_t i = 0; i < asked.size(); ++i) {
    EXPECT_EQ(asked[i], "bob" + std::to_string(i) + ".test") << "each name once, in the order the lists came";
  }
  EXPECT_TRUE(resolver.requests.empty()) << "no lookup after the dial's end";
}

// Names whose lookups are never answered share the dial's time: a lookup ends at the dial's end at the latest, and no
// candidate after it begins then, so the dial ends by one full list's time (names or addresses alike).
TEST(PeerLinkTest, ADialOverNamesWhoseLookupsAreNeverAnsweredEndsByOneFullListsTime) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  fixture->mgr_a->Book().Config().dial_attempt_timeout = std::chrono::milliseconds(30);
  fixture->mgr_a->Book().Config().dial_timeout = std::chrono::milliseconds(300);
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  const auto name = [](const int i) { return "/dns4/bob" + std::to_string(i) + ".test/udp/2000/adp/2/p2p/QmBob"; };
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", {name(0), name(1), name(2), name(3)})));
  const int64_t started = fixture->clock->NowMs();
  std::optional<LinkRoe> outcome;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { outcome = std::move(result); });
  for (int i = 0; i < 200 && !outcome; ++i) {
    fixture->clock->Advance(10);
    fixture->PumpBoth();
  }
  ASSERT_TRUE(outcome.has_value());
  EXPECT_FALSE(outcome->isOk());
  const int64_t took = fixture->clock->NowMs() - started;
  const int64_t ends = 300 + static_cast<int64_t>(DialBook::kMaxCandidatesPerKey - 1) * 30;
  EXPECT_LE(took, ends + 20) << "one list's time: " << ends << " ms";
  EXPECT_GE(took, ends) << "each lookup had the time the dial had left";
  EXPECT_EQ(resolver.requests.size(), 3u) << "the fourth name is not looked up: its turn comes at the dial's end";
}

// Lists of new addresses where no route goes, fed as fast as the attempts end, with the dial's end far off: each
// attempt fails at once with untried candidates left, and the dial ends on its last attempt's failure at its most
// attempts, with its DialFailed.
TEST(PeerLinkTest, ADialFedNewListsOfAddressesWithNoRouteEndsAtItsMostAttemptsWithItsDialFailed) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  fixture->mgr_a->Book().Config().dial_attempt_timeout = std::chrono::milliseconds(30);
  fixture->mgr_a->Book().Config().dial_timeout = std::chrono::milliseconds(5000);
  std::vector<LinkEvent> events;
  fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) { events.push_back(event); });
  // Each list names the most a key holds, none named before.
  const auto no_route = [&](const int list) {
    std::vector<std::string> addresses;
    for (int i = 0; i < static_cast<int>(DialBook::kMaxCandidatesPerKey); ++i) {
      const auto at =
          adp::IpEndpoint::V4(203, 0, 113, static_cast<uint8_t>(1 + i), static_cast<uint16_t>(20000 + list));
      fixture->io_a->SetUnreachable(at, true);
      addresses.push_back(*FormatAdpMultiaddr(at, "QmBob"));
    }
    return addresses;
  };
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", no_route(0), AddressProof::Unproven)));
  std::optional<bool> associated;
  const int64_t started = fixture->clock->NowMs();
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = result.isOk(); });
  for (int lists = 1; lists < 250 && !associated; ++lists) {
    ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", no_route(lists), AddressProof::Unproven)));
    fixture->PumpBoth();
    fixture->clock->Advance(5);
  }
  ASSERT_TRUE(associated.has_value());
  EXPECT_FALSE(*associated);
  fixture->PumpBoth();
  EXPECT_LT(fixture->clock->NowMs() - started, 5000) << "its most attempts, not its end";
  size_t attempts = 0;
  int failed = 0;
  for (const LinkEvent& event : events) {
    attempts += event.kind == LinkEvent::Kind::Dropped && !event.was_connected && event.remote ? 1 : 0;
    failed += event.kind == LinkEvent::Kind::DialFailed ? 1 : 0;
  }
  EXPECT_EQ(attempts, PeerLinkManager::kMaxAttemptsPerDial);
  EXPECT_EQ(failed, 1) << "the dial's end is its DialFailed";
}

// A list naming only a name the dial tried, registered while a later name's lookup is out: the answer finds the list
// changed, and with no untried candidate left the dial ends there, not at that name's address again.
TEST(PeerLinkTest, AListOfATriedNameRegisteredDuringALookupEndsTheDial) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  const auto name = [](const size_t i) { return "/dns4/bob" + std::to_string(i) + ".test/udp/2000/adp/2/p2p/QmBob"; };
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", {name(0)})));
  std::optional<LinkRoe> outcome;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { outcome = std::move(result); });
  ASSERT_EQ(resolver.requests.size(), 1u);
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", {name(1)})));
  resolver.answer(adp::IpEndpoint::V4(203, 0, 113, 9, 2000)); // bob0: the list changed, the dial goes on to bob1
  fixture->PumpBoth();
  ASSERT_EQ(resolver.requests.size(), 1u);
  EXPECT_EQ(resolver.requests.front().host, "bob1.test");
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", {name(0)}))); // tried already
  resolver.answer(adp::IpEndpoint::V4(203, 0, 113, 10, 2000)); // bob1: the list changed, to one tried name
  for (int i = 0; i < 20 && !outcome; ++i) {
    fixture->PumpBoth(); // no time passes: nothing untried is left
  }
  ASSERT_TRUE(outcome.has_value()) << "the dial went to an address it had tried";
  EXPECT_FALSE(outcome->isOk());
  EXPECT_TRUE(resolver.requests.empty());
}

// An attempt fails before the dial's end with an untried candidate left; its next attempt is due at the next round,
// which comes after the end: no attempt begins, and the dial ends on that failure, with its DialFailed.
TEST(PeerLinkTest, ANextAttemptDueAfterTheDialsEndDoesNotBeginAndTheDialFailsOnce) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  fixture->mgr_a->Book().Config().dial_attempt_timeout = std::chrono::milliseconds(30);
  fixture->mgr_a->Book().Config().dial_timeout = std::chrono::milliseconds(300);
  std::vector<LinkEvent> events;
  fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) { events.push_back(event); });
  std::vector<std::string> no_route;
  for (int i = 0; i < 2; ++i) {
    const auto at = adp::IpEndpoint::V4(203, 0, 113, static_cast<uint8_t>(1 + i), 59999);
    fixture->io_a->SetUnreachable(at, true);
    no_route.push_back(*FormatAdpMultiaddr(at, "QmBob"));
  }
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", no_route, AddressProof::Unproven)));
  std::optional<LinkRoe> outcome;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { outcome = std::move(result); });
  const auto attempts = [&] {
    return std::count_if(events.begin(), events.end(), [](const LinkEvent& event) {
      return event.kind == LinkEvent::Kind::Dropped && !event.was_connected && event.remote;
    });
  };
  // The first attempt's hello finds no route as it is sent: it fails at once, and its next is due at the next round.
  ASSERT_EQ(fixture->mgr_a->Book().ConcurrentDials(), 0u);
  ASSERT_FALSE(outcome.has_value());
  fixture->clock->Advance(300 + 15 * 30); // the next round comes at the dial's end
  for (int i = 0; i < 10 && !outcome; ++i) {
    fixture->pump_a->Pump();
    fixture->pump_a->Tick();
  }
  fixture->PumpBoth();
  ASSERT_TRUE(outcome.has_value());
  EXPECT_FALSE(outcome->isOk());
  EXPECT_EQ(attempts(), 1) << "no attempt at or after the dial's end";
  EXPECT_EQ(std::count_if(events.begin(), events.end(),
                          [](const LinkEvent& event) { return event.kind == LinkEvent::Kind::DialFailed; }),
            1);
}

// An address fails, the dial goes on to a name, and while its lookup is out a list naming only the tried address
// comes: the dial ends at the lookup's answer, as one that ends at a name's lookup does, with no DialFailed: the
// address's failure is not its last attempt's.
TEST(PeerLinkTest, ADialEndedWhileANamesLookupIsOutFiresNoDialFailedForAnEarlierAttempt) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  ManualResolver resolver;
  fixture->mgr_a->SetHostResolver(resolver.fn());
  std::vector<LinkEvent> events;
  fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) { events.push_back(event); });
  const auto at = adp::IpEndpoint::V4(203, 0, 113, 1, 59999);
  fixture->io_a->SetUnreachable(at, true);
  const std::string no_route = *FormatAdpMultiaddr(at, "QmBob");
  const std::string name = "/dns4/bob.test/udp/2000/adp/2/p2p/QmBob";
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", {no_route, name}, AddressProof::Unproven)));
  std::optional<LinkRoe> outcome;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { outcome = std::move(result); });
  for (int i = 0; i < 10 && resolver.requests.empty(); ++i) { // the address fails at once; the name is next
    fixture->PumpBoth();
  }
  ASSERT_EQ(resolver.requests.size(), 1u);
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", {no_route}, AddressProof::Unproven)));
  resolver.answer(adp::IpEndpoint::V4(203, 0, 113, 9, 2000)); // the list changed, to the tried address alone
  fixture->PumpBoth();
  ASSERT_TRUE(outcome.has_value());
  EXPECT_FALSE(outcome->isOk());
  EXPECT_EQ(std::count_if(events.begin(), events.end(),
                          [](const LinkEvent& event) { return event.kind == LinkEvent::Kind::DialFailed; }),
            0);
}

TEST(PeerLinkTest, AfterAFullMissTheNextDialTriesTheFirstCandidateAgain) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  fixture->mgr_a->Book().Config().dial_attempt_timeout = std::chrono::milliseconds(30);
  fixture->mgr_a->Book().Config().dial_timeout = std::chrono::milliseconds(300);
  std::vector<LinkEvent> events;
  fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) { events.push_back(event); });
  const auto first = adp::IpEndpoint::V4(203, 0, 113, 1, 901);
  const auto second = adp::IpEndpoint::V4(203, 0, 113, 2, 902);
  const auto a = FormatAdpMultiaddr(first, "QmBob");
  const auto b = FormatAdpMultiaddr(second, "QmBob");
  ASSERT_TRUE(a && b);
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", {*a, *b}, AddressProof::Unproven)));
  for (int dial = 0; dial < 2; ++dial) {
    events.clear();
    fixture->mgr_a->Book().ClearBackoff("bob");
    std::optional<bool> associated;
    fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = result.isOk(); });
    for (size_t i = 0; i < 2000 && !associated; ++i) {
      fixture->PumpBoth();
      fixture->clock->Advance(5);
    }
    ASSERT_TRUE(associated.has_value()) << dial;
    EXPECT_FALSE(*associated) << dial;
    fixture->PumpBoth();
    std::vector<adp::IpEndpoint> attempts;
    for (const LinkEvent& event : events) {
      if (event.kind == LinkEvent::Kind::Dropped && !event.was_connected && event.remote) {
        attempts.push_back(*event.remote);
      }
    }
    EXPECT_EQ(attempts, (std::vector<adp::IpEndpoint>{first, second})) << dial << ": each, the first first";
  }
}

// A relay listed with its public address first and a dead container address second.
// The public address answers but its handshake is slow (a distant node, a VPN): it keeps the full dial
// budget instead of giving way to the fallback at the short per-candidate budget.
TEST(PeerLinkTest, ACandidateThatAnswersKeepsTheFullDialBudget) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));

  auto good = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(good));
  const std::string blackhole = "/ip4/203.0.113.1/udp/59999/adp/2/p2p/QmBob";
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", {*good, blackhole})));
  fixture->mgr_a->Book().Config().dial_attempt_timeout = std::chrono::milliseconds(30);
  fixture->mgr_a->Book().Config().dial_timeout = std::chrono::milliseconds(5000);

  std::optional<bool> associated;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = result.isOk(); });
  const auto heard = [&] {
    const auto* link = fixture->mgr_a->FindLink("bob");
    const auto* conn = link ? link->ConnectionOrNull() : nullptr;
    return conn && conn->LastAuthRxMs() > 0;
  };
  for (int i = 0; i < 20 && !heard() && !associated; ++i) {
    fixture->pump_a->Pump();
    fixture->pump_b->Pump();
  }
  ASSERT_FALSE(associated.has_value()) << "the handshake must still be under way";
  ASSERT_TRUE(heard()) << "bob answered";

  // Bob's next flight is late: well past the per-candidate budget.
  for (int i = 0; i < 20; ++i) {
    fixture->clock->Advance(10);
    fixture->mgr_a->Tick();
  }
  for (int i = 0; i < 200 && !associated; ++i) {
    fixture->PumpBoth();
    fixture->clock->Advance(5);
  }
  ASSERT_TRUE(associated.has_value());
  EXPECT_TRUE(*associated);
  ASSERT_NE(fixture->mgr_a->FindLink("bob"), nullptr);
  ASSERT_NE(fixture->mgr_a->Book().Find("bob"), nullptr);
  EXPECT_EQ(fixture->mgr_a->Book().Find("bob")->multiaddr, *good) << "connected on the address that answered";
}

// A dial to bob at addresses that never answer is displaced by bob's own link to us, connected meanwhile: the
// dial's waiter is told it succeeded, on that other link. The address it was trying proves nothing: it is not
// proved, the candidate order is unchanged, and the dial gives back its place among the dials.
TEST(PeerLinkTest, ADialDisplacedByAnotherLinkSucceedsAndProvesNothingAboutItsAddress) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  fixture->ep_a->SetAcceptEnabled(true);

  const std::string dead1 = "/ip4/203.0.113.1/udp/59998/adp/2/p2p/QmBob";
  const std::string dead2 = "/ip4/203.0.113.1/udp/59999/adp/2/p2p/QmBob";
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints("bob", {dead1, dead2}, AddressProof::Unproven)));
  fixture->mgr_a->Book().Config().dial_attempt_timeout = std::chrono::milliseconds(30);
  fixture->mgr_a->Book().Config().dial_timeout = std::chrono::milliseconds(5000);
  ASSERT_NE(fixture->mgr_a->Book().Find("bob"), nullptr);
  const auto order_before = fixture->mgr_a->Book().Find("bob")->candidates;
  ASSERT_EQ(order_before, (std::vector<std::string>{dead1, dead2}));

  std::optional<bool> first_ok;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { first_ok = result.isOk(); });
  ASSERT_EQ(fixture->mgr_a->Book().ConcurrentDials(), 1u);
  // The first address times out; the dial moves on to the second.
  for (int i = 0; i < 20 && fixture->mgr_a->Book().Find("bob")->multiaddr != dead2; ++i) {
    fixture->clock->Advance(10);
    fixture->mgr_a->Tick();
  }
  ASSERT_EQ(fixture->mgr_a->Book().Find("bob")->multiaddr, dead2);
  const auto under_way = [&] {
    const auto* link = fixture->mgr_a->FindLink("bob");
    return link && link->DialUnderWay();
  };
  for (int i = 0; i < 5 && !under_way(); ++i) { // the retry starts at the next Tick
    fixture->clock->Advance(1);
    fixture->mgr_a->Tick();
  }
  ASSERT_TRUE(under_way());

  // Bob dials us; the link stays apart from A's dial, which is still under way.
  ASSERT_TRUE(
      static_cast<bool>(fixture->mgr_b->RegisterEndpoint("alice", *FormatAdpMultiaddr(fixture->addr_a, "QmAlice"))));
  std::optional<bool> bob_ok;
  fixture->mgr_b->EnsureAssociation("alice", [&](LinkRoe result) { bob_ok = result.isOk(); });
  for (int i = 0; i < 200 && fixture->mgr_a->FindConnectedInboundLink() == nullptr; ++i) {
    fixture->pump_a->Pump(); // Pump only: keep A's dial under way
    fixture->pump_b->Pump();
  }
  ASSERT_NE(fixture->mgr_a->FindConnectedInboundLink(), nullptr);
  ASSERT_FALSE(first_ok.has_value()) << "A's dial must still be under way";
  const auto* dialing = fixture->mgr_a->FindLink("bob");
  ASSERT_NE(dialing, nullptr);
  ASSERT_TRUE(dialing->IsOutbound()) << "the dial key names A's dial, not the inbound link";
  ASSERT_TRUE(dialing->DialUnderWay());

  // The next association prefers the connected link and displaces A's dial.
  std::optional<bool> second_ok;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { second_ok = result.isOk(); });
  for (int i = 0; i < 10 && (!first_ok || !second_ok); ++i) {
    fixture->pump_a->Pump();
    fixture->pump_b->Pump();
  }
  ASSERT_TRUE(first_ok.has_value()) << "the displaced dial's waiter is told";
  EXPECT_TRUE(*first_ok) << "it succeeded, on the other link";
  ASSERT_TRUE(second_ok.has_value());
  EXPECT_TRUE(*second_ok);
  EXPECT_TRUE(fixture->mgr_a->IsConnected("bob"));

  EXPECT_FALSE(fixture->mgr_a->Book().IsProved("bob", dead2)) << "no handshake completed there";
  EXPECT_FALSE(fixture->mgr_a->Book().IsProved("bob", dead1));
  ASSERT_NE(fixture->mgr_a->Book().Find("bob"), nullptr);
  EXPECT_EQ(fixture->mgr_a->Book().Find("bob")->candidates, order_before);
  EXPECT_EQ(fixture->mgr_a->Book().ConcurrentDials(), 0u) << "the dial gave back its place";
}

// A yielding dial to a peer that answers keeps the full dial budget too, also at its only address: the short budget is
// for an address that has not answered.
TEST(PeerLinkTest, AYieldingDialThatIsAnsweredKeepsTheFullDialBudget) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto good = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(good));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *good)));
  fixture->mgr_a->Book().Config().dial_attempt_timeout = std::chrono::milliseconds(30);
  fixture->mgr_a->Book().Config().dial_timeout = std::chrono::milliseconds(5000);

  std::optional<bool> associated;
  fixture->mgr_a->EnsureAssociation("bob", LinkWork::Yielding, [&](LinkRoe result) { associated = result.isOk(); });
  const auto heard = [&] {
    const auto* link = fixture->mgr_a->FindLink("bob");
    const auto* conn = link ? link->ConnectionOrNull() : nullptr;
    return conn && conn->LastAuthRxMs() > 0;
  };
  for (int i = 0; i < 20 && !heard() && !associated; ++i) {
    fixture->pump_a->Pump();
    fixture->pump_b->Pump();
  }
  ASSERT_FALSE(associated.has_value()) << "the handshake must still be under way";
  ASSERT_TRUE(heard()) << "bob answered";
  ASSERT_TRUE(fixture->mgr_a->FindLink("bob")->IsYielding());

  // Bob's next flight is late: well past the attempt budget.
  for (int i = 0; i < 20; ++i) {
    fixture->clock->Advance(10);
    fixture->mgr_a->Tick();
  }
  for (int i = 0; i < 200 && !associated; ++i) {
    fixture->PumpBoth();
    fixture->clock->Advance(5);
  }
  ASSERT_TRUE(associated.has_value());
  EXPECT_TRUE(*associated) << "an address that answered is the peer, only slow";
}

TEST(AmpRuntimeDriveTest, PostDeferredRunsAfterWorkLane) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);

  std::vector<int> order;
  harness->runtime_a->PostToIo([&] {
    order.push_back(1);
    harness->runtime_a->PostDeferred([&] { order.push_back(3); });
    order.push_back(2);
  });
  harness->runtime_a->Drive();
  ASSERT_EQ(order.size(), 3u);
  EXPECT_EQ(order[0], 1);
  EXPECT_EQ(order[1], 2);
  EXPECT_EQ(order[2], 3);
}

TEST(AmpRuntimeDriveTest, NestedDriveIsRefused) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);

  int nested_drives = 0;
  int outer_steps = 0;
  harness->runtime_a->PostToIo([&] {
    ++outer_steps;
    harness->runtime_a->Drive(); // must no-op (exclusive driver)
    if (harness->runtime_a->IsDriving()) {
      ++nested_drives; // still in outer Drive — nested refused, flag still true
    }
  });
  harness->runtime_a->Drive();
  EXPECT_EQ(outer_steps, 1);
  EXPECT_EQ(nested_drives, 1);
  EXPECT_FALSE(harness->runtime_a->IsDriving());
}

TEST(AmpRuntimeDriveTest, PostAfterFiresOnAmpClock) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);

  bool fired = false;
  harness->runtime_a->PostAfter(std::chrono::milliseconds(50), [&] { fired = true; });
  harness->runtime_a->Drive();
  EXPECT_FALSE(fired);
  harness->clock->Advance(49);
  harness->runtime_a->Drive();
  EXPECT_FALSE(fired);
  harness->clock->Advance(1);
  harness->runtime_a->Drive();
  EXPECT_TRUE(fired);
}

TEST(AmpRuntimeDriveTest, BurstDialBlackholeExpiresOnAmpClock) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);

  const std::string blackhole = "/ip4/127.0.0.1/udp/1/adp/2/p2p/" + harness->peer_id_b;
  std::optional<BurstDialResult> done;
  harness->runtime_a->BurstDial({blackhole}, std::chrono::milliseconds(100),
                                [&](BurstDialResult r) { done = std::move(r); });

  for (size_t i = 0; i < 40 && !done; ++i) {
    harness->runtime_a->Drive();
    harness->clock->Advance(5);
  }
  ASSERT_TRUE(done.has_value());
  EXPECT_FALSE(done->ok);
  EXPECT_FALSE(done->error.empty());
  // Burst keys are per job: the dial book forgets them once the burst settles.
  const std::string key = std::string(kBurstDialKeyPrefix) + "0:" + pp::logging::LogId(harness->peer_id_b);
  EXPECT_FALSE(harness->mgr_a().GetLinkSnapshot(key).has_endpoint);
}

// A key registered for one job can be forgotten; the book otherwise kept every key ever
// registered (dial-back probes, punch targets, bridge targets — one per distinct peer).
TEST(AmpRuntimeDriveTest, UnregisterEndpointForgetsTheKey) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);
  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint("probe:1", harness->ma_b)));
  EXPECT_TRUE(harness->mgr_a().GetLinkSnapshot("probe:1").has_endpoint);
  harness->runtime_a->UnregisterEndpoint("probe:1");
  EXPECT_FALSE(harness->mgr_a().GetLinkSnapshot("probe:1").has_endpoint);
  harness->runtime_a->UnregisterEndpoint("never-registered"); // no-op
}

TEST(AmpRuntimeDriveTest, BurstDialConnectsPeer) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);

  std::optional<BurstDialResult> done;
  harness->runtime_a->BurstDial({harness->ma_b}, std::chrono::milliseconds(2000),
                                [&](BurstDialResult r) { done = std::move(r); });

  for (size_t i = 0; i < 500 && !done; ++i) {
    harness->PumpBoth();
    harness->clock->Advance(5);
  }
  ASSERT_TRUE(done.has_value()) << "BurstDial did not settle";
  EXPECT_TRUE(done->ok) << done->error;
  EXPECT_EQ(done->dialed, harness->ma_b) << "one address given, and the link came up at it";
  EXPECT_TRUE(harness->runtime_a->IsConnectedToPeerId(harness->peer_id_b));
  // The burst key is forgotten; the link it brought up stays.
  const std::string key = std::string(kBurstDialKeyPrefix) + "0:" + pp::logging::LogId(harness->peer_id_b);
  EXPECT_FALSE(harness->mgr_a().GetLinkSnapshot(key).has_endpoint);
  // Snapshot fields: a link that came up through the burst is labelled Punched.
  const auto snap = harness->runtime_a->SnapshotByPeerId(harness->peer_id_b);
  EXPECT_EQ(snap.path_kind, LinkPathKind::Punched);
  EXPECT_TRUE(snap.remote.has_value());
  EXPECT_GE(snap.last_rx_age_ms, 0);
}

/** An address naming B where nobody answers (port `port` of 127.0.0.1). */
std::string NobodyThere(const amp_test::AmpTestHarness& harness, const int port = 1) {
  return "/ip4/127.0.0.1/udp/" + std::to_string(port) + "/adp/2/p2p/" + harness.peer_id_b;
}

/** A bursts `addrs` at B (a 2 s window) and pumps until it settles; `meanwhile` runs once after it starts. */
std::optional<BurstDialResult> BurstAtB(amp_test::AmpTestHarness& harness, const std::vector<std::string>& addrs,
                                        const std::function<void()>& meanwhile = {}) {
  std::optional<BurstDialResult> done;
  harness.runtime_a->BurstDial(addrs, std::chrono::milliseconds(2000), [&](BurstDialResult r) { done = std::move(r); });
  if (meanwhile) {
    meanwhile();
  }
  for (size_t i = 0; i < 1000 && !done; ++i) {
    harness.PumpBoth();
    harness.clock->Advance(5);
  }
  return done;
}

/** A's link to B, dialled at B's own address under key "b", up. */
void ConnectAToB(amp_test::AmpTestHarness& harness) {
  ASSERT_TRUE(static_cast<bool>(harness.runtime_a->RegisterEndpoint("b", harness.ma_b)));
  harness.runtime_a->EnsureAssociation("b", [](LinkRoe) {});
  harness.PumpUntil([&] { return harness.runtime_a->IsConnectedToPeerId(harness.peer_id_b); });
  ASSERT_TRUE(harness.runtime_a->IsConnectedToPeerId(harness.peer_id_b));
}

// A burst at several addresses of one peer reports the address its link came up at, not the first it was given.
TEST(AmpRuntimeDriveTest, ABurstReportsTheAddressItsLinkCameUpAt) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);
  const std::optional<BurstDialResult> done = BurstAtB(*harness, {NobodyThere(*harness), harness->ma_b});
  ASSERT_TRUE(done.has_value()) << "BurstDial did not settle";
  ASSERT_TRUE(done->ok) << done->error;
  EXPECT_EQ(done->dialed, harness->ma_b);
}

// A link that comes up from an address the burst was not given (B dials A meanwhile) lands the burst, and names none.
TEST(AmpRuntimeDriveTest, ABurstLandedByALinkAtNoGivenAddressNamesNone) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);
  harness->ep_a->SetAcceptEnabled(true);
  const std::optional<BurstDialResult> done = BurstAtB(*harness, {NobodyThere(*harness)}, [&] {
    ASSERT_TRUE(static_cast<bool>(harness->runtime_b->RegisterEndpoint("a", harness->ma_a)));
    harness->runtime_b->EnsureAssociation("a", [](LinkRoe) {});
  });
  ASSERT_TRUE(done.has_value()) << "BurstDial did not settle";
  ASSERT_TRUE(done->ok) << done->error;
  EXPECT_TRUE(harness->runtime_a->IsConnectedToPeerId(harness->peer_id_b));
  EXPECT_EQ(done->dialed, "") << "the link stands at an address the burst was not given";
}

// A burst at a peer already linked reports the given address that link stands at, or none when it stands at none.
TEST(AmpRuntimeDriveTest, ABurstAtAPeerAlreadyLinkedNamesTheGivenAddressTheLinkStandsAt) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);
  ConnectAToB(*harness);
  std::optional<BurstDialResult> done = BurstAtB(*harness, {NobodyThere(*harness), harness->ma_b});
  ASSERT_TRUE(done.has_value() && done->ok);
  EXPECT_EQ(done->dialed, harness->ma_b) << "at a given one";
  done = BurstAtB(*harness, {NobodyThere(*harness)});
  ASSERT_TRUE(done.has_value() && done->ok);
  EXPECT_EQ(done->dialed, "") << "at none of them";
}

// Of the given addresses at the link's endpoint, the one naming the peer is reported: one naming another PeerId there
// (given first) is not.
TEST(AmpRuntimeDriveTest, ABurstNamesOnlyAnAddressNamingItsPeer) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);
  std::string other_named = harness->ma_b;
  other_named.replace(other_named.find(harness->peer_id_b), harness->peer_id_b.size(), harness->peer_id_a);
  const std::optional<BurstDialResult> done = BurstAtB(*harness, {other_named, harness->ma_b});
  ASSERT_TRUE(done.has_value() && done->ok) << (done ? done->error : "not settled");
  EXPECT_EQ(done->dialed, harness->ma_b);
}

// An IPv4-mapped IPv6 address is read as its IPv4 address: a link standing at B's IPv4 address is at it.
TEST(AmpRuntimeDriveTest, ABurstReadsAnIPv4MappedAddressAsItsIPv4Address) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);
  ConnectAToB(*harness);
  const auto b = ParseAdpMultiaddr(harness->ma_b);
  ASSERT_TRUE(static_cast<bool>(b) && b->endpoint.family == pp::adp::IpEndpoint::Family::V4);
  const std::string mapped = "/ip6/::ffff:" + std::to_string(b->endpoint.addr[0]) + "." +
                             std::to_string(b->endpoint.addr[1]) + "." + std::to_string(b->endpoint.addr[2]) + "." +
                             std::to_string(b->endpoint.addr[3]) + "/udp/" + std::to_string(b->endpoint.port) +
                             "/adp/2/p2p/" + harness->peer_id_b;
  ASSERT_TRUE(static_cast<bool>(ParseAdpMultiaddr(mapped))) << mapped;
  const std::optional<BurstDialResult> done = BurstAtB(*harness, {mapped});
  ASSERT_TRUE(done.has_value() && done->ok) << (done ? done->error : "not settled");
  EXPECT_EQ(done->dialed, mapped);
}

/** A harness whose runtimes may run `dials` dials at once. */
std::unique_ptr<amp_test::AmpTestHarness> HarnessDialingAtOnce(const size_t dials) {
  auto harness = std::make_unique<amp_test::AmpTestHarness>();
  pp::amp::PeerLinkConfig config = amp_test::AmpTestLinkConfig();
  config.max_concurrent_dials = dials;
  const auto built = amp_test::AmpTestHarness::Build(*harness, config);
  EXPECT_TRUE(static_cast<bool>(built)) << built.error().message;
  return harness;
}

// A burst takes eight addresses: the eighth can be the one it reports; a ninth is not dialled. (Room for eight dials
// at once: past max_concurrent_dials, a burst's later addresses are refused as any dial is.)
TEST(AmpRuntimeDriveTest, ABurstTakesEightAddressesAndReportsTheLast) {
  ASSERT_GE(sodium_init(), 0);
  auto harness = HarnessDialingAtOnce(8);
  std::vector<std::string> addrs;
  for (int port = 1; port <= 7; ++port) {
    addrs.push_back(NobodyThere(*harness, port));
  }
  addrs.push_back(harness->ma_b);
  std::optional<BurstDialResult> done = BurstAtB(*harness, addrs);
  ASSERT_TRUE(done.has_value() && done->ok) << (done ? done->error : "not settled");
  EXPECT_EQ(done->dialed, harness->ma_b);

  auto other = HarnessDialingAtOnce(9);
  addrs.clear();
  for (int port = 1; port <= 8; ++port) {
    addrs.push_back(NobodyThere(*other, port));
  }
  addrs.push_back(other->ma_b);
  done = BurstAtB(*other, addrs);
  ASSERT_TRUE(done.has_value());
  EXPECT_FALSE(done->ok) << "the ninth, " << other->ma_b << ", was dialled";
  EXPECT_FALSE(other->runtime_a->IsConnectedToPeerId(other->peer_id_b));
}

// A burst dial's address is proved for the dial only as it is for the peer: under the peer's own key.
struct BurstAnswer {
  std::optional<BurstDialResult> done;
  std::optional<LinkEvent> failed;
};

/** B refuses every dialer (its table holds none); A bursts `addrs` at B and pumps until the burst settles. */
BurstAnswer BurstAtRefusingB(amp_test::AmpTestHarness& harness, const std::vector<std::string>& addrs) {
  harness.mgr_b().Book().Config().max_links = 0;
  BurstAnswer out;
  harness.mgr_a().AddLinkEventListener([&out](const LinkEvent& event) {
    if (event.kind == LinkEvent::Kind::DialFailed && event.dial_key.rfind(kBurstDialKeyPrefix, 0) == 0) {
      out.failed = event;
    }
  });
  harness.runtime_a->BurstDial(addrs, std::chrono::milliseconds(2000),
                               [&out](BurstDialResult r) { out.done = std::move(r); });
  for (size_t i = 0; i < 600 && !(out.done && out.failed); ++i) {
    harness.PumpBoth();
    harness.clock->Advance(5);
  }
  return out;
}

/** `ma`'s address as an IPv4-mapped IPv6 address (::ffff:a.b.c.d), same port and peer id. */
std::string MappedForm(const pp::adp::IpEndpoint& v4, const std::string& peer_id) {
  std::array<uint8_t, 16> bytes{};
  bytes[10] = 0xff;
  bytes[11] = 0xff;
  for (size_t i = 0; i < 4; ++i) {
    bytes[12 + i] = v4.addr[i];
  }
  return *FormatAdpMultiaddr(pp::adp::IpEndpoint::V6(bytes, v4.port), peer_id);
}

TEST(AmpRuntimeDriveTest, ABurstAtAnAddressProvedForThePeerCarriesItsAnswer) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);
  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint(harness->peer_id_b, harness->ma_b)));

  const auto out = BurstAtRefusingB(*harness, {harness->ma_b});
  ASSERT_TRUE(out.done.has_value());
  EXPECT_FALSE(out.done->ok);
  ASSERT_TRUE(out.failed.has_value());
  EXPECT_EQ(out.failed->proved_addresses_tried, std::vector<std::string>{harness->ma_b});
  ASSERT_TRUE(out.failed->proved_answer.has_value());
  EXPECT_EQ(out.failed->proved_answer->address, harness->ma_b);
  EXPECT_EQ(out.failed->proved_answer->kind, DialAnswerKind::Close);
  EXPECT_EQ(out.failed->proved_answer->peer_close_reason, adp::CloseReason::TableFull);
}

TEST(AmpRuntimeDriveTest, ABurstAtAnAddressNotProvedForThePeerCarriesNoAnswer) {
  ASSERT_GE(sodium_init(), 0);
  for (const bool known_unproven : {false, true}) {
    auto created = amp_test::AmpTestHarness::Create();
    ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
    auto harness = std::move(*created);
    if (known_unproven) { // the peer's key holds the address, unproven
      ASSERT_TRUE(static_cast<bool>(
          harness->runtime_a->RegisterEndpoint(harness->peer_id_b, harness->ma_b, AddressProof::Unproven)));
    }

    const auto out = BurstAtRefusingB(*harness, {harness->ma_b});
    ASSERT_TRUE(out.done.has_value());
    EXPECT_FALSE(out.done->ok);
    ASSERT_TRUE(out.failed.has_value()) << "known_unproven=" << known_unproven;
    EXPECT_TRUE(out.failed->proved_addresses_tried.empty());
    EXPECT_FALSE(out.failed->proved_answer.has_value()) << "known_unproven=" << known_unproven;
  }
}

TEST(AmpRuntimeDriveTest, ABurstAddressProvedForThePeerInAnotherFormCounts) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);
  // Proved under the peer's key as ::ffff:a.b.c.d; the burst names it as a.b.c.d.
  const std::string mapped = MappedForm(harness->addr_b, harness->peer_id_b);
  ASSERT_NE(mapped, harness->ma_b);
  ASSERT_TRUE(static_cast<bool>(harness->runtime_a->RegisterEndpoint(harness->peer_id_b, mapped)));

  const auto out = BurstAtRefusingB(*harness, {harness->ma_b});
  ASSERT_TRUE(out.failed.has_value());
  EXPECT_EQ(out.failed->proved_addresses_tried, std::vector<std::string>{harness->ma_b});
  ASSERT_TRUE(out.failed->proved_answer.has_value());
  EXPECT_EQ(out.failed->proved_answer->address, harness->ma_b);
}

TEST(DialBookTest, AnAddressIsProvedInWhicheverFormItIsWritten) {
  DialBook book{PeerLinkConfig{}};
  const auto v4 = adp::IpEndpoint::V4(198, 51, 100, 7, 4001);
  const std::string plain = *FormatAdpMultiaddr(v4, "QmBob");
  const std::string mapped = MappedForm(v4, "QmBob");
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("QmBob", mapped)));
  EXPECT_TRUE(book.IsProvedAddress("QmBob", plain));
  EXPECT_TRUE(book.IsProvedAddress("QmBob", mapped));
  EXPECT_FALSE(book.IsProved("QmBob", plain)) << "IsProved compares as written";
  // Another peer id, port or address is not the same address; nor is anything under another key.
  EXPECT_FALSE(book.IsProvedAddress("QmBob", *FormatAdpMultiaddr(v4, "QmCarol")));
  EXPECT_FALSE(book.IsProvedAddress("QmBob", *FormatAdpMultiaddr(adp::IpEndpoint::V4(198, 51, 100, 7, 4002), "QmBob")));
  EXPECT_FALSE(book.IsProvedAddress("QmBob", *FormatAdpMultiaddr(adp::IpEndpoint::V4(198, 51, 100, 8, 4001), "QmBob")));
  EXPECT_FALSE(book.IsProvedAddress("QmCarol", plain));
  // A hostname: the same name in any letter case, family and port.
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("QmDan", "/dns4/node.example.org/udp/4001/adp/2/p2p/QmDan")));
  EXPECT_TRUE(book.IsProvedAddress("QmDan", "/dns4/Node.Example.ORG/udp/4001/adp/2/p2p/QmDan"));
  EXPECT_FALSE(book.IsProvedAddress("QmDan", "/dns6/node.example.org/udp/4001/adp/2/p2p/QmDan"));
  EXPECT_FALSE(book.IsProvedAddress("QmDan", "/dns4/node.example.org/udp/4002/adp/2/p2p/QmDan"));
  // Unproven registrations prove nothing, in any form.
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("QmEve", plain, AddressProof::Unproven)));
  EXPECT_FALSE(book.IsProvedAddress("QmEve", mapped));
}

TEST(AmpRuntimeDriveTest, IsConnectedToPeerIdIgnoresCarrierOnly) {
  ASSERT_GE(sodium_init(), 0);
  auto created = amp_test::AmpTestHarness::Create();
  ASSERT_TRUE(static_cast<bool>(created)) << created.error().message;
  auto harness = std::move(*created);

  // With no ADP association, carrier-only presence must not look "connected" to BurstDial.
  EXPECT_FALSE(harness->runtime_a->IsConnectedToPeerId(harness->peer_id_b));
  EXPECT_FALSE(harness->mgr_a().IsConnectedToPeerId(harness->peer_id_b));
}

} // namespace
namespace {

TEST(PeerLinkConfigTest, DefaultsAreValid) {
  EXPECT_TRUE(static_cast<bool>(ValidatePeerLinkConfig(PeerLinkConfig{})));
}

TEST(PeerLinkConfigTest, RejectsCombinationsThatCannotWork) {
  auto invalid = [](const std::function<void(PeerLinkConfig&)>& edit) {
    PeerLinkConfig c;
    edit(c);
    return !ValidatePeerLinkConfig(c);
  };
  // The v2.13.2 stall: replay window smaller than the send window.
  EXPECT_TRUE(invalid([](PeerLinkConfig& c) { c.adp.replay_window = c.adp.reliable_window - 1; }));
  EXPECT_TRUE(invalid([](PeerLinkConfig& c) { c.adp.reliable_window = 0; }));
  EXPECT_TRUE(invalid([](PeerLinkConfig& c) { c.adp.max_rtx = 0; }));
  EXPECT_TRUE(invalid([](PeerLinkConfig& c) { c.adp.alive_timeout_ms = c.adp.rtx_interval_ms; }));
  EXPECT_TRUE(invalid([](PeerLinkConfig& c) { c.mux.max_concurrent_channels = 0; }));
  EXPECT_TRUE(invalid([](PeerLinkConfig& c) { c.mux.max_queued_bytes = 1024; }));
  EXPECT_TRUE(
      invalid([](PeerLinkConfig& c) { c.mux.frag_assembly_timeout_ms = c.adp.rtx_interval_ms * c.adp.max_rtx - 1; }));
  // A larger, consistent window is fine.
  EXPECT_FALSE(invalid([](PeerLinkConfig& c) {
    c.adp.reliable_window = 512;
    c.adp.replay_window = 512;
  }));
  // A budget that is on needs a window to count in (A-ADV-01/05/07).
  EXPECT_TRUE(invalid([](PeerLinkConfig& c) { c.budgets.pre_session = {.per_source = 8, .window_ms = 0}; }));
  EXPECT_TRUE(invalid([](PeerLinkConfig& c) { c.budgets.pre_session = {.per_source = 8, .max_sources = 0}; }));
  EXPECT_TRUE(invalid([](PeerLinkConfig& c) { c.budgets.opens = {.per_window = 8, .window_ms = 0}; }));
  EXPECT_TRUE(invalid([](PeerLinkConfig& c) { c.budgets.min_rekey_interval = std::chrono::milliseconds(-1); }));
  EXPECT_FALSE(invalid([](PeerLinkConfig& c) {
    c.budgets.pre_session = {.per_source = 8, .per_association = 64};
    c.budgets.opens = {.per_window = 32};
    c.budgets.min_rekey_interval = std::chrono::seconds(10);
  }));
}

// The dial book holds max_links + 2 x max_concurrent_dials + dial_book_room keys, so a host that raises max_links alone
// keeps a valid config; the sum stops at the type's most.
TEST(PeerLinkConfigTest, TheDialBookHasRoomPastTheKeysItKeeps) {
  const auto config = [](const size_t links, const size_t dials, const size_t room) {
    PeerLinkConfig c;
    c.max_links = links;
    c.max_concurrent_dials = dials;
    c.dial_book_room = room;
    return c;
  };
  const PeerLinkConfig defaults;
  EXPECT_EQ(defaults.dial_book_room, 1024u);
  EXPECT_EQ(DialBook::KeyCap(defaults), defaults.max_links + 2 * defaults.max_concurrent_dials + 1024);
  EXPECT_TRUE(static_cast<bool>(ValidatePeerLinkConfig(defaults)));

  const PeerLinkConfig serving = config(16384, defaults.max_concurrent_dials, defaults.dial_book_room);
  EXPECT_TRUE(static_cast<bool>(ValidatePeerLinkConfig(serving))) << "max_links raised alone";
  EXPECT_EQ(DialBook::KeyCap(serving), 16384 + 2 * defaults.max_concurrent_dials + 1024);

  EXPECT_FALSE(static_cast<bool>(ValidatePeerLinkConfig(config(48, 6, 0)))) << "no room past the kept keys";
  EXPECT_TRUE(static_cast<bool>(ValidatePeerLinkConfig(config(48, 6, 1))));
  EXPECT_EQ(DialBook::KeyCap(config(0, 0, 1)), 1u);

  constexpr size_t kMax = std::numeric_limits<size_t>::max();
  EXPECT_EQ(DialBook::KeyCap(config(kMax - 3, 1, 1)), kMax) << "max_links + 2 + 1 stops at the most";
  EXPECT_EQ(DialBook::KeyCap(config(kMax - 4, 1, 1)), kMax - 1);
  EXPECT_EQ(DialBook::KeyCap(config(kMax, 0, 1)), kMax);
  EXPECT_EQ(DialBook::KeyCap(config(0, kMax, 1)), kMax);
  EXPECT_EQ(DialBook::KeyCap(config(0, kMax / 2 + 1, 0)), kMax) << "2 x dials alone past the most";
  EXPECT_EQ(DialBook::KeyCap(config(1, 0, kMax)), kMax);
  EXPECT_TRUE(static_cast<bool>(ValidatePeerLinkConfig(config(kMax, kMax, kMax))));
}

// A dial's deadline is the clock plus dial_timeout: more than 0 and at most an hour, so the sum never wraps.
TEST(PeerLinkConfigTest, TheDialTimeoutIsMoreThanZeroAndAtMostAnHour) {
  const auto valid = [](const std::chrono::milliseconds timeout) {
    PeerLinkConfig c;
    c.dial_timeout = timeout;
    return static_cast<bool>(ValidatePeerLinkConfig(c));
  };
  EXPECT_TRUE(valid(PeerLinkConfig{}.dial_timeout));
  EXPECT_FALSE(valid(std::chrono::milliseconds(0)));
  EXPECT_FALSE(valid(std::chrono::milliseconds(-1)));
  EXPECT_TRUE(valid(std::chrono::milliseconds(1)));
  EXPECT_TRUE(valid(std::chrono::hours(1)));
  EXPECT_FALSE(valid(std::chrono::hours(1) + std::chrono::milliseconds(1)));
  EXPECT_FALSE(valid(std::chrono::milliseconds::max()));
  EXPECT_FALSE(valid(std::chrono::milliseconds::min()));
}

// v8: a node's budgets are on by default, at a desktop's preset (docs/ops/TUNING.md); Off() is v7.x's.
TEST(PeerLinkConfigTest, TheBudgetsAreOnByDefault) {
  const PeerLinkBudgets budgets;
  EXPECT_EQ(budgets.pre_session.per_source, 64u);
  EXPECT_EQ(budgets.pre_session.max_sources, 4096u);
  EXPECT_EQ(budgets.pre_session.window_ms, 1000);
  EXPECT_EQ(budgets.pre_session.per_association, 256u);
  EXPECT_EQ(budgets.opens.per_window, 64u);
  EXPECT_EQ(budgets.opens.window_ms, 1000);
  EXPECT_EQ(budgets.min_rekey_interval, std::chrono::milliseconds(10'000));
  EXPECT_TRUE(static_cast<bool>(ValidatePeerLinkConfig(PeerLinkConfig{}))) << "the defaults are a valid config";

  const PeerLinkBudgets off = PeerLinkBudgets::Off();
  EXPECT_EQ(off.pre_session.per_source, 0u);
  EXPECT_EQ(off.pre_session.per_association, 0u);
  EXPECT_EQ(off.opens.per_window, 0u);
  EXPECT_EQ(off.min_rekey_interval.count(), 0);
}

TEST(PeerLinkConfigTest, AmpStackRefusesInvalidConfig) {
  auto hub = adp::MemoryDatagramIo::MakeHub();
  auto io = std::make_shared<adp::MemoryDatagramIo>(hub, adp::IpEndpoint::V4(10, 9, 0, 1, 1000));
  AmpStack::Config config;
  config.local_peer_id = "QmTest";
  config.link_config.adp.replay_window = 1;
  auto stack = AmpStack::Create(io, std::make_shared<adp::VirtualClock>(1'000'000), std::move(config));
  ASSERT_FALSE(static_cast<bool>(stack));
  EXPECT_NE(stack.error().message.find("replay_window"), std::string::npos) << stack.error().message;
}

// PeerLinkConfig tuning reaches the endpoint and every link's mux.
TEST(PeerLinkConfigTest, TuningReachesEndpointAndLinkMux) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false, [](PeerLinkConfig& c) {
    c.adp.reliable_window = 32;
    c.adp.replay_window = 32;
    c.mux.max_concurrent_channels = 3;
  });
  ASSERT_TRUE(static_cast<bool>(fixture));
  EXPECT_EQ(fixture->ep_a->Tuning().reliable_window, 32u);
  EXPECT_EQ(fixture->ep_b->Tuning().reliable_window, 32u);

  auto bob_addr = FormatAdpMultiaddr(fixture->addr_b, "QmBob");
  ASSERT_TRUE(static_cast<bool>(bob_addr));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *bob_addr)));
  fixture->mgr_b->SetProtocolHandler("/x/1", [](LinkHandle, const std::string&, uint32_t) {});
  bool associated = false;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe r) { associated = static_cast<bool>(r); });
  fixture->PumpUntil([&] { return associated && fixture->mgr_b->FindConnectedInboundLink() != nullptr; });
  ASSERT_TRUE(associated);

  // Bob's mux allows 3 channels (capability channel included): some opens are refused.
  size_t opened = 0;
  size_t refused = 0;
  for (int i = 0; i < 6; ++i) {
    std::optional<uint32_t> ch;
    bool done = false;
    fixture->mgr_a->OpenChannel("bob", "/x/1", ControlJsonChannelPolicy(), [&](ChannelRoe r) {
      if (r) {
        ch = r.value();
      }
      done = true;
    });
    fixture->PumpUntil([&] { return done; });
    if (!ch) {
      ++refused;
      continue;
    }
    std::optional<bool> ok;
    fixture->mgr_a->WhenChannelOpenIn("bob", *ch, std::chrono::milliseconds(2000), [&](bool v) { ok = v; });
    fixture->PumpUntil([&] { return ok.has_value(); });
    (ok && *ok) ? ++opened : ++refused;
  }
  EXPECT_GE(opened, 1u);
  EXPECT_LE(opened, 3u);
  EXPECT_GE(refused, 3u);
}

} // namespace

// What a peer's reachability can be judged by: one DialFailed when every candidate missed, none for
// each candidate on the way (those are Dropped attempts) and none for a dial this side aborted.
TEST(PeerLinkTest, ADialThatMissesEveryCandidateReportsDialFailedOnce) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  fixture->mgr_a->Book().Config().dial_attempt_timeout = std::chrono::milliseconds(30);
  fixture->mgr_a->Book().Config().dial_timeout = std::chrono::milliseconds(5000);
  std::vector<LinkEvent> events;
  fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) { events.push_back(event); });

  const std::string key = "QmGone";
  auto dead1 = FormatAdpMultiaddr(adp::IpEndpoint::V4(10, 9, 9, 1, 901), key);
  auto dead2 = FormatAdpMultiaddr(adp::IpEndpoint::V4(10, 9, 9, 2, 902), key);
  ASSERT_TRUE(dead1 && dead2);
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints(key, {*dead1, *dead2})));
  std::optional<bool> dial_ok;
  fixture->mgr_a->EnsureAssociation(key, [&](LinkRoe result) { dial_ok = result.isOk(); });
  for (int i = 0; i < 1000 && !dial_ok; ++i) {
    fixture->clock->Advance(10);
    fixture->PumpBoth();
  }
  ASSERT_TRUE(dial_ok.has_value());
  EXPECT_FALSE(*dial_ok);
  fixture->PumpBoth();

  int failed = 0;
  int attempts = 0;
  for (const LinkEvent& event : events) {
    if (event.kind == LinkEvent::Kind::DialFailed) {
      ++failed;
      EXPECT_EQ(event.dial_key, key);
      EXPECT_EQ(event.peer_id, key) << "the dial book knows the peer";
      EXPECT_EQ(event.reason, LinkDropReason::HandshakeTimeout);
      EXPECT_TRUE(event.outbound);
    } else if (event.kind == LinkEvent::Kind::Dropped && !event.was_connected) {
      ++attempts;
    }
  }
  EXPECT_EQ(failed, 1) << "once, after the last candidate";
  EXPECT_GE(attempts, 1) << "each missed candidate is an attempt";
  EXPECT_STREQ(LinkEventKindName(LinkEvent::Kind::DialFailed), "dial-failed");

  // A dial this side aborts says nothing about the peer.
  events.clear();
  dial_ok.reset();
  fixture->mgr_a->ClearDialBackoff(key);
  fixture->mgr_a->EnsureAssociation(key, [&](LinkRoe result) { dial_ok = result.isOk(); });
  fixture->mgr_a->AbortInflightDial(key);
  for (int i = 0; i < 50; ++i) {
    fixture->clock->Advance(10);
    fixture->PumpBoth();
  }
  for (const LinkEvent& event : events) {
    EXPECT_NE(event.kind, LinkEvent::Kind::DialFailed);
  }
}

} // namespace pp::amp

// Release compatibility (STACK.md): readers tolerate what a
// later release sends, refusals say why, and a version mismatch says who must update. Every change is additive on
// the wire: each test below also runs against what a v6.0.0 node sends or reads.
namespace pp::amp {
namespace {

/**
 * Rewrites the handshake datagrams bob sends or receives. Before keys they are HMAC'd with the public pre-session
 * key, so a test can change one and seal it again as a node of another release would have written it.
 */
class RewriteHandshakeIo final : public adp::DatagramIo {
public:
  /** Changes a decoded handshake packet; false leaves the datagram as it was. */
  using Rewrite = std::function<bool(adp::WirePacket& packet)>;

  RewriteHandshakeIo(std::shared_ptr<adp::DatagramIo> inner, Rewrite on_send, Rewrite on_recv = {})
      : inner_(std::move(inner)), on_send_(std::move(on_send)), on_recv_(std::move(on_recv)) {}
  Roe<void> SendTo(const adp::IpEndpoint& peer, std::span<const uint8_t> datagram) override {
    const auto rewritten = Apply(on_send_, datagram);
    return inner_->SendTo(peer, rewritten);
  }
  Roe<std::optional<std::pair<adp::IpEndpoint, std::vector<uint8_t>>>> RecvFrom() override {
    auto got = inner_->RecvFrom();
    if (got && got->has_value()) {
      (*got)->second = Apply(on_recv_, (*got)->second);
    }
    return got;
  }
  adp::IpEndpoint LocalEndpoint() const override { return inner_->LocalEndpoint(); }
  size_t rewritten = 0;

private:
  std::vector<uint8_t> Apply(const Rewrite& rewrite, std::span<const uint8_t> datagram) {
    std::vector<uint8_t> out(datagram.begin(), datagram.end());
    const adp::HmacBinder binder(PreSessionPeerKey());
    auto packet = adp::WireCodec::Decode(datagram);
    if (!rewrite || !packet || !binder.Verify(datagram) || !rewrite(*packet)) {
      return out;
    }
    auto encoded = adp::WireCodec::Encode(*packet);
    auto sealed = encoded ? binder.Seal(*encoded) : Roe<std::vector<uint8_t>>(Error("encode failed"));
    if (!sealed) {
      return out;
    }
    ++rewritten;
    return *sealed;
  }

  std::shared_ptr<adp::DatagramIo> inner_;
  Rewrite on_send_;
  Rewrite on_recv_;
};

/** A `type` hello's version byte set to `version`, in its first piece (MshChunk index 0, or a whole Msh message). */
RewriteHandshakeIo::Rewrite SetHelloVersion(const MshMessageType type, const uint8_t version) {
  return [type, version](adp::WirePacket& packet) {
    auto& p = packet.payload;
    if (packet.type != adp::PacketType::PlainReliable || p.size() < 8 || p[1] != static_cast<uint8_t>(type)) {
      return false;
    }
    if (p[0] == static_cast<uint8_t>(AmpAdpPayloadKind::MshChunk) && p[2] == 0 && p[3] == 0) {
      p[7] = version; // [kind][type][index u16][count u16], then the hello: [type][version]
      return true;
    }
    if (p[0] == static_cast<uint8_t>(AmpAdpPayloadKind::Msh)) {
      p[3] = version; // [kind][type], then the hello
      return true;
    }
    return false;
  };
}

/** Bob as a v6.0.0 node: its Close carries no payload. */
bool StripClosePayload(adp::WirePacket& packet) {
  if (packet.type != adp::PacketType::Close || packet.payload.empty()) {
    return false;
  }
  packet.payload.clear();
  return true;
}

struct DialOutcome {
  std::optional<LinkRoe> result;
  std::vector<LinkEvent> a_events;
  std::vector<LinkEvent> b_events;
  int64_t took_ms = 0;

  const LinkEvent* Find(const std::vector<LinkEvent>& events, const LinkEvent::Kind kind) const {
    for (const auto& e : events) {
      if (e.kind == kind) {
        return &e;
      }
    }
    return nullptr;
  }
};

DialOutcome DialBob(PeerLinkFixture& fixture) {
  DialOutcome out;
  fixture.mgr_a->AddLinkEventListener([&out](const LinkEvent& e) { out.a_events.push_back(e); });
  fixture.mgr_b->AddLinkEventListener([&out](const LinkEvent& e) { out.b_events.push_back(e); });
  EXPECT_TRUE(static_cast<bool>(fixture.mgr_a->RegisterEndpoint("bob", *FormatAdpMultiaddr(fixture.addr_b, "QmBob"))));
  fixture.mgr_a->EnsureAssociation("bob", [&out](LinkRoe r) { out.result = std::move(r); });
  out.took_ms = fixture.PumpTimed([&] { return out.result.has_value(); }, 9000);
  fixture.PumpTimed([] { return false; }, 50); // the events that follow
  return out;
}

// A full table's refusal says so (its Close's reason byte), and the dial-failed event carries it.
TEST(ReleaseCompatTest, AFullTableSaysSoInItsClose) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false, {}, [](PeerLinkConfig& c) { c.max_links = 0; });
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto out = DialBob(*fixture);
  ASSERT_TRUE(out.result.has_value());
  ASSERT_FALSE(out.result->isOk());
  EXPECT_EQ(out.result->error().GetCode(), LinkErr::TransportFailed);
  EXPECT_NE(out.result->error().message.find("its link table is full"), std::string::npos)
      << out.result->error().message;
  EXPECT_LT(out.took_ms, 1000);
  const auto* failed = out.Find(out.a_events, LinkEvent::Kind::DialFailed);
  ASSERT_NE(failed, nullptr);
  EXPECT_EQ(failed->reason, LinkDropReason::TransportFailed) << "the reason a host reads is as before";
  EXPECT_EQ(failed->peer_close_reason, adp::CloseReason::TableFull);
}

// Compatibility: a v6.0.0 responder's Close has no payload. The dialer reads it as before: refused, at once,
// TransportFailed — only the text now says no reason was given.
TEST(ReleaseCompatTest, AV600StyleEmptyCloseReadsAsARefusalAsBefore) {
  ASSERT_GE(sodium_init(), 0);
  std::shared_ptr<RewriteHandshakeIo> io;
  auto fixture = PeerLinkFixture::Create(
      false, {}, [](PeerLinkConfig& c) { c.max_links = 0; },
      [&](std::shared_ptr<adp::DatagramIo> inner) {
        io = std::make_shared<RewriteHandshakeIo>(std::move(inner), StripClosePayload);
        return io;
      });
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto out = DialBob(*fixture);
  ASSERT_GE(io->rewritten, 1u) << "bob sent no Close";
  ASSERT_TRUE(out.result.has_value());
  ASSERT_FALSE(out.result->isOk());
  EXPECT_EQ(out.result->error().GetCode(), LinkErr::TransportFailed);
  EXPECT_NE(out.result->error().message.find("refused by the peer (no reason given"), std::string::npos)
      << out.result->error().message;
  EXPECT_LT(out.took_ms, 1000);
  const auto* failed = out.Find(out.a_events, LinkEvent::Kind::DialFailed);
  ASSERT_NE(failed, nullptr);
  EXPECT_EQ(failed->peer_close_reason, adp::CloseReason::Unspecified);
}

// An admission refusal says so.
TEST(ReleaseCompatTest, AnAdmissionRefusalSaysSo) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false);
  ASSERT_TRUE(static_cast<bool>(fixture));
  fixture->mgr_b->SetInboundAdmission([] { return false; });
  auto out = DialBob(*fixture);
  ASSERT_TRUE(out.result.has_value());
  ASSERT_FALSE(out.result->isOk());
  EXPECT_NE(out.result->error().message.find("admission"), std::string::npos) << out.result->error().message;
  const auto* failed = out.Find(out.a_events, LinkEvent::Kind::DialFailed);
  ASSERT_NE(failed, nullptr);
  EXPECT_EQ(failed->peer_close_reason, adp::CloseReason::Admission);
}

// A ServerHello of an MSH version the dialer does not speak (a newer responder) fails the dial at once as a
// version mismatch — not "handshake failed" — and the event says the peer is newer: this side must update.
TEST(ReleaseCompatTest, AServerHelloOfANewerMshVersionIsAVersionMismatchPeerNewer) {
  ASSERT_GE(sodium_init(), 0);
  std::shared_ptr<RewriteHandshakeIo> io;
  auto fixture = PeerLinkFixture::Create(false, {}, {}, [&](std::shared_ptr<adp::DatagramIo> inner) {
    io = std::make_shared<RewriteHandshakeIo>(std::move(inner), SetHelloVersion(MshMessageType::ServerHello, 2));
    return io;
  });
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto out = DialBob(*fixture);
  ASSERT_GE(io->rewritten, 1u);
  ASSERT_TRUE(out.result.has_value());
  ASSERT_FALSE(out.result->isOk());
  EXPECT_EQ(out.result->error().GetCode(), LinkErr::VersionMismatch) << out.result->error().message;
  EXPECT_NE(out.result->error().message.find("this side must update"), std::string::npos)
      << out.result->error().message;
  EXPECT_LT(out.took_ms, 1000) << "at once, not at the dial timeout";
  const auto* failed = out.Find(out.a_events, LinkEvent::Kind::DialFailed);
  ASSERT_NE(failed, nullptr);
  EXPECT_EQ(failed->reason, LinkDropReason::VersionMismatch);
  ASSERT_TRUE(failed->version_mismatch.has_value());
  EXPECT_EQ(failed->version_mismatch->layer, VersionLayer::Msh);
  EXPECT_EQ(failed->version_mismatch->ours, kMshVersion);
  EXPECT_EQ(failed->version_mismatch->theirs, std::vector<uint8_t>{2});
  EXPECT_EQ(failed->version_mismatch->skew, VersionSkew::PeerNewer);
}

// A responder that does not speak the ClientHello's MSH version (here an older dialer's, v0) drops it as a
// version mismatch, the peer older, and its Close names the versions it speaks; the dialer stops at once on it.
TEST(ReleaseCompatTest, AClientHelloOfAnotherMshVersionGetsACloseNamingTheResponders) {
  ASSERT_GE(sodium_init(), 0);
  std::shared_ptr<RewriteHandshakeIo> io;
  auto fixture = PeerLinkFixture::Create(false, {}, {}, [&](std::shared_ptr<adp::DatagramIo> inner) {
    io = std::make_shared<RewriteHandshakeIo>(std::move(inner), RewriteHandshakeIo::Rewrite{},
                                              SetHelloVersion(MshMessageType::ClientHello, 0));
    return io;
  });
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto out = DialBob(*fixture);
  ASSERT_GE(io->rewritten, 1u);
  ASSERT_TRUE(out.result.has_value());
  ASSERT_FALSE(out.result->isOk());
  EXPECT_EQ(out.result->error().GetCode(), LinkErr::VersionMismatch) << out.result->error().message;
  EXPECT_LT(out.took_ms, 1000) << "at once, not at the dial timeout";
  const auto* failed = out.Find(out.a_events, LinkEvent::Kind::DialFailed);
  ASSERT_NE(failed, nullptr);
  EXPECT_EQ(failed->peer_close_reason, adp::CloseReason::UnsupportedMshVersion);
  ASSERT_TRUE(failed->version_mismatch.has_value());
  EXPECT_EQ(failed->version_mismatch->layer, VersionLayer::Msh);
  EXPECT_EQ(failed->version_mismatch->theirs, std::vector<uint8_t>{kMshVersion}) << "bob's Close named his";

  const auto* dropped = out.Find(out.b_events, LinkEvent::Kind::Dropped);
  ASSERT_NE(dropped, nullptr);
  EXPECT_EQ(dropped->reason, LinkDropReason::VersionMismatch);
  ASSERT_TRUE(dropped->version_mismatch.has_value());
  EXPECT_EQ(dropped->version_mismatch->theirs, std::vector<uint8_t>{0});
  EXPECT_EQ(dropped->version_mismatch->skew, VersionSkew::PeerOlder) << "the dialer must update";
}

/** Bob as a node of another wire version: every datagram it receives is answered with version negotiation. */
class WireVersionIo final : public adp::DatagramIo {
public:
  WireVersionIo(std::shared_ptr<adp::DatagramIo> inner, std::vector<uint8_t> versions)
      : inner_(std::move(inner)), versions_(std::move(versions)) {}
  Roe<void> SendTo(const adp::IpEndpoint& peer, std::span<const uint8_t> datagram) override {
    return inner_->SendTo(peer, datagram);
  }
  Roe<std::optional<std::pair<adp::IpEndpoint, std::vector<uint8_t>>>> RecvFrom() override {
    while (true) {
      auto got = inner_->RecvFrom();
      if (!got || !got->has_value()) {
        return got;
      }
      (void)inner_->SendTo((*got)->first, adp::WireCodec::EncodeVersionNegotiation((*got)->second, versions_));
    }
  }
  adp::IpEndpoint LocalEndpoint() const override { return inner_->LocalEndpoint(); }

private:
  std::shared_ptr<adp::DatagramIo> inner_;
  std::vector<uint8_t> versions_;
};

// A wire version mismatch says who must update: the peer's versions compared with ours.
TEST(ReleaseCompatTest, AWireVersionMismatchSaysWhoMustUpdate) {
  ASSERT_GE(sodium_init(), 0);
  const struct {
    std::vector<uint8_t> theirs;
    VersionSkew skew;
    const char* text;
  } cases[] = {
      {{3}, VersionSkew::PeerNewer, "this side must update"},
      {{1}, VersionSkew::PeerOlder, "it must update"},
      {{1, 3}, VersionSkew::Unknown, "not v2"},
  };
  for (const auto& c : cases) {
    auto fixture = PeerLinkFixture::Create(false, {}, {}, [&](std::shared_ptr<adp::DatagramIo> inner) {
      return std::make_shared<WireVersionIo>(std::move(inner), c.theirs);
    });
    ASSERT_TRUE(static_cast<bool>(fixture));
    auto out = DialBob(*fixture);
    ASSERT_TRUE(out.result.has_value());
    ASSERT_FALSE(out.result->isOk());
    EXPECT_EQ(out.result->error().GetCode(), LinkErr::VersionMismatch);
    EXPECT_NE(out.result->error().message.find(c.text), std::string::npos) << out.result->error().message;
    const auto* failed = out.Find(out.a_events, LinkEvent::Kind::DialFailed);
    ASSERT_NE(failed, nullptr);
    ASSERT_TRUE(failed->version_mismatch.has_value());
    EXPECT_EQ(failed->version_mismatch->layer, VersionLayer::Wire);
    EXPECT_EQ(failed->version_mismatch->ours, adp::kWireVersion);
    EXPECT_EQ(failed->version_mismatch->theirs, c.theirs);
    EXPECT_EQ(failed->version_mismatch->skew, c.skew) << VersionSkewName(failed->version_mismatch->skew);
  }
}

TEST(ReleaseCompatTest, CompareVersions) {
  EXPECT_EQ(CompareVersions(2, {3, 4}), VersionSkew::PeerNewer);
  EXPECT_EQ(CompareVersions(2, {1}), VersionSkew::PeerOlder);
  EXPECT_EQ(CompareVersions(2, {1, 3}), VersionSkew::Unknown);
  EXPECT_EQ(CompareVersions(2, {2}), VersionSkew::Unknown);
  EXPECT_EQ(CompareVersions(2, {}), VersionSkew::Unknown);
  EXPECT_STREQ(VersionSkewName(VersionSkew::PeerNewer), "peer-newer");
  EXPECT_STREQ(VersionSkewName(VersionSkew::PeerOlder), "peer-older");
}

// Stopping says so in each Close; a v6.0.0 peer reads it as a plain Close, and this release records the reason.
TEST(ReleaseCompatTest, AShutdownSaysSoInItsClose) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false);
  ASSERT_TRUE(static_cast<bool>(fixture));
  auto out = DialBob(*fixture);
  ASSERT_TRUE(out.result.has_value());
  ASSERT_TRUE(out.result->isOk()) << out.result->error().message;
  out.a_events.clear();
  EXPECT_GE(fixture->mgr_b->CloseAllLinks(), 1u);
  fixture->PumpTimed([&] { return out.Find(out.a_events, LinkEvent::Kind::Dropped) != nullptr; }, 1000);
  const auto* dropped = out.Find(out.a_events, LinkEvent::Kind::Dropped);
  ASSERT_NE(dropped, nullptr);
  EXPECT_EQ(dropped->reason, LinkDropReason::ConnectionClosed);
  EXPECT_EQ(dropped->peer_close_reason, adp::CloseReason::Shutdown);
}

// An offer the responder cannot read (a later release's leading byte) is recorded as "unreadable offer, byte N",
// and the responder still answers with its own offer — so the dialer learns what the responder runs.
TEST(ReleaseCompatTest, AnUnreadableOfferIsStillAnsweredWithOurs) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false);
  ASSERT_TRUE(static_cast<bool>(fixture));
  fixture->mgr_b->SetAdvertisedNodeInfo("9.9.9", {});
  fixture->mgr_a->SetCapabilityOfferBytesForTest({6, 0xAA, 0xBB}); // 5 is a receiver report since v8.3
  auto out = DialBob(*fixture);
  ASSERT_TRUE(out.result.has_value());
  ASSERT_TRUE(out.result->isOk()) << out.result->error().message;
  fixture->PumpTimed([&] { return fixture->mgr_a->RemoteCapability("QmBob").has_value(); }, 1000);

  const auto on_a = fixture->mgr_a->RemoteCapability("QmBob");
  ASSERT_TRUE(on_a.has_value()) << "bob answered with his offer";
  EXPECT_EQ(on_a->node_version, "9.9.9");
  EXPECT_EQ(on_a->amp_wire, adp::kWireVersion);

  EXPECT_FALSE(fixture->mgr_b->RemoteCapability("QmAlice").has_value());
  const auto unreadable = fixture->mgr_b->UnreadableCapability("QmAlice");
  ASSERT_TRUE(unreadable.has_value());
  EXPECT_EQ(unreadable->leading_byte, 6);
  EXPECT_EQ(unreadable->Describe().rfind("unreadable offer, byte 6", 0), 0u) << unreadable->Describe();
  EXPECT_FALSE(fixture->mgr_a->UnreadableCapability("QmBob").has_value());
}

// What a failed dial proves: the proved addresses it tried (AddressProof), and whether this host heard a peer outside
// its local networks while it ran (LinkEvent::heard_outside).

TEST(DialBookTest, AnAddressIsProvedByTheUsersWordOrACompletedDialNeverByAnUnprovenRegistration) {
  DialBook book({});
  const std::string a = "/ip4/203.0.113.1/udp/1/adp/2/p2p/QmP";
  const std::string b = "/ip4/203.0.113.2/udp/2/adp/2/p2p/QmP";
  const std::string c = "/ip4/203.0.113.3/udp/3/adp/2/p2p/QmP";
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("k", a)));
  EXPECT_TRUE(book.IsProved("k", a)) << "proved by default: the user's word";
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("k", b, AddressProof::Unproven)));
  EXPECT_FALSE(book.IsProved("k", b));
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("k", a, AddressProof::Unproven)));
  EXPECT_TRUE(book.IsProved("k", a)) << "an unproven registration never takes a proof back";
  book.PromoteDialWinner("k", b);
  EXPECT_TRUE(book.IsProved("k", b)) << "a dial of this host's completed there";

  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoints("k", {c}, AddressProof::Unproven)));
  EXPECT_FALSE(book.IsProved("k", c));
  EXPECT_TRUE(book.IsProved("k", a)) << "kept though the candidates were replaced";
  EXPECT_TRUE(book.IsProved("k", b));
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoints("k", {c})));
  EXPECT_TRUE(book.IsProved("k", c));
}

TEST(DialBookTest, APeersOwnReportOfItsAddressesIsUnproven) {
  DialBook book({});
  const std::string known = "/ip4/203.0.113.1/udp/1/adp/2/p2p/QmP";
  const std::string reported = "/ip4/198.51.100.1/udp/1/adp/2/p2p/QmP";
  ASSERT_TRUE(static_cast<bool>(book.RegisterEndpoint("QmP", known)));
  book.IngestRemoteAddrs("QmP", {reported});
  ASSERT_EQ(book.Find("QmP")->candidates.size(), 2u);
  EXPECT_FALSE(book.IsProved("QmP", reported));
  EXPECT_TRUE(book.IsProved("QmP", known));
}

namespace {

/**
 * A's dial to a peer at two dead addresses, registered with `proof`, its events heard; `during` runs once the dial is
 * under way. The DialFailed, if one came.
 */
std::optional<LinkEvent> DialTheDead(PeerLinkFixture& fixture, const AddressProof proof,
                                     const std::function<void()>& during = {}) {
  fixture.mgr_a->Book().Config().dial_attempt_timeout = std::chrono::milliseconds(30);
  fixture.mgr_a->Book().Config().dial_timeout = std::chrono::milliseconds(5000);
  std::optional<LinkEvent> failed;
  fixture.mgr_a->AddLinkEventListener([&failed](const LinkEvent& event) {
    if (event.kind == LinkEvent::Kind::DialFailed) {
      failed = event;
    }
  });
  const std::string key = "QmGone";
  auto dead1 = FormatAdpMultiaddr(adp::IpEndpoint::V4(203, 0, 113, 1, 901), key);
  auto dead2 = FormatAdpMultiaddr(adp::IpEndpoint::V4(203, 0, 113, 2, 902), key);
  EXPECT_TRUE(dead1 && dead2);
  EXPECT_TRUE(static_cast<bool>(fixture.mgr_a->RegisterEndpoints(key, {*dead1, *dead2}, proof)));
  std::optional<bool> dial_ok;
  fixture.mgr_a->EnsureAssociation(key, [&](LinkRoe result) { dial_ok = result.isOk(); });
  fixture.clock->Advance(10);
  fixture.PumpBoth();
  if (during) {
    during();
  }
  for (int i = 0; i < 1000 && !dial_ok; ++i) {
    fixture.clock->Advance(10);
    fixture.PumpBoth();
  }
  fixture.PumpBoth();
  EXPECT_TRUE(dial_ok.has_value() && !*dial_ok);
  return failed;
}

std::vector<std::string> DeadAddresses() {
  return {*FormatAdpMultiaddr(adp::IpEndpoint::V4(203, 0, 113, 1, 901), "QmGone"),
          *FormatAdpMultiaddr(adp::IpEndpoint::V4(203, 0, 113, 2, 902), "QmGone")};
}

} // namespace

TEST(DialFailedFactsTest, ADialOverOnlyUnprovenAddressesTriedNoneProved) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  const auto failed = DialTheDead(*fixture, AddressProof::Unproven, [&] {
    fixture->ep_a->NoteHeardOutside(adp::IpEndpoint::Family::V4, fixture->clock->NowMs());
  });
  ASSERT_TRUE(failed.has_value());
  EXPECT_TRUE(failed->proved_addresses_tried.empty());
  EXPECT_FALSE(failed->heard_outside) << "nothing proved was tried: there is nothing to judge";
}

TEST(DialFailedFactsTest, ADialNamesTheProvedAddressesItTriedAndWhetherAnyoneOutsideWasHeard) {
  ASSERT_GE(sodium_init(), 0);
  auto quiet = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(quiet));
  const auto unheard = DialTheDead(*quiet, AddressProof::Proved);
  ASSERT_TRUE(unheard.has_value());
  EXPECT_EQ(unheard->proved_addresses_tried, DeadAddresses()) << "both, in the order tried";
  EXPECT_FALSE(unheard->heard_outside) << "nobody outside heard while it ran";

  auto heard = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(heard));
  const auto failed = DialTheDead(*heard, AddressProof::Proved, [&] {
    heard->ep_a->NoteHeardOutside(adp::IpEndpoint::Family::V4, heard->clock->NowMs());
  });
  ASSERT_TRUE(failed.has_value());
  EXPECT_EQ(failed->proved_addresses_tried, DeadAddresses());
  EXPECT_TRUE(failed->heard_outside);

  auto other_family = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(other_family));
  const auto v6_only = DialTheDead(*other_family, AddressProof::Proved, [&] {
    other_family->ep_a->NoteHeardOutside(adp::IpEndpoint::Family::V6, other_family->clock->NowMs());
  });
  ASSERT_TRUE(v6_only.has_value());
  EXPECT_FALSE(v6_only->heard_outside) << "an IPv6 peer heard says nothing about IPv4 addresses";
}

TEST(DialFailedFactsTest, HeardBeforeTheDialOrAheadOfNowIsNotHeard) {
  ASSERT_GE(sodium_init(), 0);
  auto before = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(before));
  before->ep_a->NoteHeardOutside(adp::IpEndpoint::Family::V4, before->clock->NowMs());
  before->clock->Advance(1000);
  const auto stale = DialTheDead(*before, AddressProof::Proved);
  ASSERT_TRUE(stale.has_value());
  EXPECT_FALSE(stale->heard_outside) << "heard before the dial began";

  auto ahead = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(ahead));
  const auto stepped = DialTheDead(*ahead, AddressProof::Proved, [&] {
    // A time from before the clock stepped back: later than every moment of this dial.
    ahead->ep_a->NoteHeardOutside(adp::IpEndpoint::Family::V4, ahead->clock->NowMs() + 3'600'000);
  });
  ASSERT_TRUE(stepped.has_value());
  EXPECT_FALSE(stepped->heard_outside) << "a time ahead of now is not heard";
}

TEST(DialFailedFactsTest, AnAttemptCountsWhereItWentNotAnAddressRegisteredWhileItRan) {
  ASSERT_GE(sodium_init(), 0);
  for (const AddressProof proof : {AddressProof::Unproven, AddressProof::Proved}) {
    auto fixture = PeerLinkFixture::Create();
    ASSERT_TRUE(static_cast<bool>(fixture));
    fixture->mgr_a->Book().Config().dial_attempt_timeout = std::chrono::milliseconds(30);
    fixture->mgr_a->Book().Config().dial_timeout = std::chrono::milliseconds(5000);
    std::optional<LinkEvent> failed;
    fixture->mgr_a->AddLinkEventListener([&failed](const LinkEvent& event) {
      if (event.kind == LinkEvent::Kind::DialFailed) {
        failed = event;
      }
    });
    const std::string key = "QmGone";
    const auto dead = FormatAdpMultiaddr(adp::IpEndpoint::V4(203, 0, 113, 1, 901), key);
    const auto later =
        FormatAdpMultiaddr(adp::IpEndpoint::V6({0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3}, 903), key);
    ASSERT_TRUE(dead && later);
    ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint(key, *dead, proof)));
    std::optional<bool> dial_ok;
    fixture->mgr_a->EnsureAssociation(key, [&](LinkRoe result) { dial_ok = result.isOk(); });
    fixture->clock->Advance(10);
    fixture->PumpBoth();
    // While the attempt at `dead` runs, a proved address of another family becomes the front candidate, then a list
    // without it is registered: no attempt of the dial goes there (an untried candidate left would be dialled next).
    ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint(key, *later)));
    ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints(key, {*dead}, proof)));
    fixture->ep_a->NoteHeardOutside(adp::IpEndpoint::Family::V4, fixture->clock->NowMs());
    for (int i = 0; i < 1000 && !dial_ok; ++i) {
      fixture->clock->Advance(10);
      fixture->PumpBoth();
    }
    fixture->PumpBoth();
    ASSERT_TRUE(dial_ok.has_value() && !*dial_ok);
    ASSERT_TRUE(failed.has_value());
    if (proof == AddressProof::Proved) {
      EXPECT_EQ(failed->proved_addresses_tried, std::vector<std::string>{*dead}) << "only where the attempts went";
      EXPECT_TRUE(failed->heard_outside) << "judged by the family the attempts went to";
    } else {
      EXPECT_TRUE(failed->proved_addresses_tried.empty()) << "no attempt went to the proved address";
      EXPECT_FALSE(failed->heard_outside);
    }
  }
}

TEST(DialFailedFactsTest, ADialEndedByThePeersOwnLinkLeavesNothingToTheNextDial) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create();
  ASSERT_TRUE(static_cast<bool>(fixture));
  fixture->ep_a->SetAcceptEnabled(true);
  fixture->mgr_a->Book().Config().dial_attempt_timeout = std::chrono::milliseconds(30);
  fixture->mgr_a->Book().Config().dial_timeout = std::chrono::milliseconds(5000);
  const std::string key = "QmBob";
  const auto dead1 = FormatAdpMultiaddr(adp::IpEndpoint::V4(203, 0, 113, 1, 901), key);
  const auto dead2 = FormatAdpMultiaddr(adp::IpEndpoint::V4(203, 0, 113, 2, 902), key);
  const auto dead3 = FormatAdpMultiaddr(adp::IpEndpoint::V4(203, 0, 113, 3, 903), key);
  ASSERT_TRUE(dead1 && dead2 && dead3);

  // A's dial at two proved addresses; while its first attempt runs, bob's own link to A connects.
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints(key, {*dead1, *dead2})));
  std::optional<bool> first_ok;
  fixture->mgr_a->EnsureAssociation(key, [&](LinkRoe result) { first_ok = result.isOk(); });
  ASSERT_TRUE(
      static_cast<bool>(fixture->mgr_b->RegisterEndpoint("alice", *FormatAdpMultiaddr(fixture->addr_a, "QmAlice"))));
  bool inbound = false;
  fixture->mgr_b->EnsureAssociation("alice", [&](LinkRoe result) { inbound = result.isOk(); });
  for (int i = 0; i < 200 && !inbound; ++i) { // Pump only: keep A's first attempt pending
    fixture->pump_a->Pump();
    fixture->pump_b->Pump();
  }
  ASSERT_TRUE(inbound);
  fixture->ep_a->NoteHeardOutside(adp::IpEndpoint::Family::V4, fixture->clock->NowMs()); // during the first dial
  // The first attempt fails; its retry waits for the next Tick.
  const auto attempt_failed = [&] {
    const auto* link = fixture->mgr_a->FindLink(key);
    return link && link->IsOutbound() && link->Phase() != PeerLinkPhase::Handshaking &&
           link->Phase() != PeerLinkPhase::Dialing;
  };
  for (int i = 0; i < 100 && !attempt_failed(); ++i) {
    fixture->clock->Advance(10);
    fixture->PumpBoth();
  }
  ASSERT_TRUE(attempt_failed());
  ASSERT_FALSE(first_ok.has_value());
  // Other work on A asks for bob: bob's own link takes the key. The retry meets it Connected; the dial ends there.
  bool second_caller = false;
  fixture->mgr_a->EnsureAssociation(key, [&](LinkRoe result) { second_caller = result.isOk(); });
  ASSERT_TRUE(second_caller);
  ASSERT_FALSE(fixture->mgr_a->FindLink(key)->IsOutbound()) << "bob's own link holds the key";
  fixture->PumpBoth();
  ASSERT_TRUE(first_ok.has_value());
  ASSERT_TRUE(*first_ok) << "the dial ended on bob's own link";

  // The link goes; later a new dial at another proved address fails, nobody outside heard since it began.
  fixture->mgr_a->RequestDropLink(key);
  fixture->PumpTimed([&] { return !fixture->mgr_a->IsConnected(key); }, 1000, 10);
  ASSERT_FALSE(fixture->mgr_a->IsConnected(key));
  fixture->clock->Advance(1000);
  std::optional<LinkEvent> failed;
  fixture->mgr_a->AddLinkEventListener([&failed](const LinkEvent& event) {
    if (event.kind == LinkEvent::Kind::DialFailed) {
      failed = event;
    }
  });
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoints(key, {*dead3})));
  std::optional<bool> second_ok;
  fixture->mgr_a->EnsureAssociation(key, [&](LinkRoe result) { second_ok = result.isOk(); });
  for (int i = 0; i < 1000 && !second_ok; ++i) {
    fixture->clock->Advance(10);
    fixture->PumpBoth();
  }
  fixture->PumpBoth();
  ASSERT_TRUE(second_ok.has_value() && !*second_ok);
  ASSERT_TRUE(failed.has_value());
  EXPECT_EQ(failed->proved_addresses_tried, std::vector<std::string>{*dead3}) << "only this dial's";
  EXPECT_FALSE(failed->heard_outside) << "heard during the first dial, before this one began";
}

TEST(DroppedFactsTest, ALostLinkSaysWhetherAnyoneOutsideWasHeardSinceItLastHeardItsPeer) {
  ASSERT_GE(sodium_init(), 0);
  for (const bool heard : {false, true}) {
    auto fixture = PeerLinkFixture::Create(/*lossy=*/true);
    ASSERT_TRUE(static_cast<bool>(fixture));
    ASSERT_TRUE(
        static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *FormatAdpMultiaddr(fixture->addr_b, "QmBob"))));
    bool associated = false;
    fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
    fixture->PumpUntil([&] { return associated; });
    ASSERT_TRUE(associated);
    const LinkHandle handle = fixture->mgr_a->FindLink("bob")->Handle();
    std::optional<LinkEvent> dropped;
    fixture->mgr_a->AddLinkEventListener([&](const LinkEvent& event) {
      if (event.kind == LinkEvent::Kind::Dropped && event.handle == handle) {
        dropped = event;
      }
    });
    // Heard from outside before the link last heard its peer: never counts.
    fixture->ep_a->NoteHeardOutside(adp::IpEndpoint::Family::V4, fixture->clock->NowMs() - 1);
    fixture->lossy_b->SetDropRate(1.0); // bob goes silent
    fixture->PumpTimed([] { return false; }, 500, 100);
    if (heard) {
      fixture->ep_a->NoteHeardOutside(adp::IpEndpoint::Family::V4, fixture->clock->NowMs());
    }
    fixture->PumpTimed([&] { return dropped.has_value(); }, 30000, 100);
    ASSERT_TRUE(dropped.has_value());
    EXPECT_TRUE(dropped->was_connected);
    EXPECT_EQ(dropped->heard_outside, heard) << (heard ? "another peer outside heard since" : "nobody heard since");
  }
}

// LinkEvent::proved_answer: what a proved address answered, on its attempt's own association.
namespace {

struct AnswerDial {
  std::optional<LinkRoe> result;
  std::optional<LinkEvent> failed;
};

/**
 * A's dial of `key` at `registered`, each registered in turn with its proof (the last registered is tried first),
 * pumped until it ends. `fixture`'s attempt budget is short, so a silent address that is not the last gives way soon.
 */
AnswerDial DialAt(PeerLinkFixture& fixture, const std::string& key,
                  const std::vector<std::pair<std::string, AddressProof>>& registered) {
  fixture.mgr_a->Book().Config().dial_attempt_timeout = std::chrono::milliseconds(200);
  fixture.mgr_a->Book().Config().dial_timeout = std::chrono::milliseconds(3000);
  AnswerDial out;
  fixture.mgr_a->AddLinkEventListener([&out](const LinkEvent& event) {
    if (event.kind == LinkEvent::Kind::DialFailed) {
      out.failed = event;
    }
  });
  for (const auto& [address, proof] : registered) {
    EXPECT_TRUE(static_cast<bool>(fixture.mgr_a->RegisterEndpoint(key, address, proof)));
  }
  fixture.mgr_a->EnsureAssociation(key, [&out](LinkRoe r) { out.result = std::move(r); });
  fixture.PumpTimed([&] { return out.result.has_value(); }, 9000);
  fixture.PumpTimed([] { return false; }, 50); // the event follows the waiters
  return out;
}

std::string BobAt(const PeerLinkFixture& fixture) {
  return *FormatAdpMultiaddr(fixture.addr_b, "QmBob");
}

std::string SilentAt(const uint8_t host) {
  return *FormatAdpMultiaddr(adp::IpEndpoint::V4(203, 0, 113, host, 900 + host), "QmBob");
}

/** A's manager again, with `identity`: the same configuration, bob still known as QmBob. */
void ReplaceAlice(PeerLinkFixture& fixture, MshIdentity identity) {
  fixture.pump_a.reset();
  fixture.mgr_a.reset();
  PeerLinkConfig config;
  config.peer_id_from_identity = [bob_pub = fixture.bob.ml_dsa_public_key](const ByteVector& pk) -> std::string {
    return pk == bob_pub ? "QmBob" : IdentityPublicKeyFingerprint(pk);
  };
  fixture.mgr_a = std::make_unique<PeerLinkManager>(*fixture.ep_a, std::move(identity), "QmAlice", config);
  fixture.pump_a = std::make_unique<EndpointPump>(*fixture.ep_a, *fixture.mgr_a);
}

/** Bob's Close payload replaced by `payload` (bob refuses every dialer: his table holds none). */
Roe<PeerLinkFixture> BobClosesWith(std::vector<uint8_t> payload, std::shared_ptr<RewriteHandshakeIo>& io) {
  return PeerLinkFixture::Create(
      false, {}, [](PeerLinkConfig& c) { c.max_links = 0; },
      [&io, payload = std::move(payload)](std::shared_ptr<adp::DatagramIo> inner) {
        io = std::make_shared<RewriteHandshakeIo>(std::move(inner), [payload](adp::WirePacket& packet) {
          if (packet.type != adp::PacketType::Close) {
            return false;
          }
          packet.payload = payload;
          return true;
        });
        return io;
      });
}

} // namespace

TEST(ProvedAnswerTest, ACloseFromAProvedAddressIsItsAnswerWhateverItsReasonByte) {
  ASSERT_GE(sodium_init(), 0);
  const struct {
    std::vector<uint8_t> payload;
    adp::CloseReason reason;
    std::optional<uint8_t> unknown;
    LinkDropReason dropped;
  } cases[] = {
      {{}, adp::CloseReason::Unspecified, std::nullopt, LinkDropReason::TransportFailed},
      {{0}, adp::CloseReason::Unspecified, std::nullopt, LinkDropReason::TransportFailed},
      {{1}, adp::CloseReason::TableFull, std::nullopt, LinkDropReason::TransportFailed},
      {{2}, adp::CloseReason::Admission, std::nullopt, LinkDropReason::TransportFailed},
      {{3}, adp::CloseReason::HandshakeFailed, std::nullopt, LinkDropReason::HandshakeFailed},
      {{5}, adp::CloseReason::Shutdown, std::nullopt, LinkDropReason::TransportFailed},
      {{6}, adp::CloseReason::Unspecified, 6, LinkDropReason::TransportFailed},
      {{255, 1, 2}, adp::CloseReason::Unspecified, 255, LinkDropReason::TransportFailed},
  };
  for (const auto& c : cases) {
    std::shared_ptr<RewriteHandshakeIo> io;
    auto fixture = BobClosesWith(c.payload, io);
    ASSERT_TRUE(static_cast<bool>(fixture));
    const auto out = DialAt(*fixture, "bob", {{BobAt(*fixture), AddressProof::Proved}});
    ASSERT_GE(io->rewritten, 1u);
    ASSERT_TRUE(out.failed.has_value());
    ASSERT_TRUE(out.failed->proved_answer.has_value()) << "payload size " << c.payload.size();
    const DialAnswer& answer = *out.failed->proved_answer;
    EXPECT_EQ(answer.address, BobAt(*fixture));
    EXPECT_EQ(answer.kind, DialAnswerKind::Close);
    EXPECT_EQ(answer.peer_close_reason, c.reason);
    EXPECT_EQ(answer.unknown_close_reason, c.unknown);
    EXPECT_EQ(answer.reason, c.dropped);
    EXPECT_EQ(out.failed->reason, c.dropped);
    EXPECT_FALSE(answer.version_mismatch.has_value());
  }
}

TEST(ProvedAnswerTest, ACloseNamingMshVersionsCarriesThemFromNoneToTheLargest) {
  ASSERT_GE(sodium_init(), 0);
  const std::vector<std::vector<uint8_t>> named = {{}, {0}, {255}, {0, 255}};
  for (const auto& versions : named) {
    std::vector<uint8_t> payload{static_cast<uint8_t>(adp::CloseReason::UnsupportedMshVersion),
                                 static_cast<uint8_t>(versions.size())};
    payload.insert(payload.end(), versions.begin(), versions.end());
    std::shared_ptr<RewriteHandshakeIo> io;
    auto fixture = BobClosesWith(payload, io);
    ASSERT_TRUE(static_cast<bool>(fixture));
    const auto out = DialAt(*fixture, "bob", {{BobAt(*fixture), AddressProof::Proved}});
    ASSERT_TRUE(out.failed.has_value());
    ASSERT_TRUE(out.failed->proved_answer.has_value());
    const DialAnswer& answer = *out.failed->proved_answer;
    EXPECT_EQ(answer.kind, DialAnswerKind::Close);
    EXPECT_EQ(answer.peer_close_reason, adp::CloseReason::UnsupportedMshVersion);
    EXPECT_EQ(answer.reason, LinkDropReason::VersionMismatch);
    ASSERT_TRUE(answer.version_mismatch.has_value());
    EXPECT_EQ(answer.version_mismatch->layer, VersionLayer::Msh);
    EXPECT_EQ(answer.version_mismatch->theirs, versions);
  }
}

TEST(ProvedAnswerTest, AVersionReplyCarriesItsVersionsAtZeroAndTheLargest) {
  ASSERT_GE(sodium_init(), 0);
  for (const std::vector<uint8_t>& versions :
       {std::vector<uint8_t>{0}, std::vector<uint8_t>{255}, std::vector<uint8_t>{0, 255}}) {
    auto fixture = PeerLinkFixture::Create(false, {}, {}, [&](std::shared_ptr<adp::DatagramIo> inner) {
      return std::make_shared<WireVersionIo>(std::move(inner), versions);
    });
    ASSERT_TRUE(static_cast<bool>(fixture));
    const auto out = DialAt(*fixture, "bob", {{BobAt(*fixture), AddressProof::Proved}});
    ASSERT_TRUE(out.failed.has_value());
    ASSERT_TRUE(out.failed->proved_answer.has_value());
    const DialAnswer& answer = *out.failed->proved_answer;
    EXPECT_EQ(answer.kind, DialAnswerKind::VersionReply);
    EXPECT_EQ(answer.reason, LinkDropReason::VersionMismatch);
    EXPECT_EQ(answer.peer_close_reason, adp::CloseReason::Unspecified);
    ASSERT_TRUE(answer.version_mismatch.has_value());
    EXPECT_EQ(answer.version_mismatch->layer, VersionLayer::Wire);
    EXPECT_EQ(answer.version_mismatch->theirs, versions);
  }
  for (const uint8_t version : {uint8_t{0}, uint8_t{255}}) {
    auto fixture = PeerLinkFixture::Create(false, {}, {}, [&](std::shared_ptr<adp::DatagramIo> inner) {
      return std::make_shared<RewriteHandshakeIo>(std::move(inner),
                                                  SetHelloVersion(MshMessageType::ServerHello, version));
    });
    ASSERT_TRUE(static_cast<bool>(fixture));
    const auto out = DialAt(*fixture, "bob", {{BobAt(*fixture), AddressProof::Proved}});
    ASSERT_TRUE(out.failed.has_value());
    ASSERT_TRUE(out.failed->proved_answer.has_value());
    const DialAnswer& answer = *out.failed->proved_answer;
    EXPECT_EQ(answer.kind, DialAnswerKind::VersionReply);
    ASSERT_TRUE(answer.version_mismatch.has_value());
    EXPECT_EQ(answer.version_mismatch->layer, VersionLayer::Msh);
    EXPECT_EQ(answer.version_mismatch->theirs, std::vector<uint8_t>{version});
  }
}

TEST(ProvedAnswerTest, AFailedHandshakeMessageAndAnotherIdentityAreThePeersWord) {
  ASSERT_GE(sodium_init(), 0);
  {
    // Bob's Finished altered on the way: it no longer matches the transcript.
    auto fixture = PeerLinkFixture::Create(false, {}, {}, [](std::shared_ptr<adp::DatagramIo> inner) {
      return std::make_shared<RewriteHandshakeIo>(std::move(inner), [](adp::WirePacket& packet) {
        auto& p = packet.payload;
        if (packet.type != adp::PacketType::PlainReliable || p.size() < 3 ||
            p[1] != static_cast<uint8_t>(MshMessageType::Finished)) {
          return false;
        }
        p.back() ^= 0x01;
        return true;
      });
    });
    ASSERT_TRUE(static_cast<bool>(fixture));
    const auto out = DialAt(*fixture, "bob", {{BobAt(*fixture), AddressProof::Proved}});
    ASSERT_TRUE(out.failed.has_value());
    ASSERT_TRUE(out.failed->proved_answer.has_value());
    EXPECT_EQ(out.failed->proved_answer->kind, DialAnswerKind::HandshakeMessage);
    EXPECT_EQ(out.failed->proved_answer->reason, LinkDropReason::HandshakeFailed);
  }
  {
    // The address answers as bob, dialed as carol.
    auto fixture = PeerLinkFixture::Create(false);
    ASSERT_TRUE(static_cast<bool>(fixture));
    const std::string carol = *FormatAdpMultiaddr(fixture->addr_b, "QmCarol");
    const auto out = DialAt(*fixture, "carol", {{carol, AddressProof::Proved}});
    ASSERT_TRUE(out.failed.has_value());
    ASSERT_TRUE(out.failed->proved_answer.has_value());
    EXPECT_EQ(out.failed->proved_answer->kind, DialAnswerKind::OtherIdentity);
    EXPECT_EQ(out.failed->proved_answer->reason, LinkDropReason::HandshakeFailed);
    EXPECT_EQ(out.failed->proved_answer->address, carol);
  }
}

TEST(ProvedAnswerTest, AnUnknownMessageTypeAndPiecesThatMakeNoMessageAreThePeersWord) {
  ASSERT_GE(sodium_init(), 0);
  const struct {
    const char* what;
    RewriteHandshakeIo::Rewrite rewrite;
  } cases[] = {
      {"bob's hello sent as an MSH message type this release does not know",
       [](adp::WirePacket& packet) {
         auto& p = packet.payload;
         const bool msh = !p.empty() && (p[0] == static_cast<uint8_t>(AmpAdpPayloadKind::Msh) ||
                                         p[0] == static_cast<uint8_t>(AmpAdpPayloadKind::MshChunk));
         if (packet.type != adp::PacketType::PlainReliable || !msh || p.size() < 2 ||
             p[1] != static_cast<uint8_t>(MshMessageType::ServerHello)) {
           return false;
         }
         p[1] = 0x7f;
         return true;
       }},
      {"bob's hello in pieces whose count is 0",
       [](adp::WirePacket& packet) {
         auto& p = packet.payload;
         if (packet.type != adp::PacketType::PlainReliable || p.size() < 6 ||
             p[0] != static_cast<uint8_t>(AmpAdpPayloadKind::MshChunk) ||
             p[1] != static_cast<uint8_t>(MshMessageType::ServerHello)) {
           return false;
         }
         p[4] = 0; // [kind][type][index u16][count u16]
         p[5] = 0;
         return true;
       }},
  };
  ASSERT_FALSE(IsKnownMshMessageType(0x7f));
  for (const auto& c : cases) {
    std::shared_ptr<RewriteHandshakeIo> io;
    auto fixture = PeerLinkFixture::Create(false, {}, {}, [&](std::shared_ptr<adp::DatagramIo> inner) {
      io = std::make_shared<RewriteHandshakeIo>(std::move(inner), c.rewrite);
      return io;
    });
    ASSERT_TRUE(static_cast<bool>(fixture));
    const auto out = DialAt(*fixture, "bob", {{BobAt(*fixture), AddressProof::Proved}});
    ASSERT_GE(io->rewritten, 1u) << c.what;
    ASSERT_TRUE(out.failed.has_value()) << c.what;
    EXPECT_EQ(out.failed->reason, LinkDropReason::HandshakeFailed) << c.what;
    ASSERT_TRUE(out.failed->proved_answer.has_value()) << c.what;
    EXPECT_EQ(out.failed->proved_answer->kind, DialAnswerKind::HandshakeMessage) << c.what;
  }
}

TEST(ProvedAnswerTest, AnUnprovenAddressesAnswerIsNotOne) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false);
  ASSERT_TRUE(static_cast<bool>(fixture));
  fixture->mgr_b->SetInboundAdmission([] { return false; });
  const auto out = DialAt(*fixture, "bob", {{BobAt(*fixture), AddressProof::Unproven}});
  ASSERT_TRUE(out.failed.has_value());
  EXPECT_EQ(out.failed->peer_close_reason, adp::CloseReason::Admission) << "bob did answer";
  EXPECT_FALSE(out.failed->proved_answer.has_value());
}

TEST(ProvedAnswerTest, AProvedAnswerOutlivesASilentUnprovenCandidateAfterIt) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false);
  ASSERT_TRUE(static_cast<bool>(fixture));
  fixture->mgr_b->SetInboundAdmission([] { return false; });
  // Bob (proved) is tried first and refuses; the silent unproven address is tried last.
  const auto out =
      DialAt(*fixture, "bob", {{SilentAt(1), AddressProof::Unproven}, {BobAt(*fixture), AddressProof::Proved}});
  ASSERT_TRUE(out.failed.has_value());
  EXPECT_EQ(out.failed->reason, LinkDropReason::HandshakeTimeout) << "the last attempt's";
  EXPECT_EQ(out.failed->proved_addresses_tried, std::vector<std::string>{BobAt(*fixture)});
  ASSERT_TRUE(out.failed->proved_answer.has_value());
  EXPECT_EQ(out.failed->proved_answer->address, BobAt(*fixture));
  EXPECT_EQ(out.failed->proved_answer->kind, DialAnswerKind::Close);
  EXPECT_EQ(out.failed->proved_answer->peer_close_reason, adp::CloseReason::Admission);
  EXPECT_EQ(out.failed->proved_answer->reason, LinkDropReason::TransportFailed);
}

TEST(ProvedAnswerTest, OfTwoProvedAnswersTheLastIsKept) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false);
  ASSERT_TRUE(static_cast<bool>(fixture));
  fixture->mgr_b->SetInboundAdmission([] { return false; });
  // A second address of the peer's, proved, that answers every datagram with version negotiation.
  const auto other = adp::IpEndpoint::V4(203, 0, 113, 8, 908);
  auto at_other = std::make_shared<adp::MemoryDatagramIo>(fixture->hub, other);
  const std::string other_address = *FormatAdpMultiaddr(other, "QmBob");
  fixture->mgr_a->Book().Config().dial_attempt_timeout = std::chrono::milliseconds(200);
  fixture->mgr_a->Book().Config().dial_timeout = std::chrono::milliseconds(3000);
  std::optional<LinkEvent> failed;
  fixture->mgr_a->AddLinkEventListener([&failed](const LinkEvent& event) {
    if (event.kind == LinkEvent::Kind::DialFailed) {
      failed = event;
    }
  });
  // Bob is tried first and refuses (a Close); the other address is tried last and answers with its versions.
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", other_address, AddressProof::Proved)));
  ASSERT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", BobAt(*fixture), AddressProof::Proved)));
  std::optional<bool> dial_ok;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { dial_ok = result.isOk(); });
  fixture->PumpTimed(
      [&] {
        auto got = at_other->RecvFrom();
        if (got && got->has_value()) {
          static constexpr uint8_t kOther[] = {3};
          (void)at_other->SendTo((*got)->first, adp::WireCodec::EncodeVersionNegotiation((*got)->second, kOther));
        }
        return dial_ok.has_value();
      },
      9000);
  fixture->PumpTimed([] { return false; }, 50);
  ASSERT_TRUE(dial_ok.has_value() && !*dial_ok);
  ASSERT_TRUE(failed.has_value());
  EXPECT_EQ(failed->proved_addresses_tried, (std::vector<std::string>{BobAt(*fixture), other_address}));
  ASSERT_TRUE(failed->proved_answer.has_value());
  EXPECT_EQ(failed->proved_answer->address, other_address) << "the last";
  EXPECT_EQ(failed->proved_answer->kind, DialAnswerKind::VersionReply);
}

TEST(ProvedAnswerTest, AnUnprovenAnswerBeforeASilentProvedCandidateIsNotOne) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false);
  ASSERT_TRUE(static_cast<bool>(fixture));
  fixture->mgr_b->SetInboundAdmission([] { return false; });
  // Bob (unproven) is tried first and refuses; the silent proved address is tried last.
  const auto out =
      DialAt(*fixture, "bob", {{SilentAt(1), AddressProof::Proved}, {BobAt(*fixture), AddressProof::Unproven}});
  ASSERT_TRUE(out.failed.has_value());
  EXPECT_EQ(out.failed->proved_addresses_tried, std::vector<std::string>{SilentAt(1)});
  EXPECT_FALSE(out.failed->proved_answer.has_value());
}

TEST(ProvedAnswerTest, AnAddressProvedWhileItsAttemptRanDoesNotMakeItsAnswerOne) {
  ASSERT_GE(sodium_init(), 0);
  auto fixture = PeerLinkFixture::Create(false);
  ASSERT_TRUE(static_cast<bool>(fixture));
  const std::string bob = BobAt(*fixture);
  bool proved_meanwhile = false;
  fixture->mgr_b->SetInboundAdmission([&] {
    // Bob's hello has arrived: A's attempt is under way. Its address is proved now, before bob's refusal reaches A.
    proved_meanwhile = static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", bob, AddressProof::Proved));
    return false;
  });
  const auto out = DialAt(*fixture, "bob", {{bob, AddressProof::Unproven}});
  ASSERT_TRUE(proved_meanwhile);
  ASSERT_TRUE(out.failed.has_value());
  EXPECT_EQ(out.failed->peer_close_reason, adp::CloseReason::Admission);
  EXPECT_FALSE(out.failed->proved_answer.has_value()) << "it was not proved when the attempt started";
}

TEST(ProvedAnswerTest, AFailureOnThisSideIsNotThePeersWord) {
  ASSERT_GE(sodium_init(), 0);
  {
    // Before anything is sent: this side's identity is unusable.
    auto fixture = PeerLinkFixture::Create(false);
    ASSERT_TRUE(static_cast<bool>(fixture));
    MshIdentity broken = fixture->alice;
    broken.ml_dsa_public_key.pop_back();
    ReplaceAlice(*fixture, std::move(broken));
    const auto out = DialAt(*fixture, "bob", {{BobAt(*fixture), AddressProof::Proved}});
    ASSERT_TRUE(out.failed.has_value());
    EXPECT_EQ(out.failed->reason, LinkDropReason::HandshakeFailed);
    EXPECT_FALSE(out.failed->proved_answer.has_value());
  }
  {
    // Mid-handshake, after bob's hello came: this side's signer refuses.
    auto fixture = PeerLinkFixture::Create(false);
    ASSERT_TRUE(static_cast<bool>(fixture));
    MshIdentity refusing = fixture->alice;
    int signed_count = 0;
    refusing.sign = [&signed_count](std::span<const uint8_t>) -> Roe<ByteVector> {
      ++signed_count;
      return Error("test: the signer refuses");
    };
    ReplaceAlice(*fixture, std::move(refusing));
    const auto out = DialAt(*fixture, "bob", {{BobAt(*fixture), AddressProof::Proved}});
    ASSERT_GE(signed_count, 1) << "bob's hello came and A went to sign its payload";
    ASSERT_TRUE(out.failed.has_value());
    EXPECT_EQ(out.failed->reason, LinkDropReason::HandshakeFailed);
    EXPECT_FALSE(out.failed->proved_answer.has_value());
  }
}

namespace {

/**
 * A's dial of bob at `dialed` alone (proved); the hello reaches `dialed`, and an answer naming its association (a
 * Close, or a version reply) comes back from `sender`. The DialFailed.
 */
std::optional<LinkEvent> AnswerFrom(const adp::IpEndpoint& dialed, const adp::IpEndpoint& sender,
                                    const bool version_reply) {
  auto fixture = PeerLinkFixture::Create(false);
  EXPECT_TRUE(static_cast<bool>(fixture));
  if (!fixture) {
    return std::nullopt;
  }
  auto at_dialed = std::make_shared<adp::MemoryDatagramIo>(fixture->hub, dialed);
  auto at_sender = sender == dialed ? at_dialed : std::make_shared<adp::MemoryDatagramIo>(fixture->hub, sender);
  fixture->mgr_a->Book().Config().dial_timeout = std::chrono::milliseconds(3000);
  std::optional<LinkEvent> failed;
  fixture->mgr_a->AddLinkEventListener([&failed](const LinkEvent& event) {
    if (event.kind == LinkEvent::Kind::DialFailed) {
      failed = event;
    }
  });
  const auto address = FormatAdpMultiaddr(dialed, "QmBob");
  EXPECT_TRUE(static_cast<bool>(address));
  if (!address) {
    return std::nullopt;
  }
  EXPECT_TRUE(static_cast<bool>(fixture->mgr_a->RegisterEndpoint("bob", *address, AddressProof::Proved)));
  std::optional<bool> dial_ok;
  fixture->mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { dial_ok = result.isOk(); });
  std::vector<uint8_t> hello;
  for (int i = 0; i < 50 && hello.empty(); ++i) {
    fixture->PumpBoth();
    auto got = at_dialed->RecvFrom();
    if (got && got->has_value()) {
      hello = std::move((*got)->second);
    }
  }
  EXPECT_FALSE(hello.empty()) << "the hello did not reach the dialed address";
  if (hello.empty()) {
    return std::nullopt;
  }
  std::vector<uint8_t> answer;
  if (version_reply) {
    static constexpr uint8_t kOther[] = {3};
    answer = adp::WireCodec::EncodeVersionNegotiation(hello, kOther);
  } else {
    auto close = adp::WireCodec::Decode(hello);
    EXPECT_TRUE(static_cast<bool>(close));
    close->type = adp::PacketType::Close;
    close->seq = 0;
    close->payload = {static_cast<uint8_t>(adp::CloseReason::Admission)};
    auto encoded = adp::WireCodec::Encode(*close);
    auto sealed = adp::HmacBinder(PreSessionPeerKey()).Seal(*encoded);
    EXPECT_TRUE(static_cast<bool>(sealed));
    answer = std::move(*sealed);
  }
  EXPECT_TRUE(static_cast<bool>(at_sender->SendTo(fixture->addr_a, answer)));
  fixture->PumpTimed([&] { return dial_ok.has_value(); }, 9000);
  fixture->PumpTimed([] { return false; }, 50);
  EXPECT_TRUE(dial_ok.has_value() && !*dial_ok);
  if (failed) {
    EXPECT_EQ(failed->reason, version_reply ? LinkDropReason::VersionMismatch : LinkDropReason::TransportFailed)
        << "the answer ended the attempt";
  }
  return failed;
}

} // namespace

TEST(ProvedAnswerTest, AnAnswerFromAnotherAddressThanTheAttemptsIsNotOne) {
  ASSERT_GE(sodium_init(), 0);
  const auto dialed = adp::IpEndpoint::V4(203, 0, 113, 7, 907);
  for (const bool version_reply : {false, true}) {
    for (const bool from_elsewhere : {false, true}) {
      const auto failed =
          AnswerFrom(dialed, from_elsewhere ? adp::IpEndpoint::V4(10, 0, 0, 9, 909) : dialed, version_reply);
      ASSERT_TRUE(failed.has_value());
      EXPECT_EQ(failed->proved_answer.has_value(), !from_elsewhere)
          << (version_reply ? "a version reply " : "a Close ")
          << (from_elsewhere ? "from another address" : "from the dialed address");
    }
  }
}

TEST(ProvedAnswerTest, AnAddressDialedInIpv4MappedFormMatchesItsIpv4Reply) {
  ASSERT_GE(sodium_init(), 0);
  // Dialed as ::ffff:203.0.113.7; a socket reports the reply's sender as 203.0.113.7.
  const auto mapped = adp::IpEndpoint::V6({0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 203, 0, 113, 7}, 907);
  for (const bool version_reply : {false, true}) {
    const auto failed = AnswerFrom(mapped, adp::IpEndpoint::V4(203, 0, 113, 7, 907), version_reply);
    ASSERT_TRUE(failed.has_value());
    ASSERT_TRUE(failed->proved_answer.has_value()) << (version_reply ? "a version reply" : "a Close");
    EXPECT_EQ(failed->proved_answer->address, *FormatAdpMultiaddr(mapped, "QmBob"));
  }
}

TEST(ProvedAnswerTest, ALinkLocalAddressDialedWithoutAScopeDoesNotMatchAReplyWithOne) {
  ASSERT_GE(sodium_init(), 0);
  const std::array<uint8_t, 16> fe80_7 = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 7};
  const auto unscoped = adp::IpEndpoint::V6(fe80_7, 907);
  const auto failed = AnswerFrom(unscoped, adp::IpEndpoint::V6(fe80_7, 907, /*scope_id=*/2), false);
  ASSERT_TRUE(failed.has_value());
  EXPECT_FALSE(failed->proved_answer.has_value()) << "the stated limit: the reply carries its interface's scope";
}

// A lossy channel's open over a link (v10.5; docs/contracts/AMP-CHANNEL.md § A lossy channel's open): the OPEN, or the
// OpenAck, lost once on the way, direct and relayed, with both ends of this release and with each end alone before it.
constexpr const char* kLossyOpenProtocol = "/test/lossy-open/1";

ChannelPolicy LossyOpenPolicy() {
  ChannelPolicy policy;
  policy.cls = ChannelClass::Realtime;
  policy.max_message_bytes = AmpChannelLimits::kMaxCallMediaFrameBytes;
  return policy;
}

/** Loses the first frame of `type` on a channel other than the capability channel; counts what it lost. */
std::function<bool(std::span<const uint8_t>)> LoseFirst(const ChannelFrameType type, std::shared_ptr<int> lost) {
  return [type, lost](std::span<const uint8_t> wire) {
    if (*lost > 0) {
      return false;
    }
    auto frame = ChannelWire::Decode(wire);
    if (!frame || frame->header.frame_type != type || frame->header.channel_id == kCapabilityChannelId) {
      return false;
    }
    ++*lost;
    return true;
  };
}

struct LossyOpen {
  bool relayed = false;
  ChannelFrameType lost = ChannelFrameType::Open;
  /** The end before v10.5: 0 neither, 1 the opener, 2 the receiver. */
  int released = 0;
};

struct LossyOpenResult {
  int64_t took_ms = 0;
  int lost = 0;
};

/** The time until A's channel opens (the budget when it does not); nullopt when the links do not come up. */
std::optional<LossyOpenResult> OpenWithOneLoss(const LossyOpen& c, const int64_t budget_ms) {
  auto fixture = PeerLinkFixture::Create();
  if (!fixture) {
    return std::nullopt;
  }
  PeerLinkFixture& f = *fixture;
  PeerLink* a = nullptr;
  PeerLink* b = nullptr;
  if (c.relayed) {
    auto nested = BringUpConnectedNested(f);
    if (!nested) {
      return std::nullopt;
    }
    a = FindNestedLink(f, nested->nested_key);
    b = f.mgr_b->FindConnectedLinkByPeerId("QmAlice", TransportClass::Carrier);
  } else {
    auto bob_addr = FormatAdpMultiaddr(f.addr_b, "QmBob");
    if (!bob_addr || !f.mgr_a->RegisterEndpoint("bob", *bob_addr)) {
      return std::nullopt;
    }
    bool associated = false;
    f.mgr_a->EnsureAssociation("bob", [&](LinkRoe result) { associated = static_cast<bool>(result); });
    f.PumpUntil([&] { return associated && f.mgr_b->FindConnectedInboundLink() != nullptr; });
    a = f.mgr_a->FindLink("bob");
    b = f.mgr_b->FindConnectedLinkByPeerId("QmAlice", TransportClass::Adp);
  }
  if (!a || !b || !a->Mux() || !b->Mux()) {
    return std::nullopt;
  }
  a->Mux()->SetControlResendForTest(c.released != 1);
  b->Mux()->SetControlResendForTest(c.released != 2);
  auto lost = std::make_shared<int>(0);
  (c.lost == ChannelFrameType::Open ? a : b)->Mux()->SetLoseForTest(LoseFirst(c.lost, lost));
  std::optional<LinkHandle> b_link;
  std::optional<uint32_t> b_channel;
  f.mgr_b->SetProtocolHandler(kLossyOpenProtocol, [&](LinkHandle link, const std::string&, uint32_t ch) {
    b_link = link;
    b_channel = ch;
  });
  bool opened = false;
  const LinkHandle a_link = a->Handle();
  f.mgr_a->OpenChannelOnLink(*a, kLossyOpenProtocol, LossyOpenPolicy(), [&](ChannelRoe ch) {
    if (ch.isOk()) {
      f.mgr_a->AwaitChannelOpenOnLink(a_link, ch.value(), std::chrono::seconds(15),
                                      [&](const ChannelOpenRoe& open) { opened = open.isOk(); });
    }
  });
  // The OpenAck lost and the receiver before v10.5: its first frame on the channel opens it (a call's media does).
  const bool receiver_sends = c.released == 2 && c.lost == ChannelFrameType::OpenAck;
  bool sent = false;
  LossyOpenResult out;
  out.took_ms = f.PumpTimed(
      [&] {
        if (receiver_sends && b_channel && !sent) {
          sent = true;
          f.mgr_b->WithLiveLink(
              *b_link, [&](PeerLink& link) { (void)link.Mux()->SendData(*b_channel, std::vector<uint8_t>(20, 1)); });
        }
        return opened;
      },
      budget_ms);
  out.lost = *lost;
  return out;
}

TEST(PeerLinkTest, AMediaChannelWhoseOpenOrOpenAckIsLostOpens) {
  ASSERT_GE(sodium_init(), 0);
  constexpr int64_t kBudgetMs = 3000;
  for (const bool relayed : {false, true}) {
    for (const ChannelFrameType lost : {ChannelFrameType::Open, ChannelFrameType::OpenAck}) {
      for (const int released : {0, 1, 2}) {
        const std::string what = std::string(relayed ? "relayed" : "direct") + " lost " +
                                 (lost == ChannelFrameType::Open ? "OPEN" : "OpenAck") + " released " +
                                 std::to_string(released);
        const auto result = OpenWithOneLoss({relayed, lost, released}, kBudgetMs);
        ASSERT_TRUE(result.has_value()) << what;
        EXPECT_EQ(result->lost, 1) << what;
        if (released == 1) {
          // The limit: only an opener of this release sends its OPEN again, and the receiver answers only a repeat.
          EXPECT_EQ(result->took_ms, kBudgetMs) << what;
        } else if (lost == ChannelFrameType::OpenAck && released == 2) {
          EXPECT_LT(result->took_ms, 250) << what; // at the receiver's first frame
        } else {
          EXPECT_GE(result->took_ms, 250) << what; // at the first resend
          EXPECT_LT(result->took_ms, 350) << what;
        }
      }
    }
  }
}

} // namespace
} // namespace pp::amp
