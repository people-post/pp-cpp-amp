#pragma once

#include "amp/L3/ChannelPolicy.h"
#include "amp/L3/ChannelSession.h"
#include "amp/link/AmpGuest.h"
#include "amp/link/ProtocolPort.h"
#include "common/Error.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pp::amp {

/**
 * One request per channel on a served protocol, answered once or held as a stream (v9.8; docs/HOST_API.md § A
 * request/reply server): what a host serving a protocol to peers needs around Amp's port, written once. The wire is
 * the protocol's: the server sends only what its owner gives it (a reply, a held stream's frames and keepalive, a
 * refusal's bytes), and closes.
 *
 * A channel's first frame is its request; frames after it are ignored (the channel stays open, no error). A request
 * that does not come within `request_deadline` closes the channel without a word.
 */
struct ServedProtocol {
  std::string protocol_id;
  /** The channels' policy, as the protocol's wire has it (the server clears `read_once`: a reply follows the request). */
  ChannelPolicy policy;
  /** Applied just before the reply (a reply larger than a request may be; `read_once` cleared); none: `policy`. */
  std::optional<ChannelPolicy> reply_policy;
  /** The request must come within this long of the open; 0: no deadline (the policy's read_timeout still applies). */
  std::chrono::milliseconds request_deadline{0};
  /** Channels a peer may have receiving at once, and all peers but trusted ones together; 0: no cap. */
  size_t max_per_peer = 0;
  size_t max_total = 0;
  /** What a channel counts as receiving until: its request arrived, or its reply went (or it ended). */
  enum class CountUntil : uint8_t { RequestArrived, Replied };
  CountUntil count_until = CountUntil::Replied;
  /** Held streams a peer may have at once, and all peers together (ServedReply::Hold); 0: no cap. */
  size_t max_held_per_peer = 0;
  size_t max_held_total = 0;
  /** Sent on each held stream every `interval` until it closes (the protocol's own keepalive bytes); 0: none. */
  struct HeldKeepalive {
    std::chrono::milliseconds interval{0};
    std::vector<uint8_t> bytes;
  };
  HeldKeepalive held_keepalive;
};

/** Why a channel is refused at its open, before its request (RequestServerOptions::refusal gives the bytes). */
enum class RequestRefusal : uint8_t {
  /** `admit` said no. */
  NotAllowed,
  /** The peer has `max_per_peer` channels receiving. */
  PeerBusy,
  /** All peers have `max_total` channels receiving. */
  NodeBusy,
};

/** What a host decides about the channels it is opened, and where its handlers run. */
struct RequestServerOptions {
  /** At each open, on the io lane: must not block (read a pushed snapshot). Empty: every peer. */
  std::function<bool(const std::string& peer_id, const std::string& protocol_id)> admit;
  /** At each open, on the io lane, must not block: a trusted peer's channels are outside `max_total`. */
  std::function<bool(const std::string& peer_id, const std::string& protocol_id)> trusted;
  /** The bytes a refused open is sent before it is closed; none (or empty): the channel is reset instead. */
  std::function<std::optional<std::vector<uint8_t>>(RequestRefusal reason, const std::string& protocol_id)> refusal;
  /** Where a handler runs (a host's worker); empty: on the io lane, where it must not block. */
  std::function<void(std::function<void()>)> run_handler;
};

/** One request: which protocol, the authenticated PeerId it came from, its link, its bytes. */
struct ServedRequest {
  std::string protocol_id;
  std::string peer_id;
  LinkHandle link;
  std::vector<uint8_t> body;
};

/**
 * The answer side of one request, from any thread. Reply once (sent, then the channel closed), or Hold it as a stream
 * (Send any number, then Close or a final Reply). The channel closes when the last owner drops it unanswered. Every
 * write is posted to the io lane in order; after the channel ended each is a no-op.
 */
class ServedReply : public std::enable_shared_from_this<ServedReply> {
public:
  ~ServedReply();
  ServedReply(const ServedReply&) = delete;
  ServedReply& operator=(const ServedReply&) = delete;

  /**
   * Send `body`, then close. Counted once: a second Reply is ignored. On a held stream it is a final frame, then the
   * close. False when already answered or closed (nothing sent).
   */
  bool Reply(std::vector<uint8_t> body);
  /**
   * Hold the channel as a stream: no reply, frames sent as they come (Send), the protocol's keepalive meanwhile, until
   * Close, a final Reply, or the peer or link ends it. False past the protocol's held caps (answer in the protocol),
   * after a Reply, or once closed.
   */
  bool Hold();
  /** A frame on a held stream; false unless held and open. */
  bool Send(std::vector<uint8_t> frame);
  /** Close the channel (after what was sent). Idempotent. */
  void Close();
  /** The channel has not ended (as last seen on the io lane). */
  bool IsOpen() const;
  bool IsHeld() const;
  /** Told once when the channel ends — by the peer, the link, Close or a Reply — on the io lane; at once if it has. */
  void OnClosed(std::function<void()> on_closed);
  const std::string& PeerId() const;
  const std::string& ProtocolId() const;

private:
  friend class RequestServer;
  struct Shared;
  explicit ServedReply(std::shared_ptr<Shared> shared);
  std::shared_ptr<Shared> shared_;
};

using RequestHandler = std::function<void(ServedRequest request, std::shared_ptr<ServedReply> reply)>;

/**
 * Serves protocols, each with its handler, on one node's ports (a guest's, AmpRuntime::Guest() or a host's). Setup and
 * teardown from one thread; channels are handled on the node's io lane. The runtime must outlive the server.
 */
class RequestServer {
public:
  explicit RequestServer(AmpGuest guest, RequestServerOptions options = {});
  /** Stop. */
  ~RequestServer();
  RequestServer(const RequestServer&) = delete;
  RequestServer& operator=(const RequestServer&) = delete;

  /** Serve `protocol` on a port of the guest's node. Error: this server has it, or another port serves the id. */
  Roe<void> Serve(ServedProtocol protocol, RequestHandler handler);
  /** Take `protocol`'s channels from elsewhere (Accept: another port's Serve, e.g. a host's port to peers). */
  Roe<void> Add(ServedProtocol protocol, RequestHandler handler);
  /** A channel of `protocol_id` (added or served), bound already: on the io lane, as a port's Serve hands it. */
  void Accept(const std::string& protocol_id, PortChannel channel);
  /**
   * Stop serving: no new opens (those that come are closed). Open channels — awaiting a reply or held — stay with their
   * holders, who answer or close them. Idempotent.
   */
  void Stop();

  /** Channels counted receiving now, and held streams now (for tests and metrics). */
  size_t ReceivingChannels() const;
  size_t HeldStreams() const;

  /** Opaque: what the server and its replies share. */
  struct State;

private:
  std::shared_ptr<State> state_;
};

} // namespace pp::amp
