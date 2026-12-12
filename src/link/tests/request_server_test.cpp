#include "amp/L3/ChannelPolicy.h"
#include "amp/link/AmpGuest.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/RequestServer.h"
#include "support/amp_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// The request/reply server (docs/HOST_API.md § A request/reply server): one request per channel, answered once or held
// as a stream; admission, caps and refusals at the open; a deadline for the request; send then close.

namespace amp_test {
namespace {

using pp::amp::ChannelEnd;
using pp::amp::ChannelEndReason;
using pp::amp::ControlJsonChannelPolicy;
using pp::amp::PortChannel;
using pp::amp::RequestRefusal;
using pp::amp::RequestServer;
using pp::amp::RequestServerOptions;
using pp::amp::ServedProtocol;
using pp::amp::ServedReply;
using pp::amp::ServedRequest;

const std::string kProtocol = "/test/request-server/1.0.0";

std::vector<uint8_t> Bytes(const std::string& s) {
  return {s.begin(), s.end()};
}

std::string Text(const std::vector<uint8_t>& b) {
  return {b.begin(), b.end()};
}

std::unique_ptr<AmpTestHarness> Harness() {
  EXPECT_GE(sodium_init(), 0);
  auto created = AmpTestHarness::Create();
  EXPECT_TRUE(created.isOk());
  auto h = std::move(created.value());
  EXPECT_TRUE(static_cast<bool>(h->runtime_a->RegisterEndpoint("b", h->ma_b)));
  return h;
}

void Turns(AmpTestHarness& h, const int n = 10, const int64_t ms = 20) {
  for (int i = 0; i < n; ++i) {
    (void)h.runtime_a->Drive();
    (void)h.runtime_b->Drive();
    h.clock->Advance(ms);
  }
}

ServedProtocol Protocol() {
  ServedProtocol protocol;
  protocol.protocol_id = kProtocol;
  protocol.policy = ControlJsonChannelPolicy(std::chrono::milliseconds{0});
  return protocol;
}

/** A's channel to B's protocol: what it received and how it ended. */
struct Client {
  std::shared_ptr<std::vector<std::string>> frames = std::make_shared<std::vector<std::string>>();
  std::shared_ptr<std::optional<ChannelEnd>> end = std::make_shared<std::optional<ChannelEnd>>();
  std::shared_ptr<pp::amp::ChannelSession> session;

  /** True when the open succeeded; a refused open may fail and still have received the refusal's bytes. */
  bool Open(AmpTestHarness& h) {
    auto policy = ControlJsonChannelPolicy(std::chrono::milliseconds{0});
    policy.read_once = false; // a stream's many frames, then the server's close
    auto port = h.runtime_a->Guest().Port(kProtocol, policy);
    pp::amp::PortHandlers handlers;
    handlers.on_frame = [frames = frames](pp::Roe<std::vector<uint8_t>> frame) {
      if (frame) {
        frames->push_back(Text(*frame));
      }
      return true;
    };
    handlers.on_closed = [end = end](const ChannelEnd& e) { *end = e; };
    std::optional<pp::amp::PortOpenRoe> opened;
    port->Open("b", std::chrono::seconds(5), std::move(handlers),
               [&opened](pp::amp::PortOpenRoe r) { opened = std::move(r); });
    for (int i = 0; i < 200 && !opened; ++i) {
      Turns(h, 1, 5);
    }
    if (!opened || !*opened) {
      return false;
    }
    session = (*opened)->session;
    return true;
  }
  void Send(AmpTestHarness& h, const std::string& body) {
    h.runtime_a->PostToIo([s = session, b = Bytes(body)]() mutable { (void)s->Send(std::move(b)); });
    Turns(h, 5, 5);
  }
  bool Ended() const { return end->has_value(); }
};

// A request, answered once: the reply then the close; a second frame before the reply is ignored.
TEST(RequestServerTest, ARequestIsAnsweredOnceThenClosed) {
  auto h = Harness();
  RequestServer server(h->runtime_b->Guest());
  auto calls = std::make_shared<int>(0);
  auto held = std::make_shared<std::shared_ptr<ServedReply>>();
  ASSERT_TRUE(server.Serve(Protocol(), [calls, held, peer = h->runtime_a->LocalPeerId()](
                                           ServedRequest request, std::shared_ptr<ServedReply> reply) {
    ++*calls;
    EXPECT_EQ(request.peer_id, peer) << "the authenticated PeerId";
    EXPECT_EQ(Text(request.body), "ping");
    *held = std::move(reply); // answered later
  }));
  Client client;
  ASSERT_TRUE(client.Open(*h));
  client.Send(*h, "ping");
  client.Send(*h, "again"); // one request per channel
  ASSERT_TRUE(*held);
  EXPECT_EQ(*calls, 1);
  EXPECT_FALSE(client.Ended()) << "later frames are ignored, the channel stays";
  EXPECT_TRUE((*held)->Reply(Bytes("pong")));
  EXPECT_FALSE((*held)->Reply(Bytes("twice"))) << "counted once";
  EXPECT_FALSE((*held)->Hold()) << "no hold after a reply";
  Turns(*h, 10, 5);
  EXPECT_EQ(*client.frames, std::vector<std::string>{"pong"});
  ASSERT_TRUE(client.Ended());
  EXPECT_EQ((*client.end)->reason, ChannelEndReason::PeerClosed);
  EXPECT_FALSE((*held)->IsOpen());
  EXPECT_FALSE((*held)->Reply(Bytes("late"))) << "a no-op after close";
}

// No request within the deadline: closed without a word.
TEST(RequestServerTest, NoRequestInTimeIsClosedWithoutAWord) {
  auto h = Harness();
  RequestServer server(h->runtime_b->Guest());
  ServedProtocol protocol = Protocol();
  protocol.request_deadline = std::chrono::milliseconds{1000};
  ASSERT_TRUE(server.Serve(protocol, [](ServedRequest, std::shared_ptr<ServedReply>) { FAIL(); }));
  Client client;
  ASSERT_TRUE(client.Open(*h));
  Turns(*h, 10, 50); // 500 ms: still open
  EXPECT_FALSE(client.Ended());
  Turns(*h, 20, 50);
  ASSERT_TRUE(client.Ended());
  EXPECT_EQ((*client.end)->reason, ChannelEndReason::PeerClosed);
  EXPECT_TRUE(client.frames->empty());
  EXPECT_EQ(server.ReceivingChannels(), 0u);
}

// The host refuses at the open: its bytes for the reason, then the close — or a reset when it gives none.
TEST(RequestServerTest, AnOpenIsRefusedWithTheHostsBytesOrReset) {
  for (const bool with_bytes : {true, false}) {
    auto h = Harness();
    RequestServerOptions options;
    options.admit = [](const std::string&, const std::string& protocol) { return protocol != kProtocol; };
    if (with_bytes) {
      options.refusal = [](const RequestRefusal reason, const std::string&) {
        return std::optional<std::vector<uint8_t>>(Bytes(reason == RequestRefusal::NotAllowed ? "not-allowed" : "?"));
      };
    }
    RequestServer server(h->runtime_b->Guest(), options);
    ASSERT_TRUE(server.Serve(Protocol(), [](ServedRequest, std::shared_ptr<ServedReply>) { FAIL(); }));
    Client client;
    const bool opened = client.Open(*h); // refused: the open may fail, its bytes come first
    Turns(*h, 10, 5);
    EXPECT_TRUE(!opened || client.Ended()) << with_bytes;
    if (with_bytes) {
      EXPECT_EQ(*client.frames, std::vector<std::string>{"not-allowed"});
    } else {
      EXPECT_TRUE(client.frames->empty()) << "reset: nothing";
    }
  }
}

// Caps on receiving channels: per peer, all peers but trusted ones; counted until the request or the reply.
TEST(RequestServerTest, ReceivingChannelsAreCappedPerPeerAndInTotal) {
  struct Case {
    size_t per_peer;
    size_t total;
    bool trusted;
    ServedProtocol::CountUntil until;
    bool send_first;
    std::optional<std::string> second_refused; // the refusal the second open gets, none: admitted
  };
  const std::vector<Case> cases = {
      {1, 0, false, ServedProtocol::CountUntil::Replied, true, "PeerBusy"},
      {0, 1, false, ServedProtocol::CountUntil::Replied, true, "NodeBusy"},
      {0, 1, true, ServedProtocol::CountUntil::Replied, true, std::nullopt},         // trusted: outside the total
      {1, 0, false, ServedProtocol::CountUntil::RequestArrived, true, std::nullopt}, // counted until its request
      {1, 0, false, ServedProtocol::CountUntil::RequestArrived, false, "PeerBusy"},  // no request yet: still counted
  };
  for (const Case& c : cases) {
    auto h = Harness();
    RequestServerOptions options;
    options.trusted = [trusted = c.trusted](const std::string&, const std::string&) { return trusted; };
    options.refusal = [](const RequestRefusal reason, const std::string&) {
      return std::optional<std::vector<uint8_t>>(Bytes(reason == RequestRefusal::PeerBusy   ? "PeerBusy"
                                                       : reason == RequestRefusal::NodeBusy ? "NodeBusy"
                                                                                            : "?"));
    };
    RequestServer server(h->runtime_b->Guest(), options);
    ServedProtocol protocol = Protocol();
    protocol.max_per_peer = c.per_peer;
    protocol.max_total = c.total;
    protocol.count_until = c.until;
    auto pending = std::make_shared<std::vector<std::shared_ptr<ServedReply>>>();
    ASSERT_TRUE(server.Serve(protocol, [pending](ServedRequest, std::shared_ptr<ServedReply> reply) {
      pending->push_back(std::move(reply)); // unanswered: the first stays receiving (Replied)
    }));
    Client first;
    ASSERT_TRUE(first.Open(*h));
    if (c.send_first) {
      first.Send(*h, "one");
    }
    Client second;
    const bool opened = second.Open(*h);
    Turns(*h, 10, 5);
    if (c.second_refused) {
      EXPECT_TRUE(!opened || second.Ended());
      EXPECT_EQ(*second.frames, std::vector<std::string>{*c.second_refused});
    } else {
      EXPECT_TRUE(opened);
      EXPECT_FALSE(second.Ended());
    }
    EXPECT_FALSE(first.Ended());
  }
}

// A held stream: frames as they come, the protocol's keepalive meanwhile, a final reply; caps on held streams; told
// when it ends.
TEST(RequestServerTest, AHeldStreamCarriesFramesAndKeepaliveUntilItsFinalReply) {
  auto h = Harness();
  RequestServer server(h->runtime_b->Guest());
  ServedProtocol protocol = Protocol();
  protocol.max_held_per_peer = 1;
  protocol.held_keepalive = {std::chrono::milliseconds{1000}, Bytes("ping")};
  auto replies = std::make_shared<std::vector<std::shared_ptr<ServedReply>>>();
  ASSERT_TRUE(server.Serve(protocol, [replies](ServedRequest, std::shared_ptr<ServedReply> reply) {
    replies->push_back(std::move(reply));
  }));
  Client watch;
  ASSERT_TRUE(watch.Open(*h));
  watch.Send(*h, "watch");
  ASSERT_EQ(replies->size(), 1u);
  auto stream = replies->front();
  ASSERT_TRUE(stream->Hold());
  EXPECT_TRUE(stream->IsHeld());
  EXPECT_EQ(server.HeldStreams(), 1u);
  auto ended = std::make_shared<bool>(false);
  stream->OnClosed([ended]() { *ended = true; });
  EXPECT_TRUE(stream->Send(Bytes("mail-1")));
  Turns(*h, 5, 5);
  Turns(*h, 25, 50); // past the keepalive's interval
  EXPECT_TRUE(stream->Send(Bytes("mail-2")));
  Turns(*h, 5, 5);

  Client second;
  ASSERT_TRUE(second.Open(*h));
  second.Send(*h, "watch");
  ASSERT_EQ(replies->size(), 2u);
  EXPECT_FALSE((*replies)[1]->Hold()) << "past the per-peer held cap: answered in the protocol instead";
  EXPECT_TRUE((*replies)[1]->Reply(Bytes("rate_limited")));

  EXPECT_TRUE(stream->Reply(Bytes("bye"))) << "a final frame, then the close";
  Turns(*h, 10, 5);
  ASSERT_GE(watch.frames->size(), 4u);
  EXPECT_EQ(watch.frames->front(), "mail-1");
  EXPECT_NE(std::find(watch.frames->begin(), watch.frames->end(), "ping"), watch.frames->end()) << "the keepalive";
  EXPECT_EQ(watch.frames->back(), "bye");
  EXPECT_TRUE(watch.Ended());
  EXPECT_TRUE(*ended);
  EXPECT_EQ(server.HeldStreams(), 0u);
  EXPECT_EQ(*second.frames, std::vector<std::string>{"rate_limited"});
}

// The last owner drops a reply unanswered: the channel closes then, nothing sent.
TEST(RequestServerTest, ARequestDroppedUnansweredIsClosed) {
  auto h = Harness();
  RequestServer server(h->runtime_b->Guest());
  ASSERT_TRUE(server.Serve(Protocol(), [](ServedRequest, std::shared_ptr<ServedReply>) {}));
  Client client;
  ASSERT_TRUE(client.Open(*h));
  client.Send(*h, "ping");
  Turns(*h, 10, 5);
  ASSERT_TRUE(client.Ended());
  EXPECT_TRUE(client.frames->empty());
  EXPECT_EQ(server.ReceivingChannels(), 0u);
}

// Stop: no new opens; an open channel still gets its reply.
TEST(RequestServerTest, StopEndsNewOpensOnly) {
  auto h = Harness();
  auto server = std::make_unique<RequestServer>(h->runtime_b->Guest());
  auto held = std::make_shared<std::shared_ptr<ServedReply>>();
  auto calls = std::make_shared<int>(0);
  ASSERT_TRUE(server->Serve(Protocol(), [held, calls](ServedRequest, std::shared_ptr<ServedReply> reply) {
    ++*calls;
    *held = std::move(reply);
  }));
  Client open;
  ASSERT_TRUE(open.Open(*h));
  open.Send(*h, "ping");
  ASSERT_TRUE(*held);
  server->Stop();
  Client late;
  if (late.Open(*h)) { // a node that takes unhandled opens: open, but served by nobody
    late.Send(*h, "ping");
  }
  Turns(*h, 10, 5);
  EXPECT_EQ(*calls, 1) << "no new opens are served";
  EXPECT_TRUE((*held)->Reply(Bytes("pong")));
  Turns(*h, 10, 5);
  EXPECT_EQ(*open.frames, std::vector<std::string>{"pong"});
  server.reset(); // the reply outliving its server is harmless
  EXPECT_FALSE((*held)->Reply(Bytes("again")));
}

// A reply larger than a request may be: the reply's policy is applied just before it.
TEST(RequestServerTest, TheReplyPolicyLetsAReplyBeLargerThanTheRequest) {
  auto h = Harness();
  RequestServer server(h->runtime_b->Guest());
  ServedProtocol protocol = Protocol();
  protocol.policy.max_message_bytes = 1024;
  protocol.reply_policy = pp::amp::MakeBulkChannelPolicy();
  const std::string big(64 * 1024, 'x');
  ASSERT_TRUE(server.Serve(
      protocol, [big](ServedRequest, std::shared_ptr<ServedReply> reply) { EXPECT_TRUE(reply->Reply(Bytes(big))); }));
  Client client;
  auto port = h->runtime_a->Guest().Port(kProtocol, pp::amp::MakeBulkChannelPolicy());
  pp::amp::PortHandlers handlers;
  handlers.on_frame = [frames = client.frames](pp::Roe<std::vector<uint8_t>> frame) {
    if (frame) {
      frames->push_back(Text(*frame));
    }
    return true;
  };
  handlers.on_closed = [end = client.end](const ChannelEnd& e) { *end = e; };
  std::optional<pp::amp::PortOpenRoe> opened;
  port->Open("b", std::chrono::seconds(5), std::move(handlers),
             [&opened](pp::amp::PortOpenRoe r) { opened = std::move(r); });
  for (int i = 0; i < 200 && !opened; ++i) {
    Turns(*h, 1, 5);
  }
  ASSERT_TRUE(opened && *opened);
  client.session = (*opened)->session;
  client.Send(*h, "get");
  Turns(*h, 40, 5);
  ASSERT_EQ(client.frames->size(), 1u);
  EXPECT_EQ(client.frames->front().size(), big.size());
}

// A reply that outlives the node (a call still on a worker at shutdown): its writes, its close and its drop are no-ops
// through the io lane's executor, never a post into the gone runtime (run under ASan).
TEST(RequestServerTest, AReplyOutlivingTheNodeIsHarmless) {
  auto h = Harness();
  auto held = std::make_shared<std::shared_ptr<ServedReply>>();
  auto watch = std::make_shared<std::shared_ptr<ServedReply>>();
  {
    RequestServer server(h->runtime_b->Guest());
    ServedProtocol protocol = Protocol();
    protocol.held_keepalive = {std::chrono::milliseconds{1000}, Bytes("ping")};
    ASSERT_TRUE(server.Serve(protocol, [held, watch](ServedRequest, std::shared_ptr<ServedReply> reply) {
      (*held ? *watch : *held) = std::move(reply);
    }));
    Client one;
    ASSERT_TRUE(one.Open(*h));
    one.Send(*h, "call");
    Client two;
    ASSERT_TRUE(two.Open(*h));
    two.Send(*h, "watch");
    ASSERT_TRUE(*held && *watch);
    ASSERT_TRUE((*watch)->Hold());
  }
  h.reset(); // the node goes first, both replies unanswered
  (*held)->Reply(Bytes("late"));
  (*watch)->Send(Bytes("late"));
  (*watch)->Close();
  held->reset();
  watch->reset();
  SUCCEED();
}

// A reply from another thread is posted to the io lane and counted once.
TEST(RequestServerTest, AReplyFromAnotherThreadIsCountedOnce) {
  auto h = Harness();
  RequestServer server(h->runtime_b->Guest());
  auto held = std::make_shared<std::shared_ptr<ServedReply>>();
  ASSERT_TRUE(server.Serve(Protocol(),
                           [held](ServedRequest, std::shared_ptr<ServedReply> reply) { *held = std::move(reply); }));
  Client client;
  ASSERT_TRUE(client.Open(*h));
  client.Send(*h, "ping");
  ASSERT_TRUE(*held);
  std::atomic<int> sent{0};
  std::vector<std::thread> threads;
  for (int i = 0; i < 4; ++i) {
    threads.emplace_back([&sent, reply = *held]() {
      if (reply->Reply(Bytes("pong"))) {
        ++sent;
      }
    });
  }
  for (auto& t : threads) {
    t.join();
  }
  Turns(*h, 10, 5);
  EXPECT_EQ(sent.load(), 1);
  EXPECT_EQ(*client.frames, std::vector<std::string>{"pong"});
}

} // namespace
} // namespace amp_test
