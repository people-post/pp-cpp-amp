#include "amp/L1/Clock.h"
#include "amp/L1/Endpoint.h"
#include "amp/L1/MemoryDatagramIo.h"
#include "amp/link/AmpRuntime.h"
#include "crypto/MlDsa.h"
#include "support/mesh_harness_support.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <memory>
#include <string>
#include <vector>

// The runtime checks its own UDP socket (AmpRuntime::CheckSocket, v7.4): a probe to its own port, a reopen on that
// port when nothing arrives, the links probed; a receive error starts a check by itself, now and then.

namespace pbr::test {
namespace {

using pp::adp::IpEndpoint;
using pp::amp::SocketCheck;
using pp::amp::SocketCheckReason;

/** A socket that can go dead (sends vanish), fail its receives, and be reopened (or refuse to be). */
class FlakyIo final : public pp::adp::DatagramIo {
public:
  explicit FlakyIo(std::shared_ptr<pp::adp::MemoryDatagramIo> inner) : inner_(std::move(inner)) {}

  bool dead = false;
  bool fail_receives = false;
  bool reopen_fails = false;
  int reopens = 0;

  pp::Roe<void> SendTo(const IpEndpoint& peer, std::span<const uint8_t> datagram) override {
    if (dead) {
      return {}; // the kernel took it; nothing will arrive
    }
    return inner_->SendTo(peer, datagram);
  }
  pp::Roe<std::optional<std::pair<IpEndpoint, std::vector<uint8_t>>>> RecvFrom() override {
    if (fail_receives) {
      return pp::Error("recvfrom: Socket is not connected");
    }
    if (dead) {
      return std::optional<std::pair<IpEndpoint, std::vector<uint8_t>>>{};
    }
    return inner_->RecvFrom();
  }
  IpEndpoint LocalEndpoint() const override { return inner_->LocalEndpoint(); }
  pp::Roe<void> Reopen() override {
    if (reopen_fails) {
      return pp::Error("bind: Address already in use");
    }
    ++reopens;
    dead = false;
    fail_receives = false;
    return {};
  }

private:
  std::shared_ptr<pp::adp::MemoryDatagramIo> inner_;
};

struct Node {
  std::shared_ptr<pp::adp::VirtualClock> clock = std::make_shared<pp::adp::VirtualClock>(1'000'000);
  std::shared_ptr<pp::adp::MemoryDatagramHub> hub = pp::adp::MemoryDatagramIo::MakeHub();
  std::shared_ptr<FlakyIo> io =
      std::make_shared<FlakyIo>(std::make_shared<pp::adp::MemoryDatagramIo>(hub, IpEndpoint::V4(10, 0, 0, 1, 1000)));
  std::unique_ptr<pp::adp::Endpoint> endpoint = std::make_unique<pp::adp::Endpoint>(io, clock);
  std::unique_ptr<pp::amp::AmpRuntime> runtime;
  std::shared_ptr<std::vector<SocketCheck>> checks = std::make_shared<std::vector<SocketCheck>>();

  Node() {
    EXPECT_GE(sodium_init(), 0);
    auto keys = pp::crypto::MlDsa::GenerateKeyPair();
    EXPECT_TRUE(keys);
    pp::amp::MshIdentity identity;
    identity.ml_dsa_secret_key = std::move(keys->secret_key);
    identity.ml_dsa_public_key = std::move(keys->public_key);
    auto peer_id = DeriveTestPeerId(identity.ml_dsa_public_key);
    EXPECT_TRUE(peer_id);
    runtime = std::make_unique<pp::amp::AmpRuntime>(*endpoint, std::move(identity), peer_id.valueOr("QmLab"),
                                                    AmpMeshTestLinkConfig());
    runtime->Start();
    runtime->SetSocketCheckObserver([checks = checks](const SocketCheck& check) { checks->push_back(check); });
  }

  /** Drive, the virtual clock 10 ms a round, for `ms`. */
  void Run(const int64_t ms) {
    for (int64_t t = 0; t < ms; t += 10) {
      runtime->Drive();
      clock->Advance(10);
    }
  }
};

TEST(SocketCheckTest, ALiveSocketAnswersTheFirstProbe) {
  Node n;
  n.runtime->CheckSocket(SocketCheckReason::Requested);
  n.Run(500);
  ASSERT_EQ(n.checks->size(), 1u);
  const SocketCheck& check = (*n.checks)[0];
  EXPECT_EQ(check.reason, SocketCheckReason::Requested);
  EXPECT_TRUE(check.was_alive);
  EXPECT_TRUE(check.alive);
  EXPECT_FALSE(check.reopened);
  EXPECT_EQ(n.io->reopens, 0);
}

TEST(SocketCheckTest, ADeadSocketIsReopenedOnItsPortAndThenAnswers) {
  Node n;
  n.io->dead = true;
  n.runtime->CheckSocket(SocketCheckReason::NetworkChange);
  n.Run(3000);
  ASSERT_EQ(n.checks->size(), 1u);
  const SocketCheck& check = (*n.checks)[0];
  EXPECT_FALSE(check.was_alive);
  EXPECT_TRUE(check.reopened);
  EXPECT_TRUE(check.alive);
  EXPECT_NE(check.error.find("nothing received"), std::string::npos) << check.error;
  EXPECT_EQ(n.io->reopens, 1);
}

TEST(SocketCheckTest, AReopenThatFailsSaysSo) {
  Node n;
  n.io->dead = true;
  n.io->reopen_fails = true;
  n.runtime->CheckSocket(SocketCheckReason::Requested);
  n.Run(3000);
  ASSERT_EQ(n.checks->size(), 1u);
  EXPECT_FALSE((*n.checks)[0].alive);
  EXPECT_FALSE((*n.checks)[0].reopened);
  EXPECT_NE((*n.checks)[0].error.find("reopen failed"), std::string::npos) << (*n.checks)[0].error;
}

TEST(SocketCheckTest, ARequestWhileOneRunsIsCoveredByIt) {
  Node n;
  n.io->dead = true;
  n.runtime->CheckSocket(SocketCheckReason::NetworkChange);
  n.Run(100);
  n.runtime->CheckSocket(SocketCheckReason::Requested); // joins the one running
  n.Run(3000);
  ASSERT_EQ(n.checks->size(), 1u);
  EXPECT_EQ((*n.checks)[0].reason, SocketCheckReason::NetworkChange);
  EXPECT_EQ(n.io->reopens, 1);
}

// A dead socket fails every receive: the runtime checks it itself, once, not every round.
TEST(SocketCheckTest, ReceiveErrorsStartACheckByThemselvesNowAndThen) {
  Node n;
  n.io->fail_receives = true;
  n.io->dead = true;
  n.Run(4000);
  ASSERT_EQ(n.checks->size(), 1u);
  EXPECT_EQ((*n.checks)[0].reason, SocketCheckReason::ReceiveError);
  EXPECT_TRUE((*n.checks)[0].reopened);
  EXPECT_TRUE((*n.checks)[0].alive);
  n.Run(8000);
  EXPECT_EQ(n.checks->size(), 1u) << "healed: no more receive errors, no more checks";
}

} // namespace
} // namespace pbr::test
