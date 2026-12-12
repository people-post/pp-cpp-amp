// pp-amp-lab-node: one Amp node for Amp's lab (tools/lab/README.md). An AmpRuntime on a real UDP socket, driven by
// AmpDriver, serving an echo protocol on a ProtocolPort; on commands read from stdin it dials, echoes, sends NAT
// primers, checks its socket and reports its counters. One JSON object per line in and out.
//
//   pp-amp-lab-node [--port N] [--warm-ms N] [--ipv6]
//     --warm-ms: the warm keepalive cadence (Amp's default otherwise); --ipv6: bind [::], dual-stack (else 0.0.0.0)
//
// In:  {"cmd":"register","key":K,"multiaddr":M}   {"cmd":"dial","key":K,"timeout_ms":N}
//      {"cmd":"echo","key":K,"count":N,"bytes":N,"timeout_ms":N}   {"cmd":"prime","ip":"a.b.c.d","port":N,"ttl":N}
//      {"cmd":"mark","key":K,"tier":"cold"|"warm"|"hot"}   {"cmd":"check_socket"}   {"cmd":"snapshot"}   {"cmd":"quit"}
// Out: {"event":"ready","peer_id":…,"port":…}, then one answer per command (`"event"` names it; `"ok"`).

#include "amp/L1/Clock.h"
#include "amp/L1/OsUdpDatagramIo.h"
#include "amp/L3/ChannelPolicy.h"
#include "amp/link/AdpMultiaddr.h"
#include "amp/link/AmpDriver.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/AmpStack.h"
#include "amp/link/PeerId.h"
#include "amp/link/ProtocolPort.h"
#include "common/Value.h"
#include "common/ValueJson.h"
#include "crypto/MlDsa.h"

#include <sodium.h>

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

using namespace std::chrono_literals;
using pp::common::Object;

constexpr const char* kEchoProtocol = "/pp-amp-lab/echo/1";

std::mutex out_mu;

void Emit(const Object& line) {
  std::lock_guard lock(out_mu);
  std::cout << pp::common::DumpJson(line) << std::endl;
}

Object Event(const std::string& name, const bool ok) {
  Object o;
  o.set("event", name);
  o.set("ok", ok);
  return o;
}

void Fail(const std::string& event, const std::string& message) {
  Object o = Event(event, false);
  o.set("error", message);
  Emit(o);
}

class AmpLabNode {
public:
  AmpLabNode(const uint16_t port, const std::chrono::milliseconds warm, const bool ipv6)
      : port_(port), warm_(warm), ipv6_(ipv6) {}

  bool Start() {
    auto keys = pp::crypto::MlDsa::GenerateKeyPair();
    if (!keys) {
      Fail("ready", "keygen: " + keys.error().message);
      return false;
    }
    pp::amp::AmpStack::Config config;
    config.local_peer_id = pp::amp::PeerIdFromIdentityKey(keys->public_key);
    config.identity.ml_dsa_secret_key = std::move(keys->secret_key);
    config.identity.ml_dsa_public_key = std::move(keys->public_key);
    config.link_config.peer_id_from_identity = [](const pp::amp::ByteVector& key) {
      return pp::amp::PeerIdFromIdentityKey(key);
    };
    if (warm_.count() > 0) {
      config.link_config.keepalive_warm_interval = warm_;
    }
    auto io = pp::adp::OsUdpDatagramIo::Bind(ipv6_ ? pp::adp::IpEndpoint::V6({}, port_)
                                                   : pp::adp::IpEndpoint::V4(0, 0, 0, 0, port_));
    if (!io) {
      Fail("ready", "bind: " + io.error().message);
      return false;
    }
    auto stack = pp::amp::AmpStack::Create(std::shared_ptr<pp::adp::DatagramIo>(std::move(*io)),
                                           std::make_shared<pp::adp::WallClock>(), std::move(config));
    if (!stack) {
      Fail("ready", "stack: " + stack.error().message);
      return false;
    }
    stack_ = std::move(*stack);
    stack_->Start();
    auto& runtime = stack_->Runtime();
    runtime.SetAcceptInbound(true);
    runtime.SetSocketCheckObserver([this](const pp::amp::SocketCheck& check) {
      std::lock_guard lock(check_mu_);
      last_check_ = check;
      check_cv_.notify_all();
    });
    port_obj_ = runtime.Port(kEchoProtocol, pp::amp::BulkChannelPolicy());
    port_obj_->Serve([held = held_](pp::amp::PortChannel channel) {
      std::weak_ptr<pp::amp::ChannelSession> weak = channel.session;
      channel.session->SetFrameHandler([weak](pp::Roe<std::vector<uint8_t>> body) {
        if (auto session = weak.lock(); session && body) {
          (void)session->Send(std::move(body.value()));
        }
        return true;
      });
      std::lock_guard lock(held->mu);
      held->sessions.push_back(std::move(channel.session));
    });
    driver_ = std::make_unique<pp::amp::AmpDriver>(runtime);
    driver_->Start();

    Object ready = Event("ready", true);
    ready.set("peer_id", stack_->LocalPeerId());
    ready.set("port", static_cast<int64_t>(stack_->LocalEndpoint().port));
    Emit(ready);
    return true;
  }

  void Stop() {
    OnLane([this]() {
      port_obj_.reset();
      std::lock_guard lock(held_->mu);
      held_->sessions.clear();
    });
    if (driver_) {
      driver_->Stop();
    }
    driver_.reset();
    stack_.reset();
  }

  bool Handle(const std::string& line) {
    auto parsed = pp::common::ParseObject(line);
    if (!parsed) {
      Fail("error", "not a JSON object: " + line);
      return true;
    }
    const Object& cmd = *parsed;
    const std::string name = cmd.getString("cmd").value_or("");
    if (name == "quit") {
      return false;
    }
    if (name == "register") {
      Register(cmd);
    } else if (name == "dial") {
      Dial(cmd);
    } else if (name == "echo") {
      Echo(cmd);
    } else if (name == "prime") {
      Prime(cmd);
    } else if (name == "mark") {
      Mark(cmd);
    } else if (name == "check_socket") {
      CheckSocket();
    } else if (name == "snapshot") {
      Snapshot();
    } else {
      Fail("error", "unknown command: " + name);
    }
    return true;
  }

private:
  struct Held {
    std::mutex mu;
    std::vector<std::shared_ptr<pp::amp::ChannelSession>> sessions;
  };

  /** `task` on the io lane while this (stdin) thread waits: the runtime's state is the lane's. */
  void OnLane(const std::function<void()>& task) { stack_->Runtime().IoExecutor()->RunAndWait(task); }

  void Register(const Object& cmd) {
    const auto key = cmd.getString("key").value_or("");
    const auto multiaddr = cmd.getString("multiaddr").value_or("");
    pp::Roe<void> registered = pp::Error("not run");
    OnLane([&]() { registered = stack_->Runtime().RegisterEndpoint(key, multiaddr); });
    Object o = Event("register", static_cast<bool>(registered));
    if (!registered) {
      o.set("error", registered.error().message);
    }
    Emit(o);
  }

  void Dial(const Object& cmd) {
    const auto key = cmd.getString("key").value_or("");
    const auto timeout = std::chrono::milliseconds(cmd.getNonNegInt("timeout_ms").value_or(15000));
    auto answer = std::make_shared<std::promise<pp::amp::LinkRoe>>();
    auto future = answer->get_future();
    const auto began = std::chrono::steady_clock::now();
    OnLane([&]() {
      stack_->Runtime().EnsureAssociation(key, [answer](pp::amp::LinkRoe r) { answer->set_value(std::move(r)); });
    });
    if (future.wait_for(timeout) != std::future_status::ready) {
      Fail("dial", "no answer in time");
      return;
    }
    const auto result = future.get();
    Object o = Event("dial", static_cast<bool>(result));
    o.set("ms",
          static_cast<int64_t>(
              std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count()));
    if (!result) {
      o.set("error", result.error().message);
    }
    Emit(o);
  }

  void Echo(const Object& cmd) {
    const auto key = cmd.getString("key").value_or("");
    const auto count = static_cast<int>(cmd.getNonNegInt("count").value_or(20));
    // Each frame's size (at least its label): a large one goes as L3 fragments, each in a datagram of its own.
    const auto bytes = static_cast<size_t>(cmd.getNonNegInt("bytes").value_or(0));
    const auto timeout = std::chrono::milliseconds(cmd.getNonNegInt("timeout_ms").value_or(10000));
    struct Tally {
      std::mutex mu;
      std::condition_variable cv;
      int received = 0;
    };
    auto tally = std::make_shared<Tally>();
    auto opened = std::make_shared<std::promise<pp::amp::PortOpenRoe>>();
    auto opened_future = opened->get_future();
    port_obj_->Open(key, timeout,
                    {[tally](pp::Roe<std::vector<uint8_t>> body) {
                       if (body) {
                         std::lock_guard lock(tally->mu);
                         ++tally->received;
                         tally->cv.notify_all();
                       }
                       return true;
                     },
                     {}},
                    [opened](pp::amp::PortOpenRoe r) { opened->set_value(std::move(r)); });
    if (opened_future.wait_for(timeout + 1s) != std::future_status::ready) {
      Fail("echo", "the open did not answer");
      return;
    }
    auto channel = opened_future.get();
    if (!channel) {
      Fail("echo", channel.error().message);
      return;
    }
    auto session = std::move(channel->session);
    OnLane([&session, count, bytes]() {
      for (int i = 0; i < count; ++i) {
        std::string text = "lab " + std::to_string(i);
        std::vector<uint8_t> frame(text.begin(), text.end());
        if (frame.size() < bytes) {
          frame.resize(bytes, static_cast<uint8_t>('.'));
        }
        (void)session->Send(std::move(frame));
      }
    });
    int received = 0;
    {
      // Let go before taking the lane: the frame handler takes the two the other way round.
      std::unique_lock lock(tally->mu);
      tally->cv.wait_for(lock, timeout, [&] { return tally->received >= count; });
      received = tally->received;
    }
    Object o = Event("echo", received >= count);
    o.set("sent", static_cast<int64_t>(count));
    o.set("received", static_cast<int64_t>(received));
    Emit(o);
    OnLane([&session]() {
      session->Close();
      session.reset();
    });
  }

  void Prime(const Object& cmd) {
    const auto ip = cmd.getString("ip").value_or("");
    const auto port = static_cast<uint16_t>(cmd.getNonNegInt("port").value_or(0));
    const auto ttl = static_cast<int>(cmd.getNonNegInt("ttl").value_or(2));
    auto parsed = pp::amp::ParseAdpMultiaddr("/ip4/" + ip + "/udp/" + std::to_string(port) + "/adp/" +
                                             std::to_string(pp::adp::kWireVersion) + "/p2p/" + stack_->LocalPeerId());
    if (!parsed) {
      Fail("prime", "bad address: " + parsed.error().message);
      return;
    }
    pp::Roe<void> sent = pp::Error("not run");
    OnLane([&]() { sent = stack_->Runtime().SendPrimer(parsed->endpoint, ttl); });
    Object o = Event("prime", static_cast<bool>(sent));
    if (!sent) {
      o.set("error", sent.error().message);
    }
    Emit(o);
  }

  /** The link's keepalive tier, as a product marks it (KEEPALIVE.md § Link policy). */
  void Mark(const Object& cmd) {
    const auto key = cmd.getString("key").value_or("");
    const auto tier = cmd.getString("tier").value_or("");
    if (tier != "cold" && tier != "warm" && tier != "hot") {
      Fail("mark", "tier is cold, warm or hot: " + tier);
      return;
    }
    OnLane([&]() {
      auto& runtime = stack_->Runtime();
      if (tier == "hot") {
        runtime.MarkHot(key);
      } else if (tier == "warm") {
        runtime.MarkWarm(key);
      } else {
        runtime.ClearWarm(key);
      }
    });
    Emit(Event("mark", true));
  }

  void CheckSocket() {
    std::unique_lock lock(check_mu_);
    last_check_.reset();
    lock.unlock();
    stack_->Runtime().CheckSocket(pp::amp::SocketCheckReason::Requested);
    lock.lock();
    if (!check_cv_.wait_for(lock, 10s, [&] { return last_check_.has_value(); })) {
      lock.unlock();
      Fail("check_socket", "no outcome in time");
      return;
    }
    const pp::amp::SocketCheck check = *last_check_;
    lock.unlock();
    Object o = Event("check_socket", true);
    o.set("was_alive", check.was_alive);
    o.set("reopened", check.reopened);
    o.set("alive", check.alive);
    o.set("error", check.error);
    Emit(o);
  }

  void Snapshot() {
    const auto stats = stack_->Runtime().DatagramStats();
    Object o = Event("snapshot", true);
    o.set("links", static_cast<int64_t>(stack_->Runtime().CountLinks()));
    o.set("rx_datagrams", static_cast<int64_t>(stats.rx_datagrams));
    o.set("tx_datagrams", static_cast<int64_t>(stats.tx_datagrams));
    o.set("rx_rejected", static_cast<int64_t>(stats.rx_rejected));
    Emit(o);
  }

  uint16_t port_;
  std::chrono::milliseconds warm_;
  bool ipv6_;
  std::unique_ptr<pp::amp::AmpStack> stack_;
  std::unique_ptr<pp::amp::AmpDriver> driver_;
  std::shared_ptr<pp::amp::ProtocolPort> port_obj_;
  std::shared_ptr<Held> held_ = std::make_shared<Held>();
  std::mutex check_mu_;
  std::condition_variable check_cv_;
  std::optional<pp::amp::SocketCheck> last_check_;
};

} // namespace

int main(int argc, char** argv) {
  uint16_t port = 4001;
  std::chrono::milliseconds warm{0};
  bool ipv6 = false;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--port" && i + 1 < argc) {
      port = static_cast<uint16_t>(std::atoi(argv[++i]));
    } else if (arg == "--warm-ms" && i + 1 < argc) {
      warm = std::chrono::milliseconds(std::atoll(argv[++i]));
    } else if (arg == "--ipv6") {
      ipv6 = true;
    } else {
      std::cerr << "usage: pp-amp-lab-node [--port N] [--warm-ms N] [--ipv6]\n";
      return 2;
    }
  }
  if (sodium_init() < 0) {
    return 2;
  }
  AmpLabNode node(port, warm, ipv6);
  if (!node.Start()) {
    return 1;
  }
  std::string line;
  while (std::getline(std::cin, line)) {
    if (!line.empty() && !node.Handle(line)) {
      break;
    }
  }
  node.Stop();
  return 0;
}
