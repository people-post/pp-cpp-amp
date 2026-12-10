#include "amp/L3/ChannelMux.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpAdpCarrier.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/ProtocolPort.h"
#include "amp/L3/ChannelSessionAccess.h"
#include "support/mesh_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// Amp's port (docs/HOST_API.md § Step 3e): a protocol on a link — serve it, open it, warm a peer — from AmpRuntime
// alone. The mesh's port is the same shape for a protocol to a peer.

namespace pbr::test {
namespace {

using namespace std::chrono_literals;
using pp::amp::ControlJsonChannelPolicy;
using pp::amp::LinkErr;
using pp::amp::LinkHandle;
using pp::amp::PortChannel;
using pp::amp::PortOpenErr;
using pp::amp::PortOpenRoe;
using pp::amp::ProtocolPort;

constexpr const char* kEcho = "/test/port/echo/1";

std::unique_ptr<AmpMeshHarness> Harness() {
  EXPECT_GE(sodium_init(), 0);
  auto created = AmpMeshHarness::Create();
  EXPECT_TRUE(created.isOk());
  return std::move(created.value());
}

/** Drive A (and B unless `b_silent`), the virtual clock 10 ms a round, until `done` or `budget_ms`. */
void RunUntil(AmpMeshHarness& h, const std::function<bool()>& done, const int64_t budget_ms = 20000,
              const bool b_silent = false) {
  for (int64_t t = 0; t < budget_ms && !done(); t += 10) {
    h.runtime_a->Drive();
    if (!b_silent) {
      h.runtime_b->Drive();
    }
    h.clock->Advance(10);
  }
}

/** B serves kEcho: each frame comes back. Keeps B's sessions alive in `held`. */
std::shared_ptr<ProtocolPort> ServeEcho(
    AmpMeshHarness& h, const std::shared_ptr<std::vector<std::shared_ptr<pp::amp::ChannelSession>>>& held) {
  h.runtime_b->SetRefuseUnhandledOpens(true);
  auto port = h.runtime_b->Port(kEcho, ControlJsonChannelPolicy());
  EXPECT_TRUE(port->Serve([held](PortChannel ch) {
    std::weak_ptr<pp::amp::ChannelSession> weak = ch.session;
    ch.session->SetFrameHandler([weak](pp::Roe<std::vector<uint8_t>> body) {
      if (auto s = weak.lock(); s && body) {
        (void)s->Send(std::move(body.value()));
      }
      return true;
    });
    held->push_back(ch.session);
  }));
  return port;
}

std::optional<PortOpenRoe> Open(AmpMeshHarness& h, ProtocolPort& port, const std::string& peer,
                                const std::chrono::milliseconds within, pp::amp::PortHandlers handlers = {},
                                const bool b_silent = false) {
  auto result = std::make_shared<std::optional<PortOpenRoe>>();
  port.Open(peer, within, std::move(handlers), [result](PortOpenRoe r) { *result = std::move(r); });
  RunUntil(h, [&] { return result->has_value(); }, within.count() + 1000, b_silent);
  return *result;
}

TEST(ProtocolPortTest, AnOpenedChannelCarriesFramesBothWays) {
  auto h = Harness();
  auto held = std::make_shared<std::vector<std::shared_ptr<pp::amp::ChannelSession>>>();
  auto served = ServeEcho(*h, held);
  ASSERT_TRUE(h->runtime_a->RegisterEndpoint("b", h->ma_b));

  auto echoed = std::make_shared<std::vector<uint8_t>>();
  auto port = h->runtime_a->Port(kEcho, ControlJsonChannelPolicy());
  const auto opened = Open(*h, *port, "b", 10s,
                           {[echoed](pp::Roe<std::vector<uint8_t>> body) {
                              if (body) {
                                *echoed = std::move(body.value());
                              }
                              return true;
                            },
                            {}});
  ASSERT_TRUE(opened.has_value());
  ASSERT_TRUE(opened->isOk()) << opened->error().message;
  EXPECT_EQ(opened->value().peer_id, h->peer_id_b);
  EXPECT_EQ(opened->value().link, h->runtime_a->ConnectedLinkFor("b"));
  ASSERT_TRUE(opened->value().session->Send({'h', 'i'}).isOk());
  RunUntil(*h, [&] { return !echoed->empty(); });
  EXPECT_EQ(*echoed, (std::vector<uint8_t>{'h', 'i'}));
  ASSERT_EQ(held->size(), 1u) << "B's port got the channel, bound";
}

TEST(ProtocolPortTest, AnOpenByPeerIdUsesTheConnectedLink) {
  auto h = Harness();
  auto held = std::make_shared<std::vector<std::shared_ptr<pp::amp::ChannelSession>>>();
  auto served = ServeEcho(*h, held);
  ASSERT_TRUE(h->runtime_a->RegisterEndpoint("b", h->ma_b));
  auto port = h->runtime_a->Port(kEcho, ControlJsonChannelPolicy());
  ASSERT_TRUE(Open(*h, *port, "b", 10s).value().isOk());
  const auto by_peer = Open(*h, *port, h->peer_id_b, 10s);
  ASSERT_TRUE(by_peer.has_value() && by_peer->isOk());
  EXPECT_EQ(by_peer->value().link, h->runtime_a->ConnectedLinkFor("b")) << "no second dial";
  EXPECT_EQ(h->runtime_a->CountLinks(), 1u);
}

TEST(ProtocolPortTest, AnOpenOnALinkHandle) {
  auto h = Harness();
  auto held = std::make_shared<std::vector<std::shared_ptr<pp::amp::ChannelSession>>>();
  auto served = ServeEcho(*h, held);
  ASSERT_TRUE(h->runtime_a->RegisterEndpoint("b", h->ma_b));
  auto port = h->runtime_a->Port(kEcho, ControlJsonChannelPolicy());
  ASSERT_TRUE(Open(*h, *port, "b", 10s).value().isOk());
  const auto link = h->runtime_a->ConnectedLinkFor("b");
  ASSERT_TRUE(link.has_value());
  auto result = std::make_shared<std::optional<PortOpenRoe>>();
  port->Open(*link, 10s, {}, [result](PortOpenRoe r) { *result = std::move(r); });
  RunUntil(*h, [&] { return result->has_value(); });
  ASSERT_TRUE(result->has_value() && (*result)->isOk());
  EXPECT_EQ((*result)->value().link, *link);
}

TEST(ProtocolPortTest, AKeyWithNoAddressSaysNoAddress) {
  auto h = Harness();
  auto port = h->runtime_a->Port(kEcho, ControlJsonChannelPolicy());
  const auto result = Open(*h, *port, "nobody", 5s);
  ASSERT_TRUE(result.has_value());
  ASSERT_FALSE(result->isOk());
  EXPECT_EQ(result->error().GetCode(), PortOpenErr::NoAddress);
  EXPECT_NE(result->error().message.find("EndpointNotRegistered"), std::string::npos) << result->error().message;
}

TEST(ProtocolPortTest, APeerThatDoesNotServeItSaysRefusedNoHandler) {
  auto h = Harness();
  h->runtime_b->SetRefuseUnhandledOpens(true);
  ASSERT_TRUE(h->runtime_a->RegisterEndpoint("b", h->ma_b));
  auto port = h->runtime_a->Port(kEcho, ControlJsonChannelPolicy());
  const auto result = Open(*h, *port, "b", 10s);
  ASSERT_TRUE(result.has_value());
  ASSERT_FALSE(result->isOk());
  EXPECT_EQ(result->error().GetCode(), PortOpenErr::RefusedNoHandler);
}

TEST(ProtocolPortTest, AnAddressNobodyAnswersSaysUnreachable) {
  auto h = Harness();
  pp::adp::IpEndpoint silent = h->addr_b;
  silent.port = static_cast<uint16_t>(silent.port + 1000);
  const auto ma = pp::amp::FormatAdpMultiaddr(silent, h->peer_id_b);
  ASSERT_TRUE(ma);
  ASSERT_TRUE(h->runtime_a->RegisterEndpoint("ghost", *ma));
  auto port = h->runtime_a->Port(kEcho, ControlJsonChannelPolicy());
  const auto result = Open(*h, *port, "ghost", 30s);
  ASSERT_TRUE(result.has_value());
  ASSERT_FALSE(result->isOk());
  EXPECT_EQ(result->error().GetCode(), PortOpenErr::Unreachable) << result->error().message;
}

// The deadline answers, and the channel it gave up on is undone at the peer's end too.
TEST(ProtocolPortTest, APeerThatNeverAnswersSaysTimeoutAtTheDeadline) {
  auto h = Harness();
  auto held = std::make_shared<std::vector<std::shared_ptr<pp::amp::ChannelSession>>>();
  auto served = ServeEcho(*h, held);
  ASSERT_TRUE(h->runtime_a->RegisterEndpoint("b", h->ma_b));
  auto port = h->runtime_a->Port(kEcho, ControlJsonChannelPolicy());
  ASSERT_TRUE(Open(*h, *port, "b", 10s).value().isOk()); // connected

  const int64_t asked_at = h->clock->NowMs();
  const auto result = Open(*h, *port, "b", 500ms, {}, /*b_silent=*/true);
  ASSERT_TRUE(result.has_value());
  ASSERT_FALSE(result->isOk());
  EXPECT_EQ(result->error().GetCode(), PortOpenErr::Timeout);
  EXPECT_GE(h->clock->NowMs() - asked_at, 500);
  EXPECT_LT(h->clock->NowMs() - asked_at, 1000) << "at the deadline, not later";
}

TEST(ProtocolPortTest, OnePortServesAProtocolAtATime) {
  auto h = Harness();
  auto first = h->runtime_b->Port(kEcho, ControlJsonChannelPolicy());
  auto second = h->runtime_b->Port(kEcho, ControlJsonChannelPolicy());
  EXPECT_TRUE(first->Serve([](PortChannel) {}));
  EXPECT_FALSE(second->Serve([](PortChannel) {}));
  first.reset(); // stops serving
  EXPECT_TRUE(second->Serve([](PortChannel) {}));
}

TEST(ProtocolPortTest, APortThatStoppedServingIsRefused) {
  auto h = Harness();
  auto held = std::make_shared<std::vector<std::shared_ptr<pp::amp::ChannelSession>>>();
  auto served = ServeEcho(*h, held);
  ASSERT_TRUE(h->runtime_a->RegisterEndpoint("b", h->ma_b));
  auto port = h->runtime_a->Port(kEcho, ControlJsonChannelPolicy());
  ASSERT_TRUE(Open(*h, *port, "b", 10s).value().isOk());
  served->StopServing();
  EXPECT_FALSE(served->IsServing());
  const auto result = Open(*h, *port, "b", 10s);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->error().GetCode(), PortOpenErr::RefusedNoHandler);
}

// The holder hears of the end once the channel opened (a failed open is told through its answer alone).
TEST(ProtocolPortTest, TheHolderHearsTheEndOfAnOpenedChannel) {
  auto h = Harness();
  auto held = std::make_shared<std::vector<std::shared_ptr<pp::amp::ChannelSession>>>();
  auto served = ServeEcho(*h, held);
  ASSERT_TRUE(h->runtime_a->RegisterEndpoint("b", h->ma_b));
  auto port = h->runtime_a->Port(kEcho, ControlJsonChannelPolicy());
  auto ended = std::make_shared<bool>(false);
  const auto opened = Open(
      *h, *port, "b", 10s,
      {[](pp::Roe<std::vector<uint8_t>>) { return true; }, [ended](const pp::amp::ChannelEnd&) { *ended = true; }});
  ASSERT_TRUE(opened.has_value() && opened->isOk());
  ASSERT_EQ(held->size(), 1u);
  (*held)[0]->Close();
  RunUntil(*h, [&] { return *ended; });
  EXPECT_TRUE(*ended);

  auto never = std::make_shared<bool>(false);
  h->runtime_b->SetRefuseUnhandledOpens(true);
  auto unserved = h->runtime_a->Port("/test/port/unserved/1", ControlJsonChannelPolicy());
  const auto refused = Open(
      *h, *unserved, "b", 10s,
      {[](pp::Roe<std::vector<uint8_t>>) { return true; }, [never](const pp::amp::ChannelEnd&) { *never = true; }});
  ASSERT_TRUE(refused.has_value() && !refused->isOk());
  RunUntil(*h, [] { return false; }, 200);
  EXPECT_FALSE(*never);
}

TEST(ProtocolPortTest, OpenChannelsAreCountedByProtocol) {
  auto h = Harness();
  auto held = std::make_shared<std::vector<std::shared_ptr<pp::amp::ChannelSession>>>();
  auto served = ServeEcho(*h, held);
  ASSERT_TRUE(h->runtime_a->RegisterEndpoint("b", h->ma_b));
  auto port = h->runtime_a->Port(kEcho, ControlJsonChannelPolicy());
  const auto first = Open(*h, *port, "b", 10s);
  const auto second = Open(*h, *port, "b", 10s);
  ASSERT_TRUE(first.has_value() && first->isOk() && second.has_value() && second->isOk());
  const auto counts = h->runtime_a->CountOpenChannelsByProtocol();
  ASSERT_TRUE(counts.contains(kEcho));
  EXPECT_EQ(counts.at(kEcho), 2u);
}

// A direct link to "b" and, over a carrier channel on it, a nested (relayed) link to the same peer under its own key
// "nested:b". Returns the direct link and the relayed one.
std::optional<std::pair<LinkHandle, LinkHandle>> DirectAndRelayed(AmpMeshHarness& harness) {
  AmpMeshHarness* h = &harness;
  h->runtime_b->EnableNestedCarrierAccept(true);
  if (!h->runtime_a->RegisterEndpoint("b", h->ma_b)) {
    ADD_FAILURE() << "RegisterEndpoint";
    return std::nullopt;
  }
  auto direct_up = std::make_shared<std::optional<bool>>();
  h->runtime_a->EnsureAssociation("b", [direct_up](pp::amp::LinkRoe r) { *direct_up = r.isOk(); });
  RunUntil(*h, [&] { return direct_up->has_value(); });
  EXPECT_EQ(*direct_up, std::optional<bool>(true));
  const auto direct = h->runtime_a->ConnectedLinkFor("b");
  if (!direct) {
    return std::nullopt;
  }

  // A carrier channel on the direct link, and a nested link over it under its own key: the "relayed" link.
  auto carrier_id = std::make_shared<std::optional<uint32_t>>();
  h->runtime_a->OpenChannel(*direct, pp::amp::kAmpCircuitCarrierProtocolId, pp::amp::CircuitCarrierChannelPolicy(),
                            [carrier_id](pp::amp::ChannelRoe r) {
                              if (r) {
                                *carrier_id = r.value();
                              }
                            });
  RunUntil(*h, [&] {
    return carrier_id->has_value() &&
           h->runtime_a->GetChannelState(*direct, **carrier_id) == std::optional(pp::amp::ChannelState::Open);
  });
  if (!carrier_id->has_value()) {
    return std::nullopt;
  }
  auto carrier = h->runtime_a->BindChannel(*direct, **carrier_id, pp::amp::CircuitCarrierChannelPolicy(),
                                           [](pp::Roe<std::vector<uint8_t>>) { return true; });
  if (!carrier) {
    return std::nullopt;
  }
  auto nested_up = std::make_shared<std::optional<bool>>();
  h->runtime_a->EstablishNestedOverCarrier("nested:b", carrier, true,
                                           [nested_up](pp::amp::LinkRoe r) { *nested_up = r.isOk(); });
  carrier.reset();
  RunUntil(*h, [&] { return nested_up->has_value(); });
  EXPECT_EQ(*nested_up, std::optional<bool>(true));
  const auto relayed = h->runtime_a->SnapshotByDialKey("nested:b");
  if (relayed.transport != pp::amp::TransportClass::Carrier || relayed.handle == *direct) {
    ADD_FAILURE() << "the key's own link is the nested one";
    return std::nullopt;
  }
  return std::make_pair(*direct, relayed.handle);
}

// Relayed first, then direct (pp-cpp-mesh's lab, L4): with a nested (carrier) link to the peer under the key and a
// direct link to the same peer up beside it, a port's open by that key takes the direct link.
TEST(ProtocolPortTest, AnOpenByAKeyWhoseLinkIsRelayedTakesADirectLinkToTheSamePeer) {
  auto h = Harness();
  auto held = std::make_shared<std::vector<std::shared_ptr<pp::amp::ChannelSession>>>();
  auto served = ServeEcho(*h, held);
  const auto links = DirectAndRelayed(*h);
  ASSERT_TRUE(links.has_value());
  const auto [direct, relayed] = *links;
  EXPECT_EQ(h->runtime_a->ConnectedLinkFor("nested:b"), std::optional(direct)) << "Amp's one rule for a key (v8)";

  auto port = h->runtime_a->Port(kEcho, ControlJsonChannelPolicy());
  const auto opened = Open(*h, *port, "nested:b", 10s);
  ASSERT_TRUE(opened.has_value() && opened->isOk()) << (opened ? opened->error().message : "no answer");
  EXPECT_EQ(opened->value().link, direct) << "a new channel goes direct";
}

// v8: OpenChannel by key takes the port's rule — #235's key-own-link-first goes. Opened, bound and awaited by the key,
// the channel is on the direct link; the relayed link stays (a channel on it stays where it is).
TEST(ProtocolPortTest, OpenChannelByAKeyWhoseLinkIsRelayedTakesTheDirectLinkToo) {
  auto h = Harness();
  auto held = std::make_shared<std::vector<std::shared_ptr<pp::amp::ChannelSession>>>();
  auto served = ServeEcho(*h, held);
  const auto links = DirectAndRelayed(*h);
  ASSERT_TRUE(links.has_value());
  const auto [direct, relayed] = *links;

  // A channel opened on the relayed link itself stays there.
  auto on_relayed = std::make_shared<std::optional<uint32_t>>();
  h->runtime_a->OpenChannel(relayed, kEcho, ControlJsonChannelPolicy(), [on_relayed](pp::amp::ChannelRoe r) {
    if (r) {
      *on_relayed = r.value();
    }
  });
  RunUntil(*h, [&] {
    return on_relayed->has_value() &&
           h->runtime_a->GetChannelState(relayed, **on_relayed) == std::optional(pp::amp::ChannelState::Open);
  });
  ASSERT_TRUE(on_relayed->has_value());

  auto channel = std::make_shared<std::optional<uint32_t>>();
  h->runtime_a->OpenChannel("nested:b", kEcho, ControlJsonChannelPolicy(), [channel](pp::amp::ChannelRoe r) {
    if (r) {
      *channel = r.value();
    }
  });
  RunUntil(*h, [&] { return channel->has_value(); });
  ASSERT_TRUE(channel->has_value());
  auto awaited = std::make_shared<std::optional<pp::amp::ChannelOpenRoe>>();
  h->runtime_a->AwaitChannelOpen("nested:b", **channel, 10s,
                                 [awaited](pp::amp::ChannelOpenRoe r) { *awaited = std::move(r); });
  RunUntil(*h, [&] { return awaited->has_value(); });
  ASSERT_TRUE(awaited->has_value() && (*awaited)->isOk());
  EXPECT_EQ(h->runtime_a->GetChannelState(direct, **channel), std::optional(pp::amp::ChannelState::Open))
      << "opened on the direct link";
  auto bound = h->runtime_a->BindChannel("nested:b", **channel, ControlJsonChannelPolicy(),
                                         [](pp::Roe<std::vector<uint8_t>>) { return true; });
  ASSERT_NE(bound, nullptr);
  EXPECT_TRUE(bound->Send(std::vector<uint8_t>{'h', 'i'}).isOk()) << "bound where it was opened";
  EXPECT_EQ(h->runtime_a->GetChannelState(relayed, **on_relayed), std::optional(pp::amp::ChannelState::Open))
      << "the relayed link's channel stays";
  EXPECT_EQ(h->runtime_a->LinksOfPeer(h->peer_id_b).size(), 2u) << "both links stay up";
}

TEST(ProtocolPortTest, EveryDialReasonHasAPortCode) {
  const struct {
    LinkErr link;
    PortOpenErr port;
  } cases[] = {
      {LinkErr::EndpointNotRegistered, PortOpenErr::NoAddress},
      {LinkErr::DialInBackoff, PortOpenErr::Busy},
      {LinkErr::TooManyConcurrentDials, PortOpenErr::Busy},
      {LinkErr::MaxLinksReached, PortOpenErr::Busy},
      {LinkErr::ChannelOpenFailed, PortOpenErr::Busy},
      {LinkErr::AssociationNotReady, PortOpenErr::LinkGone},
      {LinkErr::LinkNotFound, PortOpenErr::LinkGone},
      {LinkErr::NestedCarrierIncomplete, PortOpenErr::Unreachable},
      {LinkErr::DialTimeout, PortOpenErr::Unreachable},
      {LinkErr::TransportFailed, PortOpenErr::Unreachable},
      {LinkErr::DualDialLost, PortOpenErr::Unreachable},
      {LinkErr::Generic, PortOpenErr::Unreachable},
      {LinkErr::HandshakeFailed, PortOpenErr::HandshakeFailed},
      {LinkErr::VersionMismatch, PortOpenErr::VersionMismatch},
  };
  for (const auto& c : cases) {
    EXPECT_EQ(pp::amp::PortOpenErrOf(c.link), c.port) << static_cast<int>(c.link);
  }
  EXPECT_EQ(pp::amp::PortOpenErrOf(pp::amp::ChannelOpenErr::RefusedNoHandler), PortOpenErr::RefusedNoHandler);
  EXPECT_EQ(pp::amp::PortOpenErrOf(pp::amp::ChannelOpenErr::Timeout), PortOpenErr::Timeout);
}

} // namespace
} // namespace pbr::test

namespace pbr::test {
namespace {

// A port with a policy per class (v7.7; pp-dude CR031 step 8): a call's control and media on one protocol id. B binds
// each inbound channel with its own class's policy — before, every one took the port's single policy, so the media
// went reliable (or the control lost its class).
TEST(ProtocolPortTest, APortWithAPolicyPerClassBindsEachChannelWithItsOwn) {
  auto h = Harness();
  h->runtime_b->SetRefuseUnhandledOpens(true);
  const pp::amp::PortPolicies call{ControlJsonChannelPolicy(), pp::amp::CallMediaChannelPolicy()};
  auto served = h->runtime_b->Port(kEcho, call);
  ASSERT_NE(served, nullptr);
  auto got = std::make_shared<std::vector<PortChannel>>();
  ASSERT_TRUE(served->Serve([got](PortChannel ch) {
    ch.session->SetFrameHandler([](pp::Roe<std::vector<uint8_t>>) { return true; });
    got->push_back(std::move(ch));
  }));

  ASSERT_TRUE(h->runtime_a->RegisterEndpoint("b", h->ma_b));
  auto port = h->runtime_a->Port(kEcho, call);
  ASSERT_NE(port, nullptr);
  const auto control = Open(*h, *port, "b", 10s);
  ASSERT_TRUE(control.has_value() && control->isOk()) << (control ? control->error().message : "no answer");
  EXPECT_EQ(control->value().cls, pp::amp::ChannelClass::Control) << "an open without a class takes the first";

  auto media = std::make_shared<std::optional<PortOpenRoe>>();
  port->Open(control->value().link, pp::amp::ChannelClass::Realtime, 10s, {},
             [media](PortOpenRoe r) { *media = std::move(r); });
  RunUntil(*h, [&] { return media->has_value() && got->size() == 2; });
  ASSERT_TRUE(media->has_value() && (*media)->isOk()) << (*media ? (*media)->error().message : "no answer");
  EXPECT_EQ((*media)->value().cls, pp::amp::ChannelClass::Realtime);
  EXPECT_EQ((*media)->value().link, control->value().link) << "on the link it named";

  ASSERT_EQ(got->size(), 2u);
  for (const PortChannel& ch : *got) {
    ASSERT_NE(pp::amp::ChannelSessionAccess::Mux(*ch.session), nullptr);
    EXPECT_EQ(pp::amp::ChannelSessionAccess::Mux(*ch.session)->Class(ch.session->ChannelId()), ch.cls)
        << "B bound the channel with its own class's policy";
  }
  EXPECT_EQ((*got)[0].cls, pp::amp::ChannelClass::Control);
  EXPECT_EQ((*got)[1].cls, pp::amp::ChannelClass::Realtime);
}

// A class the serving port has no policy for is refused, never handed over; an open naming a class the opening port
// has none for answers at once.
TEST(ProtocolPortTest, AClassWithNoPolicyIsRefused) {
  auto h = Harness();
  h->runtime_b->SetRefuseUnhandledOpens(true);
  auto served =
      h->runtime_b->Port(kEcho, pp::amp::PortPolicies{ControlJsonChannelPolicy(), pp::amp::BulkChannelPolicy()});
  ASSERT_NE(served, nullptr);
  auto handed = std::make_shared<int>(0);
  ASSERT_TRUE(served->Serve([handed](PortChannel ch) {
    ++*handed;
    ch.session->SetFrameHandler([](pp::Roe<std::vector<uint8_t>>) { return true; });
  }));
  ASSERT_TRUE(h->runtime_a->RegisterEndpoint("b", h->ma_b));
  auto media_only = h->runtime_a->Port(kEcho, pp::amp::CallMediaChannelPolicy());
  const auto opened = Open(*h, *media_only, "b", 5s);
  ASSERT_TRUE(opened.has_value());
  EXPECT_FALSE(opened->isOk()) << "B has no policy for a realtime channel";
  EXPECT_EQ(*handed, 0);

  auto call = h->runtime_a->Port(kEcho, pp::amp::PortPolicies{ControlJsonChannelPolicy()});
  auto answer = std::make_shared<std::optional<PortOpenRoe>>();
  call->Open("b", pp::amp::ChannelClass::Realtime, 5s, {}, [answer](PortOpenRoe r) { *answer = std::move(r); });
  ASSERT_TRUE(answer->has_value()) << "answered at once";
  ASSERT_FALSE((*answer)->isOk());
  EXPECT_EQ((*answer)->error().GetCode(), PortOpenErr::Refused);
}

TEST(ProtocolPortTest, APortNamesEachClassOnce) {
  auto h = Harness();
  EXPECT_EQ(h->runtime_a->Port(kEcho, pp::amp::PortPolicies{}), nullptr);
  EXPECT_EQ(h->runtime_a->Port(kEcho, pp::amp::PortPolicies{ControlJsonChannelPolicy(), ControlJsonChannelPolicy()}),
            nullptr);
  auto port =
      h->runtime_a->Port(kEcho, pp::amp::PortPolicies{pp::amp::BulkChannelPolicy(), ControlJsonChannelPolicy()});
  ASSERT_NE(port, nullptr);
  EXPECT_EQ(port->Policy().cls, pp::amp::ChannelClass::Bulk) << "the first is the default";
  EXPECT_NE(port->PolicyFor(pp::amp::ChannelClass::Control), nullptr);
  EXPECT_EQ(port->PolicyFor(pp::amp::ChannelClass::Realtime), nullptr);
}

} // namespace
} // namespace pbr::test
