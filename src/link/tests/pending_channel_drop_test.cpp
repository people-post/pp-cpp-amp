#include "amp/L3/ChannelMux.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSessionAccess.h"
#include "support/mesh_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <memory>
#include <optional>
#include <string>
#include <vector>

// A link that drops tells every session bound to its mux that the channel ended, once, and none keeps the freed mux
// (v7.7.1): a session bound to a channel still opening (the peer has not acked it) and one bound to a channel not
// opened yet (bound before the peer's OPEN). ASan finds a session that calls into the mux after the link went.

namespace pbr::test {
namespace {

using pp::amp::ChannelMux;
using pp::amp::ChannelRoe;
using pp::amp::ChannelSession;
using pp::amp::ChannelState;
using pp::amp::ControlJsonChannelPolicy;
using pp::amp::LinkRoe;

std::unique_ptr<AmpMeshHarness> Harness() {
  EXPECT_GE(sodium_init(), 0);
  auto created = AmpMeshHarness::Create();
  EXPECT_TRUE(created.isOk());
  return std::move(created.value());
}

bool Associate(AmpMeshHarness& h) {
  bool done = false;
  bool ok = false;
  h.runtime_a->EnsureAssociation("b", [&](LinkRoe r) {
    done = true;
    ok = static_cast<bool>(r);
  });
  for (int i = 0; i < 500 && !done; ++i) {
    (void)h.runtime_a->Drive();
    (void)h.runtime_b->Drive();
  }
  return ok;
}

TEST(PendingChannelDropTest, ALinkDropEndsSessionsOnOpeningAndNotYetOpenedChannelsOnce) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoint("b", h->ma_b)));
  ASSERT_TRUE(Associate(*h));
  const auto link = rt.ConnectedLinkFor("b");
  ASSERT_TRUE(link.has_value());

  // Opened, and bound before the peer acks: B does not run until the link is gone.
  std::optional<uint32_t> opening;
  rt.OpenChannel("b", "/test/pending/1", ControlJsonChannelPolicy(), [&](ChannelRoe r) {
    if (r.isOk()) {
      opening = r.value();
    }
  });
  ASSERT_TRUE(opening.has_value());
  ASSERT_EQ(rt.GetChannelState(*link, *opening), ChannelState::Opening);
  std::vector<std::string> opening_ends;
  auto on_opening = rt.BindChannel(
      "b", *opening, ControlJsonChannelPolicy(), [](pp::Roe<std::vector<uint8_t>>) { return true; },
      [&](const pp::amp::ChannelEnd& end) { opening_ends.emplace_back(end.text); });
  ASSERT_NE(on_opening, nullptr);

  // Bound to the channel B opens next (A dialed: B's are even), before B opens it.
  constexpr uint32_t kNotOpenedYet = 2;
  ASSERT_EQ(rt.GetChannelState(*link, kNotOpenedYet), ChannelState::Closed) << "no record yet";
  std::vector<std::string> unopened_ends;
  auto unopened = rt.BindChannel(
      *link, kNotOpenedYet, ControlJsonChannelPolicy(), [](pp::Roe<std::vector<uint8_t>>) { return true; },
      [&](const pp::amp::ChannelEnd& end) { unopened_ends.emplace_back(end.text); });
  ASSERT_NE(unopened, nullptr);

  ASSERT_EQ(rt.RequestDropLink("b"), 1u);
  for (int i = 0; i < 10 && rt.ConnectedLinkFor("b"); ++i) {
    (void)rt.Drive(); // only A: the drop is A's alone, at its next walk
    h->clock->Advance(pp::amp::kDefaultHousekeepingInterval.count());
  }
  ASSERT_FALSE(rt.ConnectedLinkFor("b").has_value()) << "the link is gone, and its mux with it";

  EXPECT_EQ(opening_ends, std::vector<std::string>{ChannelMux::kLinkDroppedReason});
  EXPECT_EQ(unopened_ends, std::vector<std::string>{ChannelMux::kLinkDroppedReason})
      << "a session bound before its channel's OPEN hears the link drop";
  for (const auto& session : {on_opening, unopened}) {
    EXPECT_TRUE(session->IsClosed());
    EXPECT_EQ(pp::amp::ChannelSessionAccess::Mux(*session), nullptr) << "it forgot the freed mux";
    EXPECT_FALSE(session->Send(std::vector<uint8_t>{'x'})) << "a write reaches no freed mux";
  }
  for (int i = 0; i < 10; ++i) {
    (void)rt.Drive();
    (void)h->runtime_b->Drive();
  }
  on_opening.reset();
  unopened.reset(); // destroying them touches no freed mux (ASan)
  EXPECT_EQ(opening_ends.size(), 1u) << "told once";
  EXPECT_EQ(unopened_ends.size(), 1u) << "told once";
}

} // namespace
} // namespace pbr::test
