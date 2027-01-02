// A lossy channel's OPEN, sent again while no word comes back, and the OpenAck that answers each repeat (v10.5;
// docs/contracts/AMP-CHANNEL.md § A lossy channel's open). Two muxes on one link, the frames between them decoded,
// counted and lost on purpose.

#include "amp/L3/AmpChannelLimits.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelWire.h"
#include "amp_test_link.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace pp::amp {
namespace {

constexpr const char* kMedia = "/test/call-media/1.0.0";

ChannelPolicy Media() {
  ChannelPolicy policy;
  policy.cls = ChannelClass::Realtime;
  policy.max_message_bytes = AmpChannelLimits::kMaxCallMediaFrameBytes;
  return policy;
}

/** What one end sent, and which of its frames the test loses. */
struct End {
  std::vector<ChannelFrame> sent;
  /** Lose the next this many frames of a kind (OPEN, OpenAck); `silent` loses all. */
  int lose_opens = 0;
  int lose_acks = 0;
  bool silent = false;
  /** Run once a frame of this end's has been read at the other (within the send: a same-stack answer). */
  std::function<void(const ChannelFrame&)> after;

  size_t Count(const ChannelFrameType type, const std::optional<uint32_t> id = std::nullopt) const {
    size_t n = 0;
    for (const auto& f : sent) {
      if (f.header.frame_type == type && (!id || f.header.channel_id == *id)) {
        ++n;
      }
    }
    return n;
  }
};

/** A (the link's initiator) opens; B takes kMedia. Time moves only by Advance. */
struct Pair {
  std::unique_ptr<test::AmpTestLink> link;
  int64_t now = 10'000;
  End a;
  End b;
  int b_took = 0;
  std::optional<uint32_t> b_channel;
  int b_got = 0;
  int a_got = 0;

  ChannelMux& A() { return link->initiator.mux; }
  ChannelMux& B() { return link->responder.mux; }

  static std::unique_ptr<Pair> Make() {
    auto made = test::AmpTestLink::Create();
    if (!made) {
      return nullptr;
    }
    auto pair = std::make_unique<Pair>();
    pair->link = std::move(*made);
    Pair* p = pair.get();
    p->A().SetClock([p] { return p->now; });
    p->B().SetClock([p] { return p->now; });
    p->A().SetTransport([p](adp::QosClass, std::vector<uint8_t> wire) { return p->Cross(p->a, p->B(), wire); });
    p->B().SetTransport([p](adp::QosClass, std::vector<uint8_t> wire) { return p->Cross(p->b, p->A(), wire); });
    p->B().SetProtocolHandler(kMedia, [p](const uint32_t ch, const std::string&) {
      ++p->b_took;
      p->b_channel = ch;
      p->B().SetDataHandler(ch, [p](uint32_t, std::vector<uint8_t>) { ++p->b_got; });
    });
    return pair;
  }

  Roe<void> Cross(End& from, ChannelMux& to, const std::vector<uint8_t>& wire) {
    auto frame = ChannelWire::Decode(wire);
    if (!frame) {
      return frame.error();
    }
    from.sent.push_back(*frame);
    if (from.silent) {
      return Roe<void>();
    }
    if (frame->header.frame_type == ChannelFrameType::Open && from.lose_opens > 0) {
      --from.lose_opens;
      return Roe<void>();
    }
    if (frame->header.frame_type == ChannelFrameType::OpenAck && from.lose_acks > 0) {
      --from.lose_acks;
      return Roe<void>();
    }
    (void)to.OnFrameInbound(wire);
    if (from.after) {
      from.after(*frame);
    }
    return Roe<void>();
  }

  void Advance(const int64_t ms) {
    for (int64_t t = 0; t < ms; t += 10) {
      now += 10;
      A().Tick(now);
      B().Tick(now);
    }
  }

  /** Time until A's channel `id` is Open, in 10 ms steps; nullopt if not within `budget_ms`. */
  std::optional<int64_t> UntilOpen(const uint32_t id, const int64_t budget_ms) {
    for (int64_t t = 0; t <= budget_ms; t += 10) {
      if (A().State(id) == ChannelState::Open) {
        return t;
      }
      Advance(10);
    }
    return std::nullopt;
  }
};

// One OPEN lost: the opener sends it again 250 ms on, and the channel opens. So it does with a receiver before v10.5:
// the opener's resend alone does it.
TEST(ControlResendTest, AnOpenLostOnceIsSentAgainAndTheChannelOpens) {
  for (const bool receiver_resends : {true, false}) {
    auto p = Pair::Make();
    ASSERT_TRUE(p);
    p->B().SetControlResendForTest(receiver_resends);
    p->a.lose_opens = 1;
    auto id = p->A().OpenOutbound(kMedia, Media());
    ASSERT_TRUE(static_cast<bool>(id));
    EXPECT_EQ(p->b_took, 0) << "lost";
    const auto took = p->UntilOpen(*id, 15'000);
    ASSERT_TRUE(took.has_value()) << receiver_resends;
    EXPECT_EQ(*took, 250) << receiver_resends;
    EXPECT_EQ(p->b_took, 1);
    EXPECT_EQ(p->a.Count(ChannelFrameType::Open, *id), 2U);
    p->Advance(10'000);
    EXPECT_EQ(p->a.Count(ChannelFrameType::Open, *id), 2U) << "no more once it opened";
  }
}

// One OpenAck lost: the opener's OPEN sent again 250 ms on meets the receiver's answer, and the channel opens. The
// receiver keeps no schedule: an opener before v10.5 (it sends its OPEN once) gets no second OpenAck, and its channel
// stays opening.
TEST(ControlResendTest, AnOpenAckLostOnceIsAnsweredAtTheOpenersRepeat) {
  for (const bool opener_new : {true, false}) {
    auto p = Pair::Make();
    ASSERT_TRUE(p);
    p->A().SetControlResendForTest(opener_new);
    p->b.lose_acks = 1;
    auto id = p->A().OpenOutbound(kMedia, Media());
    ASSERT_TRUE(static_cast<bool>(id));
    EXPECT_EQ(p->b_took, 1);
    EXPECT_EQ(p->A().State(*id), ChannelState::Opening) << "lost";
    const auto took = p->UntilOpen(*id, 15'000);
    if (opener_new) {
      ASSERT_TRUE(took.has_value());
      EXPECT_EQ(*took, 250);
      EXPECT_EQ(p->a.Count(ChannelFrameType::Open, *id), 2U);
      EXPECT_EQ(p->b.Count(ChannelFrameType::OpenAck, *id), 2U) << "the first and the answer";
    } else {
      EXPECT_FALSE(took.has_value());
      EXPECT_EQ(p->a.Count(ChannelFrameType::Open, *id), 1U);
      EXPECT_EQ(p->b.Count(ChannelFrameType::OpenAck, *id), 1U) << "no schedule at the receiver";
    }
    EXPECT_FALSE(p->B().NextTickDueMs(p->now).has_value());
  }
}

// One OpenAck lost, and a receiver before v10.5 (it answers once, and a repeat of the same OPEN not at all): the
// receiver's first frame on the channel opens it, at once, and what it sent is read. With nothing from the receiver,
// the channel stays opening (the opener's resends, 5 at most, go unanswered), as before v10.5.
TEST(ControlResendTest, ThePeersFirstFrameOpensAChannelWhoseOpenAckIsLost) {
  for (const bool receiver_sends : {true, false}) {
    auto p = Pair::Make();
    ASSERT_TRUE(p);
    p->B().SetControlResendForTest(false);
    p->b.lose_acks = 1;
    auto id = p->A().OpenOutbound(kMedia, Media());
    ASSERT_TRUE(static_cast<bool>(id));
    ASSERT_TRUE(p->b_channel.has_value());
    p->A().SetDataHandler(*id, [&p](uint32_t, std::vector<uint8_t>) { ++p->a_got; });
    if (receiver_sends) {
      ASSERT_TRUE(static_cast<bool>(p->B().SendData(*p->b_channel, std::vector<uint8_t>(20, 2))));
      EXPECT_EQ(p->A().State(*id), ChannelState::Open) << "at once";
      EXPECT_EQ(p->a_got, 1);
      p->Advance(10'000);
      EXPECT_EQ(p->a.Count(ChannelFrameType::Open, *id), 1U) << "no resend once open";
    } else {
      p->Advance(15'000);
      EXPECT_EQ(p->A().State(*id), ChannelState::Opening);
      EXPECT_EQ(p->a.Count(ChannelFrameType::Open, *id), 6U) << "the first and 5 more";
      EXPECT_EQ(p->b_took, 1) << "a repeat is not taken again";
      EXPECT_EQ(p->b.Count(ChannelFrameType::OpenAck, *id), 1U) << "nor answered";
    }
  }
}

// A message of the receiver's in fragments opens it the same, and is read whole.
TEST(ControlResendTest, APeersFragmentOpensAChannelWhoseOpenAckIsLost) {
  auto p = Pair::Make();
  ASSERT_TRUE(p);
  p->B().SetControlResendForTest(false);
  p->b.lose_acks = 1;
  auto id = p->A().OpenOutbound(kMedia, Media());
  ASSERT_TRUE(static_cast<bool>(id));
  ASSERT_TRUE(p->b_channel.has_value());
  std::vector<uint8_t> got;
  p->A().SetDataHandler(*id, [&got](uint32_t, std::vector<uint8_t> payload) { got = std::move(payload); });
  const std::vector<uint8_t> large(5000, 3);
  ASSERT_TRUE(static_cast<bool>(p->B().SendData(*p->b_channel, large)));
  ASSERT_GT(p->b.Count(ChannelFrameType::Frag, *p->b_channel), 1U) << "in fragments";
  EXPECT_EQ(p->A().State(*id), ChannelState::Open);
  EXPECT_EQ(got, large);
}

// What of the receiver's does not open it: a CLOSE first leaves it opening (held, as before v10.5); a RESET first ends
// it; a refusing OpenAck after a frame opened it ends it.
TEST(ControlResendTest, OnlyAFrameWithDataOpensAndARefusalAfterItEndsTheChannel) {
  for (const int kind : {0, 1, 2}) { // 0 CLOSE first; 1 RESET first; 2 DATA, then a refusing OpenAck
    std::optional<std::string> ended;
    auto p = Pair::Make();
    ASSERT_TRUE(p);
    p->B().SetControlResendForTest(false);
    p->b.lose_acks = 1;
    auto id = p->A().OpenOutbound(kMedia, Media());
    ASSERT_TRUE(static_cast<bool>(id));
    ASSERT_TRUE(p->b_channel.has_value());
    p->A().SetTerminalHandler(*id, [&ended](uint32_t, const std::string& why) { ended = why; });
    if (kind == 0) {
      ASSERT_TRUE(static_cast<bool>(p->B().CloseChannel(*p->b_channel)));
      EXPECT_EQ(p->A().State(*id), ChannelState::Opening) << "a CLOSE opens nothing";
      EXPECT_FALSE(ended.has_value());
    } else if (kind == 1) {
      ASSERT_TRUE(static_cast<bool>(p->B().ResetChannel(*p->b_channel)));
      EXPECT_EQ(p->A().State(*id), ChannelState::Closed) << "a RESET ends it";
      EXPECT_TRUE(ended.has_value());
    } else {
      ASSERT_TRUE(static_cast<bool>(p->B().SendData(*p->b_channel, std::vector<uint8_t>(20, 2))));
      ASSERT_EQ(p->A().State(*id), ChannelState::Open);
      ChannelFrame refusal;
      refusal.header.frame_type = ChannelFrameType::OpenAck;
      refusal.header.channel_id = *id;
      refusal.open_ack_result = ChannelMux::kOpenAckNoHandler;
      auto wire = ChannelWire::Encode(refusal);
      ASSERT_TRUE(static_cast<bool>(wire));
      (void)p->A().OnFrameInbound(*wire);
      EXPECT_EQ(p->A().State(*id), ChannelState::Closed) << "the refusal ends it";
      ASSERT_TRUE(ended.has_value());
    }
  }
}

// OpenAck lost and the receiver sending at once (2000 frames, more than a channel may hold): the first opens the
// channel and every one is read; nothing waits, and the channel is not reset.
TEST(ControlResendTest, NothingIsHeldForAChannelThePeersFrameOpened) {
  std::optional<std::string> ended;
  auto p = Pair::Make();
  ASSERT_TRUE(p);
  p->B().SetControlResendForTest(false);
  p->b.lose_acks = 1;
  auto id = p->A().OpenOutbound(kMedia, Media());
  ASSERT_TRUE(static_cast<bool>(id));
  ASSERT_TRUE(p->b_channel.has_value());
  p->A().SetTerminalHandler(*id, [&ended](uint32_t, const std::string& why) { ended = why; });
  p->A().SetDataHandler(*id, [&p](uint32_t, std::vector<uint8_t>) { ++p->a_got; });
  for (int i = 0; i < 2000; ++i) {
    ASSERT_TRUE(static_cast<bool>(p->B().SendData(*p->b_channel, std::vector<uint8_t>(20, 2))));
  }
  EXPECT_EQ(p->A().State(*id), ChannelState::Open);
  EXPECT_EQ(p->a_got, 2000);
  EXPECT_FALSE(ended.has_value());
}

// A peer that answers nothing: the OPEN goes 6 times (250, 500, 1000, 2000 and 4000 ms apart), then never again, and
// nothing is due.
TEST(ControlResendTest, AnOpenNobodyAnswersGoesSixTimesAtMost) {
  auto p = Pair::Make();
  ASSERT_TRUE(p);
  p->a.silent = true;
  auto id = p->A().OpenOutbound(kMedia, Media());
  ASSERT_TRUE(static_cast<bool>(id));
  std::vector<int64_t> at;
  for (int64_t t = 0; t <= 60'000; t += 10) {
    const size_t before = p->a.Count(ChannelFrameType::Open, *id);
    p->Advance(10);
    if (p->a.Count(ChannelFrameType::Open, *id) > before) {
      at.push_back(t + 10);
    }
  }
  EXPECT_EQ(p->a.Count(ChannelFrameType::Open, *id), 6U);
  EXPECT_EQ(at, (std::vector<int64_t>{250, 750, 1750, 3750, 7750}));
  EXPECT_FALSE(p->A().NextTickDueMs(p->now).has_value()) << "no timer left";
}

// Every lossy channel opening at an id of the opener's range is sent again, 5 times at most: n opening toward a peer
// that answers nothing send n + 5n OPENs. Tried at 0, 1, 4 and 255 opens. A receiver whose answers are all lost sends
// as many OpenAcks: the first, and one for each repeat.
TEST(ControlResendTest, EachOpeningLossyChannelIsSentAgainFiveTimesAtMost) {
  for (const int opens : {0, 1, 4, 255}) {
    const auto all = static_cast<size_t>(opens) * 6;
    {
      auto p = Pair::Make();
      ASSERT_TRUE(p);
      p->a.silent = true;
      for (int i = 0; i < opens; ++i) {
        ASSERT_TRUE(static_cast<bool>(p->A().OpenOutbound(kMedia, Media())));
      }
      p->Advance(60'000);
      EXPECT_EQ(p->a.Count(ChannelFrameType::Open), all) << opens;
    }
    {
      auto p = Pair::Make();
      ASSERT_TRUE(p);
      p->b.silent = true;
      for (int i = 0; i < opens; ++i) {
        ASSERT_TRUE(static_cast<bool>(p->A().OpenOutbound(kMedia, Media())));
      }
      p->Advance(60'000);
      EXPECT_EQ(p->b_took, opens);
      EXPECT_EQ(p->b.Count(ChannelFrameType::OpenAck), all) << opens;
    }
  }
}

// Channels the opener only reads from take nothing at the receiver: with 4 of them open, a 5th whose OpenAck is lost
// opens at the answer to its repeat, and the receiver's own open whose OPEN is lost opens at its resend.
TEST(ControlResendTest, QuietChannelsLeaveEveryOtherOpenItsRecovery) {
  auto p = Pair::Make();
  ASSERT_TRUE(p);
  for (int i = 0; i < 4; ++i) {
    auto quiet = p->A().OpenOutbound(kMedia, Media());
    ASSERT_TRUE(static_cast<bool>(quiet));
    ASSERT_EQ(p->A().State(*quiet), ChannelState::Open);
  }
  p->b.lose_acks = 1;
  auto fifth = p->A().OpenOutbound(kMedia, Media());
  ASSERT_TRUE(static_cast<bool>(fifth));
  EXPECT_EQ(p->UntilOpen(*fifth, 15'000), std::optional<int64_t>(250));
  p->A().SetProtocolHandler(kMedia, [](uint32_t, const std::string&) {});
  p->b.lose_opens = 1;
  auto own = p->B().OpenOutbound(kMedia, Media());
  ASSERT_TRUE(static_cast<bool>(own));
  p->Advance(300);
  EXPECT_EQ(p->B().State(*own), ChannelState::Open);
}

// A Reliable channel's OPEN and OpenAck go once here (the link's reliable path resends them), and so does an open at a
// fixed id (channel 0, the capability channel, is the one).
TEST(ControlResendTest, AReliableOpenAndAnOpenAtAFixedIdGoOnce) {
  auto p = Pair::Make();
  ASSERT_TRUE(p);
  p->a.silent = true;
  auto reliable = p->A().OpenOutbound("/test/chat/1.0.0", ControlJsonChannelPolicy());
  auto fixed = p->A().OpenOutbound(kMedia, Media(), /*fixed_id=*/41);
  ASSERT_TRUE(static_cast<bool>(reliable) && static_cast<bool>(fixed));
  p->Advance(30'000);
  EXPECT_EQ(p->a.Count(ChannelFrameType::Open, *reliable), 1U);
  EXPECT_EQ(p->a.Count(ChannelFrameType::Open, 41), 1U);
  EXPECT_FALSE(p->A().NextTickDueMs(p->now).has_value());
}

// A channel that ends while its OPEN, or its OpenAck, is in its resends: nothing more is sent, and no timer is left.
// The receiver's CLOSE (lost here) ends its resends as its RESET does.
TEST(ControlResendTest, AChannelThatEndsSendsNoMoreOpensOrOpenAcks) {
  for (const int kind : {0, 1, 2}) { // 0 the opener resets; 1 the receiver resets; 2 the receiver closes
    auto p = Pair::Make();
    ASSERT_TRUE(p);
    const bool opener = kind == 0;
    (opener ? p->a : p->b).silent = true;
    auto id = p->A().OpenOutbound(kMedia, Media());
    ASSERT_TRUE(static_cast<bool>(id));
    p->Advance(300);
    const ChannelFrameType type = opener ? ChannelFrameType::Open : ChannelFrameType::OpenAck;
    End& end = opener ? p->a : p->b;
    ASSERT_EQ(end.Count(type, *id), 2U) << kind;
    ChannelMux& mux = opener ? p->A() : p->B();
    ASSERT_TRUE(static_cast<bool>(kind == 2 ? mux.CloseChannel(*id) : mux.ResetChannel(*id)));
    p->Advance(10);
    EXPECT_FALSE(mux.NextTickDueMs(p->now).has_value()) << kind;
    p->Advance(30'000);
    EXPECT_EQ(end.Count(type, *id), 2U) << kind;
  }
}

// A link that goes (its mux detaches every channel) sends no OPEN and no OpenAck after, at either end, and leaves no
// timer.
TEST(ControlResendTest, ALinkThatGoesSendsNoMoreOpensOrOpenAcks) {
  auto p = Pair::Make();
  ASSERT_TRUE(p);
  p->b.silent = true; // A keeps opening; B keeps answering
  auto id = p->A().OpenOutbound(kMedia, Media());
  ASSERT_TRUE(static_cast<bool>(id));
  ASSERT_EQ(p->b_took, 1);
  p->Advance(300);
  ASSERT_EQ(p->a.Count(ChannelFrameType::Open, *id), 2U);
  ASSERT_EQ(p->b.Count(ChannelFrameType::OpenAck, *id), 2U);
  for (auto& notice : p->A().DetachAllChannels()) {
    notice();
  }
  for (auto& notice : p->B().DetachAllChannels()) {
    notice();
  }
  EXPECT_FALSE(p->A().NextTickDueMs(p->now).has_value()) << "at once";
  EXPECT_FALSE(p->B().NextTickDueMs(p->now).has_value()) << "at once";
  p->Advance(30'000);
  EXPECT_EQ(p->a.Count(ChannelFrameType::Open, *id), 2U);
  EXPECT_EQ(p->b.Count(ChannelFrameType::OpenAck, *id), 2U);
  EXPECT_FALSE(p->A().NextTickDueMs(p->now).has_value());
  EXPECT_FALSE(p->B().NextTickDueMs(p->now).has_value());
}

// An OpenAck behind the opener's close (the answer to a repeat, crossing the CLOSE; or the first, late) finds the
// channel closing: it stays closing, a DATA after it is not read, and it is not counted open. So too for a channel the
// peer's frame opened.
TEST(ControlResendTest, AnOpenAckAfterACloseLeavesTheChannelClosing) {
  for (const bool by_frame : {false, true}) {
    auto p = Pair::Make();
    ASSERT_TRUE(p);
    if (by_frame) {
      p->b.lose_acks = 1;
    }
    auto id = p->A().OpenOutbound(kMedia, Media());
    ASSERT_TRUE(static_cast<bool>(id));
    ASSERT_TRUE(p->b_channel.has_value());
    p->A().SetDataHandler(*id, [&p](uint32_t, std::vector<uint8_t>) { ++p->a_got; });
    if (by_frame) {
      ASSERT_TRUE(static_cast<bool>(p->B().SendData(*p->b_channel, std::vector<uint8_t>(20, 2))));
      ASSERT_EQ(p->a_got, 1);
    }
    ASSERT_EQ(p->A().State(*id), ChannelState::Open) << by_frame;
    p->a.silent = true; // A's CLOSE is lost
    ASSERT_TRUE(static_cast<bool>(p->A().CloseChannel(*id)));
    ChannelFrame ack;
    ack.header.frame_type = ChannelFrameType::OpenAck;
    ack.header.channel_id = *id;
    auto wire = ChannelWire::Encode(ack);
    ASSERT_TRUE(static_cast<bool>(wire));
    (void)p->A().OnFrameInbound(*wire);
    EXPECT_EQ(p->A().State(*id), ChannelState::Closing) << by_frame;
    ASSERT_TRUE(static_cast<bool>(p->B().SendData(*p->b_channel, std::vector<uint8_t>(20, 3))));
    EXPECT_EQ(p->a_got, by_frame ? 1 : 0) << by_frame << ": not read";
    std::unordered_map<std::string, size_t> open;
    p->A().CountOpenChannels(open);
    EXPECT_EQ(open[kMedia], 0U) << by_frame;
  }
}

// A receiver whose channel ends within its OpenAck's send (a same-stack answer: the opener's RESET) does not tell its
// protocol handler of it.
TEST(ControlResendTest, AChannelThatEndsWithinItsOpenAcksSendIsNotHandedOn) {
  auto p = Pair::Make();
  ASSERT_TRUE(p);
  p->b.after = [&p](const ChannelFrame& frame) {
    if (frame.header.frame_type == ChannelFrameType::OpenAck) {
      (void)p->A().ResetChannel(frame.header.channel_id);
    }
  };
  auto id = p->A().OpenOutbound(kMedia, Media());
  ASSERT_TRUE(static_cast<bool>(id));
  EXPECT_EQ(p->B().State(*id), ChannelState::Closed);
  EXPECT_EQ(p->b_took, 0);
  p->Advance(10'000);
  EXPECT_EQ(p->b.Count(ChannelFrameType::OpenAck, *id), 1U);
}

// A repeat of an OPEN whose channel the receiver ended (its RESET lost on the way): a receiver of this release gives it
// no answer and takes no channel (the opener stays opening). One before v10.5 has no "ended here" guard: it takes the
// repeat as a new open and answers it, as it takes an OPEN the network delivers late. Both ends then hold the channel
// open: the opener its first, the receiver a second one at the same id.
TEST(ControlResendTest, ARepeatOfAnOpenAfterItsChannelEndedAtAReceiverOfEachRelease) {
  for (const bool receiver_new : {true, false}) {
    auto p = Pair::Make();
    ASSERT_TRUE(p);
    p->B().SetControlResendForTest(receiver_new);
    p->b.lose_acks = 1;
    auto id = p->A().OpenOutbound(kMedia, Media());
    ASSERT_TRUE(static_cast<bool>(id));
    ASSERT_EQ(p->b_took, 1);
    p->b.silent = true; // B's RESET is lost
    ASSERT_TRUE(static_cast<bool>(p->B().ResetChannel(*id)));
    p->b.silent = false;
    p->Advance(10'000);
    if (receiver_new) {
      EXPECT_EQ(p->b_took, 1) << "not taken again";
      EXPECT_EQ(p->b.Count(ChannelFrameType::OpenAck, *id), 1U) << "not answered";
      EXPECT_EQ(p->B().State(*id), ChannelState::Closed);
      EXPECT_EQ(p->A().State(*id), ChannelState::Opening);
    } else {
      EXPECT_EQ(p->b_took, 2) << "taken as new";
      EXPECT_EQ(p->B().State(*id), ChannelState::Open);
      EXPECT_EQ(p->A().State(*id), ChannelState::Open);
    }
  }
}

// The OpenAck lost, the receiver sends a DATA and then its CLOSE, and the CLOSE arrives first: it waits (a CLOSE opens
// nothing). The DATA then opens the channel and is read, before the CLOSE that came behind it in the receiver's order.
TEST(ControlResendTest, AReceiversCloseAheadOfItsOpeningDataLetsTheDataBeReadFirst) {
  std::optional<std::string> ended;
  auto p = Pair::Make();
  ASSERT_TRUE(p);
  p->b.lose_acks = 1;
  auto id = p->A().OpenOutbound(kMedia, Media());
  ASSERT_TRUE(static_cast<bool>(id));
  ASSERT_TRUE(p->b_channel.has_value());
  p->A().SetDataHandler(*id, [&p](uint32_t, std::vector<uint8_t>) { ++p->a_got; });
  p->A().SetTerminalHandler(*id, [&ended](uint32_t, const std::string& why) { ended = why; });
  p->b.silent = true; // taken here, and handed over below in the other order
  const size_t before = p->b.sent.size();
  ASSERT_TRUE(static_cast<bool>(p->B().SendData(*p->b_channel, std::vector<uint8_t>(20, 2))));
  ASSERT_TRUE(static_cast<bool>(p->B().CloseChannel(*p->b_channel)));
  ASSERT_EQ(p->b.sent.size(), before + 2);
  const ChannelFrame data = p->b.sent[before];
  const ChannelFrame close = p->b.sent[before + 1];
  ASSERT_EQ(data.header.frame_type, ChannelFrameType::Data);
  ASSERT_EQ(close.header.frame_type, ChannelFrameType::Close);
  for (const ChannelFrame* frame : {&close, &data}) {
    auto wire = ChannelWire::Encode(*frame);
    ASSERT_TRUE(static_cast<bool>(wire));
    (void)p->A().OnFrameInbound(*wire);
    if (frame == &close) {
      EXPECT_EQ(p->A().State(*id), ChannelState::Opening);
      EXPECT_FALSE(ended.has_value());
    }
  }
  EXPECT_EQ(p->a_got, 1) << "the DATA read";
  EXPECT_EQ(p->A().State(*id), ChannelState::Closed) << "then the CLOSE";
  EXPECT_EQ(ended.value_or(""), "peer_close");
}

// The mux asks for a tick when each resend is due: 250 ms after the OPEN, then at each doubled wait; after the last,
// nothing.
TEST(ControlResendTest, EachResendIsDueAtItsTime) {
  auto p = Pair::Make();
  ASSERT_TRUE(p);
  p->a.silent = true;
  const int64_t opened = p->now;
  auto id = p->A().OpenOutbound(kMedia, Media());
  ASSERT_TRUE(static_cast<bool>(id));
  for (const int64_t at : {250, 750, 1750, 3750, 7750}) {
    const auto due = p->A().NextTickDueMs(p->now);
    ASSERT_TRUE(due.has_value()) << at;
    EXPECT_EQ(*due, opened + at);
    const size_t sent = p->a.Count(ChannelFrameType::Open, *id);
    p->now = *due;
    p->A().Tick(p->now);
    EXPECT_EQ(p->a.Count(ChannelFrameType::Open, *id), sent + 1) << at;
  }
  EXPECT_FALSE(p->A().NextTickDueMs(p->now).has_value());
}

// The peer's DATA ahead of a lost OpenAck opens neither a Reliable channel nor one opened at a fixed id: each waits for
// its OpenAck, the DATA held.
TEST(ControlResendTest, APeersDataOpensNoReliableChannelAndNoneAtAFixedId) {
  for (const bool reliable : {true, false}) {
    auto p = Pair::Make();
    ASSERT_TRUE(p);
    p->B().SetControlResendForTest(false);
    p->b.lose_acks = 1;
    ChannelPolicy policy = reliable ? ControlJsonChannelPolicy() : Media();
    policy.read_once = false;
    auto id = reliable ? p->A().OpenOutbound(kMedia, policy) : p->A().OpenOutbound(kMedia, policy, /*fixed_id=*/41);
    ASSERT_TRUE(static_cast<bool>(id));
    ASSERT_TRUE(p->b_channel.has_value()) << reliable;
    p->A().SetDataHandler(*id, [&p](uint32_t, std::vector<uint8_t>) { ++p->a_got; });
    ASSERT_TRUE(static_cast<bool>(p->B().SendData(*p->b_channel, std::vector<uint8_t>(20, 2))));
    EXPECT_EQ(p->A().State(*id), ChannelState::Opening) << reliable;
    EXPECT_EQ(p->a_got, 0) << reliable;
  }
}

/** The OPEN of channel `id` as A sent it, handed to B again `times` times; the OpenAcks B sends for them. */
size_t RepeatOpen(Pair& p, const uint32_t id, const int times) {
  const ChannelFrame* open = nullptr;
  for (const auto& f : p.a.sent) {
    if (f.header.frame_type == ChannelFrameType::Open && f.header.channel_id == id) {
      open = &f;
    }
  }
  if (!open) {
    return 0;
  }
  auto wire = ChannelWire::Encode(*open);
  if (!wire) {
    return 0;
  }
  const size_t before = p.b.Count(ChannelFrameType::OpenAck, id);
  for (int i = 0; i < times; ++i) {
    (void)p.B().OnFrameInbound(*wire);
  }
  return p.b.Count(ChannelFrameType::OpenAck, id) - before;
}

// The receiver answers a repeat of an OPEN whose lossy channel is open here with its OpenAck, at most 5 times a
// channel; past that, nothing. The answers take nothing from the open budget: a new OPEN after them is taken, with no
// budget and with room for one.
TEST(ControlResendTest, ARepeatOfAnOpenIsAnsweredAtMostFiveTimesAChannel) {
  for (const uint32_t budget : {0U, 2U}) {
    for (const int repeats : {0, 5, 6, 255}) {
      auto p = Pair::Make();
      ASSERT_TRUE(p);
      p->B().SetOpenBudget(OpenBudget{.per_window = budget, .window_ms = 60'000});
      auto id = p->A().OpenOutbound(kMedia, Media());
      ASSERT_TRUE(static_cast<bool>(id));
      ASSERT_EQ(p->A().State(*id), ChannelState::Open);
      EXPECT_EQ(RepeatOpen(*p, *id, repeats), static_cast<size_t>(std::min(repeats, 5))) << repeats;
      auto next = p->A().OpenOutbound(kMedia, Media());
      ASSERT_TRUE(static_cast<bool>(next));
      EXPECT_EQ(p->A().State(*next), ChannelState::Open) << budget << " " << repeats << ": taken";
      EXPECT_EQ(p->b_took, 2);
    }
  }
}

// A repeat meets the receiver's record: open, one OpenAck; closing (its CLOSE lost), none; ended here, none (the
// guard); an OPEN of a Reliable channel, none; a lossy one at a fixed id, one, as any (its opener sends it once). An
// OPEN the receiver refused left no record: its repeat is a new OPEN, refused again (a lost refusal is sent again), and
// under the open budget as any new OPEN.
TEST(ControlResendTest, ARepeatOfAnOpenIsAnsweredOnlyWhileItsLossyChannelIsOpenHere) {
  {
    auto p = Pair::Make();
    ASSERT_TRUE(p);
    auto id = p->A().OpenOutbound(kMedia, Media());
    ASSERT_TRUE(static_cast<bool>(id));
    EXPECT_EQ(RepeatOpen(*p, *id, 1), 1U) << "open";
    p->b.silent = true;
    ASSERT_TRUE(static_cast<bool>(p->B().CloseChannel(*id)));
    EXPECT_EQ(RepeatOpen(*p, *id, 1), 0U) << "closing";
    ASSERT_TRUE(static_cast<bool>(p->B().ResetChannel(*id)));
    EXPECT_EQ(RepeatOpen(*p, *id, 1), 0U) << "ended here";
    EXPECT_EQ(p->b_took, 1);
  }
  {
    auto p = Pair::Make();
    ASSERT_TRUE(p);
    auto reliable = p->A().OpenOutbound(kMedia, ControlJsonChannelPolicy());
    auto fixed = p->A().OpenOutbound(kMedia, Media(), /*fixed_id=*/41);
    ASSERT_TRUE(static_cast<bool>(reliable) && static_cast<bool>(fixed));
    EXPECT_EQ(RepeatOpen(*p, *reliable, 1), 0U) << "Reliable";
    EXPECT_EQ(RepeatOpen(*p, *fixed, 1), 1U) << "a fixed id open here is answered as any";
  }
  for (const uint32_t budget : {0U, 1U}) {
    auto p = Pair::Make();
    ASSERT_TRUE(p);
    p->B().SetRefuseUnhandledOpens(true);
    p->B().SetOpenBudget(OpenBudget{.per_window = budget, .window_ms = 60'000});
    p->b.lose_acks = 1; // the refusal is lost
    auto id = p->A().OpenOutbound("/test/nobody/1.0.0", Media());
    ASSERT_TRUE(static_cast<bool>(id));
    ASSERT_EQ(p->A().State(*id), ChannelState::Opening);
    p->Advance(300);
    EXPECT_EQ(p->A().State(*id), ChannelState::Closed) << budget << ": refused again";
    EXPECT_EQ(p->b.sent.back().open_ack_result,
              budget == 0 ? ChannelMux::kOpenAckNoHandler : ChannelMux::kOpenAckTooManyChannels)
        << budget;
  }
}

// A peer's OPEN at an id this end opened is not answered: only a channel the peer opened is.
TEST(ControlResendTest, AnOpenAtAnIdOpenedHereIsNotAnswered) {
  auto p = Pair::Make();
  ASSERT_TRUE(p);
  auto id = p->A().OpenOutbound(kMedia, Media());
  ASSERT_TRUE(static_cast<bool>(id));
  const ChannelFrame* open = nullptr;
  for (const auto& f : p->a.sent) {
    if (f.header.frame_type == ChannelFrameType::Open) {
      open = &f;
    }
  }
  ASSERT_NE(open, nullptr);
  auto wire = ChannelWire::Encode(*open);
  ASSERT_TRUE(static_cast<bool>(wire));
  const size_t before = p->a.Count(ChannelFrameType::OpenAck);
  (void)p->A().OnFrameInbound(*wire);
  EXPECT_EQ(p->a.Count(ChannelFrameType::OpenAck), before);
}

} // namespace
} // namespace pp::amp
