# AMP Channel — L3 normative contract

> The protocols that run on channels (the protocol-id map, the call-media bundle, the circuit tunnel's requests) are a host's, not this contract's (§ Protocols on channels).

**Status:** Foundation spec (2026-08-30). Normative for amp L3 (`include/amp/L3/`, `src/L3/`).
**Stack:** [STACK.md](../architecture/STACK.md) · L2 [AMP-SESSION.md](AMP-SESSION.md) · L1 [ADP.md](ADP.md)  
**Version axes:** the ADP wire version (a packet's first byte), per-channel `protocol_id`

## Role

L3 **AMP Channel** replaces Yamux + app `StreamFrameIo` framing:

- Multiplex logical conversations on one **Session**
- Map channel class → ADP QoS ([STACK.md § QoS](../architecture/STACK.md#qos-mapping-fixed-at-channel-open))
- Fragment/reassemble large L4 messages (up to app max, e.g. 256 KiB)
- Port `StreamIoPolicy` semantics (drop oldest, read_once, timeouts)

L2 AEAD wraps **L3 frame bytes**. L4 payloads inside L3 DATA frames are unchanged (their schemas are the host's).

## Channel identifiers

| Id | Reserved use |
|----|----------------|
| **0** | Capability / identify plane ([A016](../architecture/DECISIONS.md#a016--channel-0--capability--identify-plane)) |
| **1 … 0xFFFF_FFFE** | Dynamic; allocated by opener |
| **0xFFFF_FFFF** | Illegal |

`protocol_id` is a UTF-8 string (e.g. `/pp/rpc/chat/1.0.0`) carried in OPEN.

L4 ids name **conversation kinds**, not product features; the complete set and when to mint a new id are the host's.

## Channel classes

| Class | ADP QoS | Duplex | Typical `protocol_id` |
|-------|---------|--------|------------------------|
| **Transactional** | Reliable | half; `read_once` | `/pp/rpc/chat/1.0.0`, `/pp/rpc/history/1.0.0` |
| **Control** | Reliable | half or full | a host's reach protocol, ch0 |
| **Bulk** | Reliable | half | `/pp/blob/1.0.0` |
| **Realtime** | BestEffort | full | Opus/media relay media frames |
| **RealtimeControl** | Reliable | full | call-media hello/teardown on same call |

Class is fixed at OPEN and selects ADP QoS for the channel lifetime.

## L3 frame types

All multi-byte integers **little-endian** unless noted.

### Common header

9 B, sealed inside the packet (wire v2, [A029](../architecture/DECISIONS.md#a029--a-smaller-packet-one-sealed-header-derived-nonces-no-second-tag) H1): a path observer sees neither channel nor seq. The packet's first byte carries the wire version; the frame has none.

| Field | Size | Notes |
|-------|------|-------|
| `frame_type` | 1 | see below |
| `channel_id` | 4 | u32 |
| `channel_seq` | 4 | per-channel, per-direction; Reliable channels only |

### Frame types

| Value | Name | Payload |
|-------|------|---------|
| 0 | `Open` | `protocol_id` LenUtf8, `channel_class` u8, `flags` u16 |
| 1 | `OpenAck` | `result` u8 (0=ok) |
| 2 | `Data` | L4 bytes or fragment (see § Fragmentation) |
| 3 | `Close` | optional reason LenUtf8 |
| 4 | `Reset` | error code u32 |
| 5 | `Frag` | fragmentation meta + chunk (Reliable bulk/large txn) |

**LenUtf8:** `u32` LE byte count + UTF-8 (the pp binary wire profile's string, but with an LE length for L3).

After the link opens the packet, the parser dispatches on `frame_type` and enforces per-channel ordering for Reliable.

## Channel lifecycle

```text
        OPEN ──────────────► OPEN_ACK (ok)
          │                      │
          ▼                      ▼
       DATA ◄────────────────► DATA
          │                      │
    CLOSE / RESET            CLOSE / RESET
          │                      │
          ▼                      ▼
       terminal               terminal
```

| Event | Scope |
|-------|--------|
| **RESET** | This channel only; drop queued outbound |
| **CLOSE** | Graceful; Reliable may drain |
| **Session fail** | All channels on peer |

### Order (v9)

**Each channel keeps its own order; channels do not wait for each other** (pp-specs [traffic-classes](https://github.com/people-post/pp-specs/tree/main/programs/traffic-classes)
TC004). A link hands its reliable packets up as they arrive (the handshake's plain packets excepted), so:

- a reliable channel's DATA, FRAG and CLOSE are read in its `channel_seq` order — one that arrives early waits for the
  ones before it; one already read is dropped;
- a frame of a channel whose OPEN has not been read yet (or, on the opener's side, whose OPEN_ACK has not come back)
  waits until it opens, and is dropped if the open is refused; on the opener's side of a lossy channel, the peer's
  DATA or FRAG opens it instead (§ A lossy channel's open);
- OPEN, OPEN_ACK and RESET are read at once; a RESET drops what its channel held;
- what waits is bounded (1024 frames a channel, 8192 a link: more and the channel is reset as a bad message) and goes
  after the reassembly timeout when its channel never opened.

Messages on **different** channels of one link may arrive in another order than sent: a lost packet of one channel no
longer holds the others back. Nothing changes on the wire: a sender of any version is read the same way, and a reader
before v9 (in order across the link) is a case of the rule above.

### A lossy channel's open (v10.5)

A channel of a class whose QoS is BestEffort (Realtime) has its OPEN and OPEN_ACK sent as lossy frames, so either can be
lost on the way. The opener's schedule is the only clock; nothing changes on the wire.

- **The opener** sends the OPEN of such a channel again 250 ms after it first went, then after 500, 1000, 2000 and 4000
  ms: 5 more at most. It stops when the channel opens or ends. Only a channel opened at an id of the opener's own range
  is resent; a Reliable class's OPEN, and an open at a fixed id, go once.
- **The receiver** keeps no schedule. It answers a repeat of an OPEN whose lossy channel the peer opened and which is
  open here with its OPEN_ACK, one for each repeat, at most 5 times a channel; past that, and while the channel is
  closing, nothing. A repeat takes nothing from the open budget and is never refused. A repeat of an OPEN whose channel
  is among the last 256 that ended here on the link opens nothing and is not answered; one that ended before those is
  a new OPEN. An OPEN refused here leaves no record: its repeat is a new OPEN, refused again, under the open budget as
  any.
- **The peer's first DATA or FRAG** on a channel the opener holds as opening opens it: the peer took the OPEN, and its
  OPEN_ACK is lost on the way. It is read with what the peer sent ahead of it, in the peer's order (a CLOSE sent after
  it comes after it). A CLOSE first does not open it; a RESET ends it; a refusing OPEN_ACK after it opened ends it.
- **An OPEN_ACK** that is not a refusal opens only a channel that is opening: one behind the peer's first frame, or an
  answer that crosses the opener's close, finds the channel open or closing here and changes nothing. A refusing one
  ends the channel in any state it has here.
- A link that goes ends every resend on it: nothing is sent after, and no timer is left.

Bounds, toward a peer that answers nothing: one channel's OPEN goes 6 times in 7.75 s; n lossy channels opening at once
send n + 5n OPENs, n at most the channel cap. A receiver sends at most 6 OPEN_ACKs for a channel: the first, and 5
answers. A channel opened and ended in a loop sends none again: its resends end with it. An end before v10.5 sends each
frame once and answers no repeat: a lost OPEN from such an opener is not recovered, nor a lost OPEN_ACK to it; a lost
OPEN_ACK from such a receiver opens the channel at the receiver's first frame on it. Such a receiver also takes a repeat
of an OPEN whose channel it ended (its CLOSE or RESET lost on the way) as a new open, as it takes an OPEN the network
delivers late: it answers, and both ends hold the channel open, the receiver's a new one at the same id.

### Failure propagation

Matches [STACK.md § Failure propagation](../architecture/STACK.md#failure-propagation).

## Channel 0 — capability plane

Opened immediately after Session `Established`.

**Dialer (outbound link) opens channel 0** and sends a capability payload; **responder OpenAcks and replies** with its own payload on the same channel ([A016](../architecture/DECISIONS.md#a016--channel-0--capability--identify-plane)). Wired from `PeerLinkManager::OnLinkEstablished`.

**Payload (Transactional / Control DATA)**, leading byte `4` (`2` is session control, `5` a receiver report, below; `1`, the payload before it said what the node runs, and `3`, that alone, are retired and refused):

- `local_peer_id`
- `listen_multiaddrs[]`
- `protocols[]` supported (includes circuit / media-relay protocol ids when hosted)
- what the node runs: `amp_wire` (u8), `node_version` (len-prefixed UTF-8), `features[]` (string list). A serving node (and a desktop in the node role) fills `node_version` with its build's version; an app in the client role sends it empty. `RemoteCapability(peer_id)` reads a connected peer's.

- Amp's own features (v8.2): `amp_features[]` (string list) after `features`, **only when not empty** — an offer without
  them is byte for byte the one before. Named by Amp, not the host: `amp-receiver-reports/1` says this side reads
  receiver reports; `amp-carrier-tiers/1` (v9.2) that it takes carriers per tier on its nested links. Bytes there that
  are no string list are some other release's, read as none. A nested link (v9.2) sends an offer with `amp_features`
  only — the dialing end first, the other answering once — and nothing else on its channel 0.

A decoder ignores bytes past the fields it knows (a later version's). Until 2026-11-12 the node's claims went as a second message (leading byte `3`) so a peer before them could drop it; with no bridges pre-release they ride the payload.

**Receiver report** (v8.2; pp-specs [traffic-classes](https://github.com/people-post/pp-specs/tree/main/programs/traffic-classes) phase 2), leading byte `5`: when this side's best-effort
packets arrived, so the peer that sent them learns the path's delay and loss on streams nothing acknowledges. Sent
only to a peer whose offer names `amp-receiver-reports/1` (a release before reads it as an unreadable offer: it
answers with its own offer at most once, as for any). Little-endian:

```
[0x05][version 0x01][count u16] then count × [seq u32][arrival_ms u32]
```

`seq` is the ADP best-effort packet's sequence number; `arrival_ms` the receiver's clock (ms, mod 2^32), whose
differences only are used. At most 256 entries, in arrival order; at most one report per link per 100 ms, while
packets arrived. Packets the sender sent between a report's lowest and highest `seq` that it does not list count as
lost. Bytes past the entries are a later version's; a version other than 1 is ignored (its sender knows from our offer
that we read 1). A nested (circuit) link's carrier reports for it.

Channel 0 may stay open (long-lived control) or close after exchange — implementation policy; default **long-lived, Reliable Control**.

Replaces libp2p Identify stream on the AMP path.

## Fragmentation (L3)

**A link's frame budget** decides when a message fragments: the largest frame its transport carries in one packet (`ChannelMux::SetMaxFrameBytes`). A direct ADP link carries one sealed packet's payload, **1203 B** (a DATA frame up to 1194 B of message, fragments of 1178 B). A carrier-backed (nested) link carries what rides one DATA frame of its outer link whole, less the inner packet's lane wrapper, header and tag: **1168 B** (1143 B per fragment), so the outer link never fragments an inner packet again. L3 fragments larger L4 messages:

| Field (Frag payload) | Size |
|----------------------|------|
| `msg_id` | 8 |
| `frag_index` | 2 |
| `frag_count` | 2 |
| `total_len` | 4 |
| `chunk` | remainder |

- **Reliable** channels: reassemble in order; dup `msg_id`+index dropped; incomplete assembly times out (default **30 s**).
- **BestEffort** (optional, video): may skip missing frags; out of scope for v1 control paths.

Max reassembled size defaults match today’s stream caps:

| Policy | Default max |
|--------|-------------|
| Control JSON | 256 KiB |
| Bulk (blob) | per `AmpChannelLimits::kMaxBulkFrameBytes` |
| Call media | per `AmpChannelLimits` / product policy |

## Channel policies (port StreamIoPolicy)

Core factories: pp-cpp-amp `amp/L3/ChannelPolicy.h` (Amp owns Bulk class + size). A host's L4 factories wrap them (product-only extras + `read_once` / timeouts). See [OWNERSHIP](../architecture/OWNERSHIP.md).

| Factory | Class | `read_once` | Read timeout | Home |
|---------|-------|-------------|--------------|------|
| `CallMediaChannelPolicy` | Realtime | no | off | core |
| `CallMediaControlChannelPolicy` | RealtimeControl | no | off | product |
| `MediaRelayDataChannelPolicy` | Realtime | no | off | product |
| `MediaRelayClientChannelPolicy` | RealtimeControl | no | off | product |
| `CircuitTunnelChannelPolicy` | Control | no | off | product |
| `CircuitCarrierChannelPolicy` | Realtime | no | off | core |
| `ControlJsonChannelPolicy` | Control | yes | 8 s (callers pass their deadline) | core |
| `MakeBulkChannelPolicy` / `BulkChannelPolicy()` | Bulk | no | off | **core** |
| `BulkChannelPolicy(bool)` (wrap + timeout) | Bulk | configurable | 8 s (client: remaining operation time; inbound: 15 s) | product |

No policy queues or drops outbound (pp-cpp-amp v6.0.0): a session sends each payload to its mux at once; a reliable frame waits there for window space, a best-effort one goes to the link. The drop-oldest caps (64 call-media, 2 hop, 6 client, 1 control) never filled and are gone.

**Read timeout is enforced** (pp-cpp-amp v2.15.0+): a channel with nothing *inbound*
for that long is reset (`read-timeout` to the local side, RESET to the peer); the clock
starts at open / bind and restarts on every inbound DATA or FRAG, not on sends. So:

- **Long-lived legs have it off** — call control and media, media-relay attach and hop,
  circuit tunnels and carriers. Each is legitimately silent on one side for long
  stretches (standby-path heartbeat 10 s, a publisher gets nothing back, reservations,
  one-way splices); their coordinators own handshake deadlines and liveness.
- **Request/response channels keep it**, sized to the slowest legitimate reply: the
  inbound side of a request answered by a worker (`InboundReplyPolicy`) waits for the
  whole job — dial-back serving waits for its sequential target walk (4 × 15 s + 5 s);
  an inbound blob fetch drains its reply outbound-only after `Close`, so it gets the
  client's 15 s operation deadline.

Checked on the mux tick (`EndpointPump` io thread), so it fires up to one tick late.

**State tied to a channel is released in its closed callback.** A channel's end — the peer's
CLOSE / RESET, a read timeout, the link dropping, a failed write, a local close — reaches L4
**only** through the closed callback (never as a frame error), and peers usually just close
instead of sending a goodbye message. Anything kept per channel (a relay participant, a tunnel,
an in-flight request, a placeholder) must be released there or by a deadline. Since pp-cpp-amp
v2.16.0 a closed session also drops its handlers, so a handler may hold the session (and
since v2.16.1 it forgets its mux, so it may outlive its link); and dial
keys registered for one job are dropped with `UnregisterEndpoint` when it ends
([pp-cpp-amp STACK § Lifetimes](../architecture/STACK.md)).
The closed callback can run while the component's own lock is held (a write that fails inside
`Send`): post the release to the io strand rather than locking inline.

## Protocols on channels

What runs on a channel is the embedder's, not this library's ([OWNERSHIP](../architecture/OWNERSHIP.md)), and its docs keep it: the map of `protocol_id`s to their L4 shapes, an app's call-media bundle with its path migration, failover and end of a call, a host's circuit tunnel requests, the kinds of conversation and the gate for a new `protocol_id`.

## Nested Session carrier ([A024](../architecture/DECISIONS.md#a024--amp-call-media-over-circuit--nested-session))

For Amp **call-media** over circuit, the bridged channel is **not** the product L4 pipe. Outer `target_protocol` is Amp `kAmpCircuitCarrierProtocolId` (`/pp-amp/circuit-carrier/1.0.0`). After splice:

1. A and B run **inner MSH** over the carrier (`PeerLink` carrier mode; non-chunked `AmpAdpCarrier` MSH/sealed frames as ChannelSession DATA).
2. Inner `Session` + `ChannelMux` becomes a normal PeerLink; `OpenChannel` opens the call's control+media on that mux.
3. Outer policy: `CircuitCarrierChannelPolicy` (BestEffort Realtime) so media FRAG bursts are not stalled by ADP `reliable_window`.

**Carrier payloads** (one per carrier DATA message, first byte the kind):

| Kind | Layout | Use |
|------|--------|-----|
| `0` Msh / `2` MshChunk | `[kind][msh type][body]` | inner handshake: a message that fits one frame as `Msh`, a larger one as `MshChunk` pieces (first send and resends alike) |
| `1` Sealed / `5` SealedReliable | `[kind][number u32 LE][frame ciphertext][tag 16]` | inner data, sealed by the inner session ([AMP-SESSION.md § Sealing packets](AMP-SESSION.md#sealing-packets)): spaces CarrierBestEffort / CarrierReliable, `[kind][number]` the associated data |
| `3` LaneData | `[kind][lane seq u32 LE][inner payload]` | the reliable lane around a SealedReliable packet |
| `4` LaneAck | `[kind][cumulative u32][selective u64]` | lane acks (every nested link speaks the lane: no probe, no negotiation) |

Each inner space keeps a replay window (best effort 128, reliable 1024): a relay between the ends could replay an inner packet, and the window turns it away. An inner frame is at most the nested link's budget (§ Fragmentation), so a sealed inner packet rides one outer DATA frame whole.

A media-relay hop reachable only through a circuit is reached the same way: a nested Session, on which the hop's control channel and its data lane open as on a direct link (the single adopted tunnel channel of before is gone).

## Three objects (do not collapse)

| Object | Type |
|--------|------|
| **ChannelSession** | L3 pipe — replaces `DuplexFrameSession` |
| **PeerLinkManager** | peer link — replaces dial + warm in `PeerSessionManager` |
| **Domain session** | LiveCall, thread store, relay participant |

## Ownership hierarchy ([A027](../architecture/DECISIONS.md#a027--parent-only-destroy-l3l4-ownership-hierarchy))

Amp's tree. The rules themselves are the C++ repositories' one convention, [cpp-source-layout § 12](https://github.com/people-post/pp-specs/blob/main/programs/cpp-source-layout/README.md#12-ownership-and-lifetime)
(CS024); this section says where they show up in Amp.

```text
PeerLinkManager                 // owns PeerLink by key; elects/drops links (A026)
  └── PeerLink                  // owns ChannelMux
        └── ChannelMux          // owns channel records + handler slots
              └── ChannelSession  // durable owner = the L4 consumer's slot
                    └── on_frame_ / on_closed_   // non-owning; signal only
```

| § 12 rule | In Amp |
|------|---------|
| **1. Only the parent destroys** | `CloseQuiet`, `return false` from `on_frame_` and `on_closed` reasons are requests; the parent tears down, erases and unbinds (`ReleaseHandlers` / `SetDataHandler({})` after close). `~ChannelSession`'s unbind is a safety net only. |
| **2. One durable owner; a pin is short** | One slot owns each `ChannelSession`. `Bind` pins it for the current mux callback only. |
| **4. No use after erase** | Copy fields out, then `erase(id)` (the `AdoptClientChannel` pattern). |
| **5. Observers do not own** | Bind captures `weak_ptr` (or parent id + lookup), not a strong cycle into the L4 parent. |
| **7. Lifetime tickets** | One owner captures raw self through `pp::Lifetime`: `RuntimeCore` (`io_lifetime_`, the gate on its `IoExecutor`'s calls; `InvalidateAndWait` first thing in its destructor). |
| **`PeerLink` parent-only** | The manager drops loser links ([A026](../architecture/DECISIONS.md#a026--one-session-per-peerid-under-dual-dial-mesh-election)). L4 keeps no long-lived raw `PeerLink*`; it resolves via `peer_key`. |

**Mux:** copy handlers before invoke so parent unbind mid-callback does not destroy the running `std::function`. Mux never owns `ChannelSession`.

**Transitional:** some L4 paths still TearDown inside `on_frame_`; Bind’s dispatch pin makes that safe. Target shape remains signal → parent drop after dispatch.

## Threading

`ChannelSession` is **io-thread affine**. Heavy work posts to worker pool.

## Testing requirements

| Suite | Coverage |
|-------|----------|
| OPEN/ACK/CLOSE/RESET | single + parallel channels |
| QoS map | Reliable channel never sends BE ADP |
| Fragmentation | loss, reorder, dup, timeout |
| ch0 | capability round-trip |
| Policy | read_once, 8 s timeout; a best-effort session sends at once (no queue) |
| Isolate | RESET does not kill sibling channel |
| Ownership canaries | DualDial call-media (`CallMediaLeg*`); media-relay adopt + `Subscribe` after attach (`LocalHopFanoutRoundTrip`) |

## Related ADRs

[A014](../architecture/DECISIONS.md#a014--one-association-per-peer-pair) · [A016](../architecture/DECISIONS.md#a016--channel-0--capability--identify-plane) · [A018](../architecture/DECISIONS.md#a018--fragmentation-at-l3-not-l1) · [A019](../architecture/DECISIONS.md#a019--circuit-relay--channel-tunnel) · [A026](../architecture/DECISIONS.md#a026--one-session-per-peerid-under-dual-dial-mesh-election) · [A027](../architecture/DECISIONS.md#a027--parent-only-destroy-l3l4-ownership-hierarchy)
