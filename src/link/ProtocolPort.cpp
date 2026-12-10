#include "amp/link/ProtocolPort.h"

#include "amp/L3/ChannelMux.h"
#include "amp/link/AmpRuntime.h"
#include "amp/link/PeerLink.h"
#include "amp/link/RuntimeAccess.h"

#include <algorithm>
#include <string>
#include <utility>

namespace pp::amp {

namespace {

const char* LinkErrName(const LinkErr err) {
  switch (err) {
    case LinkErr::Ok:
      return "Ok";
    case LinkErr::EndpointNotRegistered:
      return "EndpointNotRegistered";
    case LinkErr::DialInBackoff:
      return "DialInBackoff";
    case LinkErr::TooManyConcurrentDials:
      return "TooManyConcurrentDials";
    case LinkErr::MaxLinksReached:
      return "MaxLinksReached";
    case LinkErr::AssociationNotReady:
      return "AssociationNotReady";
    case LinkErr::LinkNotFound:
      return "LinkNotFound";
    case LinkErr::NestedCarrierIncomplete:
      return "NestedCarrierIncomplete";
    case LinkErr::DialTimeout:
      return "DialTimeout";
    case LinkErr::HandshakeFailed:
      return "HandshakeFailed";
    case LinkErr::TransportFailed:
      return "TransportFailed";
    case LinkErr::DualDialLost:
      return "DualDialLost";
    case LinkErr::ChannelOpenFailed:
      return "ChannelOpenFailed";
    case LinkErr::VersionMismatch:
      return "VersionMismatch";
    case LinkErr::Generic:
      return "Generic";
  }
  return "?";
}

PortOpenRoe Fail(const PortOpenErr err, std::string message) {
  return PortOpenFailure::Of(err, std::move(message));
}

PortOpenRoe FailFromLink(const CodedFailure<LinkErr>& failure) {
  return Fail(PortOpenErrOf(failure.GetCode()),
              failure.message + " [" + LinkErrName(failure.GetCode()) + "]"); // the dial's own reason stays readable
}

} // namespace

PortOpenErr PortOpenErrOf(const LinkErr err) {
  switch (err) {
    case LinkErr::Ok:
      return PortOpenErr::Ok;
    case LinkErr::EndpointNotRegistered:
      return PortOpenErr::NoAddress;
    case LinkErr::DialInBackoff:
    case LinkErr::TooManyConcurrentDials:
    case LinkErr::MaxLinksReached:
    case LinkErr::ChannelOpenFailed: // the link's mux took no more channels
      return PortOpenErr::Busy;
    case LinkErr::HandshakeFailed:
      return PortOpenErr::HandshakeFailed;
    case LinkErr::VersionMismatch:
      return PortOpenErr::VersionMismatch;
    case LinkErr::AssociationNotReady:
    case LinkErr::LinkNotFound:
      return PortOpenErr::LinkGone;
    case LinkErr::NestedCarrierIncomplete:
    case LinkErr::DialTimeout:
    case LinkErr::TransportFailed:
    case LinkErr::DualDialLost:
    case LinkErr::Generic:
      return PortOpenErr::Unreachable;
  }
  return PortOpenErr::Unreachable;
}

PortOpenErr PortOpenErrOf(const ChannelOpenErr err) {
  switch (err) {
    case ChannelOpenErr::Ok:
      return PortOpenErr::Ok;
    case ChannelOpenErr::Refused:
      return PortOpenErr::Refused;
    case ChannelOpenErr::RefusedNoHandler:
      return PortOpenErr::RefusedNoHandler;
    case ChannelOpenErr::LinkGone:
      return PortOpenErr::LinkGone;
    case ChannelOpenErr::Timeout:
      return PortOpenErr::Timeout;
  }
  return PortOpenErr::Refused;
}

/** One Open: answered once, by whichever comes first — the open's end or the deadline. On the io lane. */
struct ProtocolPort::Attempt {
  Attempt(AmpRuntime& rt, PortOpenCb cb, ChannelPolicy p) : runtime(rt), done(std::move(cb)), policy(std::move(p)) {}
  AmpRuntime& runtime;
  PortOpenCb done;
  /** The policy the channel opens and binds with (its class the one the open names). */
  const ChannelPolicy policy;
  bool answered = false;
  AmpRuntime::TimerId deadline_timer = 0;

  /** False when it was answered already. `from_deadline`: the deadline's own timer (nothing to cancel). */
  bool Answer(PortOpenRoe result, const bool from_deadline = false) {
    if (answered) {
      return false;
    }
    answered = true;
    if (!from_deadline && deadline_timer != 0) {
      runtime.CancelTimer(deadline_timer);
    }
    auto cb = std::move(done);
    done = nullptr;
    if (cb) {
      cb(std::move(result));
    }
    return true;
  }
};

ProtocolPort::ProtocolPort(AmpRuntime& runtime, std::string protocol_id, PortPolicies policies)
    : runtime_(runtime), protocol_id_(std::move(protocol_id)), policies_(std::move(policies)) {}

const ChannelPolicy* ProtocolPort::PolicyFor(const ChannelClass cls) const {
  const auto found =
      std::find_if(policies_.begin(), policies_.end(), [cls](const ChannelPolicy& p) { return p.cls == cls; });
  return found != policies_.end() ? &*found : nullptr;
}

ProtocolPort::~ProtocolPort() {
  StopServing();
}

bool ProtocolPort::Serve(Inbound on_inbound) {
  if (serving_ || !runtime_.ClaimPortProtocol(protocol_id_)) {
    return false;
  }
  serving_ = true;
  // The handler outlives no port: StopServing removes it. It still holds the port weakly (a handler in flight on the
  // lane while the port is destroyed elsewhere binds nothing).
  runtime_.SetProtocolHandler(
      protocol_id_, [weak = weak_from_this(), on_inbound = std::move(on_inbound)](
                        const LinkHandle link, const std::string& peer_id, const uint32_t channel_id) {
        auto self = weak.lock();
        if (!self || !on_inbound) {
          return;
        }
        // The class the open named (on the wire): a port with a policy per class binds with that class's.
        auto cls = self->Policy().cls;
        (void)RuntimeAccess::Core(self->runtime_).WithLiveLink(link, [&](PeerLink& live) {
          if (const auto* mux = live.Mux()) {
            cls = mux->Class(channel_id);
          }
        });
        const ChannelPolicy* policy = self->policies_.size() == 1 ? &self->Policy() : self->PolicyFor(cls);
        auto session = self->runtime_.BindChannel(link, channel_id, policy ? *policy : self->Policy(),
                                                  [](Roe<std::vector<uint8_t>>) { return true; });
        if (!session) {
          return; // the link went
        }
        if (!policy) {
          session->Reset(); // a class this port has no policy for: refused, never handed over
          return;
        }
        on_inbound(PortChannel{link, peer_id, std::move(session), cls});
      });
  return true;
}

void ProtocolPort::StopServing() {
  if (!serving_) {
    return;
  }
  serving_ = false;
  runtime_.RemoveProtocolHandler(protocol_id_);
  runtime_.ReleasePortProtocol(protocol_id_);
}

void ProtocolPort::Open(const DialKey& peer, const std::chrono::milliseconds within, PortHandlers handlers,
                        PortOpenCb done) {
  OpenWith(peer, Policy(), within, std::move(handlers), std::move(done));
}

void ProtocolPort::Open(const LinkHandle link, const std::chrono::milliseconds within, PortHandlers handlers,
                        PortOpenCb done) {
  OpenWith(link, Policy(), within, std::move(handlers), std::move(done));
}

void ProtocolPort::Open(const DialKey& peer, const ChannelClass cls, const std::chrono::milliseconds within,
                        PortHandlers handlers, PortOpenCb done) {
  if (const ChannelPolicy* policy = PolicyFor(cls)) {
    OpenWith(peer, *policy, within, std::move(handlers), std::move(done));
  } else if (done) {
    done(Fail(PortOpenErr::Refused, "amp port: no policy for that channel class"));
  }
}

void ProtocolPort::Open(const LinkHandle link, const ChannelClass cls, const std::chrono::milliseconds within,
                        PortHandlers handlers, PortOpenCb done) {
  if (const ChannelPolicy* policy = PolicyFor(cls)) {
    OpenWith(link, *policy, within, std::move(handlers), std::move(done));
  } else if (done) {
    done(Fail(PortOpenErr::Refused, "amp port: no policy for that channel class"));
  }
}

void ProtocolPort::OpenWith(const DialKey& peer, const ChannelPolicy& policy, const std::chrono::milliseconds within,
                            PortHandlers handlers, PortOpenCb done) {
  auto attempt = std::make_shared<Attempt>(runtime_, std::move(done), policy);
  const int64_t deadline_ms = runtime_.NowMs() + std::max<int64_t>(within.count(), 0);
  attempt->deadline_timer = runtime_.PostAt(deadline_ms, [attempt]() {
    (void)attempt->Answer(Fail(PortOpenErr::Timeout, "amp port: the channel did not open in time"),
                          /*from_deadline=*/true);
  });
  runtime_.PostToIo([weak = weak_from_this(), peer, deadline_ms, handlers = std::move(handlers), attempt]() mutable {
    auto self = weak.lock();
    if (!self) {
      (void)attempt->Answer(Fail(PortOpenErr::LinkGone, "amp port: the port is gone"));
      return;
    }
    // A Connected link to the peer carries the channel; only with none up does the open dial (as OpenChannel).
    if (const auto link = self->LinkForOpen(peer)) {
      self->OpenOnLink(*link, deadline_ms, std::move(handlers), attempt);
      return;
    }
    self->runtime_.EnsureAssociation(
        peer, [weak, peer, deadline_ms, handlers = std::move(handlers), attempt](LinkRoe dialed) mutable {
          if (attempt->answered) {
            return;
          }
          auto self = weak.lock();
          if (!self) {
            (void)attempt->Answer(Fail(PortOpenErr::LinkGone, "amp port: the port is gone"));
            return;
          }
          if (!dialed) {
            (void)attempt->Answer(FailFromLink(dialed.error()));
            return;
          }
          const auto link = self->LinkForOpen(peer);
          if (!link) {
            (void)attempt->Answer(Fail(PortOpenErr::LinkGone, "amp port: the link went after the dial"));
            return;
          }
          self->OpenOnLink(*link, deadline_ms, std::move(handlers), attempt);
        });
  });
}

void ProtocolPort::OpenWith(const LinkHandle link, const ChannelPolicy& policy, const std::chrono::milliseconds within,
                            PortHandlers handlers, PortOpenCb done) {
  auto attempt = std::make_shared<Attempt>(runtime_, std::move(done), policy);
  const int64_t deadline_ms = runtime_.NowMs() + std::max<int64_t>(within.count(), 0);
  attempt->deadline_timer = runtime_.PostAt(deadline_ms, [attempt]() {
    (void)attempt->Answer(Fail(PortOpenErr::Timeout, "amp port: the channel did not open in time"),
                          /*from_deadline=*/true);
  });
  runtime_.PostToIo([weak = weak_from_this(), link, deadline_ms, handlers = std::move(handlers), attempt]() mutable {
    auto self = weak.lock();
    if (!self) {
      (void)attempt->Answer(Fail(PortOpenErr::LinkGone, "amp port: the port is gone"));
      return;
    }
    self->OpenOnLink(link, deadline_ms, std::move(handlers), attempt);
  });
}

std::optional<LinkHandle> ProtocolPort::LinkForOpen(const DialKey& peer) const {
  const auto link = runtime_.ConnectedLinkFor(peer);
  if (!link) {
    return std::nullopt;
  }
  // OpenChannel's rule takes the key's own link first — a relayed (nested) one too, while a direct link to the same
  // peer has since come up (a punch or a dial upgraded the path). A port opens on the direct one then: a channel
  // already open stays where it is, a new one goes direct (pp-cpp-mesh's lab, L4).
  const std::string by_key = runtime_.SnapshotByDialKey(peer).peer_id;
  const auto links = runtime_.LinksOfPeer(by_key.empty() ? peer : by_key);
  const auto chosen =
      std::find_if(links.begin(), links.end(), [&](const LinkSnapshotEx& s) { return s.handle == *link; });
  if (chosen == links.end() || chosen->transport == TransportClass::Adp) {
    return link;
  }
  const auto direct = std::find_if(links.begin(), links.end(),
                                   [](const LinkSnapshotEx& s) { return s.transport == TransportClass::Adp; });
  return direct != links.end() ? std::optional<LinkHandle>(direct->handle) : link;
}

void ProtocolPort::OpenOnLink(const LinkHandle link, const int64_t deadline_ms, PortHandlers handlers,
                              const std::shared_ptr<Attempt>& attempt) {
  if (attempt->answered) {
    return;
  }
  runtime_.OpenChannel(
      link, protocol_id_, attempt->policy,
      [weak = weak_from_this(), link, deadline_ms, handlers = std::move(handlers), attempt](ChannelRoe opened) {
        if (!opened) {
          (void)attempt->Answer(FailFromLink(opened.error()));
          return;
        }
        auto self = weak.lock();
        if (!self) {
          (void)attempt->Answer(Fail(PortOpenErr::LinkGone, "amp port: the port is gone"));
          return;
        }
        self->BindAndAwait(link, opened.value(), deadline_ms, handlers, attempt);
      });
}

void ProtocolPort::BindAndAwait(const LinkHandle link, const uint32_t channel_id, const int64_t deadline_ms,
                                const PortHandlers& handlers, const std::shared_ptr<Attempt>& attempt) {
  // Bound at once: a frame the peer sends as it takes the channel finds its handler. The holder hears of the end
  // only once the channel opened; an open that fails is told through `done`.
  auto opened = std::make_shared<bool>(false);
  auto session = runtime_.BindChannel(link, channel_id, attempt->policy, handlers.on_frame,
                                      [opened, on_closed = handlers.on_closed](const ChannelEnd& end) {
                                        if (*opened && on_closed) {
                                          on_closed(end);
                                        }
                                      });
  if (!session) {
    (void)attempt->Answer(Fail(PortOpenErr::LinkGone, "amp port: the link went before the channel was bound"));
    return;
  }
  if (attempt->answered) {
    session->Reset(); // the deadline answered while the open was on its way: nobody will hold this channel
    return;
  }
  std::string peer_id;
  if (const auto snapshot = runtime_.SnapshotOf(link)) {
    peer_id = snapshot->peer_id;
  }
  const int64_t remaining = std::max<int64_t>(deadline_ms - runtime_.NowMs(), 0);
  runtime_.AwaitChannelOpen(
      link, channel_id, std::chrono::milliseconds(remaining),
      [attempt, session, opened, link, peer_id = std::move(peer_id)](ChannelOpenRoe settled) {
        if (attempt->answered) {
          session->Reset(); // the deadline answered first: nobody holds this channel
          return;
        }
        if (!settled) {
          session->CloseQuiet(); // AwaitChannelOpen reset it if it was still opening
          (void)attempt->Answer(Fail(PortOpenErrOf(settled.error().GetCode()), settled.error().message));
          return;
        }
        *opened = true;
        (void)attempt->Answer(PortChannel{link, peer_id, session, attempt->policy.cls});
      });
}

void ProtocolPort::Warm(const DialKey& peer) {
  runtime_.MarkWarm(peer);
}

void ProtocolPort::ClearWarm(const DialKey& peer) {
  runtime_.ClearWarm(peer);
}

} // namespace pp::amp
