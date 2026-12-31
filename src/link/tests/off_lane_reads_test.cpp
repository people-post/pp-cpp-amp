#include "amp/link/AmpGuest.h"
#include "amp/link/IoLaneMutex.h"
#include "amp/link/RuntimeAccess.h"
#include "support/amp_test_harness.h"

#include <gtest/gtest.h>
#include <sodium.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// The link-state reads any thread may make (v7.7.1) — IsConnected, IsConnectedToPeerId, IsReachable, GetLinkSnapshot,
// SnapshotByDialKey, SnapshotByPeerId, ConnectedLinkFor, LinksOfPeer, PreferredMultiaddr, CountLinks, SnapshotOf (v7.8),
// and the guest's — are safe off the lane and do not wait for its turn: published, they read the views; between
// turns, the table, under a lock taken without a wait. Run under TSan, the first test is the race check.

namespace amp_test {
namespace {

using pp::amp::AmpGuest;
using pp::amp::AmpRuntime;
using pp::amp::IoLaneMutex;
using pp::amp::LinkRoe;
using pp::amp::PeerLinkPhase;
using std::chrono::milliseconds;

std::unique_ptr<AmpTestHarness> Harness() {
  EXPECT_GE(sodium_init(), 0);
  auto created = AmpTestHarness::Create();
  EXPECT_TRUE(created.isOk());
  return std::move(created.value());
}

/** One turn of each side, then the Amp clock on by `ms`. */
void Turn(AmpTestHarness& h, const int64_t ms = 5) {
  (void)h.runtime_a->Drive();
  (void)h.runtime_b->Drive();
  h.clock->Advance(ms);
}

bool Associate(AmpTestHarness& h) {
  bool done = false;
  bool ok = false;
  h.runtime_a->EnsureAssociation("b", [&](LinkRoe r) {
    done = true;
    ok = static_cast<bool>(r);
  });
  for (int i = 0; i < 500 && !done; ++i) {
    Turn(h);
  }
  return ok;
}

/** Every read, once: what a host's or a guest's thread asks. */
struct Reads {
  bool connected = false;
  bool connected_to_peer = false;
  bool reachable = false;
  PeerLinkPhase phase = PeerLinkPhase::Unavailable;
  PeerLinkPhase snapshot_phase = PeerLinkPhase::Unavailable;
  PeerLinkPhase by_peer_phase = PeerLinkPhase::Unavailable;
  std::optional<pp::amp::LinkHandle> link;
  size_t links_of_peer = 0;
  size_t count = 0;
  bool guest_connected = false;
  size_t guest_count = 0;
  PeerLinkPhase guest_snapshot_phase = PeerLinkPhase::Unavailable;
  std::optional<std::string> preferred;
  /** v7.8: SnapshotOf the connected link (by its handle), and the guest's further reads. */
  std::optional<pp::amp::LinkSnapshotEx> by_handle;
  bool guest_reachable = false;
  std::optional<std::string> guest_preferred;
  PeerLinkPhase guest_phase = PeerLinkPhase::Unavailable;
  PeerLinkPhase guest_by_peer_phase = PeerLinkPhase::Unavailable;
  size_t guest_links_of_peer = 0;
  std::optional<pp::amp::LinkSnapshotEx> guest_by_handle;
};

Reads ReadAll(const AmpRuntime& rt, const AmpGuest& guest, const std::string& peer_b) {
  Reads r;
  r.connected = rt.IsConnected("b");
  r.connected_to_peer = rt.IsConnectedToPeerId(peer_b);
  r.reachable = rt.IsReachable(peer_b);
  r.phase = rt.GetLinkSnapshot("b").phase;
  r.snapshot_phase = rt.SnapshotByDialKey("b").base.phase;
  r.by_peer_phase = rt.SnapshotByPeerId(peer_b).base.phase;
  r.link = rt.ConnectedLinkFor("b");
  r.links_of_peer = rt.LinksOfPeer(peer_b).size();
  r.count = rt.CountLinks();
  r.preferred = rt.PreferredMultiaddr("b");
  r.guest_connected = guest.IsConnected("b");
  r.guest_count = guest.CountLinks();
  r.guest_snapshot_phase = guest.SnapshotByDialKey("b").base.phase;
  if (r.link) {
    r.by_handle = rt.SnapshotOf(*r.link);
    r.guest_by_handle = guest.SnapshotOf(*r.link);
  }
  r.guest_reachable = guest.IsReachable(peer_b);
  r.guest_preferred = guest.PreferredMultiaddr("b");
  r.guest_phase = guest.GetLinkSnapshot("b").phase;
  r.guest_by_peer_phase = guest.SnapshotByPeerId(peer_b).base.phase;
  r.guest_links_of_peer = guest.LinksOfPeer(peer_b).size();
  return r;
}

/** While it lives, another thread holds the io lane: a turn that does not end (one waiting for the UI's lock). */
class LaneHeld {
public:
  explicit LaneHeld(AmpRuntime& runtime) {
    thread_ = std::thread([&runtime, this] {
      IoLaneMutex::DriverScope driving; // a turn: not an off-lane wait of its own
      runtime.WithIoLock([this] {
        holding_.set_value();
        let_go_.get_future().wait();
      });
    });
    holding_.get_future().wait();
  }
  ~LaneHeld() {
    let_go_.set_value();
    thread_.join();
  }
  LaneHeld(const LaneHeld&) = delete;
  LaneHeld& operator=(const LaneHeld&) = delete;

private:
  std::promise<void> holding_;
  std::promise<void> let_go_;
  std::thread thread_;
};

std::mutex g_mu;
std::vector<IoLaneMutex::CallSite> g_sites;
void Record(const IoLaneMutex::CallSite where) {
  std::lock_guard lock(g_mu);
  g_sites.push_back(where);
}
struct ReporterInstalled {
  ReporterInstalled() {
    {
      std::lock_guard lock(g_mu);
      g_sites.clear();
    }
    IoLaneMutex::SetOffLaneReporter(&Record);
  }
  ~ReporterInstalled() { IoLaneMutex::SetOffLaneReporter(nullptr); }
  ReporterInstalled(const ReporterInstalled&) = delete;
  ReporterInstalled& operator=(const ReporterInstalled&) = delete;
  size_t Told() {
    std::lock_guard lock(g_mu);
    return g_sites.size();
  }
};

// A driver thread runs the lane — links come up and go, again and again — while two other threads read every link-state
// read, the runtime's and the guest's, as fast as they can: with the views published and without. Under TSan this finds
// a read that touches the table, or a view, unsynchronized with the lane.
TEST(OffLaneReadsTest, ReadsFromOtherThreadsWhileTheLaneRunsAndLinksComeAndGo) {
  constexpr int kCycles = 20;
  for (const bool published : {false, true}) {
    SCOPED_TRACE(published ? "published" : "not published");
    auto h = Harness();
    auto& rt = *h->runtime_a;
    ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoint("b", h->ma_b)));
    if (published) {
      rt.PublishLinkState();
    }
    const AmpGuest guest = rt.Guest();
    const std::string peer_b = h->peer_id_b;

    std::atomic<bool> stop{false};
    std::atomic<int> cycles{0};
    std::atomic<size_t> reads{0};
    std::atomic<int> readers_reading{0};
    bool read_in_the_loop = false; // the driver's; read after it joins
    std::thread driver([&] {
      // The readers read while the lane runs: the cycles start once both have read, however late their threads start.
      while (readers_reading.load() < 2) {
        std::this_thread::yield();
      }
      h->runtime_a->ClaimDriver();
      h->runtime_b->ClaimDriver();
      const size_t reads_before = reads.load();
      for (int cycle = 0; cycle < kCycles; ++cycle) {
        if (!Associate(*h)) {
          break;
        }
        for (int i = 0; i < 20; ++i) {
          Turn(*h, 20); // past a housekeeping interval: walks publish
        }
        (void)h->runtime_a->RequestDropLink("b");
        for (int i = 0; i < 20; ++i) {
          Turn(*h, 20);
        }
        cycles.fetch_add(1);
      }
      // The readers read in their loops, not only once at start.
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
      while (reads.load() == reads_before && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
      }
      read_in_the_loop = reads.load() > reads_before;
      h->runtime_a->ReleaseDriver();
      h->runtime_b->ReleaseDriver();
      stop.store(true);
    });

    auto reader = [&] {
      (void)ReadAll(rt, guest, peer_b);
      readers_reading.fetch_add(1);
      while (!stop.load()) {
        (void)ReadAll(rt, guest, peer_b);
        reads.fetch_add(1);
      }
    };
    std::thread reader_1(reader);
    std::thread reader_2(reader);
    driver.join();
    reader_1.join();
    reader_2.join();

    EXPECT_EQ(cycles.load(), kCycles) << "every cycle connected and dropped";
    EXPECT_TRUE(read_in_the_loop) << "the readers read in their loops, not only once at start";
    // The lane is idle now: what a reader off it sees is what the lane sees.
    const Reads off_lane = std::async(std::launch::async, [&] { return ReadAll(rt, guest, peer_b); }).get();
    EXPECT_FALSE(off_lane.connected);
    EXPECT_EQ(off_lane.count, pp::amp::RuntimeAccess::Links(rt).CountLinks());
    EXPECT_EQ(off_lane.guest_count, off_lane.count);
  }
}

// Published, a read off the lane never waits for the turn: another thread holds the lane (a turn that waits for the
// UI's lock, while the UI's thread asks whether a peer is up) and every read still answers, from the views.
TEST(OffLaneReadsTest, PublishedAReadOffTheLaneNeverWaitsForTheTurn) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  rt.PublishLinkState();
  ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoint("b", h->ma_b)));
  ASSERT_TRUE(Associate(*h));
  for (int i = 0; i < 10; ++i) {
    Turn(*h, 20);
  }
  const AmpGuest guest = rt.Guest();
  const auto live_link = pp::amp::RuntimeAccess::Links(rt).ConnectedLinkFor("b");
  const auto live_preferred = pp::amp::RuntimeAccess::Links(rt).PreferredMultiaddr("b");
  ASSERT_TRUE(live_link.has_value());

  std::future<Reads> reads;
  std::future_status status = std::future_status::timeout;
  {
    LaneHeld held(rt);
    reads = std::async(std::launch::async, [&] { return ReadAll(rt, guest, h->peer_id_b); });
    status = reads.wait_for(std::chrono::seconds(2));
  } // the lane is let go: a read that waited for it finishes now
  ASSERT_EQ(status, std::future_status::ready) << "a read waited for the lane's turn";
  const Reads r = reads.get();
  EXPECT_TRUE(r.connected);
  EXPECT_TRUE(r.connected_to_peer);
  EXPECT_TRUE(r.reachable);
  EXPECT_EQ(r.phase, PeerLinkPhase::Connected);
  EXPECT_EQ(r.snapshot_phase, PeerLinkPhase::Connected);
  EXPECT_EQ(r.by_peer_phase, PeerLinkPhase::Connected);
  ASSERT_TRUE(r.link.has_value());
  EXPECT_TRUE(*r.link == *live_link) << "the published handle is the live one";
  EXPECT_EQ(r.links_of_peer, 1u);
  EXPECT_EQ(r.count, 1u);
  EXPECT_EQ(r.preferred, live_preferred);
  EXPECT_TRUE(r.guest_connected);
  EXPECT_EQ(r.guest_count, 1u);
  EXPECT_EQ(r.guest_snapshot_phase, PeerLinkPhase::Connected);
  ASSERT_TRUE(r.by_handle.has_value());
  EXPECT_EQ(r.by_handle->peer_id, h->peer_id_b);
  EXPECT_TRUE(r.by_handle->handle == *live_link);
  ASSERT_TRUE(r.guest_by_handle.has_value());
  EXPECT_EQ(r.guest_by_handle->peer_id, h->peer_id_b);
  EXPECT_TRUE(r.guest_reachable);
  EXPECT_EQ(r.guest_preferred, live_preferred);
  EXPECT_EQ(r.guest_phase, PeerLinkPhase::Connected);
  EXPECT_EQ(r.guest_by_peer_phase, PeerLinkPhase::Connected);
  EXPECT_EQ(r.guest_links_of_peer, 1u);
}

// Not published, a read off the lane between turns reads the table under a lock it takes without a wait: the answer is
// live and the off-lane reporter (which tells the waits for the lane) is told nothing. Only while a turn runs does it
// wait for it — told, as documented — so a host whose readers must never wait publishes.
TEST(OffLaneReadsTest, NotPublishedAReadBetweenTurnsTakesNoWaitAndOneDuringATurnWaitsForIt) {
  auto h = Harness();
  auto& rt = *h->runtime_a;
  ASSERT_TRUE(static_cast<bool>(rt.RegisterEndpoint("b", h->ma_b)));
  ASSERT_TRUE(Associate(*h));
  const AmpGuest guest = rt.Guest();
  ReporterInstalled installed;

  const Reads between = std::async(std::launch::async, [&] { return ReadAll(rt, guest, h->peer_id_b); }).get();
  EXPECT_TRUE(between.connected);
  EXPECT_EQ(between.snapshot_phase, PeerLinkPhase::Connected);
  EXPECT_TRUE(between.link.has_value());
  EXPECT_EQ(between.count, 1u);
  ASSERT_TRUE(between.by_handle.has_value());
  EXPECT_EQ(between.by_handle->peer_id, h->peer_id_b);
  EXPECT_TRUE(between.guest_reachable);
  EXPECT_EQ(between.guest_links_of_peer, 1u);
  EXPECT_EQ(installed.Told(), 0u) << "between turns no read waited";

  std::future<bool> during;
  {
    LaneHeld held(rt);
    during = std::async(std::launch::async, [&] { return guest.IsConnected("b"); });
    // The reporter is told just before the read takes the lock, so once told it waits for the turn: no guess at how
    // soon its thread gets there.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (installed.Told() == 0 && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(milliseconds(1));
    }
    ASSERT_EQ(installed.Told(), 1u) << "the read never came to the lock";
    EXPECT_EQ(during.wait_for(milliseconds(100)), std::future_status::timeout) << "nothing published: it waits";
    EXPECT_EQ(guest.CountLinks(), 1u) << "the count never waits";
  }
  EXPECT_TRUE(during.get());
  EXPECT_EQ(installed.Told(), 1u) << "the one wait is told";
}

} // namespace
} // namespace amp_test
