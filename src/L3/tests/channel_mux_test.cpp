#include "amp/L3/AmpChannelLimits.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "amp/L3/ChannelSessionAccess.h"
#include "amp/L3/ChannelWire.h"
#include "amp/L3/UplinkPacer.h"
#include "amp_test_link.h"

#include <gtest/gtest.h>

#include <array>
#include <optional>
#include <string>
#include <unordered_map>

namespace pp::amp {
namespace {

ChannelPolicy TestRealtimePolicy() {
  ChannelPolicy policy;
  policy.cls = ChannelClass::Realtime;
  policy.max_message_bytes = AmpChannelLimits::kMaxCallMediaFrameBytes;
  return policy;
}

ChannelPolicy TestBulkPolicy() {
  ChannelPolicy policy;
  policy.cls = ChannelClass::Bulk;
  policy.max_message_bytes = AmpChannelLimits::kMaxBulkFrameBytes;
  return policy;
}

TEST(ChannelMuxTest, OpenAndDataRoundTrip) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;

  std::vector<uint8_t> received;
  auto ch = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(ch));
  EXPECT_EQ(link.initiator.mux.State(*ch), ChannelState::Open);

  link.responder.mux.SetDataHandler(*ch,
                                    [&](uint32_t, std::vector<uint8_t> payload) { received = std::move(payload); });

  const std::vector<uint8_t> msg = {'h', 'i'};
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch, msg)));
  EXPECT_EQ(received, msg);
}

TEST(ChannelMuxTest, RealtimeUsesBestEffortQos) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;

  auto ch = link.initiator.mux.OpenOutbound("/test/call-media/1.0.0", TestRealtimePolicy());
  ASSERT_TRUE(static_cast<bool>(ch));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch, {'o'})));
  EXPECT_EQ(link.initiator.mux.LastSendQos(), adp::QosClass::BestEffort);
}

TEST(ChannelMuxTest, ResetDoesNotKillSiblingChannel) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;

  auto ch1 = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
  auto ch2 = link.initiator.mux.OpenOutbound("/test/chat-history/1.0.0", ControlJsonChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(ch1));
  ASSERT_TRUE(static_cast<bool>(ch2));

  std::vector<uint8_t> received;
  link.responder.mux.SetDataHandler(*ch2,
                                    [&](uint32_t, std::vector<uint8_t> payload) { received = std::move(payload); });

  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.ResetChannel(*ch1)));
  EXPECT_EQ(link.initiator.mux.State(*ch1), ChannelState::Closed);
  EXPECT_EQ(link.initiator.mux.State(*ch2), ChannelState::Open);

  const std::vector<uint8_t> msg = {'o', 'k'};
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch2, msg)));
  EXPECT_EQ(received, msg);
}

TEST(ChannelMuxTest, CountsOpenChannelsByProtocol) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;

  auto chat1 = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
  auto chat2 = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
  auto media = link.initiator.mux.OpenOutbound("/test/call-media/1.0.0", TestRealtimePolicy());
  ASSERT_TRUE(static_cast<bool>(chat1));
  ASSERT_TRUE(static_cast<bool>(chat2));
  ASSERT_TRUE(static_cast<bool>(media));

  std::unordered_map<std::string, size_t> counts;
  link.initiator.mux.CountOpenChannels(counts);
  EXPECT_EQ(counts["/test/chat/1.0.0"], 2u);
  EXPECT_EQ(counts["/test/call-media/1.0.0"], 1u);

  // Closing and reset channels are no longer open.
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.CloseChannel(*chat1)));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.ResetChannel(*media)));
  counts.clear();
  link.initiator.mux.CountOpenChannels(counts);
  EXPECT_EQ(counts["/test/chat/1.0.0"], 1u);
  EXPECT_EQ(counts.count("/test/call-media/1.0.0"), 0u);
}

// The capability channel (0) is not "in use" whatever id the peer gave it (another release may name
// it differently); any other open channel is.
TEST(ChannelMuxTest, OnlyTheCapabilityChannelOpenIsNotInUse) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  auto cap = link.initiator.mux.OpenOutbound("/test/older-capability-name/1.0.0", CapabilityChannelPolicy(),
                                             kCapabilityChannelId);
  ASSERT_TRUE(static_cast<bool>(cap));
  EXPECT_FALSE(link.initiator.mux.HasOpenChannelsBesidesCapability());
  EXPECT_FALSE(link.responder.mux.HasOpenChannelsBesidesCapability());
  auto chat = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(chat));
  EXPECT_TRUE(link.initiator.mux.HasOpenChannelsBesidesCapability());
  EXPECT_TRUE(link.responder.mux.HasOpenChannelsBesidesCapability());
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.CloseChannel(*chat)));
  EXPECT_FALSE(link.initiator.mux.HasOpenChannelsBesidesCapability());
}

TEST(ChannelMuxTest, LargePayloadFragments) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;

  auto ch = link.initiator.mux.OpenOutbound("/test/chat-blob/1.0.0", TestBulkPolicy());
  ASSERT_TRUE(static_cast<bool>(ch));

  std::vector<uint8_t> received;
  link.responder.mux.SetDataHandler(*ch,
                                    [&](uint32_t, std::vector<uint8_t> payload) { received = std::move(payload); });

  std::vector<uint8_t> large(2500, 0xAB);
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch, large)));
  EXPECT_EQ(received, large);
}

TEST(ChannelMuxTest, OpenCarriesMaxMessageBytesForBlob) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;

  auto ch = link.initiator.mux.OpenOutbound("/test/chat-blob/1.0.0", BulkChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(ch));

  std::vector<uint8_t> received;
  link.responder.mux.SetDataHandler(*ch,
                                    [&](uint32_t, std::vector<uint8_t> payload) { received = std::move(payload); });

  // A large bulk payload (512 KiB) and beyond the prior responder default (256 KiB).
  std::vector<uint8_t> large(512 * 1024, 0xCD);
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch, large)));
  ASSERT_EQ(received.size(), large.size());
  EXPECT_EQ(received, large);
}

// Regression: an inbound Open declaring Control class but a Bulk-sized max_message_bytes must be
// clamped to the local Control ceiling, not trusted at face value — the offered byte count is a
// hint, not policy (a Bulk channel genuinely gets the larger ceiling; see
// OpenCarriesMaxMessageBytesForBlob above).
TEST(ChannelMuxTest, InboundOpenClampsOfferedBytesToLocalClassCeiling) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;

  ChannelPolicy spoofed;
  spoofed.cls = ChannelClass::Control;
  spoofed.max_message_bytes = AmpChannelLimits::kMaxBulkFrameBytes;
  auto ch = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", spoofed);
  ASSERT_TRUE(static_cast<bool>(ch));

  // Between the Control ceiling and the Bulk ceiling: must be refused on the responder, which
  // only ever saw channel_class=Control on the wire.
  std::vector<uint8_t> mid(AmpChannelLimits::kMaxChatStreamJsonBytes + 4096, 0xEE);
  EXPECT_FALSE(static_cast<bool>(link.responder.mux.SendData(*ch, mid)));

  std::vector<uint8_t> received;
  link.initiator.mux.SetDataHandler(*ch,
                                    [&](uint32_t, std::vector<uint8_t> payload) { received = std::move(payload); });
  std::vector<uint8_t> small(1024, 0xAA);
  ASSERT_TRUE(static_cast<bool>(link.responder.mux.SendData(*ch, small)));
  EXPECT_EQ(received, small);
}

TEST(ChannelMuxTest, ApplyChannelPolicyRaisesReassemblyBudget) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;

  // OPEN with default ControlJson budget (256 KiB).
  auto ch = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(ch));

  ASSERT_TRUE(static_cast<bool>(link.responder.mux.ApplyChannelPolicy(*ch, BulkChannelPolicy())));

  std::vector<uint8_t> received;
  link.responder.mux.SetDataHandler(*ch,
                                    [&](uint32_t, std::vector<uint8_t> payload) { received = std::move(payload); });

  std::vector<uint8_t> large(512 * 1024, 0xEE);
  // Initiator still limited by ControlJson until Apply on initiator too.
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.ApplyChannelPolicy(*ch, BulkChannelPolicy())));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch, large)));
  EXPECT_EQ(received, large);
}

TEST(ChannelMuxTest, CapabilityChannelZero) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;

  CapabilityPayload offer;
  offer.local_peer_id = "QmCap";
  offer.protocols = {"/test/chat/1.0.0"};

  CapabilityPayload decoded;
  link.responder.mux.SetDataHandler(kCapabilityChannelId, [&](uint32_t, std::vector<uint8_t> payload) {
    auto cap = CapabilityCodec::Decode(payload);
    ASSERT_TRUE(static_cast<bool>(cap));
    decoded = std::move(*cap);
  });

  ASSERT_TRUE(static_cast<bool>(ChannelMux::SendCapabilityOffer(link.initiator.mux, offer)));
  EXPECT_EQ(decoded.local_peer_id, offer.local_peer_id);
  EXPECT_EQ(decoded.protocols, offer.protocols);
}

TEST(ChannelMuxTest, InboundProtocolHandler) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;

  uint32_t opened_id = 0;
  link.responder.mux.SetProtocolHandler("/test/chat/1.0.0", [&](const uint32_t channel_id, const std::string& pid) {
    opened_id = channel_id;
    EXPECT_EQ(pid, "/test/chat/1.0.0");
  });

  auto ch = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(ch));
  EXPECT_EQ(opened_id, *ch);
}

TEST(ChannelMuxTest, RemoteResetNotifiesChannelSession) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;

  auto ch1 = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
  auto ch2 = link.initiator.mux.OpenOutbound("/test/chat-history/1.0.0", ControlJsonChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(ch1));
  ASSERT_TRUE(static_cast<bool>(ch2));

  std::string terminal_reason;
  ChannelSession session;
  pp::amp::ChannelSessionAccess::Bind(
      session, link.responder.mux, *ch1, ControlJsonChannelPolicy(), [](Roe<std::vector<uint8_t>>) { return true; },
      [&](const ChannelEnd& end) { terminal_reason = end.text; });

  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.ResetChannel(*ch1)));
  EXPECT_EQ(terminal_reason, "peer_reset");
  EXPECT_TRUE(session.IsClosed());
  EXPECT_EQ(link.initiator.mux.State(*ch2), ChannelState::Open);
}

// v8: the closed callback is told a ChannelEnd — the reason to branch on, a peer's RESET code, the log name to write.
TEST(ChannelMuxTest, TheClosedCallbackIsToldAChannelEnd) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;

  auto reset = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
  auto closed = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(reset));
  ASSERT_TRUE(static_cast<bool>(closed));
  std::optional<ChannelEnd> reset_end;
  std::optional<ChannelEnd> closed_end;
  ChannelSession reset_session;
  pp::amp::ChannelSessionAccess::Bind(
      reset_session, link.responder.mux, *reset, ControlJsonChannelPolicy(),
      [](Roe<std::vector<uint8_t>>) { return true; }, [&](const ChannelEnd& end) { reset_end = end; });
  ChannelSession closed_session;
  pp::amp::ChannelSessionAccess::Bind(
      closed_session, link.responder.mux, *closed, ControlJsonChannelPolicy(),
      [](Roe<std::vector<uint8_t>>) { return true; }, [&](const ChannelEnd& end) { closed_end = end; });

  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.ResetChannel(*reset, 7)));
  ASSERT_TRUE(reset_end.has_value());
  EXPECT_EQ(reset_end->reason, ChannelEndReason::PeerReset);
  EXPECT_EQ(reset_end->reset_code, std::optional<uint32_t>(7));
  EXPECT_STREQ(reset_end->text, "peer_reset: code 7");

  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.CloseChannel(*closed)));
  ASSERT_TRUE(closed_end.has_value());
  EXPECT_EQ(closed_end->reason, ChannelEndReason::PeerClosed);
  EXPECT_FALSE(closed_end->reset_code.has_value());
  EXPECT_STREQ(closed_end->text, "peer_close");
}

TEST(ChannelSessionTest, ReadOnceClosesAfterFirstFrame) {
  // Before the link: a session not owned by a shared_ptr gives the mux handlers on `this`, so it must outlive the mux
  // (its closing channel's record keeps them until the mux goes; clang's ASan sees the use after scope).
  ChannelSession session;
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;

  auto ch = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(ch));

  int deliveries = 0;
  pp::amp::ChannelSessionAccess::Bind(session, link.responder.mux, *ch, ControlJsonChannelPolicy(),
                                      [&](Roe<std::vector<uint8_t>> body) {
                                        EXPECT_TRUE(static_cast<bool>(body));
                                        ++deliveries;
                                        return false;
                                      });

  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch, {'a'})));
  EXPECT_EQ(deliveries, 1);
  EXPECT_TRUE(session.IsClosed());
}

// A session's handlers often capture the session itself (a holder the handler reads). Once it
// closes, by whatever route, it drops them — otherwise session -> handler -> session kept every
// such session alive for the process's lifetime (a server leaked one per request).
TEST(ChannelSessionTest, ClosedSessionDropsHandlersThatOwnIt) {
  enum class Route { LocalClose, CloseQuiet, LocalReset, PeerClose, PeerReset, ReadOnce };
  for (const Route route :
       {Route::LocalClose, Route::CloseQuiet, Route::LocalReset, Route::PeerClose, Route::PeerReset, Route::ReadOnce}) {
    auto link_result = test::AmpTestLink::Create();
    ASSERT_TRUE(static_cast<bool>(link_result));
    auto& link = **link_result;
    auto ch = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
    ASSERT_TRUE(static_cast<bool>(ch));

    std::weak_ptr<ChannelSession> watch;
    std::string closed_reason;
    {
      auto holder = std::make_shared<std::shared_ptr<ChannelSession>>(std::make_shared<ChannelSession>());
      watch = *holder;
      ChannelPolicy policy = ControlJsonChannelPolicy();
      policy.read_once = route == Route::ReadOnce;
      pp::amp::ChannelSessionAccess::Bind(
          *(*holder), link.responder.mux, *ch, policy,
          [holder](Roe<std::vector<uint8_t>>) { return holder != nullptr; }, // owns the session
          [holder, &closed_reason](const ChannelEnd& end) { closed_reason = end.text; });
    }
    ASSERT_FALSE(watch.expired()) << "the handlers own it while open";

    switch (route) {
      case Route::LocalClose:
        watch.lock()->Close();
        break;
      case Route::CloseQuiet:
        watch.lock()->CloseQuiet();
        break;
      case Route::LocalReset:
        watch.lock()->Reset();
        break;
      case Route::PeerClose:
        ASSERT_TRUE(static_cast<bool>(link.initiator.mux.CloseChannel(*ch)));
        break;
      case Route::PeerReset:
        ASSERT_TRUE(static_cast<bool>(link.initiator.mux.ResetChannel(*ch)));
        break;
      case Route::ReadOnce:
        ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch, {'a'})));
        break;
    }
    EXPECT_TRUE(watch.expired()) << "route " << static_cast<int>(route) << " kept the session alive";
    if (route != Route::CloseQuiet) {
      EXPECT_FALSE(closed_reason.empty()) << "route " << static_cast<int>(route) << ": closed notice still delivered";
    }
  }
}

// A mux destroyed with its owner (a PeerLinkManager torn down with links up, no link drop first)
// ends the sessions still bound to it: a served session whose own handlers own it was never told
// and leaked. It ends quietly — its owner is mid-destruction, so no closed callback runs — and one
// kept alive elsewhere forgets the mux instead of calling into it later.
TEST(ChannelSessionTest, AMuxDestroyedWithItsOwnerEndsTheSessionsBoundToIt) {
  std::weak_ptr<ChannelSession> owned_by_handlers;
  std::shared_ptr<ChannelSession> held_elsewhere = std::make_shared<ChannelSession>();
  bool closed_called = false;
  {
    auto link_result = test::AmpTestLink::Create();
    ASSERT_TRUE(static_cast<bool>(link_result));
    auto& link = **link_result;
    auto owned_ch = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
    auto held_ch = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
    ASSERT_TRUE(static_cast<bool>(owned_ch));
    ASSERT_TRUE(static_cast<bool>(held_ch));
    {
      auto holder = std::make_shared<std::shared_ptr<ChannelSession>>(std::make_shared<ChannelSession>());
      owned_by_handlers = *holder;
      pp::amp::ChannelSessionAccess::Bind(
          *(*holder), link.responder.mux, *owned_ch, ControlJsonChannelPolicy(),
          [holder](Roe<std::vector<uint8_t>>) { return holder != nullptr; }, // owns the session
          [holder, &closed_called](const ChannelEnd&) { closed_called = true; });
    }
    pp::amp::ChannelSessionAccess::Bind(
        *held_elsewhere, link.responder.mux, *held_ch, ControlJsonChannelPolicy(),
        [](Roe<std::vector<uint8_t>>) { return true; }, [&closed_called](const ChannelEnd&) { closed_called = true; });
    ASSERT_FALSE(owned_by_handlers.expired());
  } // both muxes go with the link, no DetachAllChannels first
  EXPECT_TRUE(owned_by_handlers.expired()) << "the session its handlers own leaked";
  EXPECT_FALSE(closed_called) << "no closed callback runs while the owner is torn down";
  EXPECT_TRUE(held_elsewhere->IsClosed());
  EXPECT_FALSE(held_elsewhere->Send(std::vector<uint8_t>{'a'}).isOk()) << "it no longer reaches the mux";
  held_elsewhere.reset(); // destroying it later touches no freed mux (ASan)
}

// A closed session forgets its mux: the mux notifies only open channels when its link drops, so a
// pointer kept past close dangled, and destroying the session afterwards called into the freed
// mux (a serving node crashed when a dial-back timer released a probe's session after the link dropped).
TEST(ChannelSessionTest, ClosedSessionForgetsItsMuxAndOutlivesIt) {
  enum class Route { LocalClose, CloseQuiet, LocalReset, PeerClose, PeerReset };
  for (const Route route :
       {Route::LocalClose, Route::CloseQuiet, Route::LocalReset, Route::PeerClose, Route::PeerReset}) {
    std::shared_ptr<ChannelSession> session = std::make_shared<ChannelSession>();
    {
      auto link_result = test::AmpTestLink::Create();
      ASSERT_TRUE(static_cast<bool>(link_result));
      auto& link = **link_result;
      auto ch = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
      ASSERT_TRUE(static_cast<bool>(ch));
      pp::amp::ChannelSessionAccess::Bind(*session, link.responder.mux, *ch, ControlJsonChannelPolicy(),
                                          [](Roe<std::vector<uint8_t>>) { return true; });
      switch (route) {
        case Route::LocalClose:
          session->Close();
          break;
        case Route::CloseQuiet:
          session->CloseQuiet();
          break;
        case Route::LocalReset:
          session->Reset();
          break;
        case Route::PeerClose:
          ASSERT_TRUE(static_cast<bool>(link.initiator.mux.CloseChannel(*ch)));
          break;
        case Route::PeerReset:
          ASSERT_TRUE(static_cast<bool>(link.initiator.mux.ResetChannel(*ch)));
          break;
      }
      EXPECT_TRUE(session->IsClosed());
      EXPECT_EQ(pp::amp::ChannelSessionAccess::Mux(*session), nullptr) << "route " << static_cast<int>(route);
    } // the link and its muxes go first
    session.reset(); // must not call into the freed mux
  }
}

// A link drop (DetachAllChannels, then the mux goes, then the notices run) tells each session bound to the mux that
// its channel ended, once: one on a channel still opening (the peer has not acked it), and one bound to a channel the
// mux has no record of yet (bound before the peer's OPEN). That one was dropped unheard: it never learned the channel
// ended and kept the freed mux, which its next write or its destructor called into (ASan).
TEST(ChannelSessionTest, ALinkDropEndsSessionsOnOpeningAndUnrecordedChannelsOnce) {
  auto mux = std::make_unique<ChannelMux>(/*initiator=*/true);
  mux->SetTransport([](adp::QosClass, std::vector<uint8_t>) { return Roe<void>(); }); // the peer never answers
  const auto opening = mux->OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(opening));
  ASSERT_EQ(mux->State(*opening), ChannelState::Opening);
  constexpr uint32_t kNotOpenedYet = 2; // the peer's first channel (even: it answered the dial)

  std::vector<std::string> opening_ends;
  std::vector<std::string> unrecorded_ends;
  auto on_opening = std::make_shared<ChannelSession>();
  pp::amp::ChannelSessionAccess::Bind(
      *on_opening, *mux, *opening, ControlJsonChannelPolicy(), [](Roe<std::vector<uint8_t>>) { return true; },
      [&opening_ends](const ChannelEnd& end) { opening_ends.emplace_back(end.text); });
  auto unrecorded = std::make_shared<ChannelSession>();
  pp::amp::ChannelSessionAccess::Bind(
      *unrecorded, *mux, kNotOpenedYet, ControlJsonChannelPolicy(), [](Roe<std::vector<uint8_t>>) { return true; },
      [&unrecorded_ends](const ChannelEnd& end) { unrecorded_ends.emplace_back(end.text); });
  ASSERT_EQ(mux->State(kNotOpenedYet), ChannelState::Closed) << "no record: its handlers wait for the OPEN";

  auto notices = mux->DetachAllChannels();
  mux.reset(); // the link and its mux go before the notices run (PeerLinkManager::DropLinkNow)
  for (auto& notice : notices) {
    notice();
  }
  EXPECT_EQ(opening_ends, std::vector<std::string>{ChannelMux::kLinkDroppedReason});
  EXPECT_EQ(unrecorded_ends, std::vector<std::string>{ChannelMux::kLinkDroppedReason})
      << "a session bound before its channel's OPEN is told the link dropped";
  for (const auto& session : {on_opening, unrecorded}) {
    EXPECT_TRUE(session->IsClosed());
    EXPECT_EQ(pp::amp::ChannelSessionAccess::Mux(*session), nullptr);
    EXPECT_FALSE(session->Send(std::vector<uint8_t>{'a'}).isOk()) << "it no longer reaches the mux";
  }
  on_opening.reset();
  unrecorded.reset(); // destroying them touches no freed mux (ASan)
  EXPECT_EQ(opening_ends.size(), 1u);
  EXPECT_EQ(unrecorded_ends.size(), 1u);
}

// A link drop's notices run one by one after the mux is gone, so a closed callback run by the first reaches sessions
// whose own notice is still to come: a bridge closes its other side (ChannelBridge), a service closes, sends on or lets
// go of its other lane. Each of those called into the freed mux (UBSan: a call through an invalid vptr, found by a
// circuit relay bridging a dialer to itself). Every session stops calling in when the mux is detached, told or not.
TEST(ChannelSessionTest, ALinkDropNoticeThatClosesASiblingSessionDoesNotReachTheGoneMux) {
  for (const int act :
       {0, 1, 2, 3}) { // what the first callback to run does to the other session: close, send, reset, drop
    auto mux = std::make_unique<ChannelMux>(/*initiator=*/true);
    mux->SetTransport([](adp::QosClass, std::vector<uint8_t>) { return Roe<void>(); });
    std::array<std::shared_ptr<ChannelSession>, 2> sessions{std::make_shared<ChannelSession>(),
                                                            std::make_shared<ChannelSession>()};
    std::array<std::vector<std::string>, 2> ends;
    bool acted = false;
    for (size_t i = 0; i < 2; ++i) {
      const auto id = mux->OpenOutbound(i == 0 ? "/test/left/1.0.0" : "/test/right/1.0.0", ControlJsonChannelPolicy());
      ASSERT_TRUE(static_cast<bool>(id));
      pp::amp::ChannelSessionAccess::Bind(
          *sessions[i], *mux, *id, ControlJsonChannelPolicy(), [](Roe<std::vector<uint8_t>>) { return true; },
          [&sessions, &ends, &acted, act, i](const ChannelEnd& end) {
            ends[i].emplace_back(end.text);
            if (acted) {
              return;
            }
            acted = true; // the notices run in the mux's channel order: whichever runs first acts on the other
            auto& other = sessions[1 - i];
            if (act == 0) {
              other->CloseQuiet();
            } else if (act == 1) {
              EXPECT_FALSE(other->Send(std::vector<uint8_t>{'a'}).isOk()) << "its mux is gone";
            } else if (act == 2) {
              other->Reset();
            } else {
              other.reset(); // its destructor lets go of its handlers
            }
          });
    }

    auto notices = mux->DetachAllChannels();
    mux.reset(); // the link and its mux go before the notices run (PeerLinkManager::DropLinkNow)
    for (auto& notice : notices) {
      notice();
    }
    ASSERT_TRUE(acted) << "act " << act;
    for (size_t i = 0; i < 2; ++i) {
      if (!sessions[i]) {
        EXPECT_TRUE(ends[i].empty()) << "act " << act << ": a session let go of hears nothing";
        continue;
      }
      EXPECT_EQ(ends[i], std::vector<std::string>{ChannelMux::kLinkDroppedReason})
          << "act " << act << ", session " << i << ": it hears its channel end, once";
      EXPECT_EQ(pp::amp::ChannelSessionAccess::Mux(*sessions[i]), nullptr);
    }
    sessions = {}; // touches no freed mux (ASan)
  }
}

/**
 * Simulated ADP reliable window: each reliable send takes a slot; Ack() frees
 * them. Frames reach the responder as they are sent.
 */
struct WindowedTransport {
  size_t window = 0;
  size_t outstanding = 0;
  size_t sends = 0;

  void Attach(test::AmpTestLink& link) {
    link.initiator.mux.SetTransportCredits(
        [this](TrafficTier) { return window > outstanding ? window - outstanding : 0; });
    link.initiator.mux.SetTransport([this, &link](adp::QosClass qos, std::vector<uint8_t> frame) {
      if (qos == adp::QosClass::Reliable) {
        if (outstanding >= window) {
          return Roe<void>(Error("adp: window full"));
        }
        ++outstanding;
      }
      ++sends;
      (void)link.responder.mux.OnFrameInbound(frame);
      return Roe<void>();
    });
  }
  /** Peer acked everything in flight; the mux sends what waits on its next tick. */
  void AckAndTick(test::AmpTestLink& link) {
    outstanding = 0;
    link.initiator.mux.Tick(0);
  }
};

/** Records each frame's size; frames cross to the responder as AmpTestLink's do. */
struct SizeRecordingTransport {
  std::vector<size_t> sizes;
  void Attach(test::AmpTestLink& link) {
    link.initiator.mux.SetTransport([this, &link](adp::QosClass, std::vector<uint8_t> frame) {
      sizes.push_back(frame.size());
      (void)link.responder.mux.OnFrameInbound(frame);
      return Roe<void>();
    });
  }
};

// A029 H1: the link's budget, not a fixed 900 B, decides when a message fragments, and fragments fill it.
TEST(ChannelMuxTest, AMessageFragmentsOnlyPastTheLinksFrameBudgetAndFillsIt) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  EXPECT_EQ(link.initiator.mux.MaxFrameBytes(),
            adp::kMaxDatagramBytes - adp::kSealedHeaderBytes - adp::kPacketTagBytes);
  auto ch = link.initiator.mux.OpenOutbound("/test/chat-blob/1.0.0", TestBulkPolicy());
  ASSERT_TRUE(static_cast<bool>(ch));
  SizeRecordingTransport transport;
  transport.Attach(link);
  std::vector<std::vector<uint8_t>> received;
  link.responder.mux.SetDataHandler(
      *ch, [&](uint32_t, std::vector<uint8_t> payload) { received.push_back(std::move(payload)); });
  const size_t budget = link.initiator.mux.MaxFrameBytes();

  const std::vector<uint8_t> whole(budget - kChannelHeaderBytes, 0x11);
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch, whole)));
  ASSERT_EQ(transport.sizes.size(), 1u) << "one DATA frame exactly at the budget";
  EXPECT_EQ(transport.sizes[0], budget);

  transport.sizes.clear();
  const std::vector<uint8_t> over(whole.size() + 1, 0x22);
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch, over)));
  ASSERT_EQ(transport.sizes.size(), 2u);
  EXPECT_EQ(transport.sizes[0], budget) << "the first fragment fills the budget";
  ASSERT_EQ(received.size(), 2u);
  EXPECT_EQ(received[1], over);

  transport.sizes.clear();
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SetMaxFrameBytes(600)));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch, std::vector<uint8_t>(1000, 0x33))));
  for (const size_t size : transport.sizes) {
    EXPECT_LE(size, 600u);
  }
  EXPECT_EQ(transport.sizes.size(), 2u);
}

// A link with small frames (a Bluetooth link, a carrier nested in a small one): a budget too small to fragment into
// is refused and the old one kept, and a message needing more fragments than a FRAG frame counts is refused before
// anything is sent, never sent with a wrapped count the peer cannot assemble.
TEST(ChannelMuxTest, ASmallFrameBudgetIsBoundedAndNeverWrapsTheFragmentCount) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  const size_t before = link.initiator.mux.MaxFrameBytes();
  EXPECT_FALSE(static_cast<bool>(link.initiator.mux.SetMaxFrameBytes(ChannelMux::kMinFrameBytes - 1)));
  EXPECT_FALSE(static_cast<bool>(link.initiator.mux.SetMaxFrameBytes(kChannelHeaderBytes + kChannelFragFieldsBytes)))
      << "a fragment would carry nothing";
  EXPECT_EQ(link.initiator.mux.MaxFrameBytes(), before);
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SetMaxFrameBytes(ChannelMux::kMinFrameBytes)));

  auto ch = link.initiator.mux.OpenOutbound("/test/chat-blob/1.0.0", TestBulkPolicy());
  ASSERT_TRUE(static_cast<bool>(ch));
  SizeRecordingTransport transport;
  transport.Attach(link);
  std::vector<std::vector<uint8_t>> received;
  link.responder.mux.SetDataHandler(
      *ch, [&](uint32_t, std::vector<uint8_t> payload) { received.push_back(std::move(payload)); });
  const size_t chunk = ChannelMux::kMinFrameBytes - kChannelHeaderBytes - kChannelFragFieldsBytes;

  const std::vector<uint8_t> most(chunk * ChannelMux::kMaxFragmentsPerMessage, 0x44);
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch, most)));
  EXPECT_EQ(transport.sizes.size(), ChannelMux::kMaxFragmentsPerMessage) << "the most fragments a frame counts";
  ASSERT_EQ(received.size(), 1u);
  EXPECT_EQ(received[0], most);

  transport.sizes.clear();
  EXPECT_FALSE(static_cast<bool>(link.initiator.mux.SendData(*ch, std::vector<uint8_t>(most.size() + 1, 0x55))))
      << "one fragment more would wrap the 16-bit count";
  EXPECT_TRUE(transport.sizes.empty()) << "nothing of it is sent";
}

// Regression: a message needing more fragments than the window had room for
// was refused ("transport window full"); ChannelSession then closed the
// channel and the reply was lost. It now waits for room and arrives whole.
TEST(ChannelMuxTest, FragWaitsForWindowThenDeliversWholeMessage) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  auto ch = link.initiator.mux.OpenOutbound("/test/chat-blob/1.0.0", TestBulkPolicy());
  ASSERT_TRUE(static_cast<bool>(ch));
  WindowedTransport transport;
  transport.window = 1; // 2500 B needs 3 FRAG frames (a direct link's chunk is 1178 B)
  transport.Attach(link);

  std::vector<uint8_t> received;
  link.responder.mux.SetDataHandler(*ch,
                                    [&](uint32_t, std::vector<uint8_t> payload) { received = std::move(payload); });
  const std::vector<uint8_t> large(2500, 0xAB);
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch, large)));
  EXPECT_EQ(link.initiator.mux.QueuedFrameCount(), 2u);
  EXPECT_TRUE(received.empty());

  transport.AckAndTick(link);
  transport.AckAndTick(link);
  EXPECT_EQ(link.initiator.mux.QueuedFrameCount(), 0u);
  EXPECT_EQ(received, large);
}

// A channel's keepalive tier changes alone (a request held for its answer holds its link up, then lets it go): a message
// part-way through reassembly is still delivered whole, which SetPolicy would drop.
TEST(ChannelMuxTest, AKeepaliveTierChangeKeepsAMessageBeingReassembled) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  auto ch = link.initiator.mux.OpenOutbound("/test/chat-blob/1.0.0", TestBulkPolicy());
  ASSERT_TRUE(static_cast<bool>(ch));
  WindowedTransport transport;
  transport.window = 1; // the message's first FRAG crosses now, the other two after acks
  transport.Attach(link);
  std::vector<uint8_t> received;
  link.responder.mux.SetDataHandler(*ch,
                                    [&](uint32_t, std::vector<uint8_t> payload) { received = std::move(payload); });
  const std::vector<uint8_t> large(2500, 0xAB);
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch, large)));
  ASSERT_TRUE(received.empty());

  EXPECT_EQ(link.responder.mux.ChannelsKeepaliveTier(), KeepaliveTier::None);
  ASSERT_TRUE(static_cast<bool>(link.responder.mux.SetKeepaliveTier(*ch, KeepaliveTier::Warm)));
  EXPECT_EQ(link.responder.mux.ChannelsKeepaliveTier(), KeepaliveTier::Warm);
  transport.AckAndTick(link);
  transport.AckAndTick(link);
  EXPECT_EQ(received, large) << "the parts that came before the change were kept";

  ASSERT_TRUE(static_cast<bool>(link.responder.mux.SetKeepaliveTier(*ch, KeepaliveTier::None)));
  EXPECT_EQ(link.responder.mux.ChannelsKeepaliveTier(), KeepaliveTier::None);
  EXPECT_FALSE(link.responder.mux.SetKeepaliveTier(9999, KeepaliveTier::Warm).isOk());
}

// An ack frees window and what waited goes at once (OnTransportCredit), not at the next housekeeping walk: the walk
// is slow now (AmpRuntime's cadence), and a bulk transfer must not crawl at one window per walk.
TEST(ChannelMuxTest, QueuedFramesGoWhenTheTransportHasWindowAgain) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  auto ch = link.initiator.mux.OpenOutbound("/test/chat-blob/1.0.0", TestBulkPolicy());
  ASSERT_TRUE(static_cast<bool>(ch));
  WindowedTransport transport;
  transport.window = 1;
  transport.Attach(link);
  std::vector<uint8_t> received;
  link.responder.mux.SetDataHandler(*ch,
                                    [&](uint32_t, std::vector<uint8_t> payload) { received = std::move(payload); });
  const std::vector<uint8_t> large(2500, 0xAB);
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch, large)));
  ASSERT_EQ(link.initiator.mux.QueuedFrameCount(), 2u);
  for (int i = 0; i < 2; ++i) {
    transport.outstanding = 0; // the peer acked: no Tick
    link.initiator.mux.OnTransportCredit();
  }
  EXPECT_EQ(link.initiator.mux.QueuedFrameCount(), 0u);
  EXPECT_EQ(received, large);
}

// SendData from the caller's bytes delivers what the vector form does: one frame encoded straight from them, and a
// message larger than a frame fragmented as before (a relay's fan-out sends one frame to many channels this way).
TEST(ChannelMuxTest, SendDataFromASpanDeliversTheSameBytes) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  auto ch = link.initiator.mux.OpenOutbound("/test/chat-blob/1.0.0", TestBulkPolicy());
  ASSERT_TRUE(static_cast<bool>(ch));
  std::vector<std::vector<uint8_t>> received;
  link.responder.mux.SetDataHandler(
      *ch, [&](uint32_t, std::vector<uint8_t> payload) { received.push_back(std::move(payload)); });
  const std::vector<uint8_t> small(300, 0x5a);
  const std::vector<uint8_t> large(5000, 0xa5);
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch, std::span<const uint8_t>(small))));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch, std::span<const uint8_t>(large))));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch, std::vector<uint8_t>(small))));
  ASSERT_EQ(received.size(), 3u);
  EXPECT_EQ(received[0], small);
  EXPECT_EQ(received[1], large);
  EXPECT_EQ(received[2], small);
}

// A single message larger than the whole window could never be sent before.
TEST(ChannelMuxTest, MessageLargerThanWholeWindowIsDelivered) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  auto ch = link.initiator.mux.OpenOutbound("/test/chat-blob/1.0.0", TestBulkPolicy());
  ASSERT_TRUE(static_cast<bool>(ch));
  WindowedTransport transport;
  transport.window = 4;
  transport.Attach(link);

  std::vector<uint8_t> received;
  link.responder.mux.SetDataHandler(*ch,
                                    [&](uint32_t, std::vector<uint8_t> payload) { received = std::move(payload); });
  std::vector<uint8_t> large(20 * 900 + 7);
  for (size_t i = 0; i < large.size(); ++i) {
    large[i] = static_cast<uint8_t>(i * 31);
  }
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch, large)));
  for (int i = 0; i < 10 && received.empty(); ++i) {
    transport.AckAndTick(link);
  }
  EXPECT_EQ(received, large);
}

// CLOSE must not overtake the channel's queued data.
TEST(ChannelMuxTest, CloseWaitsBehindQueuedData) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  auto ch = link.initiator.mux.OpenOutbound("/test/chat-blob/1.0.0", TestBulkPolicy());
  ASSERT_TRUE(static_cast<bool>(ch));
  WindowedTransport transport;
  transport.window = 1;
  transport.Attach(link);

  std::vector<std::string> events;
  link.responder.mux.SetDataHandler(
      *ch, [&](uint32_t, std::vector<uint8_t> payload) { events.push_back("data:" + std::to_string(payload.size())); });
  link.responder.mux.SetTerminalHandler(
      *ch, [&](uint32_t, const char* reason) { events.push_back(std::string("terminal:") + (reason ? reason : "")); });
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch, std::vector<uint8_t>(2500, 1))));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.CloseChannel(*ch)));
  EXPECT_TRUE(events.empty());
  for (int i = 0; i < 5; ++i) {
    transport.AckAndTick(link);
  }
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(events[0], "data:2500");
  EXPECT_EQ(events[1].rfind("terminal:", 0), 0u);
}

// Waiting channels share the window round-robin: a small reply is not stuck
// behind another channel's large transfer.
TEST(ChannelMuxTest, QueuedChannelsShareWindowRoundRobin) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  auto big = link.initiator.mux.OpenOutbound("/test/chat-blob/1.0.0", TestBulkPolicy());
  auto small = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(big) && static_cast<bool>(small));
  WindowedTransport transport;
  transport.window = 0; // window full while both are queued
  transport.Attach(link);

  bool bigDone = false;
  bool smallDone = false;
  link.responder.mux.SetDataHandler(*big, [&](uint32_t, std::vector<uint8_t>) { bigDone = true; });
  link.responder.mux.SetDataHandler(*small, [&](uint32_t, std::vector<uint8_t>) { smallDone = true; });
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*big, std::vector<uint8_t>(10 * 900, 2))));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*small, {'h', 'i'})));

  transport.window = 1; // one frame per tick
  transport.AckAndTick(link);
  transport.AckAndTick(link);
  EXPECT_TRUE(smallDone);
  EXPECT_FALSE(bigDone);
  for (int i = 0; i < 12; ++i) {
    transport.AckAndTick(link);
  }
  EXPECT_TRUE(bigDone);
}

// Traffic classes (pp-specs traffic-classes TC001–TC003): when frames wait for window space, a control reply goes
// before a transfer queued earlier, and background goes only when nothing else waits.
TEST(ChannelMuxTest, QueuedFramesGoByTrafficClass) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  ChannelPolicy background = TestBulkPolicy();
  background.traffic = TrafficClass::Background;
  auto sync = link.initiator.mux.OpenOutbound("/test/history/1.0.0", background);
  auto file = link.initiator.mux.OpenOutbound("/test/chat-blob/1.0.0", TestBulkPolicy());
  auto reply = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(sync) && static_cast<bool>(file) && static_cast<bool>(reply));
  WindowedTransport transport;
  transport.Attach(link);

  std::vector<uint32_t> arrivals;
  for (const uint32_t id : {*sync, *file, *reply}) {
    link.responder.mux.SetDataHandler(
        id, [&arrivals](uint32_t channel, std::vector<uint8_t>) { arrivals.push_back(channel); });
  }
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*sync, std::vector<uint8_t>(3 * 900, 1))));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*file, std::vector<uint8_t>(3 * 900, 2))));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*reply, {'o', 'k'})));
  EXPECT_GT(link.initiator.mux.QueuedFrameCount(), 0u);

  transport.window = 1; // one frame per tick
  for (int i = 0; i < 20 && link.initiator.mux.QueuedFrameCount() > 0; ++i) {
    transport.AckAndTick(link);
  }
  EXPECT_EQ(arrivals, (std::vector<uint32_t>{*reply, *file, *sync}));

  const TrafficStats stats = link.initiator.mux.Counters().Snapshot();
  EXPECT_EQ(stats.Of(TrafficClass::Control).frames, 2u) << "its OPEN, then its reply";
  EXPECT_EQ(stats.Of(TrafficClass::Control).waited, 1u);
  EXPECT_GT(stats.Of(TrafficClass::ForegroundTransfer).frames, 1u);
  EXPECT_GT(stats.Of(TrafficClass::Background).bytes, 3u * 900u);
}

// A request raised while it waits (TC002): a background send whose file was opened overtakes a transfer.
TEST(ChannelMuxTest, ARaisedChannelOvertakes) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  ChannelPolicy background = TestBulkPolicy();
  background.traffic = TrafficClass::Background;
  auto prefetch = link.initiator.mux.OpenOutbound("/test/prefetch/1.0.0", background);
  auto file = link.initiator.mux.OpenOutbound("/test/chat-blob/1.0.0", TestBulkPolicy());
  ASSERT_TRUE(static_cast<bool>(prefetch) && static_cast<bool>(file));
  WindowedTransport transport;
  transport.Attach(link);
  std::vector<uint32_t> arrivals;
  for (const uint32_t id : {*prefetch, *file}) {
    link.responder.mux.SetDataHandler(
        id, [&arrivals](uint32_t channel, std::vector<uint8_t>) { arrivals.push_back(channel); });
  }
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*prefetch, std::vector<uint8_t>(3 * 900, 1))));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*file, std::vector<uint8_t>(6 * 900, 2))));
  EXPECT_EQ(link.initiator.mux.TrafficClassOf(*prefetch), TrafficClass::Background);
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SetTrafficClass(*prefetch, TrafficClass::Control)));
  EXPECT_EQ(link.initiator.mux.TrafficClassOf(*prefetch), TrafficClass::Control);
  transport.window = 1;
  for (int i = 0; i < 30 && link.initiator.mux.QueuedFrameCount() > 0; ++i) {
    transport.AckAndTick(link);
  }
  EXPECT_EQ(arrivals, (std::vector<uint32_t>{*prefetch, *file}));
  EXPECT_FALSE(link.initiator.mux.SetTrafficClass(9999, TrafficClass::Control).isOk());
}

// A message names its class (TC002): a best-effort channel's frames are each their own (a call's audio and video on one
// media channel); on a reliable channel the class becomes the channel's.
TEST(ChannelMuxTest, AMessageNamesItsClass) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  int64_t now = 5'000;
  link.initiator.mux.SetClock([&now] { return now; });
  auto media = link.initiator.mux.OpenOutbound("/test/call-media/1.0.0", TestRealtimePolicy());
  auto chat = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(media) && static_cast<bool>(chat));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*media, {'a'}, TrafficClass::Audio)));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*media, {'v', 'v'}, TrafficClass::LiveVideo)));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*media, {'v'})));
  EXPECT_EQ(link.initiator.mux.TrafficClassOf(*media), TrafficClass::LiveVideo) << "per message only";
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*chat, {'h'}, TrafficClass::Messages)));
  EXPECT_EQ(link.initiator.mux.TrafficClassOf(*chat), TrafficClass::Messages) << "the reliable channel's from now on";
  const TrafficStats stats = link.initiator.mux.Counters().Snapshot();
  EXPECT_EQ(stats.Of(TrafficClass::Audio).frames, 1u);
  EXPECT_EQ(stats.Of(TrafficClass::Audio).last_sent_ms, 5'000);
  EXPECT_EQ(stats.Of(TrafficClass::LiveVideo).frames, 3u) << "its OPEN and two frames";
  EXPECT_EQ(stats.Of(TrafficClass::Messages).frames, 1u);
  EXPECT_TRUE(TrafficBudgetFor(TrafficClass::Background, stats, 6'000).paused) << "audio is flowing";
}

// A relay's message keeps its class and is counted as forwarded too (v9.1).
TEST(ChannelMuxTest, AForwardedMessageKeepsItsClassAndIsCountedAsForwarded) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  auto media = link.initiator.mux.OpenOutbound("/test/call-media/1.0.0", TestRealtimePolicy());
  ASSERT_TRUE(static_cast<bool>(media));
  ASSERT_TRUE(static_cast<bool>(
      link.initiator.mux.SendData(*media, std::vector<uint8_t>{'a'}, TrafficClass::Audio, TrafficOrigin::Forwarded)));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*media, std::vector<uint8_t>{'b'}, TrafficClass::Audio)));
  const TrafficStats stats = link.initiator.mux.Counters().Snapshot();
  EXPECT_EQ(stats.Of(TrafficClass::Audio).frames, 2u);
  EXPECT_EQ(stats.Of(TrafficClass::Audio).forwarded_frames, 1u);
  EXPECT_EQ(stats.Of(TrafficClass::Forwarded).frames, 0u) << "its class, not the catch-all";
}

// A full send queue's refusals are counted by class.
TEST(ChannelMuxTest, RefusalsOfAFullQueueAreCounted) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  MuxTuning tuning;
  tuning.max_queued_bytes = 4096;
  link.initiator.mux.SetTuning(tuning);
  auto file = link.initiator.mux.OpenOutbound("/test/chat-blob/1.0.0", TestBulkPolicy());
  ASSERT_TRUE(static_cast<bool>(file));
  WindowedTransport transport;
  transport.Attach(link);
  EXPECT_FALSE(link.initiator.mux.SendData(*file, std::vector<uint8_t>(10 * 900, 1)).isOk());
  EXPECT_EQ(link.initiator.mux.Counters().Snapshot().Of(TrafficClass::ForegroundTransfer).refused, 1u);
}

// pp-specs traffic-classes phase 2: past the device's uplink rate, frames wait in the mux — best-effort ones too — and
// go as the pacer allows, a control reply before video queued earlier; video past its deadline is dropped and counted.
TEST(ChannelMuxTest, PastTheUplinkFramesWaitAndGoByClass) {
  // Declared before the link: the mux it is given forgets it on destruction (it must outlive the mux).
  UplinkPacer pacer;
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  int64_t now = 0;
  link.initiator.mux.SetClock([&now] { return now; });
  pacer.SetRate(100'000, 0); // 100 kB/s
  link.initiator.mux.SetUplink(&pacer);
  auto media = link.initiator.mux.OpenOutbound("/test/call-media/1.0.0", TestRealtimePolicy());
  auto chat = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(media) && static_cast<bool>(chat));
  std::vector<std::string> arrivals;
  link.responder.mux.SetDataHandler(*media, [&](uint32_t, std::vector<uint8_t>) { arrivals.push_back("video"); });
  link.responder.mux.SetDataHandler(*chat, [&](uint32_t, std::vector<uint8_t>) { arrivals.push_back("reply"); });
  pacer.Charge(10'000); // the burst (a tenth of a second's) spent
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*media, std::vector<uint8_t>(1000, 1))));
  }
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*chat, {'o', 'k'})));
  EXPECT_TRUE(arrivals.empty()) << "all wait for the uplink";
  EXPECT_EQ(link.initiator.mux.QueuedFrameCount(), 4u);
  EXPECT_EQ(pacer.Waiters(), 1u);
  now = 15; // 1.5 kB refilled: the reply and two video frames (the last may overdraw by one frame)
  (void)pacer.Release(now);
  ASSERT_GE(arrivals.size(), 2u);
  EXPECT_EQ(arrivals.front(), "reply") << "control before video queued earlier";
  now = 1'000; // the last video frame is long past its deadline
  (void)pacer.Release(now);
  const TrafficStats stats = link.initiator.mux.Counters().Snapshot();
  EXPECT_EQ(stats.Of(TrafficClass::LiveVideo).frames + stats.Of(TrafficClass::LiveVideo).deadline_drops, 4u)
      << "its OPEN and three frames: each sent or dropped";
  EXPECT_GE(stats.Of(TrafficClass::LiveVideo).deadline_drops, 1u);
  EXPECT_EQ(link.initiator.mux.QueuedFrameCount(), 0u);
  pacer.SetRate(0, now);
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*media, std::vector<uint8_t>(1000, 1))));
  EXPECT_EQ(arrivals.back(), "video") << "no limit: at once";
}

// The device's policy on the uplink every mux shares (TC013): a held class's messages wait in the mux, in order, while
// others go; let go, they go at the next tick (the runtime ticks every mux when the policy changes).
TEST(ChannelMuxTest, AClassThePolicyHoldsWaitsInOrderAndGoesWhenLetGo) {
  // Declared before the link: the mux it is given forgets it on destruction (it must outlive the mux).
  UplinkPacer pacer; // no rate: only the policy holds
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  link.initiator.mux.SetUplink(&pacer);
  ChannelPolicy background = ControlJsonChannelPolicy();
  background.read_once = false;
  background.traffic = TrafficClass::Background;
  auto sync = link.initiator.mux.OpenOutbound("/test/history/1.0.0", background);
  auto chat = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(sync) && static_cast<bool>(chat));
  std::vector<std::string> arrivals;
  link.responder.mux.SetDataHandler(
      *sync, [&](uint32_t, std::vector<uint8_t> p) { arrivals.emplace_back(p.begin(), p.end()); });
  link.responder.mux.SetDataHandler(
      *chat, [&](uint32_t, std::vector<uint8_t> p) { arrivals.emplace_back(p.begin(), p.end()); });
  pacer.SetPolicy(TrafficPolicy{}.Hold(TrafficClass::Background));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*sync, {'h', '1'})));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*sync, {'h', '2'})));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*chat, {'c'})));
  EXPECT_EQ(arrivals, std::vector<std::string>{"c"}) << "the held class waits; the rest goes";
  EXPECT_EQ(link.initiator.mux.QueuedFrameCount(), 2u);
  link.initiator.mux.Tick(0);
  EXPECT_EQ(arrivals.size(), 1u) << "a tick lets nothing held go";
  pacer.SetPolicy(TrafficPolicy{});
  link.initiator.mux.Tick(0);
  EXPECT_EQ(arrivals, (std::vector<std::string>{"c", "h1", "h2"})) << "let go: in order";
}

/** Frames the initiator sends, kept (not delivered) so a test hands them to the responder in the order it likes. */
struct CapturingTransport {
  std::vector<std::vector<uint8_t>> frames;
  void Attach(test::AmpTestLink& link) {
    link.initiator.mux.SetTransport([this](adp::QosClass, std::vector<uint8_t> frame) {
      frames.push_back(std::move(frame));
      return Roe<void>();
    });
  }
};

// Ordering per channel (v9; pp-specs traffic-classes TC004): frames reach the mux as their packets arrive. A
// channel's own are dispatched in its order — an early one waits — and frames that come before their channel's OPEN
// wait for it; another channel's never wait for this one's.
TEST(ChannelMuxTest, EachChannelKeepsItsOwnOrderAndNoneWaitsForAnother) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  CapturingTransport wire;
  wire.Attach(link);
  std::vector<std::string> got;
  link.responder.mux.SetProtocolHandler("/test/a/1", [&](uint32_t id, const std::string&) {
    link.responder.mux.SetDataHandler(
        id, [&](uint32_t, std::vector<uint8_t> p) { got.push_back("a" + std::string(p.begin(), p.end())); });
  });
  link.responder.mux.SetProtocolHandler("/test/b/1", [&](uint32_t id, const std::string&) {
    link.responder.mux.SetDataHandler(
        id, [&](uint32_t, std::vector<uint8_t> p) { got.push_back("b" + std::string(p.begin(), p.end())); });
  });
  auto a = link.initiator.mux.OpenOutbound("/test/a/1", ControlJsonChannelPolicy());
  auto b = link.initiator.mux.OpenOutbound("/test/b/1", ControlJsonChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(a) && static_cast<bool>(b));
  // The OPENs were captured too: ack them by hand so the initiator may send.
  ASSERT_EQ(wire.frames.size(), 2u);
  const auto open_a = wire.frames[0];
  const auto open_b = wire.frames[1];
  wire.frames.clear();
  link.initiator.mux.SetTransport([&](adp::QosClass, std::vector<uint8_t> frame) {
    wire.frames.push_back(std::move(frame));
    return Roe<void>();
  });
  // Pretend the responder acked both (its acks go nowhere here): the initiator's channels open.
  for (const uint32_t id : {*a, *b}) {
    ChannelFrame ack;
    ack.header.frame_type = ChannelFrameType::OpenAck;
    ack.header.channel_id = id;
    auto encoded = ChannelWire::Encode(ack);
    ASSERT_TRUE(static_cast<bool>(encoded));
    ASSERT_TRUE(static_cast<bool>(link.initiator.mux.OnFrameInbound(*encoded)));
  }
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*a, std::vector<uint8_t>{'1'})));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*a, std::vector<uint8_t>{'2'})));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*b, std::vector<uint8_t>{'1'})));
  ASSERT_EQ(wire.frames.size(), 3u);
  const auto a1 = wire.frames[0];
  const auto a2 = wire.frames[1];
  const auto b1 = wire.frames[2];
  // Arrival: a2 (a1 is late), b's data before b's OPEN, then the OPENs, then a1.
  (void)link.responder.mux.OnFrameInbound(open_a);
  EXPECT_TRUE(static_cast<bool>(link.responder.mux.OnFrameInbound(a2)));
  EXPECT_TRUE(static_cast<bool>(link.responder.mux.OnFrameInbound(b1)));
  EXPECT_TRUE(got.empty()) << "a2 waits for a1; b1 for b's OPEN";
  (void)link.responder.mux.OnFrameInbound(open_b);
  EXPECT_EQ(got, (std::vector<std::string>{"b1"})) << "b did not wait for a";
  EXPECT_TRUE(static_cast<bool>(link.responder.mux.OnFrameInbound(a1)));
  EXPECT_EQ(got, (std::vector<std::string>{"b1", "a1", "a2"})) << "a in its own order";
  EXPECT_TRUE(static_cast<bool>(link.responder.mux.OnFrameInbound(a2))) << "a duplicate is dropped quietly";
  EXPECT_EQ(got.size(), 3u);
}

// A channel's CLOSE waits behind its own late data; a RESET goes at once and drops what was held.
TEST(ChannelMuxTest, ACloseWaitsForItsDataAndAResetDropsWhatWasHeld) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  std::vector<std::string> events;
  link.responder.mux.SetProtocolHandler("/test/a/1", [&](uint32_t id, const std::string&) {
    link.responder.mux.SetDataHandler(
        id, [&](uint32_t, std::vector<uint8_t> p) { events.push_back("data " + std::string(p.begin(), p.end())); });
    link.responder.mux.SetTerminalHandler(id, [&](uint32_t, const char* reason) { events.push_back(reason); });
  });
  auto a = link.initiator.mux.OpenOutbound("/test/a/1", ControlJsonChannelPolicy()); // delivered: opens
  auto c = link.initiator.mux.OpenOutbound("/test/a/1", ControlJsonChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(a) && static_cast<bool>(c));
  CapturingTransport wire;
  wire.Attach(link);
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*a, std::vector<uint8_t>{'x'})));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.CloseChannel(*a)));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*c, std::vector<uint8_t>{'1'})));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*c, std::vector<uint8_t>{'2'})));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.ResetChannel(*c)));
  ASSERT_EQ(wire.frames.size(), 5u);
  (void)link.responder.mux.OnFrameInbound(wire.frames[1]); // a's CLOSE before its data
  EXPECT_TRUE(events.empty()) << "the close waits for x";
  (void)link.responder.mux.OnFrameInbound(wire.frames[0]);
  EXPECT_EQ(events, (std::vector<std::string>{"data x", "peer_close"}));
  (void)link.responder.mux.OnFrameInbound(wire.frames[3]); // c's 2 before its 1: held
  (void)link.responder.mux.OnFrameInbound(wire.frames[4]); // then c's RESET: at once, and 2 dropped
  ASSERT_GE(events.size(), 3u);
  EXPECT_EQ(events[2], std::string(ChannelMux::kPeerResetReason));
  (void)link.responder.mux.OnFrameInbound(wire.frames[2]); // c's 1, late: the channel is gone
  EXPECT_EQ(events.size(), 3u) << "nothing of c delivered after its reset";
}

TEST(ChannelMuxTest, BestEffortFramesNeverQueue) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  auto ch = link.initiator.mux.OpenOutbound("/test/call-media/1.0.0", TestRealtimePolicy());
  ASSERT_TRUE(static_cast<bool>(ch));
  WindowedTransport transport;
  transport.window = 0;
  transport.Attach(link);
  transport.sends = 0;
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch, {'o'})));
  EXPECT_EQ(transport.sends, 1u);
  EXPECT_EQ(link.initiator.mux.QueuedFrameCount(), 0u);
}

// A best-effort channel's session sends each payload as it comes: none waits, none is dropped by the session (it
// once kept a 64-frame drop-oldest queue that never filled: the send runs to the link in the same call). A payload
// sent from inside a send goes right after it, in order — from the span form too, which left it for the next send.
TEST(ChannelSessionTest, ABestEffortSessionSendsEveryPayloadAtOnceInOrder) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  auto ch = link.initiator.mux.OpenOutbound("/test/call-media/1.0.0", TestRealtimePolicy());
  ASSERT_TRUE(static_cast<bool>(ch));
  ChannelSession session;
  pp::amp::ChannelSessionAccess::Bind(session, link.initiator.mux, *ch, TestRealtimePolicy(),
                                      [](Roe<std::vector<uint8_t>>) { return true; });
  std::vector<uint8_t> sent; // each frame's last byte: the payload's mark
  bool reentered = false;
  link.initiator.mux.SetTransport([&](adp::QosClass qos, std::vector<uint8_t> frame) {
    EXPECT_EQ(qos, adp::QosClass::BestEffort);
    sent.push_back(frame.back());
    if (frame.back() == 3 && !reentered) {
      reentered = true;
      EXPECT_TRUE(session.Send(std::vector<uint8_t>{0xEE}).isOk()) << "from inside the send of 3";
      EXPECT_EQ(sent.size(), 4u) << "not sent inside the send that caused it";
    }
    return Roe<void>();
  });
  for (int i = 0; i < 200; ++i) {
    const std::vector<uint8_t> payload{static_cast<uint8_t>(i)};
    ASSERT_TRUE(session.Send(std::span<const uint8_t>(payload)).isOk()); // a relay's fan-out form
    ASSERT_EQ(sent.back(), i == 3 ? 0xEE : static_cast<uint8_t>(i)) << "sent at once, not with the next send";
  }
  ASSERT_EQ(sent.size(), 201u) << "every payload, past the old cap of 64";
  EXPECT_EQ(sent[3], 3);
  EXPECT_EQ(sent[4], 0xEE) << "right after the send it came from";
  EXPECT_EQ(sent[5], 4);
}

TEST(ChannelMuxTest, ResetDropsQueuedFrames) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  auto ch = link.initiator.mux.OpenOutbound("/test/chat-blob/1.0.0", TestBulkPolicy());
  ASSERT_TRUE(static_cast<bool>(ch));
  WindowedTransport transport;
  transport.window = 0;
  transport.Attach(link);
  bool delivered = false;
  link.responder.mux.SetDataHandler(*ch, [&](uint32_t, std::vector<uint8_t>) { delivered = true; });
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch, std::vector<uint8_t>(2500, 3))));
  EXPECT_EQ(link.initiator.mux.QueuedFrameCount(), 3u);
  transport.window = 8;
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.ResetChannel(*ch)));
  EXPECT_EQ(link.initiator.mux.QueuedFrameCount(), 0u);
  transport.AckAndTick(link);
  EXPECT_FALSE(delivered);
}

// A peer that answers before reading the whole message (a refusal) and closes or resets the channel
// must not be sent the rest: the frames waiting for window space are dropped.
TEST(ChannelMuxTest, PeerCloseOrResetDropsQueuedFrames) {
  for (const bool reset : {false, true}) {
    auto link_result = test::AmpTestLink::Create();
    ASSERT_TRUE(static_cast<bool>(link_result));
    auto& link = **link_result;
    auto ch = link.initiator.mux.OpenOutbound("/test/chat-blob/1.0.0", TestBulkPolicy());
    ASSERT_TRUE(static_cast<bool>(ch));
    WindowedTransport transport;
    transport.window = 0;
    transport.Attach(link);
    ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch, std::vector<uint8_t>(2500, 3))));
    EXPECT_EQ(link.initiator.mux.QueuedFrameCount(), 3u);
    if (reset) {
      ASSERT_TRUE(static_cast<bool>(link.responder.mux.ResetChannel(*ch)));
    } else {
      ASSERT_TRUE(static_cast<bool>(link.responder.mux.CloseChannel(*ch)));
    }
    EXPECT_EQ(link.initiator.mux.QueuedFrameCount(), 0u) << (reset ? "reset" : "close");
    transport.window = 8;
    transport.AckAndTick(link);
    EXPECT_EQ(transport.sends, 0u) << (reset ? "reset" : "close");
  }
}

TEST(ChannelMuxTest, ConcurrentChannelCapIsTunable) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  MuxTuning tuning;
  tuning.max_concurrent_channels = 3;
  link.responder.mux.SetTuning(tuning);
  size_t open = 0;
  uint32_t id = 101;
  for (int i = 0; i < 6; ++i, id += 2) {
    auto ch = link.initiator.mux.OpenOutbound("/x/1", ControlJsonChannelPolicy(), id);
    ASSERT_TRUE(static_cast<bool>(ch));
    open += link.responder.mux.State(*ch) == ChannelState::Open ? 1 : 0;
  }
  EXPECT_GE(open, 1u);
  EXPECT_LE(open, 3u);
}

namespace {

ChannelPolicy ReplyChannelPolicy(std::chrono::milliseconds read_timeout) {
  auto policy = ControlJsonChannelPolicy(read_timeout);
  policy.read_once = false; // server side: stays open until it replies
  return policy;
}

} // namespace

// A peer that opens a channel and never sends must not hold it (and a mux slot) forever.
TEST(ChannelMuxTest, SilentChannelIsResetAfterReadTimeout) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  auto ch = link.initiator.mux.OpenOutbound("/x/1", ReplyChannelPolicy(std::chrono::milliseconds{0}));
  ASSERT_TRUE(static_cast<bool>(ch));

  std::string reason;
  ChannelSession session;
  pp::amp::ChannelSessionAccess::Bind(
      session, link.responder.mux, *ch, ReplyChannelPolicy(std::chrono::milliseconds{1000}),
      [](Roe<std::vector<uint8_t>>) { return true; }, [&](const ChannelEnd& end) { reason = end.text; });

  link.responder.mux.Tick(5000); // arms the clock
  link.responder.mux.Tick(5999);
  EXPECT_FALSE(session.IsClosed());
  link.responder.mux.Tick(6000);
  EXPECT_TRUE(session.IsClosed());
  EXPECT_EQ(reason, ChannelMux::kReadTimeoutReason);
  EXPECT_EQ(link.responder.mux.State(*ch), ChannelState::Closed);
  EXPECT_EQ(link.initiator.mux.State(*ch), ChannelState::Closed); // the peer got a RESET
}

TEST(ChannelMuxTest, MessageOverTheReadersLimitResetsTheChannel) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  auto ch = link.initiator.mux.OpenOutbound("/x/1", TestBulkPolicy());
  ASSERT_TRUE(static_cast<bool>(ch));

  auto small = TestBulkPolicy();
  small.max_message_bytes = 64 * 1024;
  std::string reason;
  bool delivered = false;
  ChannelSession session;
  pp::amp::ChannelSessionAccess::Bind(
      session, link.responder.mux, *ch, small, [&](Roe<std::vector<uint8_t>>) { return delivered = true; },
      [&](const ChannelEnd& end) { reason = end.text; });
  std::string sender_reason;
  link.initiator.mux.SetTerminalHandler(*ch, [&](uint32_t, const char* r) { sender_reason = r ? r : ""; });

  // The first fragment declares the size: refused there, and the sender is told (RESET).
  EXPECT_FALSE(static_cast<bool>(link.initiator.mux.SendData(*ch, std::vector<uint8_t>(256 * 1024, 0x5A))));
  EXPECT_FALSE(delivered);
  EXPECT_TRUE(session.IsClosed());
  EXPECT_EQ(reason, ChannelMux::kBadMessageReason);
  EXPECT_EQ(link.responder.mux.State(*ch), ChannelState::Closed);
  EXPECT_EQ(link.initiator.mux.State(*ch), ChannelState::Closed);
  EXPECT_EQ(sender_reason, "peer_reset");
}

TEST(ChannelMuxTest, InboundDataRestartsReadClock) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  auto ch = link.initiator.mux.OpenOutbound("/x/1", ReplyChannelPolicy(std::chrono::milliseconds{0}));
  ASSERT_TRUE(static_cast<bool>(ch));

  ChannelSession session;
  pp::amp::ChannelSessionAccess::Bind(session, link.responder.mux, *ch,
                                      ReplyChannelPolicy(std::chrono::milliseconds{1000}),
                                      [](Roe<std::vector<uint8_t>>) { return true; });

  link.responder.mux.Tick(0);
  link.responder.mux.Tick(800);
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.SendData(*ch, {'a'})));
  link.responder.mux.Tick(900); // restarts here
  link.responder.mux.Tick(1800);
  EXPECT_FALSE(session.IsClosed());
  link.responder.mux.Tick(1900);
  EXPECT_TRUE(session.IsClosed());
}

TEST(ChannelMuxTest, ZeroReadTimeoutNeverExpires) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  auto ch = link.initiator.mux.OpenOutbound("/x/media", CallMediaChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(ch));
  EXPECT_EQ(CallMediaChannelPolicy().read_timeout.count(), 0);
  EXPECT_EQ(CircuitCarrierChannelPolicy().read_timeout.count(), 0);

  link.initiator.mux.Tick(0);
  link.initiator.mux.Tick(24LL * 3600 * 1000);
  EXPECT_EQ(link.initiator.mux.State(*ch), ChannelState::Open);
}

TEST(MessageReassemblyTest, AssemblyTimeoutIsTunable) {
  MessageReassembly reassembly;
  ChannelFragBody frag;
  frag.msg_id = 7;
  frag.frag_index = 0;
  frag.frag_count = 2;
  frag.total_len = 4;
  frag.chunk = {1, 2};
  ASSERT_TRUE(static_cast<bool>(reassembly.Push(frag, /*now_ms=*/1000)));
  reassembly.SweepExpired(/*now_ms=*/1600, /*timeout_ms=*/500); // expired: dropped
  frag.frag_index = 1;
  frag.chunk = {3, 4};
  auto completed = reassembly.Push(frag, 1700);
  ASSERT_TRUE(static_cast<bool>(completed));
  EXPECT_FALSE(completed->has_value()); // the first half was swept
}

// Regression: an Open whose channel id has the *same* parity as the receiver's own dynamic ids
// (i.e. the parity the receiver expects for ITS OWN opens, not the peer's) is a glare / squatting
// attempt and must be refused, not silently accepted.
TEST(ChannelMuxTest, RejectsOpenWithWrongIdParity) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;

  // Responder's own opens use even ids; the initiator must use odd. Force an even fixed_id from
  // the initiator to simulate a peer violating that.
  auto bad = link.initiator.mux.OpenOutbound("/x/1", ControlJsonChannelPolicy(), /*fixed_id=*/2u);
  ASSERT_TRUE(static_cast<bool>(bad));
  EXPECT_EQ(link.responder.mux.State(*bad), ChannelState::Closed) << "no record kept on the receiver";
  EXPECT_EQ(link.initiator.mux.State(*bad), ChannelState::Closed) << "rejection round-trips back";
}

// Regression: a peer cannot Open more than kMaxConcurrentChannels channel records at once.
TEST(ChannelMuxTest, RejectsOpenBeyondConcurrentChannelCap) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;

  // Fixed ids, odd (initiator's own parity), starting past the capability/default ids in use.
  uint32_t id = 101;
  for (size_t i = 0; i < AmpChannelLimits::kMaxConcurrentChannels; ++i, id += 2) {
    auto ch = link.initiator.mux.OpenOutbound("/x/1", ControlJsonChannelPolicy(), id);
    ASSERT_TRUE(static_cast<bool>(ch)) << "open #" << i;
    ASSERT_EQ(link.responder.mux.State(*ch), ChannelState::Open) << "open #" << i;
  }

  auto over_cap = link.initiator.mux.OpenOutbound("/x/1", ControlJsonChannelPolicy(), id);
  ASSERT_TRUE(static_cast<bool>(over_cap));
  EXPECT_EQ(link.responder.mux.State(*over_cap), ChannelState::Closed);
  EXPECT_EQ(link.initiator.mux.State(*over_cap), ChannelState::Closed);
}

TEST(ChannelMuxTest, RefusingMuxRejectsOpensNobodyHandles) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  link.responder.mux.SetRefuseUnhandledOpens(true);

  std::string terminal_reason;
  auto refused = link.initiator.mux.OpenOutbound("/nobody/1", ControlJsonChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(refused));
  EXPECT_EQ(link.initiator.mux.State(*refused), ChannelState::Closed);
  EXPECT_EQ(link.responder.mux.State(*refused), ChannelState::Closed) << "no record kept";

  bool handler_called = false;
  link.responder.mux.SetProtocolHandler("/served/1", [&](uint32_t, const std::string&) { handler_called = true; });
  auto served = link.initiator.mux.OpenOutbound("/served/1", ControlJsonChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(served));
  EXPECT_EQ(link.initiator.mux.State(*served), ChannelState::Open);
  EXPECT_TRUE(handler_called);
}

TEST(ChannelMuxTest, RefusingMuxStillAcceptsPreboundAndCapabilityChannels) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  link.responder.mux.SetRefuseUnhandledOpens(true);

  // Data handler bound to the id before the OPEN arrives (the capability channel pattern).
  CapabilityPayload decoded;
  link.responder.mux.SetDataHandler(kCapabilityChannelId, [&](uint32_t, std::vector<uint8_t> payload) {
    auto cap = CapabilityCodec::Decode(payload);
    ASSERT_TRUE(static_cast<bool>(cap));
    decoded = std::move(*cap);
  });
  CapabilityPayload offer;
  offer.local_peer_id = "QmCap";
  ASSERT_TRUE(static_cast<bool>(ChannelMux::SendCapabilityOffer(link.initiator.mux, offer)));
  EXPECT_EQ(decoded.local_peer_id, "QmCap");
}

TEST(ChannelMuxTest, RawMuxAcceptsUnhandledOpensByDefault) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  auto ch = link.initiator.mux.OpenOutbound("/nobody/1", ControlJsonChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(ch));
  EXPECT_EQ(link.initiator.mux.State(*ch), ChannelState::Open) << "policy is opt-in";
}

} // namespace
} // namespace pp::amp

namespace pp::amp {
namespace {

/** A frame of a type this release does not know (a later release's), on `channel_id`, with seq 0. */
std::vector<uint8_t> UnknownTypeFrame(const uint32_t channel_id, const uint8_t type = 9) {
  return {type,
          static_cast<uint8_t>(channel_id),
          static_cast<uint8_t>(channel_id >> 8),
          static_cast<uint8_t>(channel_id >> 16),
          static_cast<uint8_t>(channel_id >> 24),
          0,
          0,
          0,
          0,
          0xAB};
}

// Release compatibility: a frame type the reader does not know gets a RESET with a code (before: dropped
// silently, and a reliable channel stalled if the frame had taken a seq). Both ends' sessions learn why.
TEST(ChannelMuxTest, AnUnknownFrameTypeIsAnsweredWithACodedReset) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  auto ch = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(ch));

  std::string sender_reason;
  std::string reader_reason;
  ChannelSession sender;
  pp::amp::ChannelSessionAccess::Bind(
      sender, link.initiator.mux, *ch, ControlJsonChannelPolicy(), [](Roe<std::vector<uint8_t>>) { return true; },
      [&](const ChannelEnd& end) { sender_reason = end.text; });
  ChannelSession reader;
  pp::amp::ChannelSessionAccess::Bind(
      reader, link.responder.mux, *ch, ControlJsonChannelPolicy(), [](Roe<std::vector<uint8_t>>) { return true; },
      [&](const ChannelEnd& end) { reader_reason = end.text; });

  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.InjectFrameForTest(*ch, UnknownTypeFrame(*ch))));
  EXPECT_EQ(reader_reason, ChannelMux::kUnknownFrameTypeReason);
  EXPECT_EQ(sender_reason, "peer_reset: unknown-frame-type");
  EXPECT_EQ(ChannelMux::PeerResetCode(sender_reason.c_str()), ChannelMux::kResetCodeUnknownFrameType);
  EXPECT_TRUE(sender.IsClosed());
  EXPECT_TRUE(reader.IsClosed());
  EXPECT_EQ(link.initiator.mux.State(*ch), ChannelState::Closed);
  EXPECT_EQ(link.responder.mux.State(*ch), ChannelState::Closed);
}

// On a channel the reader has no record of, the sender is still told (a bare RESET).
TEST(ChannelMuxTest, AnUnknownFrameTypeOnAnUnknownChannelIsStillAnswered) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  auto ch = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(ch));
  std::string sender_reason;
  link.initiator.mux.SetTerminalHandler(*ch,
                                        [&](uint32_t, const char* reason) { sender_reason = reason ? reason : ""; });
  // The responder forgets the channel (no RESET goes back); the initiator still has it open.
  link.responder.mux.SetTransport([](adp::QosClass, std::vector<uint8_t>) { return Roe<void>(); });
  ASSERT_TRUE(static_cast<bool>(link.responder.mux.ResetChannel(*ch)));
  std::vector<std::vector<uint8_t>> answered;
  link.responder.mux.SetTransport([&](adp::QosClass, std::vector<uint8_t> frame) {
    answered.push_back(frame);
    (void)link.initiator.mux.OnFrameInbound(frame);
    return Roe<void>();
  });
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.InjectFrameForTest(*ch, UnknownTypeFrame(*ch))));
  ASSERT_EQ(answered.size(), 1u);
  auto reset = ChannelWire::Decode(answered[0]);
  ASSERT_TRUE(static_cast<bool>(reset));
  EXPECT_EQ(reset->header.frame_type, ChannelFrameType::Reset);
  EXPECT_EQ(reset->reset_code, ChannelMux::kResetCodeUnknownFrameType);
  EXPECT_EQ(sender_reason, "peer_reset: unknown-frame-type");
}

// Channel 0 is the link's own: an unknown frame type on it is dropped, never reset (new types there are optional).
TEST(ChannelMuxTest, AnUnknownFrameTypeOnChannelZeroIsDropped) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  auto ch0 = link.initiator.mux.OpenOutbound(kCapabilityProtocolId, CapabilityChannelPolicy(), kCapabilityChannelId);
  ASSERT_TRUE(static_cast<bool>(ch0));
  size_t answered = 0;
  link.responder.mux.SetTransport([&](adp::QosClass, std::vector<uint8_t>) {
    ++answered;
    return Roe<void>();
  });
  EXPECT_FALSE(static_cast<bool>(link.responder.mux.OnFrameInbound(UnknownTypeFrame(kCapabilityChannelId))));
  EXPECT_EQ(answered, 0u);
  EXPECT_EQ(link.responder.mux.State(kCapabilityChannelId), ChannelState::Open);
}

// Release compatibility: the RESET code reaches the terminal reason. The default code keeps the reason every
// v6.0.0 reset gave ("peer_reset"), so products matching it see no change.
TEST(ChannelMuxTest, TheResetCodeReachesTheTerminalReason) {
  auto link_result = test::AmpTestLink::Create();
  ASSERT_TRUE(static_cast<bool>(link_result));
  auto& link = **link_result;
  auto ch1 = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
  auto ch2 = link.initiator.mux.OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
  ASSERT_TRUE(static_cast<bool>(ch1));
  ASSERT_TRUE(static_cast<bool>(ch2));
  std::string reason1;
  std::string reason2;
  link.responder.mux.SetTerminalHandler(*ch1, [&](uint32_t, const char* reason) { reason1 = reason; });
  link.responder.mux.SetTerminalHandler(*ch2, [&](uint32_t, const char* reason) { reason2 = reason; });
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.ResetChannel(*ch1)));
  ASSERT_TRUE(static_cast<bool>(link.initiator.mux.ResetChannel(*ch2, 7)));
  EXPECT_EQ(reason1, "peer_reset");
  EXPECT_EQ(reason2, "peer_reset: code 7");
  EXPECT_EQ(ChannelMux::PeerResetCode(reason1.c_str()), 1u);
  EXPECT_EQ(ChannelMux::PeerResetCode(reason2.c_str()), 7u);
  EXPECT_EQ(ChannelMux::PeerResetReason(7), ChannelMux::PeerResetReason(7)) << "interned: the pointer lasts";
  EXPECT_FALSE(ChannelMux::PeerResetCode("peer_close").has_value());
  EXPECT_FALSE(ChannelMux::PeerResetCode("peer_reset: code x").has_value());
  EXPECT_FALSE(ChannelMux::PeerResetCode(nullptr).has_value());
}

} // namespace
} // namespace pp::amp
