#pragma once

#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "amp/link/CodedFailure.h"
#include "amp/link/LinkIdentity.h"
#include "amp/link/Types.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pp::amp {

class MeshRuntime;
using AmpRuntime = MeshRuntime; // its name from v7.3 (link/AmpRuntime.h)

/**
 * A channel of a port: the link it is on, the peer's PeerId, the session bound to it, and its class (the one the open
 * named; a port with a policy per class bound it with that class's).
 */
struct PortChannel {
  LinkHandle link;
  std::string peer_id;
  std::shared_ptr<ChannelSession> session;
  ChannelClass cls = ChannelClass::Control;
};

/**
 * A port's policies, one per channel class (v7.7): control and media of one protocol id, told apart by the class each
 * open carries (pp-dude CR031 step 8). Each class at most once; the first is the default an open without a class
 * takes.
 */
using PortPolicies = std::vector<ChannelPolicy>;

/**
 * Why a port's open failed, one code a caller can act on. The dial's own reasons (LinkErr) are sorted into what to do
 * about them; the LinkErr's name stays in the failure's message. Local only: nothing here goes on the wire.
 */
enum class PortOpenErr : int32_t {
  Ok = 0,
  /** No address is known for the key (LinkErr::EndpointNotRegistered): find one first. */
  NoAddress,
  /** This node is at a limit or backing off (DialInBackoff, TooManyConcurrentDials, MaxLinksReached): try later. */
  Busy,
  /** The dial did not reach the peer (DialTimeout, TransportFailed, …): another path, or later. */
  Unreachable,
  /** The handshake failed: the peer is not who was dialed, or is broken. Do not retry blindly. */
  HandshakeFailed,
  /** The peer speaks another wire version. */
  VersionMismatch,
  /** The peer refused the channel (another refusal than RefusedNoHandler), or it ended before it opened. */
  Refused,
  /** The peer serves no such protocol. */
  RefusedNoHandler,
  /** The link the channel was on went (or the port did) before the channel opened. */
  LinkGone,
  /** The time ran out (the open is undone: a channel still opening is reset). */
  Timeout,
};
using PortOpenFailure = CodedFailure<PortOpenErr>;
using PortOpenRoe = CodedRoe<PortChannel, PortOpenErr>;
using PortOpenCb = std::function<void(PortOpenRoe)>;

/** What a dial's or an open's LinkErr means to a port's caller. */
PortOpenErr PortOpenErrOf(LinkErr err);
/** What an AwaitChannelOpen code means to a port's caller (the same name). */
PortOpenErr PortOpenErrOf(ChannelOpenErr err);

/** The handlers an outbound channel is bound with, at once (no frame the peer sends first is missed). */
struct PortHandlers {
  ChannelSession::FrameHandler on_frame;
  /** Told when the channel ends after it opened (never for an open that failed: the open's answer says that). */
  ChannelSession::ClosedCallback on_closed;
};

/**
 * A protocol on a link: Amp's half of the protocol port (docs/HOST_API.md § Step 3e; pp-dude CR031). Serve a protocol
 * id, open it on a peer's link, warm a peer — built only from AmpRuntime's supported surface. The mesh's port is the
 * same shape for a protocol to a peer (it reaches the peer, then opens through this one).
 *
 * Made by AmpRuntime::Port. The runtime must outlive its ports. Callbacks run on the runtime's io lane; Open, Warm
 * and ClearWarm may be called from any thread; Serve and StopServing are setup and teardown (as SetProtocolHandler).
 */
class ProtocolPort : public std::enable_shared_from_this<ProtocolPort> {
public:
  /** An inbound channel, bound: set its session's handlers before returning (or Reset it to turn it away). */
  using Inbound = std::function<void(PortChannel channel)>;

  ~ProtocolPort();
  ProtocolPort(const ProtocolPort&) = delete;
  ProtocolPort& operator=(const ProtocolPort&) = delete;

  const std::string& ProtocolId() const { return protocol_id_; }
  /** The default policy: the first (the only one of a port made with one). */
  const ChannelPolicy& Policy() const { return policies_.front(); }
  const PortPolicies& Policies() const { return policies_; }
  /** The policy for channels of class `cls`; null when this port has none for it. */
  const ChannelPolicy* PolicyFor(ChannelClass cls) const;

  /**
   * Serve the protocol: each channel a peer opens arrives bound to a session with this port's policy — with a policy
   * per class, its class's; a class it has none for is refused (reset at once, never handed over). False when
   * another port of this runtime serves the protocol id already (one server per protocol). A peer opening a protocol
   * no port serves is refused as RefusedNoHandler where the runtime refuses unhandled opens.
   */
  bool Serve(Inbound on_inbound);
  /** Stop serving (no new inbound channels; those open stay with their holders). Idempotent; the destructor does it. */
  void StopServing();
  bool IsServing() const { return serving_; }

  /**
   * Open the protocol to `peer` (a dial key or a PeerId): on a Connected link to the peer if there is one (the one
   * OpenChannel would use — but a direct link over a relayed one: a channel open while relayed stays put, a new one
   * goes direct once a direct link is up), else after dialing. The session is bound with `handlers` at once; `done` is told once, on
   * the io lane, within `within`: the channel when the peer took it, else why not.
   */
  void Open(const DialKey& peer, std::chrono::milliseconds within, PortHandlers handlers, PortOpenCb done);
  /** Open on the one link `link` names (a relay's target link). */
  void Open(LinkHandle link, std::chrono::milliseconds within, PortHandlers handlers, PortOpenCb done);
  /**
   * The same with the policy of class `cls` (a port with a policy per class: a call's media beside its control). A
   * class this port has no policy for answers Refused at once.
   */
  void Open(const DialKey& peer, ChannelClass cls, std::chrono::milliseconds within, PortHandlers handlers,
            PortOpenCb done);
  void Open(LinkHandle link, ChannelClass cls, std::chrono::milliseconds within, PortHandlers handlers,
            PortOpenCb done);

  /** Keep the peer's link up while idle (MarkWarm), and stop (ClearWarm). */
  void Warm(const DialKey& peer);
  void ClearWarm(const DialKey& peer);

private:
  friend class MeshRuntime;
  struct Attempt;

  ProtocolPort(AmpRuntime& runtime, std::string protocol_id, PortPolicies policies);
  /** The open of `policy`'s class, by key or on a link (the public Opens). */
  void OpenWith(const DialKey& peer, const ChannelPolicy& policy, std::chrono::milliseconds within,
                PortHandlers handlers, PortOpenCb done);
  void OpenWith(LinkHandle link, const ChannelPolicy& policy, std::chrono::milliseconds within, PortHandlers handlers,
                PortOpenCb done);
  /**
   * The link an open by `peer` uses: OpenChannel's (the key's own Connected link, else the peer's best), except a
   * relayed one while a direct link to the same peer is up — then the direct one.
   */
  std::optional<LinkHandle> LinkForOpen(const DialKey& peer) const;
  /** On the lane: open on `link` and wait for the peer until `deadline_ms` (Amp clock). */
  void OpenOnLink(LinkHandle link, int64_t deadline_ms, PortHandlers handlers, const std::shared_ptr<Attempt>& attempt);
  /** On the lane: bind the just-opened channel with `handlers`, then answer when the peer takes it (or not). */
  void BindAndAwait(LinkHandle link, uint32_t channel_id, int64_t deadline_ms, const PortHandlers& handlers,
                    const std::shared_ptr<Attempt>& attempt);

  AmpRuntime& runtime_;
  const std::string protocol_id_;
  const PortPolicies policies_;
  bool serving_ = false;
};

} // namespace pp::amp
