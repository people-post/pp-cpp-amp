# STACK

Amp's big picture and layer map: the four layers and the objects they hold, how failures travel, one association per peer, QoS, security, the capability channel, fragmentation, circuits, addressing; then the entry points an embedder uses and the lifetimes it can rely on. Normative detail: [ADP](../contracts/ADP.md) (L1), [AMP-SESSION](../contracts/AMP-SESSION.md) (L2), [AMP-CHANNEL](../contracts/AMP-CHANNEL.md) (L3); why: [DECISIONS.md](DECISIONS.md).

> The big picture (§ Names to § Non-goals, and § Related docs) is merged here with this file's layer map and product entry. It is the stack as first designed (2026-08-30); *Since then* / *Now* notes say where it has changed.

**Status:** Foundation spec (2026-08-30)  
**Owner:** Hongwei + agents  
**Related:** [ADP.md](../contracts/ADP.md) (L1), [AMP-SESSION.md](../contracts/AMP-SESSION.md) (L2), [AMP-CHANNEL.md](../contracts/AMP-CHANNEL.md) (L3), [DECISIONS.md](DECISIONS.md) (the transport's; an app's stay with the app)

## Names

| Name | Scope |
|------|--------|
| **ADP** | L1 wire only — Association Datagram Protocol (`src/lib/amp/L1/`, `pp_base_adp`) |
| **AMP** | Full four-layer peer mesh stack built on ADP — **A**ssociation **M**esh **P**rotocol |

When migrating off TCP/QUIC/Yamux, say **AMP** or **ADP stack**. Reserve **ADP** for the UDP datagram layer.

## North star

Replace the product peer underlay (**TCP + Noise + Yamux**) with **UDP + AMP (L1–L3)**. Application payloads stay at L4 unchanged.

Libp2p shrinks to retained crypto/identity utilities; `Host::newStream` and stream transports retire from the product path.

## Four layers

```text
┌─────────────────────────────────────────────────────────┐
│  L4  Application protocols (kinds: identify / discover /│
│      reach / circuit / rpc / blob / realtime)           │
│      /pp/* and each layer's own ids and payloads        │
└─────────────────────────┬───────────────────────────────┘
                          │ messages ≤ app max (e.g. 256 KiB)
┌─────────────────────────▼───────────────────────────────┐
│  L3  AMP Channel                                        │
│      mux, OPEN/CLOSE/RESET, fragmentation, QoS policy   │
│      channel 0 = capabilities / identify                │
└─────────────────────────┬───────────────────────────────┘
                          │ AEAD plaintext (L2-full)
┌─────────────────────────▼───────────────────────────────┐
│  L2  AMP Session (FULL)                                 │
│      MSH handshake, PeerId bind, session AEAD, rekey    │
│      derives K_assoc → L1 HMAC                          │
└─────────────────────────┬───────────────────────────────┘
                          │ ADP payloads (≤ 1200 B per datagram)
┌─────────────────────────▼───────────────────────────────┐
│  L1  ADP Wire v1                                        │
│      HMAC bind, BestEffort + Reliable, path migrate     │
└─────────────────────────┬───────────────────────────────┘
                          │ UDP
                    PeerLinkManager
              (dial, warm, backoff, address book)
```

**Horizontal (not a layer):** `PeerLinkManager` — who to dial, warm/cold policy, circuit escalation, preferred multiaddrs. Evolves from today’s `PeerSessionManager`.

*Since then:* the diagram is the stack as designed (wire v1). Since v4.0.0 L1, the L2 envelope and the L3 frame header are one packet sealed once: a datagram is at most 1232 B, a sealed packet carries no HMAC and `K_assoc` keys only the handshake and control packets' HMAC (§ [Wire v2](#wire-v2-since-v400), [A029](DECISIONS.md#a029--a-smaller-packet-one-sealed-header-derived-nonces-no-second-tag)). The layers' headers and roles now: § [Layers](#layers).

## Layers

| Layer | Headers | Role |
|-------|---------|------|
| L1 ADP | `amp/L1/` | UDP association, Reliable/BestEffort, sealed data packets (through `IPacketProtection`), HMAC for the handshake and control packets |
| L2 MSH | `amp/L2/` | Session handshake, the packet AEAD (nonce from the packet number), rekey, session control |
| L3 mux | `amp/L3/` | Channel OPEN/CLOSE, FRAG to the link's frame budget, Bulk credit, capability codec |
| Link | `amp/link/` | Dial book, PeerLink, AmpRuntime / AmpStack / AmpDriver |

Since v8 the headers a host may include are under `include/amp/` (supported and testing); the internal ones (the
endpoint, the session, the mux, the link manager) are under `src/internal/amp/`, on Amp's own include path only
([HOST_API § The headers](../HOST_API.md#the-headers)).

Dependencies: `pp-cpp-common` + `pp-cpp-crypto` only. No product L4.

### Wire v2 (since v4.0.0)

One packet, sealed once. A data packet is the version/type byte, the 8 B association id and the packet number in
the clear, then the frame sealed with the session's keys: XChaCha20-Poly1305, the nonce derived from direction, packet
space, key epoch and packet number (never sent), the clear header as associated data — 29 B around the frame. The frame
(type, channel id, channel seq, fragment fields) travels sealed. Handshake and control packets (ack, close, keepalive)
keep a sequence number, a timestamp and an HMAC (33 B). The largest datagram is 1232 B, IPv6's smallest MTU less its
headers; a link's mux fragments to what one packet carries (`ChannelMux::SetMaxFrameBytes`). A carrier-backed link
seals its inner packets the same way, `[kind][number]` in the clear, each space with its own replay window. Peers on
wire v1 are refused. Design: [A029](DECISIONS.md#a029--a-smaller-packet-one-sealed-header-derived-nonces-no-second-tag).

### Release compatibility: readers tolerate, refusals say why

Additive on the wire in both directions with v6.0.0; no version byte changed.

- **L3 frames.** OPEN, OpenAck, CLOSE and RESET ignore bytes past the fields they know (new fields append). A
  frame type the reader does not know gets a RESET of its channel with code `ChannelMux::kResetCodeUnknownFrameType`
  (a bare RESET when the reader has no such channel; dropped on channel 0, the link's own). A new frame type must not
  use the channel seq, and must be optional or used only once the peer's offer says it is understood: a v6.0.0
  reader drops it silently. The RESET code reaches the terminal reason: the default code (1, every reset so far)
  still reads `"peer_reset"`; others read `"peer_reset: unknown-frame-type"` or `"peer_reset: code N"` — match with
  `ChannelMux::PeerResetCode`. Amp's own codes are from `0x1'0000`; the others are the product's.
- **MSH.** A message type the handshake does not know fails it at once
  (`MshAdpHandshake::kErrUnknownMessageType`, `HandshakeFailed`) instead of waiting for the timeout. A hello of
  another MSH version fails as `kErrUnsupportedVersion`, reported as `VersionMismatch` (not `HandshakeFailed`) on
  either side.
- **The ADP Close says why.** Its payload, empty in v6.0.0 and ignored by a v6.0.0 reader, carries an
  `adp::CloseReason`: `TableFull` (refused, or an idle link evicted for room), `Admission`, `HandshakeFailed`,
  `UnsupportedMshVersion` (followed by `[count][versions]`, the ones the closer speaks) and `Shutdown`; a close no
  reason fits sends none. A dialer maps each (`Connection::PeerClose`, `PeerLink::FailRefused`): table full,
  admission and shutdown stay `TransportFailed`, a handshake failure is `HandshakeFailed`, an unsupported MSH
  version `VersionMismatch`; no reason (a v6.0.0 peer) reads as before. `LinkEvent::peer_close_reason` carries it.
- **Who must update.** A `VersionMismatch` — the peer's version negotiation (wire), its hello or its Close (MSH)
  — sets `LinkEvent::version_mismatch` (`VersionMismatchInfo`: layer, ours, theirs, `VersionSkew` `PeerNewer` /
  `PeerOlder` / `Unknown`) on the `DialFailed` and `Dropped` events, and the error text says which side updates.
- **Channel 0's offer.** Leading byte 4 is frozen; fields append. An offer that does not decode is recorded
  (`PeerLinkManager::UnreadableCapability`, `AmpRuntime::UnreadableCapability`: "unreadable offer, byte N"), and
  the responder still answers with its own offer.

## Object hierarchy

Carry forward the three-object discipline of the earlier libp2p stream stack (pipe vs peer link vs domain session):

| Object | Question | Lifetime | Notes |
|--------|----------|----------|-------|
| **Endpoint** | UDP I/O + L1 demux? | Process | One or more per host; `Endpoint::Pump()` |
| **Association** (L1) | Which `assoc_id` + UDP path? | Until L1 Close / fatal error | Path migrate via `SetPeerEndpoint` |
| **Session** (L2) | Which **PeerId** + crypto epoch? | Until session fail or explicit close | Survives path migrate |
| **Channel** (L3) | Which **protocol / conversation**? | Until RESET or CLOSE | Siblings independent |
| **Domain session** (L4) | What product work? | Call, thread, relay hop | Never on the wire |

### Failure propagation

| Event | Effect |
|-------|--------|
| **Channel RESET** | That channel only; session + siblings continue |
| **Channel CLOSE** | Graceful end; drain or abort per policy |
| **Session rekey** | Channels stay open; new `session_epoch` |
| **Path migrate** (L1) | Session + channels unchanged |
| **Session fail** | All channels on that peer torn down |
| **Association Close** | Session ends |
| **Endpoint stop** | Everything on that socket |

Domain state (call roster, SQLite, jitter buffers) lives on L4 consumers — not on Channel/Session objects.

**Error escalation** follows the same hierarchy: each owner wraps its immediate child's
`CodedFailure` (code remap + `AppendFrom` on `message`; the type and its rules are pp-cpp-common's,
[CODED_FAILURE.md](https://github.com/people-post/pp-cpp-common/blob/main/docs/CODED_FAILURE.md)). The link-level codes are `LinkErr` (`link/Types.h`). The wraps, child to parent:

| Wrap | Child → parent codes |
|------|----------------------|
| `PeerLink::WrapConnectionFailure` | `adp::Connection::Err` → `PeerLink::Err`: `Closed`, `WindowFull` → `TransportUnavailable`; the rest (`PayloadTooLarge`, `SeqWrap`, `WireError`) → `TransportFailed` |
| `PeerLinkManager::WrapPeerLinkFailure` | `PeerLink::Err` → `LinkErr`: `DialTimeout`, `DualDialLost`, `VersionMismatch`, `HandshakeFailed` keep their names; `TransportUnavailable`, `TransportFailed`, `NoConnection`, `CarrierClosed`, `CarrierEnqueueFailed` → `TransportFailed`; `NotConnected` → `AssociationNotReady`; the rest → `Generic` |
| A channel's open (`AwaitChannelOpen`) | The open's outcome → `ChannelOpenErr` (`Refused`, `RefusedNoHandler`, `LinkGone`, `Timeout`; [HOST_API.md](../HOST_API.md)) |

## One association per peer pair (default)

**One long-lived Association + one Session per remote PeerId**, many Channels on top ([A026](DECISIONS.md#a026--one-session-per-peerid-under-dual-dial-mesh-election)).

| Anti-pattern | Why avoid |
|--------------|-----------|
| New assoc per chat message | Handshake + NAT churn |
| Separate assocs for media vs control | Double punch / double bind |
| Assoc per call | Breaks warm-peer policy |
| Keep both dual-dial links Connected | Two muxes → L4 TearDown / dangling `ChannelSession` |

**Dual-dial:** both sides may dial briefly; the link plane **elects** one Connected link (higher base58 PeerId’s outbound wins when both initiated; else keep already-Connected), then drops the loser **on Tick** (never `DropLink` the existing winner’s rival mid-`OnLinkEstablished` — UAF). Call-media OPEN glare stays on that single mux.

**Ownership:** only the parent destroys a child (manager → link/mux → `ChannelSession` → L4 slot; callbacks signal only) — the rules are [cpp-source-layout § 12](https://github.com/people-post/pp-specs/blob/main/programs/cpp-source-layout/README.md#12-ownership-and-lifetime); Amp's tree: [A027](DECISIONS.md#a027--parent-only-destroy-l3l4-ownership-hierarchy), [AMP-CHANNEL § Ownership](../contracts/AMP-CHANNEL.md#ownership-hierarchy-a027).

Media vs control separation uses **channels + QoS**, not separate UDP associations.

## QoS mapping (fixed at channel OPEN)

| L3 channel class | ADP QoS | Examples |
|------------------|---------|----------|
| Transactional, Control, Bulk | **Reliable** | chat, history, blob, dial-back, call hello/teardown |
| Realtime media | **BestEffort** | Opus, relay media frames |
| Realtime signaling on a call | **Reliable** | same call may use both classes on different channels |

**Rule:** L3 Reliable channels send only on ADP Reliable. Realtime media sends only on ADP BestEffort. Do not stack reliable byte streams on top of unreliable ADP for control.

Port today’s `StreamIoPolicy` concepts (`CallMediaIoPolicy`, `ControlJsonIoPolicy`, …) to **channel policies** at L3.

### Traffic classes (local, not on the wire)

Beside its class on the wire, a channel has a **traffic class** on each side: how urgent that side's sends on it are
(pp-specs [traffic-classes](https://github.com/people-post/pp-specs/tree/main/programs/traffic-classes); [HOST_API § Traffic classes](../HOST_API.md#traffic-classes-v81)). The mux's
`SendScheduler` orders frames waiting for window space by it: tier 1 earliest deadline first, tier 2 by weight,
tier 3 last, each stream within a work-conserving rate cap; a channel's own frames stay in order. Per-class counts
are kept per runtime (`AmpRuntime::TrafficByClass`).

## L2-full security (summary)

- **MSH** (Message Session Handshake): PQ peer authentication + forward secrecy — message-native transcript; semantic reference: the earlier libp2p PQ transport (ML-KEM-768 + ML-DSA-65).
- **Session profile:** **full only** on the product path ([A013](DECISIONS.md#a013--l2-full-session-only)).
- **Key separation** ([A015](DECISIONS.md#a015--k_assoc-and-k_session-from-msh-transcript)):
  - `K_assoc` → ADP L1 HMAC only
  - `K_session` → L2 AEAD only (never reuse labels)
- **AEAD AAD:** `session_epoch || channel_id || channel_seq || direction`
  *Now* (wire v2): the clear packet header is the associated data and the nonce derives from the packet number; channel id and seq travel sealed ([AMP-SESSION § Sealing packets](../contracts/AMP-SESSION.md#sealing-packets)).
- L4 E2E (chat body, call-media AEAD) remains; L2 hides metadata (envelope JSON, Identify addrs, relay control).

Transitional call Opus path (`CallMediaAdpPath`) used TCP-hello `K_assoc`; **delete when AMP call-media ships** ([A015](DECISIONS.md#a015--k_assoc-and-k_session-from-msh-transcript)).

## Channel 0 — capability plane

Immediately after Session completes, open **well-known channel 0** ([A016](DECISIONS.md#a016--channel-0--capability--identify-plane)):

- PeerId confirmation, supported L4 protocol ids, listen multiaddrs
- Relay/circuit capability flags
- Replaces libp2p Identify + partial peerstore on the product path

Dynamic protocols use `OPEN` with `protocol_id` (the same `/pp/*/1.0.0` and other layers' strings where applicable).

## Fragmentation

**L1 ADP payload cap stays 1200 B.** Multi-datagram **L3 messages** for L4 frames up to app max ([A018](DECISIONS.md#a018--fragmentation-at-l3-not-l1)) — analogous to today’s `u64` length-prefixed stream frames, but message-native.

*Now:* the limit is the datagram's, 1232 B, and each link fragments to its own frame budget (`ChannelMux::SetMaxFrameBytes`; [AMP-CHANNEL § Fragmentation (L3)](../contracts/AMP-CHANNEL.md#fragmentation-l3)).

## Circuit / media-relay (big-picture)

**Channel tunnel model** ([A019](DECISIONS.md#a019--circuit-relay--channel-tunnel)):

```text
A ──Session──► R ──Session──► B
     tunnel_ch_A              tunnel_ch_B
          └──── R forwards L3 frames opaque ────┘
```

- **v1 (shipped):** `CircuitTunnelCoordinator` splices opaque **L4 DATA** on A↔R and R↔B Sessions via `ChannelBridge` — message-oriented, non-blocking (not a sync `RequestBridge` port)
- **Future:** nested A↔B Session so relay sees only L2 ciphertext (full [A019](DECISIONS.md#a019--circuit-relay--channel-tunnel) blind)
- Target `protocol_id` in bridge JSON (replaces stream-bridge target protocol)

*Now:* the nested A↔B Session is built ([A024](DECISIONS.md#a024--amp-call-media-over-circuit--nested-session), [AMP-CHANNEL § Nested Session carrier](../contracts/AMP-CHANNEL.md#nested-session-carrier-a024)); the circuit and media-relay coordinators are a host's.

## Addressing

```text
/ip4/<host>/udp/<port>/adp/1.0.0/p2p/<PeerId>
```

Listen: one UDP socket per host (`Endpoint` demuxes many associations). Dial: create association toward `(ip, port)`; MSH binds PeerId.

*Now:* an address names its wire version, `/adp/2/`, and may name a host (`/dns4|dns6|dns/…`); the versionless `/adp/1.0.0/` is refused ([ADP § Addresses](../contracts/ADP.md#addresses), § [Lifetimes](#lifetimes-product-code-can-rely-on)).

## Product entry

**`AmpRuntime`** is the sole product-facing composer (ADR_LINK_PLANE), made by `AmpStack::Create` and driven by an
`AmpDriver` (or by hand). What a host is given, and which headers are supported or testing: [HOST_API](../HOST_API.md).
Its entry points:

- Dial / channel: `EnsureAssociation`, `OpenChannel`, `AwaitChannelOpen`, `BindChannel` (by key, or on a `LinkHandle`)
- Snapshots: `SnapshotByDialKey`, `SnapshotByPeerId`, `SnapshotOf`, `LinksOfPeer`, `IsReachable`, `IsConnected`
- Peer lookup vs dial state: a dial key names one dial slot, but a peer can have several links
  (ADP + relay carrier, A024). One rule picks the link traffic to a key uses (`ConnectedLinkFor`) — the key's
  own link when Connected, but a direct link to the same peer over a relayed one under the key (v8; the port's since
  v7.5), else the best Connected link to the key's peer (ADP, then carrier).
  `OpenChannel`, `AwaitChannelOpen` (pinned to that link at registration), `BindChannel`,
  `IsConnected`, `VerifyLink` and `GetLinkSnapshot` resolve through it, so a dial in flight under the key never
  hides a live link, and a channel opened by key is bound and awaited where it was opened. Dial state
  (`EnsureAssociation`, drops, backoff) stays on the key's own link.
- Handlers: `SetProtocolHandler`, `SetCapabilityHandler` (no `PeerLink&`)
- Node info: `SetAdvertisedNodeInfo` (node version, features) rides the capability offer with amp's wire version (channel 0's leading byte 4; the retired 1 and 3 are refused); `RemoteCapability(peer_id)` reads a connected peer's
- Version negotiation: a datagram of another wire version is answered (rate-limited, never larger than what it answers) with `[0xF0][16 B echo][count][versions]`; a dialer still handshaking fails at once as `VersionMismatch` (`LinkDropReason::VersionMismatch`, "version-mismatch")
- `SetRefuseUnhandledOpens(true)`: inbound opens for protocols without a handler are refused
  (OpenAck `kOpenAckNoHandler`) — the opener's `AwaitChannelOpen` fails at once (`RefusedNoHandler`) instead of
  seeing an open channel whose requests vanish. Off by default (raw muxes / tests bind by channel id).
  `AwaitChannelOpen` also fails as soon as a connected link reports the channel Closed.
  A channel opened on a `LinkHandle` is awaited on it (`AwaitChannelOpen(link, …)`: that link's mux, not whatever the
  key resolves to; `LinkGone` at once when the link is gone).
- Nested carrier: `EstablishNestedOverCarrier`, `EnableNestedCarrierAccept`
- Drive: `Start` / `Stop`, `Drive` / `Pump` / `Tick`, `PostToIo`, `WithIoLock`. **One driver:** the
  thread that runs the drive loop calls `ClaimDriver()` as it starts; from then on a drive from any
  other thread returns at once, doing nothing (`RefusedDrives()` counts them — a second driver is a
  bug). `OnDriverThread()` is true on that thread (unclaimed: on the thread inside a drive): where io
  work and handlers run, so nothing there may wait for posted io work. `Stop()` releases the claim.
  Unclaimed runtimes are driven by any thread, one at a time (harnesses driving by hand).
  `IsDriving()` may be read from any thread.
- **Posting never waits for a turn.** A drive holds the io lock for its whole turn (every posted task,
  timer and link callback runs under it). `PostToIo` / `PostDeferred` from a thread that does not
  hold the lock queue the task under a small lock of their own and wake a waiting driver; the next
  drain takes them, in the order they were posted. Posted from the lane itself (a task, a callback,
  inside `WithIoLock`), a task goes straight into the queue and can still run in the same turn. Why:
  a thread that holds a lock the lane needs — an app's UI lock inside a platform callback, while the
  lane posts to the UI — must not wait for the io lock just to post. Everything
  else that takes the io lock (`WithIoLock`, the link manager's calls, timers) still waits for the
  turn: such a thread must not call it. One wake per wait: a post and a change made under the lock
  share it. Arming a timer (`PostAfter` / `PostAt`) never waits either: off the lane it is queued as
  a post is and armed by the next turn, its id valid at once; it wakes a waiting driver by the rule a
  change under the lock does. `CancelTimer` still takes the lock — once it returns the timer never
  fires — and cancels a timer whose arming is still on its way.
- **Two guards a host can turn on** for the lane's two rules. *The lane stays short*:
  `SetSlowTurnReporter(threshold, report)` tells the host, after the lock is let go, about any turn
  that ran longer than `threshold` (wall clock), with its slowest part (`posted task`, `deferred task`,
  `timer`, `io tick`, `datagrams`, `link walk`, `link state`, `link-state listener`) and, for a
  callable, its name when it is a `NamedTask` (`Named("warm a link", fn)`, which fits any
  `std::function<void()>`, so it passes through a host's posting ports; a port that wraps the task
  keeps the name with `KeepTaskName`), else its type as C++ names it (a lambda's names the function
  it was written in). Unset, nothing is timed. *Nobody waits for the
  lane where the host forbids it*: `IoLaneMutex::SetLockProbe(forbidden, report)` (process-wide) asks
  `forbidden()` at every lock and calls `report()` first when it says yes; an app forbids the
  lock inside SDL's event watches, where waiting for it deadlocks against the lane posting to the UI. And
  `IoLaneMutex::SetOffLaneReporter(report)` (process-wide, off by default) tells a host each lock a
  thread that drives no lane takes outside a setup call: the waits for the lane's turn that are
  left, with `WithIoLock`'s caller (file and line; none for a call inside Amp). Setup and teardown
  calls are marked (`IoLaneMutex::SetupScope`: Amp's own start, stop, setters, handler and
  listener changes, `CancelTimer`, `BindChannel`, `RunAndWait`, a runtime's construction and
  destruction (v9.11.1); a host marks its own); the claimed
  driver and a thread driving by hand are not reported.
- **A time budget per turn, opt-in.** A turn drains at most 32 posted tasks per drain, every due timer
  and every deferred task. `SetTurnBudget(budget)` also bounds the posted tasks and timers by time:
  once the turn has run past `budget` (wall clock, from its start under the lock) it runs no more of
  them, and the rest run in the next turn, which is due at once (`next_due` 0), in the order they
  would have run; a timer left waiting can still be cancelled. Each turn runs at least one. So a
  burst (a reconnect storm, a large sync) cannot keep the socket, the link walk and keepalives
  waiting. Deferred (teardown) work always runs to the end; datagrams keep their per-pump count.
  `TurnsOverBudget()` counts the turns it cut short. 0 (the default): no time budget.
- **Link state without the lock.** A host that reads link state where it must not wait for the lane
  (a UI) calls `PublishLinkState()` once: from then on each link walk builds a
  `LinkStateView` — what `GetLinkSnapshot`, `IsConnected`, `IsConnectedToPeerId`, `IsReachable` and
  `CountLinks` answer then (and `PreferredMultiaddr`, `HeldMultiaddr`, and whether `GetSnapshotByPeerId` per transport
  shows a Connected link), for every key that can say more than Unavailable (the dial book's, the
  table's dial keys, connected peers' ids) — and stores it when it differs from the last, under a
  generation that rises by one. `LinkState()` returns the latest on any thread, with no io lock;
  `AddLinkStateListener(fn)` runs `fn` on the lane with each new generation (post to the UI from
  it; do not draw there). Every change is published within a housekeeping interval: a change made
  under the lock or by lane work pulls the walk forward; a dial-book change (a registration, an
  unregistration) or a link event (connected, dropped, moved, a dial failed) publishes at the end
  of its own turn. `DialBook::CheckEndpoint(s)` say, on any thread, what a registration would
  refuse, so a caller off the lane can answer at once and post the registration itself. With it, each
  walk also publishes every link's connection stats (`LinkStats()`: a `LinkStatsView`, no change
  check or listeners, as they move all the time): `PublishedConnectionStats(handle)` and
  `PublishedLinkByDialKey(key)` read them off the lane with no io lock — on the lane, or while nothing
  is published, they are the live calls. A backoff is kept as its deadline, so it
  ends on time in the view. Off by default: a rebuild costs the dial book plus the link table.
  The reads themselves follow the views off the lane (v7.7.1): `IsConnected`, `IsConnectedToPeerId`,
  `IsReachable`, `GetLinkSnapshot`, `PreferredMultiaddr`, `HeldMultiaddr` and `ConnectedLinkFor` from the
  `LinkStateView`, `SnapshotByDialKey`, `SnapshotByPeerId` and `LinksOfPeer` from the
  `LinkStatsView` (which carries their snapshots, and is published with the state at a turn that
  changed it), with no io lock. With nothing published they read the table under the io lock when
  the lane is between turns, taken without a wait (`IoLaneMutex::TryLockUnprobed`: no probe or
  off-lane report), and wait only for a turn that runs. On the lane they read the table, as always.
  `CountLinks` takes no lock anywhere (the table keeps its size in an atomic).
- **When to drive.** Each `Drive()` returns a `DriveResult`: datagrams read, whether it worked
  (posted or deferred work, timers, a change another thread made on the lane) and `next_due` — how
  soon the next turn has something to do: posted work (now), the earliest timer, the earliest
  resend (`Endpoint::NextResendDueMs`), queued link work and channel-open deadlines, the link walk's
  deadline and the io ticks'. The walk (`PeerLinkManager::Tick(sweep)`) reports the earliest
  time-bound step on any link (`SweepDueMs`: a handshake timeout, keepalive, liveness window end,
  network-change probe or grace, FRAG or read timeout, nested-carrier resend). While the lane is
  active the walk and the io ticks still run every housekeeping interval (50 ms), and once after
  the activity; idle, only when due — never more often than the interval. `NextDueIn()` asks from
  any thread. A driver waits until `next_due` (capped) or a datagram (`Endpoint::WaitReadable`).
  `SetWakeHandler(fn)` ends that wait early: it is called, under the io lock, when a thread other
  than the one driving lets go of the lane having made something due before the planned wake (a
  post, a sooner timer, a reliable send's resend), or while the driver waits longer than the
  interval (any change: a dial or a mark is then looked at within the interval, as when drivers
  polled). The lane's lock (`IoLaneMutex`) reports each outermost release for this. Io ticks:
  `AddIoDueTick(fn)` runs `fn` when it asked (its result; `kIoTickIdle`: only after activity);
  `AddIoTick(fn)` keeps the fixed interval (an idle driver then wakes that often).
- Receive errors: `Endpoint::Pump` returns the datagrams it handled; a receive that fails (not
  "nothing ready") is counted (`EndpointStats::rx_errors`) and handed to
  `SetReceiveErrorObserver` — the owner checks the socket (a host reopens a dead one). Before,
  they were dropped.
- `OsUdpDatagramIo::WaitReadable` never says "ready" for ever: a socket the poll reports hung up or
  invalid (POLLHUP / POLLNVAL — a shutdown, iOS's defunct socket, an fd closed under it) leaves the
  poll and reads fail until `Reopen`; one polled readable that reads nothing twice running (an error
  pending that reading does not clear) leaves the poll for 50 ms, doubling to 1 s, and the read says
  so once; a wake pipe that hangs up is replaced; a failed poll waits out its timeout. Transient
  receive errors (a signal, an earlier send's ICMP error; Windows' `WSAECONNRESET`, also switched off
  with `SIO_UDP_CONNRESET`) are not errors.
- PeerId: `amp/link/PeerId.h` — links name peers by the PeerId of their ML-DSA-65 identity key
  (pp-cpp-crypto's `PeerIdFromMlDsaPublicKey`, the one derivation every embedder uses): set
  `PeerLinkConfig::peer_id_from_identity = PeerIdFromIdentityKey`. `PeerIdFromMultiaddr` reads the
  last `/p2p/` component.
- Io executor: `IoExecutor()` is the io lane as a `pp::SerialExecutor` (pp-cpp-common), for code that
  runs on the lane without driving it — a library's control logic, a guest's servers — and
  that tests may swap for a `pp::ManualExecutor`. `Post` is `PostToIo`; `PostAfter`
  / `CancelTimer` are Amp-clock timers; `RunsTasksOnCurrentThread` is `OnDriverThread()` or inside
  `RunAndWait`. `RunAndWait` runs the task on the caller under the io lock (`WithIoLock`): serialized
  with everything on the lane, with no wait for a drive turn, so a thread that drives by hand cannot
  wait on itself; the task must not destroy the runtime. The executor may outlive its runtime: posts
  and timers are then dropped and `RunAndWait` runs on the caller (the destructor waits for a call
  in progress on another thread). Like every post, work queued when the runtime stops is dropped.

### Lifetimes product code can rely on

- **A closed `ChannelSession` drops its handlers.** However it closes — `Close`, `CloseQuiet`,
  `Reset`, the peer's CLOSE / RESET, a read timeout, the link dropping, a failed write — the
  closed callback gets its notice (not for `CloseQuiet`), then both the frame handler and the
  closed callback are released. A handler may therefore capture the session (or a holder of it)
  without keeping it alive forever. The end of a channel is reported **only** to the closed
  callback, never as a frame error: state tied to a channel must be released there.
- **Stopping a stack is a goodbye.** `AmpRuntime::Stop` (and so `AmpStack::Stop`) first calls
  `PeerLinkManager::CloseAllLinks`: every link is dropped (reason `local-shutdown`) and each ADP peer
  gets a Close, so it evicts our link at once instead of after its alive timeout. Link events and
  completions those drops post are discarded with the stopped runtime's queues. A link whose peer
  already closed holds no `max_links` slot even before Tick evicts it.
- **Dial keys live until unregistered.** `RegisterEndpoint(s)` keeps a key's endpoints and
  backoff for the process's lifetime; keys made for one job (a probe, a punch target, a bridge
  target) should be dropped with `UnregisterEndpoint` when the job ends. `BurstDial` drops its own.
- **A full node answers like a TCP server.** A full link table evicts its longest-idle inbound
  link (quiet 1 s since its last receive and since this side let it go), else refuses the
  newcomer at once (`Err::TransportFailed`, "refused by the peer"); a full
  handshake backlog drops the hello silently and the dialer resends it on a doubling interval; a
  failed dial backs off from 1 s, doubling to 30 s, jittered ([TUNING.md](../ops/TUNING.md)).
- **A key's candidates are tried in turn.** With a candidate the dial has not tried still left, one that has
  not answered within `dial_attempt_timeout` gives way to the next; one that answered is the peer,
  only slow, and keeps the whole `dial_timeout` (a distant node, a post-quantum handshake). A
  nested handshake over a carrier is not a candidate: it always keeps the whole `dial_timeout`, even
  when the peer's record has untried addresses (two long legs through a relay need more than the
  short budget). A yielding dial gives up a silent address at `dial_attempt_timeout` even as the
  last candidate ([YIELDING.md](YIELDING.md)). A list names each address once, in the first form
  given (an IPv4 address and its IPv4-mapped form, or a host name in two letter cases, are one
  address). Candidates registered while a dial is under way replace the list it walks: when an
  attempt fails, the dial goes on to the new list's first candidate that none of its attempts went
  to, wherever the list places the addresses tried. A dial goes to each address once, and ends as a
  full miss when no untried candidate is left or after 16 attempts (the most a list holds), however
  many lists come while it is out. Its attempts that nobody answers end by what one list of 16
  silent addresses takes: `dial_timeout` + 15 × `dial_attempt_timeout` from its start, or with
  `dial_attempt_timeout` at 0 (no short budget: every candidate has `dial_timeout`) 16 ×
  `dial_timeout` (v10.6). Candidates that name a host share that time: a name's lookup ends at the
  dial's end at the latest, and no candidate begins at or after it, so names whose lookups take
  the time leave none to the candidates after them. A lookup whose answer finds the list replaced
  goes on to the new list's candidate, and that attempt counts toward the 16 too.
- **Multiaddrs may name a host.** Besides `/ip4|ip6/<ip>/udp/<port>/adp/<wire>/p2p/<id>`, a
  dial candidate may be `/dns4|dns6|dns/<host>/udp/<port>/adp/<wire>/p2p/<id>` (`dns4` asks for an
  IPv4 address, `dns6` IPv6, `dns` either; `/dnsaddr` is not supported). The name is resolved when
  the candidate is dialed, on a thread of its own (`HostResolver`) so the strand never blocks; dials
  under the key wait on that one lookup. A name that does not resolve fails the candidate like a
  failed dial (next candidate, then backoff). The address is kept for `host_resolution_ttl` and
  dropped when a dial to it fails, so a host that moved is looked up again. A bare
  `PeerLinkManager` has no resolver (`SetHostResolver`): there, a hostname candidate fails.

Since v8 a host reaches no `PeerLinkManager`, `PeerLink`, mux or endpoint: `Links()`, `FindLink`, `WithLiveLink`,
`GetEndpoint()` and `ChannelSession::Mux()` are gone, each with a supported replacement ([HOST_API § v8](../HOST_API.md#v8-what-left-and-what-to-use-instead)).
Amp's white-box tests reach the internals through `RuntimeAccess` (internal).

## Threading — the driver

| Thread | Work |
|--------|------|
| **The driver (`AmpDriver`; the host owns it)** | `AmpRuntime::Drive` when due → Endpoint drain → Session decrypt → Channel demux → L4 dispatch (fast) |
| **A control pool (the host's, 1–2)** | Blocking Connect / `IoPumpUntil` facades; may call the host's `Tick` while waiting |
| **WorkerPool (shared)** | SQLite history serve, HTTP fetches, heavy decrypt/parse — **not** Amp dial waits |

L3 channel objects are **pump/control affine** (same rule as former io-thread affinity).

**Product pump:** Amp has no async reactor. A host's start owns an `AmpDriver` (before v7.2, its own pump thread) that calls `AmpRuntime::Drive()`. A host's tests attach the control pool only and leave Tick to the harness — VirtualClock is not continuous-pump safe. `Drive` is mutex-serialized so the control waiters’ nested `Tick` and the pump do not race PeerLink/Mux.

**Known debt:** many L4 facades still use sync `IoPumpUntil` on the control pool. Prefer non-blocking callbacks (`StartBridge` + completion) when touching a path; async `Connect(cb)` for call-media is deferred.

*Now:* the node wrapper is the host's; who drives the runtime, and when: § [Product entry](#product-entry) (one driver, `DriveResult::next_due`).

## Code layout (planned)

*History:* the layout planned before the stack had a repo of its own (`src/lib/amp/L1/` … `L3/`, the link layer beside
them; no libp2p below the link layer). This repo's: [README § Layout](../../README.md#layout).

## Transition

*History:* an app's move onto Amp, done.

| Phase | Milestone |
|-------|-----------|
| **A** | AMP stack parallel — `MemoryDatagramIo` + unit tests only |
| **B** | L4 protocols port one-by-one (chat → history → call → relay) |
| **C** | Delete TCP/Yamux/Noise wire path; libp2p Host gone from product |

No scattered `if (amp) … else (libp2p) …` in features — single `ChannelSession` entry per protocol.

## Non-goals (v1)

- Traffic padding / traffic analysis resistance
- Kademlia DHT as dial requirement (contacts-first mesh)
- QUIC compatibility
- Per-channel lite/full session profiles (session is full only)

## Ownership

See [OWNERSHIP.md](OWNERSHIP.md). Keepalive: [KEEPALIVE.md](KEEPALIVE.md). Fault matrix: [FAULT_CASES.md](../testing/FAULT_CASES.md).

## Related docs

| Doc | What |
|-----|------|
| [DESIGN.md](DESIGN.md) | L1 detail |
| [AMP-SESSION.md](../contracts/AMP-SESSION.md) | L2 normative |
| [AMP-CHANNEL.md](../contracts/AMP-CHANNEL.md) | L3 normative |
| [OWNERSHIP.md](OWNERSHIP.md) | What Amp owns, and what is the embedder's L4 |
| [DECISIONS.md](DECISIONS.md) | Why the stack is as it is |
| [testing/TEST_MATRIX.md](../testing/TEST_MATRIX.md) | Test matrices: across layers (Tier B), and per layer from there |
