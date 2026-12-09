#include "amp/L3/ChannelPolicy.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpAdpCarrier.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/ProtocolPort.h"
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
  const auto opened =
      Open(*h, *port, "b", 10s,
           {[](pp::Roe<std::vector<uint8_t>>) { return true; }, [ended](const char*) { *ended = true; }});
  ASSERT_TRUE(opened.has_value() && opened->isOk());
  ASSERT_EQ(held->size(), 1u);
  (*held)[0]->Close();
  RunUntil(*h, [&] { return *ended; });
  EXPECT_TRUE(*ended);

  auto never = std::make_shared<bool>(false);
  h->runtime_b->SetRefuseUnhandledOpens(true);
  auto unserved = h->runtime_a->Port("/test/port/unserved/1", ControlJsonChannelPolicy());
  const auto refused =
      Open(*h, *unserved, "b", 10s,
           {[](pp::Roe<std::vector<uint8_t>>) { return true; }, [never](const char*) { *never = true; }});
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

// Relayed first, then direct (pp-cpp-mesh's lab, L4): with a nested (carrier) link to the peer under the key and a
// direct link to the same peer up beside it, a port's open by that key takes the direct link.
TEST(ProtocolPortTest, AnOpenByAKeyWhoseLinkIsRelayedTakesADirectLinkToTheSamePeer) {
  auto h = Harness();
  auto held = std::make_shared<std::vector<std::shared_ptr<pp::amp::ChannelSession>>>();
  auto served = ServeEcho(*h, held);
  h->runtime_b->EnableNestedCarrierAccept(true);
  ASSERT_TRUE(h->runtime_a->RegisterEndpoint("b", h->ma_b));
  auto direct_up = std::make_shared<std::optional<bool>>();
  h->runtime_a->EnsureAssociation("b", [direct_up](pp::amp::LinkRoe r) { *direct_up = r.isOk(); });
  RunUntil(*h, [&] { return direct_up->has_value(); });
  ASSERT_EQ(*direct_up, std::optional<bool>(true));
  const auto direct = h->runtime_a->ConnectedLinkFor("b");
  ASSERT_TRUE(direct.has_value());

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
  ASSERT_TRUE(carrier_id->has_value());
  auto carrier = h->runtime_a->BindChannel(*direct, **carrier_id, pp::amp::CircuitCarrierChannelPolicy(),
                                           [](pp::Roe<std::vector<uint8_t>>) { return true; });
  ASSERT_NE(carrier, nullptr);
  auto nested_up = std::make_shared<std::optional<bool>>();
  h->runtime_a->EstablishNestedOverCarrier("nested:b", carrier, true,
                                           [nested_up](pp::amp::LinkRoe r) { *nested_up = r.isOk(); });
  carrier.reset();
  RunUntil(*h, [&] { return nested_up->has_value(); });
  ASSERT_EQ(*nested_up, std::optional<bool>(true));
  const auto relayed = h->runtime_a->ConnectedLinkFor("nested:b");
  ASSERT_TRUE(relayed.has_value());
  ASSERT_NE(*relayed, *direct) << "the key's own link is the nested one (OpenChannel's rule)";

  auto port = h->runtime_a->Port(kEcho, ControlJsonChannelPolicy());
  const auto opened = Open(*h, *port, "nested:b", 10s);
  ASSERT_TRUE(opened.has_value() && opened->isOk()) << (opened ? opened->error().message : "no answer");
  EXPECT_EQ(opened->value().link, *direct) << "a new channel goes direct";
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
