// Yielding work (docs/architecture/YIELDING.md): dials and links made for work the host does for others give way to
// the host's own. A host and servers on one memory network.

#include "amp/L1/Clock.h"
#include "amp/L1/Endpoint.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSessionAccess.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/EndpointPump.h"
#include "amp/link/PeerLinkManager.h"
#include "crypto/MlDsa.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pp::amp {
namespace {

constexpr const char* kProtocol = "/test/yielding/1";

struct Node {
  std::shared_ptr<adp::MemoryDatagramIo> io;
  std::unique_ptr<adp::Endpoint> endpoint;
  MshIdentity identity;
  std::string peer_id;
  adp::IpEndpoint addr;
  std::unique_ptr<PeerLinkManager> links;
  std::unique_ptr<EndpointPump> pump;
};

/** The host and `servers` servers; each server takes channels on kProtocol. */
struct Net {
  std::shared_ptr<adp::VirtualClock> clock = std::make_shared<adp::VirtualClock>(1'000'000);
  std::shared_ptr<adp::MemoryDatagramHub> hub = adp::MemoryDatagramIo::MakeHub();
  Node host;
  std::vector<Node> servers;
  /** The host's sessions on channels servers opened (HostTakesChannels). */
  std::vector<std::shared_ptr<ChannelSession>> host_sessions;

  static std::unique_ptr<Net> Make(const size_t servers, const std::function<void(PeerLinkConfig&)>& tune = {}) {
    auto net = std::make_unique<Net>();
    const auto make_identity = [](MshIdentity& id) {
      auto keys = crypto::MlDsa::GenerateKeyPair();
      EXPECT_TRUE(static_cast<bool>(keys));
      id.ml_dsa_secret_key = std::move(keys->secret_key);
      id.ml_dsa_public_key = std::move(keys->public_key);
    };
    std::vector<std::pair<ByteVector, std::string>> names;
    for (size_t i = 0; i < servers; ++i) {
      Node node;
      make_identity(node.identity);
      node.peer_id = "QmS" + std::to_string(i);
      node.addr = adp::IpEndpoint::V4(10, 0, 0, static_cast<uint8_t>(10 + i), static_cast<uint16_t>(2000 + i));
      names.emplace_back(node.identity.ml_dsa_public_key, node.peer_id);
      net->servers.push_back(std::move(node));
    }
    make_identity(net->host.identity);
    net->host.peer_id = "QmHost";
    net->host.addr = adp::IpEndpoint::V4(10, 0, 0, 1, 1000);
    names.emplace_back(net->host.identity.ml_dsa_public_key, net->host.peer_id);
    const auto name_of = [names](const ByteVector& key) -> std::string {
      for (const auto& [known, name] : names) {
        if (known == key) {
          return name;
        }
      }
      return IdentityPublicKeyFingerprint(key);
    };
    const auto start = [&](Node& node, const bool is_host) {
      node.io = std::make_shared<adp::MemoryDatagramIo>(net->hub, node.addr);
      node.endpoint = std::make_unique<adp::Endpoint>(node.io, net->clock);
      node.endpoint->SetAcceptEnabled(true);
      PeerLinkConfig config;
      config.peer_id_from_identity = name_of;
      if (is_host && tune) {
        tune(config);
      }
      node.links = std::make_unique<PeerLinkManager>(*node.endpoint, node.identity, node.peer_id, config);
      node.pump = std::make_unique<EndpointPump>(*node.endpoint, *node.links);
    };
    start(net->host, true);
    for (Node& server : net->servers) {
      start(server, false);
      server.links->SetProtocolHandler(kProtocol, [](LinkHandle, const std::string&, uint32_t) {});
    }
    return net;
  }

  void PumpAll() {
    host.pump->Pump();
    for (Node& server : servers) {
      server.pump->Pump();
    }
    host.pump->Tick();
    for (Node& server : servers) {
      server.pump->Tick();
    }
  }

  void PumpUntil(const std::function<bool()>& done, const size_t rounds = 400) {
    for (size_t i = 0; i < rounds && !done(); ++i) {
      PumpAll();
    }
  }

  /** The host's dial key for server `i`. */
  std::string Server(const size_t i) {
    const std::string key = "s" + std::to_string(i);
    auto addr = FormatAdpMultiaddr(servers[i].addr, servers[i].peer_id);
    EXPECT_TRUE(static_cast<bool>(addr));
    EXPECT_TRUE(static_cast<bool>(host.links->RegisterEndpoint(key, *addr)));
    return key;
  }

  /** A dial key at an address nobody listens on: its dial stays in flight. */
  std::string Nowhere(const size_t j) {
    const std::string key = "dead" + std::to_string(j);
    const auto at = adp::IpEndpoint::V4(10, 0, 1, static_cast<uint8_t>(1 + j), static_cast<uint16_t>(4000 + j));
    auto addr = FormatAdpMultiaddr(at, "QmDead" + std::to_string(j));
    EXPECT_TRUE(static_cast<bool>(addr));
    EXPECT_TRUE(static_cast<bool>(host.links->RegisterEndpoint(key, *addr)));
    return key;
  }

  /** The host takes channels servers open on kProtocol, binding them with `policy`. */
  void HostTakesChannels(const ChannelPolicy& policy) {
    host.links->SetProtocolHandler(kProtocol, [this, policy](LinkHandle link, const std::string&, uint32_t id) {
      host_sessions.push_back(
          host.links->BindChannelOnLink(link, id, policy, [](Roe<std::vector<uint8_t>>) { return true; }));
    });
  }
};

/** What a dial ended with: nullopt while in flight, else Ok or the error's code. Copies share it. */
struct Dial {
  std::shared_ptr<std::optional<LinkErr>> state = std::make_shared<std::optional<LinkErr>>();
  const std::optional<LinkErr>& code() const { return *state; }
  LinkCb Cb() const {
    return [state = state](LinkRoe result) { *state = result ? LinkErr::Ok : result.error().GetCode(); };
  }
};

Dial Ensure(Net& net, const std::string& key, const LinkWork work) {
  Dial dial;
  net.host.links->EnsureAssociation(key, work, dial.Cb());
  return dial;
}

/** Dials `key` for `work` and pumps until it is connected (or fails). */
std::optional<LinkErr> Connect(Net& net, const std::string& key, const LinkWork work) {
  const Dial dial;
  net.host.links->EnsureAssociation(key, work, dial.Cb());
  net.PumpUntil([&] { return dial.code().has_value(); });
  return dial.code();
}

bool Connected(const Net& net, const std::string& key) {
  return net.host.links->GetSnapshotByDialKey(key).base.phase == PeerLinkPhase::Connected;
}

TEST(YieldingWorkTest, AYieldingDialStartsOnlyUnderTheDialCapLessItsHeadroom) {
  ASSERT_GE(sodium_init(), 0);
  auto net = Net::Make(0);
  ASSERT_EQ(PeerLinkConfig{}.max_concurrent_dials, 6u);
  std::vector<std::unique_ptr<Dial>> yielding;
  for (size_t j = 0; j < 5; ++j) {
    auto dial = std::make_unique<Dial>();
    net->host.links->EnsureAssociation(net->Nowhere(j), LinkWork::Yielding, dial->Cb());
    yielding.push_back(std::move(dial));
  }
  net->PumpAll();
  for (size_t j = 0; j < 4; ++j) {
    EXPECT_FALSE(yielding[j]->code().has_value()) << "yielding dial " << j << " is in flight";
  }
  ASSERT_TRUE(yielding[4]->code().has_value());
  EXPECT_EQ(*yielding[4]->code(), LinkErr::Yielded) << "four in flight: 6 less 2";
  EXPECT_TRUE(net->host.links->GetSnapshotByDialKey("dead0").yielding);

  // The host's own dials are not held to the yielding ones: six of its own start beside them.
  std::vector<std::unique_ptr<Dial>> own;
  for (size_t j = 10; j < 17; ++j) {
    auto dial = std::make_unique<Dial>();
    net->host.links->EnsureAssociation(net->Nowhere(j), LinkWork::Own, dial->Cb());
    own.push_back(std::move(dial));
  }
  net->PumpAll();
  for (size_t j = 0; j < 6; ++j) {
    EXPECT_FALSE(own[j]->code().has_value()) << "own dial " << j << " is in flight";
  }
  ASSERT_TRUE(own[6]->code().has_value());
  EXPECT_EQ(*own[6]->code(), LinkErr::TooManyConcurrentDials);
  EXPECT_FALSE(net->host.links->GetSnapshotByDialKey("dead10").yielding);

  const PeerLinkCapStats stats = net->host.links->CapStats();
  EXPECT_EQ(stats.yielding_dials_refused, 1u);
  EXPECT_EQ(stats.dials_refused_at_cap, 1u);
}

TEST(YieldingWorkTest, AYieldingDialStartsOnlyWithMoreThanItsHeadroomOfSlotsFree) {
  ASSERT_GE(sodium_init(), 0);
  auto net = Net::Make(5, [](PeerLinkConfig& c) { c.max_links = 8; });
  for (size_t i = 0; i < 3; ++i) {
    ASSERT_EQ(Connect(*net, net->Server(i), LinkWork::Own), LinkErr::Ok);
  }
  EXPECT_EQ(Connect(*net, net->Server(3), LinkWork::Yielding), LinkErr::Ok) << "3 held: 5 free, more than 4";
  EXPECT_EQ(Connect(*net, net->Server(4), LinkWork::Yielding), LinkErr::Yielded) << "4 held: 4 free";
  EXPECT_EQ(net->host.links->CapStats().yielding_dials_refused, 1u);
}

// The edges, as the header says: a dial cap of 2 or less, or a table of 4 or less, starts no yielding dial ever.
TEST(YieldingWorkTest, SmallCapsStartNoYieldingDial) {
  ASSERT_GE(sodium_init(), 0);
  const auto first_yielding_dial = [](const std::function<void(PeerLinkConfig&)>& tune) {
    auto net = Net::Make(1, tune);
    return Connect(*net, net->Server(0), LinkWork::Yielding);
  };
  EXPECT_EQ(first_yielding_dial([](PeerLinkConfig& c) { c.max_concurrent_dials = kYieldingDialHeadroom; }),
            LinkErr::Yielded);
  EXPECT_EQ(first_yielding_dial([](PeerLinkConfig& c) { c.max_concurrent_dials = 0; }), LinkErr::Yielded);
  EXPECT_EQ(first_yielding_dial([](PeerLinkConfig& c) { c.max_concurrent_dials = kYieldingDialHeadroom + 1; }),
            LinkErr::Ok);
  EXPECT_EQ(first_yielding_dial([](PeerLinkConfig& c) { c.max_links = kYieldingLinkHeadroom; }), LinkErr::Yielded);
  EXPECT_EQ(first_yielding_dial([](PeerLinkConfig& c) { c.max_links = 0; }), LinkErr::Yielded);
  EXPECT_EQ(first_yielding_dial([](PeerLinkConfig& c) { c.max_links = kYieldingLinkHeadroom + 1; }), LinkErr::Ok);
}

// At a full table the host's own dial takes a link only yielding work holds: the idle one first, then one whose
// channels are all yielding work (they end with it); with none, MaxLinksReached as before.
TEST(YieldingWorkTest, AtAFullTableTheHostsOwnDialTakesAYieldingLinkIdleFirst) {
  ASSERT_GE(sodium_init(), 0);
  auto net = Net::Make(11, [](PeerLinkConfig& c) { c.max_links = 8; });
  std::vector<LinkEvent> dropped;
  net->host.links->AddLinkEventListener([&](const LinkEvent& e) {
    if (e.kind == LinkEvent::Kind::Dropped) {
      dropped.push_back(e);
    }
  });
  const std::string idle = net->Server(0);
  const std::string working = net->Server(1);
  ASSERT_EQ(Connect(*net, working, LinkWork::Yielding), LinkErr::Ok);
  ASSERT_EQ(Connect(*net, idle, LinkWork::Yielding), LinkErr::Ok);
  ChannelPolicy yielding_policy = ControlJsonChannelPolicy(std::chrono::seconds(60));
  yielding_policy.yielding = true;
  std::optional<ChannelRoe> opened;
  net->host.links->OpenChannel(working, kProtocol, yielding_policy, [&](ChannelRoe c) { opened = c; });
  net->PumpUntil([&] { return opened.has_value(); });
  ASSERT_TRUE(opened && *opened);
  EXPECT_TRUE(net->host.links->GetSnapshotByDialKey(working).yielding) << "a yielding open claims nothing";
  for (size_t i = 2; i < 8; ++i) {
    ASSERT_EQ(Connect(*net, net->Server(i), LinkWork::Own), LinkErr::Ok) << i;
  }
  ASSERT_EQ(net->host.links->CountLinks(), 8u);

  EXPECT_EQ(Connect(*net, net->Server(8), LinkWork::Own), LinkErr::Ok);
  EXPECT_FALSE(Connected(*net, idle)) << "the idle yielding link went first";
  EXPECT_TRUE(Connected(*net, working));
  EXPECT_EQ(Connect(*net, net->Server(9), LinkWork::Own), LinkErr::Ok);
  EXPECT_FALSE(Connected(*net, working)) << "then the one with only yielding work";
  EXPECT_EQ(Connect(*net, net->Server(10), LinkWork::Own), LinkErr::MaxLinksReached) << "no yielding link left";

  const PeerLinkCapStats stats = net->host.links->CapStats();
  EXPECT_EQ(stats.yielding_links_taken, 2u);
  EXPECT_EQ(stats.dials_refused_table_full, 1u);
  net->PumpAll();
  size_t yielded = 0;
  for (const LinkEvent& e : dropped) {
    yielded += e.reason == LinkDropReason::Yielded ? 1 : 0;
  }
  EXPECT_EQ(yielded, 2u);
}

// A yielding dial still in flight is yielding work too: the host's own dial at a full table takes its slot, and its
// waiters are told Yielded at once.
TEST(YieldingWorkTest, AYieldingDialInFlightGivesItsSlotToTheHostsOwn) {
  ASSERT_GE(sodium_init(), 0);
  auto net = Net::Make(6, [](PeerLinkConfig& c) { c.max_links = 6; });
  Dial waiting = Ensure(*net, net->Nowhere(0), LinkWork::Yielding);
  net->PumpAll();
  ASSERT_FALSE(waiting.code().has_value());
  for (size_t i = 0; i < 5; ++i) {
    ASSERT_EQ(Connect(*net, net->Server(i), LinkWork::Own), LinkErr::Ok) << i;
  }
  EXPECT_EQ(Connect(*net, net->Server(5), LinkWork::Own), LinkErr::Ok);
  ASSERT_TRUE(waiting.code().has_value());
  EXPECT_EQ(*waiting.code(), LinkErr::Yielded);
  EXPECT_EQ(net->host.links->CapStats().yielding_links_taken, 1u);
}

// The host's own work claims a yielding link for good: its own open, its own EnsureAssociation, or a mark.
TEST(YieldingWorkTest, TheHostsOwnWorkClaimsAYieldingLink) {
  ASSERT_GE(sodium_init(), 0);
  auto net = Net::Make(3);
  const std::string opened_on = net->Server(0);
  const std::string ensured = net->Server(1);
  const std::string marked = net->Server(2);
  for (const std::string& key : {opened_on, ensured, marked}) {
    ASSERT_EQ(Connect(*net, key, LinkWork::Yielding), LinkErr::Ok);
    EXPECT_TRUE(net->host.links->GetSnapshotByDialKey(key).yielding);
  }
  std::optional<ChannelRoe> opened;
  net->host.links->OpenChannel(opened_on, kProtocol, ControlJsonChannelPolicy(), [&](ChannelRoe c) { opened = c; });
  EXPECT_EQ(Connect(*net, ensured, LinkWork::Own), LinkErr::Ok);
  net->host.links->MarkWarm(marked);
  for (const std::string& key : {opened_on, ensured, marked}) {
    EXPECT_FALSE(net->host.links->GetSnapshotByDialKey(key).yielding) << key;
  }
  // A yielding dial an own dial joins is the host's too.
  auto net2 = Net::Make(0);
  const std::string key = net2->Nowhere(0);
  Dial first = Ensure(*net2, key, LinkWork::Yielding);
  Dial joined = Ensure(*net2, key, LinkWork::Own);
  EXPECT_FALSE(net2->host.links->GetSnapshotByDialKey(key).yielding);
}

// A channel the far side opens and the host binds keeps a yielding link busy while it is open, and only then.
TEST(YieldingWorkTest, AChannelTheFarSideOpensKeepsAYieldingLinkBusyWhileOpen) {
  ASSERT_GE(sodium_init(), 0);
  auto net = Net::Make(7, [](PeerLinkConfig& c) { c.max_links = 6; });
  net->HostTakesChannels(ControlJsonChannelPolicy(std::chrono::seconds(60)));
  const std::string asked = net->Server(0);
  ASSERT_EQ(Connect(*net, asked, LinkWork::Yielding), LinkErr::Ok);
  PeerLink* to_host = net->servers[0].links->FindConnectedInboundLink();
  ASSERT_NE(to_host, nullptr);
  std::optional<ChannelRoe> opened;
  net->servers[0].links->OpenChannelOnLink(*to_host, kProtocol, ControlJsonChannelPolicy(std::chrono::seconds(60)),
                                           [&](ChannelRoe c) { opened = c; });
  net->PumpUntil([&] { return opened.has_value() && !net->host_sessions.empty(); });
  ASSERT_EQ(net->host_sessions.size(), 1u);
  for (size_t i = 1; i < 6; ++i) {
    ASSERT_EQ(Connect(*net, net->Server(i), LinkWork::Own), LinkErr::Ok) << i;
  }
  const std::string next = net->Server(6);
  EXPECT_EQ(Connect(*net, next, LinkWork::Own), LinkErr::MaxLinksReached) << "the far side's channel is open";
  EXPECT_TRUE(Connected(*net, asked));

  net->host_sessions.front()->Close();
  net->PumpAll();
  EXPECT_TRUE(net->host.links->GetSnapshotByDialKey(asked).yielding) << "not claimed for good";
  EXPECT_EQ(Connect(*net, next, LinkWork::Own), LinkErr::Ok) << "closed, the link is yielding work's again";
  EXPECT_FALSE(Connected(*net, asked));
}

// The host's own nested dial (over a relay's carrier) takes a yielding link at a full table as its ADP dials do.
TEST(YieldingWorkTest, TheHostsOwnNestedDialTakesAYieldingLinkAtAFullTable) {
  ASSERT_GE(sodium_init(), 0);
  auto net = Net::Make(6, [](PeerLinkConfig& c) { c.max_links = 6; });
  net->servers[0].links->EnableNestedCarrierAccept(true);
  const std::string yielding = net->Server(1);
  ASSERT_EQ(Connect(*net, yielding, LinkWork::Yielding), LinkErr::Ok);
  const std::string relay = net->Server(0);
  ASSERT_EQ(Connect(*net, relay, LinkWork::Own), LinkErr::Ok);
  for (size_t i = 2; i < 6; ++i) {
    ASSERT_EQ(Connect(*net, net->Server(i), LinkWork::Own), LinkErr::Ok) << i;
  }
  ASSERT_EQ(net->host.links->CountLinks(), 6u);

  std::optional<uint32_t> channel_id;
  net->host.links->OpenChannel(relay, kAmpCircuitCarrierProtocolId, CircuitCarrierChannelPolicy(), [&](ChannelRoe c) {
    if (c) {
      channel_id = *c;
    }
  });
  net->PumpUntil([&] {
    const PeerLink* link = net->host.links->FindLink(relay);
    return channel_id && link && link->Mux() && link->Mux()->State(*channel_id) == ChannelState::Open;
  });
  ASSERT_TRUE(channel_id.has_value());
  auto carrier = std::make_shared<ChannelSession>();
  ChannelSessionAccess::Bind(*carrier, *net->host.links->FindLink(relay)->Mux(), *channel_id,
                             CircuitCarrierChannelPolicy(), [](Roe<std::vector<uint8_t>>) { return true; });
  const Dial nested;
  net->host.links->EstablishNestedOverCarrier("nested:" + relay, carrier, true, nested.Cb());
  net->PumpUntil([&] { return nested.code().has_value(); });
  ASSERT_TRUE(nested.code().has_value());
  EXPECT_EQ(*nested.code(), LinkErr::Ok);
  EXPECT_FALSE(Connected(*net, yielding)) << "it made room";
  EXPECT_EQ(net->host.links->CapStats().yielding_links_taken, 1u);
}

// A peer dialing in over a carrier (the host is the nested association's far side) takes an idle yielding link at a
// full table, as an inbound ADP association does.
TEST(YieldingWorkTest, APeerDialingInOverACarrierTakesAnIdleYieldingLink) {
  ASSERT_GE(sodium_init(), 0);
  auto net = Net::Make(6, [](PeerLinkConfig& c) { c.max_links = 6; });
  net->host.links->EnableNestedCarrierAccept(true);
  const std::string yielding = net->Server(1);
  ASSERT_EQ(Connect(*net, yielding, LinkWork::Yielding), LinkErr::Ok);
  // Server 0 dials in and will carry its nested dial to the host on that link.
  Node& peer = net->servers[0];
  auto host_addr = FormatAdpMultiaddr(net->host.addr, net->host.peer_id);
  ASSERT_TRUE(static_cast<bool>(host_addr));
  ASSERT_TRUE(static_cast<bool>(peer.links->RegisterEndpoint("host", *host_addr)));
  std::optional<bool> in;
  peer.links->EnsureAssociation("host", [&](LinkRoe r) { in = static_cast<bool>(r); });
  net->PumpUntil([&] { return in.has_value(); });
  ASSERT_EQ(in, std::optional<bool>(true));
  for (size_t i = 2; i < 6; ++i) {
    ASSERT_EQ(Connect(*net, net->Server(i), LinkWork::Own), LinkErr::Ok) << i;
  }
  ASSERT_EQ(net->host.links->CountLinks(), 6u);
  for (int step = 0; step < 15; ++step) {
    net->clock->Advance(100);
    net->PumpAll();
  }

  std::optional<uint32_t> channel_id;
  peer.links->OpenChannel("host", kAmpCircuitCarrierProtocolId, CircuitCarrierChannelPolicy(), [&](ChannelRoe c) {
    if (c) {
      channel_id = *c;
    }
  });
  net->PumpUntil([&] {
    const PeerLink* link = peer.links->FindLink("host");
    return channel_id && link && link->Mux() && link->Mux()->State(*channel_id) == ChannelState::Open;
  });
  ASSERT_TRUE(channel_id.has_value());
  auto carrier = std::make_shared<ChannelSession>();
  ChannelSessionAccess::Bind(*carrier, *peer.links->FindLink("host")->Mux(), *channel_id, CircuitCarrierChannelPolicy(),
                             [](Roe<std::vector<uint8_t>>) { return true; });
  std::optional<bool> nested;
  peer.links->EstablishNestedOverCarrier("nested:host", carrier, true,
                                         [&](LinkRoe r) { nested = static_cast<bool>(r); });
  net->PumpUntil([&] { return nested.has_value(); });
  EXPECT_EQ(nested, std::optional<bool>(true));
  EXPECT_FALSE(Connected(*net, yielding)) << "the idle yielding link made room";
  EXPECT_EQ(net->host.links->CapStats().yielding_links_taken, 1u);
  for (size_t i = 2; i < 6; ++i) {
    EXPECT_TRUE(Connected(*net, "s" + std::to_string(i))) << i;
  }
}

TEST(YieldingWorkTest, AnInboundAssociationRefusedAtAFullTableIsCounted) {
  ASSERT_GE(sodium_init(), 0);
  auto net = Net::Make(2, [](PeerLinkConfig& c) { c.max_links = 1; });
  ASSERT_EQ(Connect(*net, net->Server(0), LinkWork::Own), LinkErr::Ok);
  // Server 1 dials the host; the host's only slot holds its own link, which is not idle-evictable (it dialed it).
  auto host_addr = FormatAdpMultiaddr(net->host.addr, net->host.peer_id);
  ASSERT_TRUE(static_cast<bool>(host_addr));
  ASSERT_TRUE(static_cast<bool>(net->servers[1].links->RegisterEndpoint("host", *host_addr)));
  std::optional<bool> in;
  net->servers[1].links->EnsureAssociation("host", [&](LinkRoe r) { in = static_cast<bool>(r); });
  net->PumpUntil([&] { return in.has_value(); });
  ASSERT_TRUE(in.has_value());
  EXPECT_FALSE(*in);
  EXPECT_GE(net->host.links->CapStats().inbound_refused_table_full, 1u) << "each hello refused counts";
}

// Whoever dials in is the host's own too: an inbound association at a full table takes an idle yielding link (silent
// kMinIdleForEvictionMs), never a yielding dial in flight or a link with yielding work open.
TEST(YieldingWorkTest, AnInboundAssociationAtAFullTableTakesOnlyAnIdleYieldingLink) {
  ASSERT_GE(sodium_init(), 0);
  auto net = Net::Make(10, [](PeerLinkConfig& c) {
    c.max_links = 8;
    c.dial_attempt_timeout = c.dial_timeout; // the yielding dial to nowhere stays in flight while the links go idle
  });
  std::vector<LinkEvent> dropped;
  net->host.links->AddLinkEventListener([&](const LinkEvent& e) {
    if (e.kind == LinkEvent::Kind::Dropped) {
      dropped.push_back(e);
    }
  });
  const std::string idle = net->Server(0);
  const std::string working = net->Server(1);
  ASSERT_EQ(Connect(*net, idle, LinkWork::Yielding), LinkErr::Ok);
  ASSERT_EQ(Connect(*net, working, LinkWork::Yielding), LinkErr::Ok);
  ChannelPolicy yielding_policy = ControlJsonChannelPolicy(std::chrono::seconds(60));
  yielding_policy.yielding = true;
  std::optional<ChannelRoe> opened;
  net->host.links->OpenChannel(working, kProtocol, yielding_policy, [&](ChannelRoe c) { opened = c; });
  net->PumpUntil([&] { return opened.has_value(); });
  ASSERT_TRUE(opened && *opened);
  const Dial in_flight = Ensure(*net, net->Nowhere(0), LinkWork::Yielding);
  net->PumpAll();
  ASSERT_FALSE(in_flight.code().has_value());
  for (size_t i = 2; i < 7; ++i) {
    ASSERT_EQ(Connect(*net, net->Server(i), LinkWork::Own), LinkErr::Ok) << i;
  }
  ASSERT_EQ(net->host.links->CountLinks(), 8u);

  auto host_addr = FormatAdpMultiaddr(net->host.addr, net->host.peer_id);
  ASSERT_TRUE(static_cast<bool>(host_addr));
  const auto dial_in = [&](const size_t i) {
    EXPECT_TRUE(static_cast<bool>(net->servers[i].links->RegisterEndpoint("host", *host_addr)));
    std::optional<bool> in;
    net->servers[i].links->EnsureAssociation("host", [&](LinkRoe r) { in = static_cast<bool>(r); });
    net->PumpUntil([&] { return in.has_value(); });
    return in;
  };

  EXPECT_EQ(dial_in(9), std::optional<bool>(false)) << "a link heard from just now is not idle";
  EXPECT_TRUE(Connected(*net, idle));
  for (int step = 0; step < 15; ++step) {
    net->clock->Advance(100);
    net->PumpAll();
  }
  EXPECT_EQ(dial_in(7), std::optional<bool>(true)) << "the idle yielding link made room";
  EXPECT_FALSE(Connected(*net, idle));
  EXPECT_EQ(dial_in(8), std::optional<bool>(false)) << "nothing idle left to take";
  EXPECT_TRUE(Connected(*net, working)) << "a link with yielding work open stays";
  EXPECT_NE(in_flight.code(), std::optional<LinkErr>(LinkErr::Yielded)) << "a dial in flight stays";
  for (size_t i = 2; i < 7; ++i) {
    EXPECT_TRUE(Connected(*net, "s" + std::to_string(i))) << i;
  }

  const PeerLinkCapStats stats = net->host.links->CapStats();
  EXPECT_EQ(stats.yielding_links_taken, 1u);
  EXPECT_GE(stats.inbound_refused_table_full, 2u);
  net->PumpAll();
  size_t yielded = 0;
  for (const LinkEvent& e : dropped) {
    yielded += e.reason == LinkDropReason::Yielded ? 1 : 0;
    EXPECT_EQ(e.yielding, e.reason == LinkDropReason::Yielded) << "the drop says whose link it was";
  }
  EXPECT_EQ(yielded, 1u);
}

// The same rule as an idle inbound link's: a yielding link let go a moment ago (its warm channel closed) is not idle,
// however long it was quiet under the hold before. A peer dialing in at a full table takes it only once it has been
// quiet kMinIdleForEvictionMs since the let-go.
TEST(YieldingWorkTest, AnInboundAssociationAtAFullTableDoesNotTakeAYieldingLinkJustLetGo) {
  ASSERT_GE(sodium_init(), 0);
  auto net = Net::Make(10, [](PeerLinkConfig& c) { c.max_links = 8; });
  const std::string held = net->Server(0);
  ASSERT_EQ(Connect(*net, held, LinkWork::Yielding), LinkErr::Ok);
  for (size_t i = 1; i < 8; ++i) {
    ASSERT_EQ(Connect(*net, net->Server(i), LinkWork::Own), LinkErr::Ok) << i;
  }
  ASSERT_EQ(net->host.links->CountLinks(), 8u);
  auto host_addr = FormatAdpMultiaddr(net->host.addr, net->host.peer_id);
  ASSERT_TRUE(static_cast<bool>(host_addr));
  const auto dial_in = [&](const size_t i) {
    EXPECT_TRUE(static_cast<bool>(net->servers[i].links->RegisterEndpoint("host", *host_addr)));
    std::optional<bool> in;
    net->servers[i].links->EnsureAssociation("host", [&](LinkRoe r) { in = static_cast<bool>(r); });
    net->PumpUntil([&] { return in.has_value(); });
    return in;
  };
  const auto quiet_for = [&](const int64_t ms) {
    for (int64_t t = 0; t < ms; t += 100) {
      net->clock->Advance(100);
      net->PumpAll();
    }
  };

  ChannelPolicy warm_policy = ControlJsonChannelPolicy(std::chrono::seconds(60));
  warm_policy.yielding = true;
  warm_policy.keepalive = KeepaliveTier::Warm; // held while it works: its warm cadence is long, so the link is quiet
  std::optional<ChannelRoe> opened;
  net->host.links->OpenChannel(held, kProtocol, warm_policy, [&](ChannelRoe c) { opened = c; });
  net->PumpUntil([&] { return opened.has_value(); });
  ASSERT_TRUE(opened && *opened);
  quiet_for(3 * PeerLinkManager::kMinIdleForEvictionMs);
  // The host closes it and lets the link go; the peer's acknowledgement is lost, so nothing is heard since the hold.
  net->servers[0].io->SetDropRate(1.0);
  ASSERT_TRUE(static_cast<bool>(net->host.links->FindLink(held)->Mux()->CloseChannel(opened->value())));
  net->PumpAll();
  net->servers[0].io->SetDropRate(0.0);
  EXPECT_EQ(dial_in(8), std::optional<bool>(false)) << "a yielding link let go a moment ago is not idle";
  EXPECT_TRUE(Connected(*net, held));
  const auto close_acknowledged = [&] {
    bool outstanding = true;
    net->host.links->WithLiveLink(net->host.links->FindLink(held)->Handle(),
                                  [&](PeerLink& link) { outstanding = link.ConnectionOrNull()->HasOutstanding(); });
    return !outstanding;
  };
  for (int step = 0; step < 50 && !close_acknowledged(); ++step) {
    quiet_for(100); // the close is sent again and acknowledged: heard from then
  }
  ASSERT_TRUE(close_acknowledged());
  quiet_for(PeerLinkManager::kMinIdleForEvictionMs + 200);
  EXPECT_EQ(dial_in(9), std::optional<bool>(true)) << "quiet since then, it is idle now and makes room";
  EXPECT_FALSE(Connected(*net, held));
}

// A yielding dial gives up an address that has not answered at dial_attempt_timeout, even as its last candidate; the
// host's own dial keeps dial_timeout, and so does a yielding dial the host's own work claims while it is in flight.
TEST(YieldingWorkTest, AYieldingDialGivesUpAnAddressThatDoesNotAnswerAtTheAttemptBudget) {
  ASSERT_GE(sodium_init(), 0);
  auto net = Net::Make(0);
  const PeerLinkConfig defaults;
  const int64_t attempt = defaults.dial_attempt_timeout.count();
  const int64_t full = defaults.dial_timeout.count();
  ASSERT_LT(attempt + 500, full);
  const Dial yielding = Ensure(*net, net->Nowhere(0), LinkWork::Yielding);
  const Dial own = Ensure(*net, net->Nowhere(1), LinkWork::Own);
  const std::string claimed_key = net->Nowhere(2);
  const Dial claimed = Ensure(*net, claimed_key, LinkWork::Yielding);
  net->PumpAll();
  ASSERT_FALSE(yielding.code() || own.code() || claimed.code()) << "all three in flight";
  const Dial claim = Ensure(*net, claimed_key, LinkWork::Own); // the host's own work joins it: its own from now on
  EXPECT_FALSE(net->host.links->GetSnapshotByDialKey(claimed_key).yielding);

  const int64_t start = net->clock->NowMs();
  int64_t yielding_failed_at = 0;
  while (net->clock->NowMs() - start < full + 1000 && !(own.code() && claimed.code())) {
    net->clock->Advance(50);
    net->PumpAll();
    if (yielding.code() && yielding_failed_at == 0) {
      yielding_failed_at = net->clock->NowMs() - start;
    }
  }
  ASSERT_TRUE(yielding.code().has_value());
  EXPECT_EQ(*yielding.code(), LinkErr::DialTimeout);
  EXPECT_GT(yielding_failed_at, attempt - 100) << "not before its attempt budget";
  EXPECT_LE(yielding_failed_at, attempt + 100) << "the yielding dial gave the silent address up at its attempt budget";
  ASSERT_TRUE(own.code().has_value());
  EXPECT_EQ(*own.code(), LinkErr::DialTimeout);
  ASSERT_TRUE(claimed.code().has_value());
  EXPECT_EQ(claimed.code(), claim.code()) << "one dial, both told";
  EXPECT_GE(net->clock->NowMs() - start, full - 100) << "the host's own dials keep dial_timeout";
}

// A yielding dial's give-up never holds back the host's own dial: it arms a backoff only yielding dials see. A peer that
// answers late (here: its first answers lost) makes a yielding dial give up at the attempt budget; a yielding dial to it
// right after backs off, and the host's own dial goes ahead and connects. The failure is reported as yielding.
TEST(YieldingWorkTest, AYieldingGiveUpDoesNotHoldBackTheHostsOwnDial) {
  ASSERT_GE(sodium_init(), 0);
  auto net = Net::Make(1);
  std::vector<LinkEvent> failed;
  net->host.links->AddLinkEventListener([&](const LinkEvent& e) {
    if (e.kind == LinkEvent::Kind::DialFailed) {
      failed.push_back(e);
    }
  });
  const std::string key = net->Server(0);
  const int64_t attempt = PeerLinkConfig{}.dial_attempt_timeout.count();
  const int64_t full = PeerLinkConfig{}.dial_timeout.count();

  net->servers[0].io->SetDropRate(1.0); // the peer is there, but its answers are late: lost until the give-up
  const Dial yielding = Ensure(*net, key, LinkWork::Yielding);
  const int64_t start = net->clock->NowMs();
  while (!yielding.code() && net->clock->NowMs() - start < full) {
    net->clock->Advance(50);
    net->PumpAll();
  }
  ASSERT_TRUE(yielding.code().has_value());
  EXPECT_EQ(*yielding.code(), LinkErr::DialTimeout);
  EXPECT_LE(net->clock->NowMs() - start, attempt + 100) << "given up at the attempt budget";
  net->PumpAll();
  ASSERT_EQ(failed.size(), 1u);
  EXPECT_TRUE(failed[0].yielding) << "the failure says it was yielding work";
  net->servers[0].io->SetDropRate(0.0);

  EXPECT_EQ(Connect(*net, key, LinkWork::Yielding), LinkErr::DialInBackoff)
      << "yielding dials back off among themselves";
  const Dial own = Ensure(*net, key, LinkWork::Own);
  const int64_t own_start = net->clock->NowMs();
  while (!own.code() && net->clock->NowMs() - own_start < full) {
    net->clock->Advance(10);
    net->PumpAll();
  }
  ASSERT_TRUE(own.code().has_value());
  EXPECT_EQ(*own.code(), LinkErr::Ok) << "the host's own dial is not refused for a yielding give-up";
  EXPECT_TRUE(Connected(*net, key));
  EXPECT_FALSE(net->host.links->GetSnapshotByDialKey(key).yielding);
}

} // namespace
} // namespace pp::amp
