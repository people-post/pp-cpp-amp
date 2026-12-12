#include "amp/link/RequestServer.h"

#include "common/SerialExecutor.h"

#include <map>
#include <mutex>
#include <tuple>
#include <utility>

namespace pp::amp {

namespace {

/** A count held while this lasts (a receiving channel, a held stream); released once, by Release or destruction. */
class CountHold {
public:
  explicit CountHold(std::function<void()> release) : release_(std::move(release)) {}
  ~CountHold() { Release(); }
  CountHold(const CountHold&) = delete;
  CountHold& operator=(const CountHold&) = delete;
  void Release() {
    if (auto release = std::exchange(release_, nullptr)) {
      release();
    }
  }

private:
  std::function<void()> release_;
};

ChannelPolicy WithoutReadOnce(ChannelPolicy policy) {
  policy.read_once = false; // the reply follows the request on the same channel
  return policy;
}

} // namespace

struct RequestServer::State : std::enable_shared_from_this<RequestServer::State> {
  struct Entry {
    ServedProtocol protocol;
    RequestHandler handler;
    std::shared_ptr<ProtocolPort> port;
  };

  AmpGuest guest;
  /**
   * The node's io lane as an executor: posts and timers through it are no-ops once the runtime is gone, so a reply or a
   * timer outliving the node never reaches freed memory (the guest's own posts reach the runtime directly).
   */
  std::shared_ptr<SerialExecutor> io;
  RequestServerOptions options;
  std::atomic<bool> stopped{false};
  mutable std::mutex mu;
  std::map<std::string, Entry> entries;
  /** Receiving channels by (protocol, peer, trusted); all but trusted by protocol; held by (protocol, peer) and protocol. */
  std::map<std::tuple<std::string, std::string, bool>, size_t> receiving;
  std::map<std::string, size_t> receiving_total;
  std::map<std::pair<std::string, std::string>, size_t> held;
  std::map<std::string, size_t> held_total;

  State(AmpGuest g, RequestServerOptions o) : guest(std::move(g)), io(guest.IoExecutor()), options(std::move(o)) {}

  /** A receiving slot for `peer` on `protocol`, or why not. Any thread. */
  std::unique_ptr<CountHold> AcquireReceiving(const ServedProtocol& protocol, const std::string& peer,
                                              const bool trusted, RequestRefusal& refused) {
    std::lock_guard lock(mu);
    const auto key = std::make_tuple(protocol.protocol_id, peer, trusted);
    if (protocol.max_per_peer != 0 && receiving[key] >= protocol.max_per_peer) {
      refused = RequestRefusal::PeerBusy;
      return nullptr;
    }
    if (!trusted && protocol.max_total != 0 && receiving_total[protocol.protocol_id] >= protocol.max_total) {
      refused = RequestRefusal::NodeBusy;
      return nullptr;
    }
    ++receiving[key];
    if (!trusted) {
      ++receiving_total[protocol.protocol_id];
    }
    return std::make_unique<CountHold>([weak = weak_from_this(), key, trusted]() {
      if (auto state = weak.lock()) {
        std::lock_guard lock(state->mu);
        if (auto it = state->receiving.find(key); it != state->receiving.end() && --it->second == 0) {
          state->receiving.erase(it);
        }
        if (!trusted) {
          if (auto it = state->receiving_total.find(std::get<0>(key));
              it != state->receiving_total.end() && --it->second == 0) {
            state->receiving_total.erase(it);
          }
        }
      }
    });
  }

  /** A held stream for `peer` on `protocol`; none past the held caps. Any thread. */
  std::unique_ptr<CountHold> AcquireHeld(const ServedProtocol& protocol, const std::string& peer) {
    std::lock_guard lock(mu);
    const auto key = std::make_pair(protocol.protocol_id, peer);
    if (protocol.max_held_per_peer != 0 && held[key] >= protocol.max_held_per_peer) {
      return nullptr;
    }
    if (protocol.max_held_total != 0 && held_total[protocol.protocol_id] >= protocol.max_held_total) {
      return nullptr;
    }
    ++held[key];
    ++held_total[protocol.protocol_id];
    return std::make_unique<CountHold>([weak = weak_from_this(), key]() {
      if (auto state = weak.lock()) {
        std::lock_guard lock(state->mu);
        if (auto it = state->held.find(key); it != state->held.end() && --it->second == 0) {
          state->held.erase(it);
        }
        if (auto it = state->held_total.find(key.first); it != state->held_total.end() && --it->second == 0) {
          state->held_total.erase(it);
        }
      }
    });
  }

  /** On the io lane: the refusal's bytes then a close, or a reset when the host gives none. */
  void Refuse(ChannelSession& session, const RequestRefusal reason, const std::string& protocol_id) const {
    std::optional<std::vector<uint8_t>> bytes;
    if (options.refusal) {
      bytes = options.refusal(reason, protocol_id);
    }
    if (!bytes || bytes->empty()) {
      session.Reset();
      return;
    }
    (void)session.Send(std::move(*bytes));
    if (!session.IsClosed()) {
      session.Close();
    }
  }

  static void AcceptOn(const std::shared_ptr<State>& state, const std::string& protocol_id, PortChannel channel);
};

struct ServedReply::Shared {
  enum Phase : int { Pending = 0, Replied = 1, Held = 2 };

  std::weak_ptr<RequestServer::State> state;
  /** The node's io lane (State::io): every write and timer goes through it, a no-op once the runtime is gone. */
  std::shared_ptr<SerialExecutor> io;
  ServedProtocol protocol;
  std::string peer_id;
  std::shared_ptr<ChannelSession> session;
  std::atomic<bool> requested{false};
  std::atomic<int> phase{Pending};
  /** Set on the io lane when the channel ended. */
  std::atomic<bool> closed{false};
  std::mutex mu;
  std::unique_ptr<CountHold> receiving;
  std::unique_ptr<CountHold> held;
  std::vector<std::function<void()>> on_closed;

  Shared(std::shared_ptr<SerialExecutor> lane, ServedProtocol p) : io(std::move(lane)), protocol(std::move(p)) {}

  /** Run `task` on the io lane; nothing when there is none (the runtime went). */
  void Post(std::function<void()> task) const {
    if (io) {
      io->Post(std::move(task));
    }
  }

  void ReleaseReceiving() {
    std::unique_ptr<CountHold> gone;
    {
      std::lock_guard lock(mu);
      gone = std::move(receiving);
    }
  }

  /** On the io lane: the channel ended. Its counts go; the owner's callbacks are told once. */
  void Ended() {
    if (closed.exchange(true)) {
      return;
    }
    std::unique_ptr<CountHold> gone_receiving;
    std::unique_ptr<CountHold> gone_held;
    std::vector<std::function<void()>> tell;
    {
      std::lock_guard lock(mu);
      gone_receiving = std::move(receiving);
      gone_held = std::move(held);
      tell.swap(on_closed);
    }
    for (auto& fn : tell) {
      if (fn) {
        fn();
      }
    }
  }

  static void KeepAlive(const std::weak_ptr<Shared>& weak) {
    auto self = weak.lock();
    if (!self || self->protocol.held_keepalive.interval.count() <= 0) {
      return;
    }
    if (!self->io) {
      return;
    }
    self->io->PostAfter(self->protocol.held_keepalive.interval, [weak]() {
      auto shared = weak.lock();
      if (!shared || shared->closed.load() || shared->phase.load() != Held || !shared->session) {
        return;
      }
      (void)shared->session->Send(shared->protocol.held_keepalive.bytes);
      KeepAlive(weak);
    });
  }
};

void RequestServer::State::AcceptOn(const std::shared_ptr<State>& state, const std::string& protocol_id,
                                    PortChannel channel) {
  const std::shared_ptr<ChannelSession> session = channel.session;
  if (!session) {
    return;
  }
  ServedProtocol protocol;
  RequestHandler handler;
  {
    std::lock_guard lock(state->mu);
    const auto it = state->entries.find(protocol_id);
    if (state->stopped.load() || it == state->entries.end()) {
      session->Close();
      return;
    }
    protocol = it->second.protocol;
    handler = it->second.handler;
  }
  const std::string& peer = channel.peer_id;
  if (state->options.admit && !state->options.admit(peer, protocol_id)) {
    state->Refuse(*session, RequestRefusal::NotAllowed, protocol_id);
    return;
  }
  const bool trusted = state->options.trusted && state->options.trusted(peer, protocol_id);
  RequestRefusal refused = RequestRefusal::NodeBusy;
  auto receiving = state->AcquireReceiving(protocol, peer, trusted, refused);
  if (!receiving) {
    state->Refuse(*session, refused, protocol_id);
    return;
  }

  auto shared = std::make_shared<ServedReply::Shared>(state->io, protocol);
  shared->state = state;
  shared->peer_id = peer;
  shared->session = session;
  shared->receiving = std::move(receiving);
  std::weak_ptr<ServedReply::Shared> weak = shared;
  session->SetClosedCallback([weak](const ChannelEnd&) {
    if (auto s = weak.lock()) {
      s->Ended();
    }
  });
  // Until the request, the channel's handler holds its state (dropped with the handlers when the channel ends).
  session->SetFrameHandler([shared, handler, run = state->options.run_handler, link = channel.link,
                            protocol_id](Roe<std::vector<uint8_t>> frame) -> bool {
    if (shared->requested.exchange(true)) {
      return true; // one request per channel: later frames are ignored, the channel stays
    }
    if (!frame) {
      return false;
    }
    if (shared->protocol.count_until == ServedProtocol::CountUntil::RequestArrived) {
      shared->ReleaseReceiving();
    }
    auto reply = std::shared_ptr<ServedReply>(new ServedReply(shared));
    ServedRequest request{protocol_id, shared->peer_id, link, std::move(*frame)};
    if (run) {
      run([handler, request = std::move(request), reply = std::move(reply)]() mutable {
        handler(std::move(request), std::move(reply));
      });
    } else {
      handler(std::move(request), std::move(reply));
    }
    return true;
  });
  if (protocol.request_deadline.count() > 0 && state->io) {
    state->io->PostAfter(protocol.request_deadline, [weak]() {
      auto s = weak.lock();
      if (s && !s->requested.load() && !s->closed.load() && s->session && !s->session->IsClosed()) {
        s->session->Close(); // no request in time: closed without a word
      }
    });
  }
}

ServedReply::ServedReply(std::shared_ptr<Shared> shared) : shared_(std::move(shared)) {}

ServedReply::~ServedReply() {
  // The last owner went without an answer (or while holding): the channel closes, as nothing will be sent on it.
  if (shared_->phase.load() != Shared::Replied) {
    Close();
  }
}

bool ServedReply::Reply(std::vector<uint8_t> body) {
  int expected = Shared::Pending;
  if (!shared_->phase.compare_exchange_strong(expected, Shared::Replied)) {
    expected = Shared::Held;
    if (!shared_->phase.compare_exchange_strong(expected, Shared::Replied)) {
      return false; // answered already
    }
  }
  if (shared_->closed.load()) {
    return false;
  }
  shared_->Post([shared = shared_, body = std::move(body)]() mutable {
    if (shared->closed.load() || !shared->session || shared->session->IsClosed()) {
      return; // a reply after the channel ended is a no-op
    }
    if (shared->protocol.reply_policy) {
      (void)shared->session->SetPolicy(WithoutReadOnce(*shared->protocol.reply_policy));
    }
    (void)shared->session->Send(std::move(body));
    if (!shared->session->IsClosed()) {
      shared->session->Close(); // after the reply (the channel's frames keep their order)
    }
  });
  return true;
}

bool ServedReply::Hold() {
  if (shared_->closed.load() || shared_->phase.load() != Shared::Pending) {
    return false;
  }
  auto state = shared_->state.lock();
  if (!state) {
    return false;
  }
  auto held = state->AcquireHeld(shared_->protocol, shared_->peer_id);
  if (!held) {
    return false; // past the held caps: the owner answers in its protocol
  }
  int expected = Shared::Pending;
  if (!shared_->phase.compare_exchange_strong(expected, Shared::Held)) {
    return false;
  }
  {
    std::lock_guard lock(shared_->mu);
    shared_->held = std::move(held);
  }
  Shared::KeepAlive(shared_);
  return true;
}

bool ServedReply::Send(std::vector<uint8_t> frame) {
  if (shared_->phase.load() != Shared::Held || shared_->closed.load()) {
    return false;
  }
  shared_->Post([shared = shared_, frame = std::move(frame)]() mutable {
    if (!shared->closed.load() && shared->session && !shared->session->IsClosed()) {
      (void)shared->session->Send(std::move(frame));
    }
  });
  return true;
}

void ServedReply::Close() {
  if (shared_->closed.load()) {
    return; // ended already: nothing to close
  }
  shared_->Post([shared = shared_]() {
    if (!shared->closed.load() && shared->session && !shared->session->IsClosed()) {
      shared->session->Close();
    }
  });
}

bool ServedReply::IsOpen() const {
  return !shared_->closed.load();
}

bool ServedReply::IsHeld() const {
  return shared_->phase.load() == Shared::Held;
}

void ServedReply::OnClosed(std::function<void()> on_closed) {
  if (!on_closed) {
    return;
  }
  {
    std::lock_guard lock(shared_->mu);
    if (!shared_->closed.load()) {
      shared_->on_closed.push_back(std::move(on_closed));
      return;
    }
  }
  on_closed(); // ended already
}

const std::string& ServedReply::PeerId() const {
  return shared_->peer_id;
}

const std::string& ServedReply::ProtocolId() const {
  return shared_->protocol.protocol_id;
}

RequestServer::RequestServer(AmpGuest guest, RequestServerOptions options)
    : state_(std::make_shared<State>(std::move(guest), std::move(options))) {}

RequestServer::~RequestServer() {
  Stop();
}

Roe<void> RequestServer::Add(ServedProtocol protocol, RequestHandler handler) {
  if (protocol.protocol_id.empty() || !handler) {
    return Error("request server: a protocol needs an id and a handler");
  }
  protocol.policy = WithoutReadOnce(protocol.policy);
  std::lock_guard lock(state_->mu);
  if (state_->entries.contains(protocol.protocol_id)) {
    return Error("request server: " + protocol.protocol_id + " is served by this server already");
  }
  const std::string id = protocol.protocol_id;
  state_->entries.emplace(id, State::Entry{std::move(protocol), std::move(handler), nullptr});
  state_->stopped.store(false);
  return {};
}

Roe<void> RequestServer::Serve(ServedProtocol protocol, RequestHandler handler) {
  const std::string id = protocol.protocol_id;
  if (auto added = Add(std::move(protocol), std::move(handler)); !added) {
    return added;
  }
  ChannelPolicy policy;
  {
    std::lock_guard lock(state_->mu);
    policy = state_->entries.at(id).protocol.policy;
  }
  auto port = state_->guest.Port(id, policy);
  const bool served = port && port->Serve([weak = std::weak_ptr<State>(state_), id](PortChannel channel) {
    if (auto state = weak.lock()) {
      State::AcceptOn(state, id, std::move(channel));
    } else if (channel.session) {
      channel.session->Close();
    }
  });
  std::lock_guard lock(state_->mu);
  if (!served) {
    state_->entries.erase(id);
    return Error("request server: another port serves " + id);
  }
  state_->entries.at(id).port = std::move(port);
  return {};
}

void RequestServer::Accept(const std::string& protocol_id, PortChannel channel) {
  State::AcceptOn(state_, protocol_id, std::move(channel));
}

void RequestServer::Stop() {
  state_->stopped.store(true);
  std::vector<std::shared_ptr<ProtocolPort>> ports;
  {
    std::lock_guard lock(state_->mu);
    for (auto& [id, entry] : state_->entries) {
      (void)id;
      if (entry.port) {
        ports.push_back(std::move(entry.port));
      }
    }
  }
  for (auto& port : ports) {
    port->StopServing(); // no new opens; those open stay with their holders
  }
}

size_t RequestServer::ReceivingChannels() const {
  std::lock_guard lock(state_->mu);
  size_t n = 0;
  for (const auto& [key, count] : state_->receiving) {
    (void)key;
    n += count;
  }
  return n;
}

size_t RequestServer::HeldStreams() const {
  std::lock_guard lock(state_->mu);
  size_t n = 0;
  for (const auto& [id, count] : state_->held_total) {
    (void)id;
    n += count;
  }
  return n;
}

} // namespace pp::amp
