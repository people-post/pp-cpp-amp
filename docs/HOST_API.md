# The host API: what Amp gives a host

**Status:** v8.0.0 — the supported surface alone (a hard cut, no additive v7.8 release). The surface itself is v7.1.0's,
with step 3e's additions (v7.2.0) and those since; the design was proposed in #63, not merged. Builds on
[ADR_LINK_PLANE](architecture/ADR_LINK_PLANE.md) (`AmpRuntime` is the product entry) and
[STACK § Product entry](architecture/STACK.md#product-entry).

**Versions:** v7.1 the supported surface; v7.2 step 3e's verbs, the driver, the port; v7.3 the runtime named
`AmpRuntime`; v7.4 the socket check; v7.5 a port's open goes direct over relayed; v7.6 the guest view; v7.7 a policy
per class on a port; v7.7.1 lane-safe link-state reads; **v8.0 the hard cut** — the escapes and old forms go (§ v8),
internal headers leave the include path, the runtime, stack and driver hide their internals, one link rule for a key,
budgets on by default.

A host embedding Amp gets six things, and nothing else:

1. **A node** — `AmpStack` owns the socket, the identity and the peer table for one local peer: `AmpStack::Create` is
   the only way to make an `AmpRuntime` (v8).
2. **One driver** — one thread calls `ClaimDriver` / `Drive`; any other thread queues with `PostToIo`, `PostDeferred`,
   `PostAfter`, which never wait for the turn. `AmpDriver` (v7.2) is that thread: it claims and drives a runtime and
   waits idle on its socket until the next deadline, a datagram or posted work.
3. **A dial** — an address in, a coded result out (`EnsureAssociation`, `BurstDial`).
4. **A channel** — open or bind a protocol id with a `ChannelPolicy`; send, receive, be told how it ended
   (`ChannelEnd`).
5. **A snapshot** — who is up, who dropped and why, from any thread (`LinkEvent`, `LinkStateView`, `LinkStatsView`,
   `LinkSnapshotEx`); the host does not walk Amp's tables.
6. **Budgets** — limits a host configures in `PeerLinkConfig` (on by default since v8).

A caller names a peer, a link (`LinkHandle`) and a channel. It never receives a `PeerLink`, a `PeerLinkManager`, a
`ChannelMux`, a session or a connection: since v8 it cannot name one.

## The headers

Supported headers are the host API: a change that breaks a host's build is a major version. **Testing** headers are
test doubles and faults consumers' tests may use (never their production code). **Internal** headers are Amp's own:
since v8 they are not installed and not on a consumer's include path.

| Kind | Where | Headers |
|---|---|---|
| **Supported** (28) | `include/`, and the build's `generated/include/` | `AmpVersion.h` (generated), `link/AmpStack.h`, `link/AmpRuntime.h`, `link/AmpDriver.h`, `link/ProtocolPort.h`, `link/AmpGuest.h`, `link/Types.h`, `link/LinkIdentity.h`, `link/LinkEvents.h`, `link/LinkStateView.h`, `link/LinkStatsView.h`, `link/CodedFailure.h`, `link/NamedTask.h`, `link/IoLaneMutex.h`, `link/AdpMultiaddr.h`, `link/PeerId.h`, `L3/ChannelSession.h`, `L3/ChannelPolicy.h`, `L3/TrafficClass.h`, `L3/ChannelBridge.h`, `L3/Capability.h`, `L3/AmpChannelLimits.h`, `L3/Types.h`, `L1/Clock.h`, `L1/CodedFailure.h`, `L1/Types.h`, `L1/DatagramIo.h`, `L1/OsUdpDatagramIo.h` |
| **Testing** (4) | `include/` | `L1/MemoryDatagramIo.h`, `L1/LossyDatagramIo.h`, `testing/LinkFaults.h`, `testing/WireTesting.h` |
| **Internal** (36) | `src/internal/` (not installed) | `link/PeerLink.h`, `link/PeerLinkManager.h`, `link/RuntimeCore.h`, `link/RuntimeAccess.h`, `link/EndpointPump.h`, `link/DriverThread.h`, `link/DialBook.h`, `link/LinkTable.h`, `link/DualDialElector.h`, `link/CarrierLane.h`, `link/AmpAdpCarrier.h`, `link/HostResolver.h`, `link/MshAdpHandshake.h`, `L3/ChannelMux.h`, `L3/ChannelSessionAccess.h`, `L3/ChannelWire.h`, `L3/MessageReassembly.h`, `L3/SendScheduler.h`, `L3/TrafficCounters.h`, `L3/UplinkPacer.h`, `L2/Session.h`, `L2/SessionAead.h`, `L2/SessionControl.h`, `L2/SessionCrypto.h`, `L2/SessionKeys.h`, `L2/MshHandshake.h`, `L2/MshMessages.h`, `L2/Types.h`, `L1/BestEffortFeedback.h`, `L1/Connection.h`, `L1/PathRateController.h`, `L1/Endpoint.h`, `L1/HmacBinder.h`, `L1/PacketProtection.h`, `L1/ReplayWindow.h`, `L1/WireCodec.h` |

`ChannelBridge` stays supported: it is the splice a relay uses to forward opaque bytes between two sessions.

**How the internals are hidden (v8).**

- **Two include roots.** `include/` holds the supported and testing headers: it is what installs and what a
  consumer's include path gets (each Amp library's `PUBLIC` include directory). `src/internal/` holds the internal ones
  under the same `amp/...` paths: each Amp library takes it as a `PRIVATE` include directory, and Amp's own tests add
  it for white-box tests of the internal classes. A consumer's `#include "amp/link/PeerLinkManager.h"` finds nothing.
- **The pimpl.** `AmpRuntime` holds a `std::unique_ptr<RuntimeCore>` (internal; the old class body) and forwards every
  call; its constructor is private (`AmpStack::Create` makes it). `AmpStack` holds its `adp::Endpoint` behind a
  forward-declared `std::unique_ptr`, `AmpDriver` its `DriverThread`. `ChannelSession` forward-declares its mux; its
  plumbing (`Bind`, `Mux`, `OrphanFromMux`) is private. `ChannelBridge`, `ProtocolPort` and `AmpGuest` include only
  supported headers. `AmpRuntime::WithIoLock` stays a template: it takes the runtime's `IoLaneMutex` (supported).
- **Amp's own reach behind them.** Two internal friends: `RuntimeAccess` (the core, the link manager, the endpoint —
  for the driver's idle wait, the testing faults and white-box tests) and `ChannelSessionAccess` (a session's mux
  plumbing — for the link plane and white-box tests). Anything a host does, Amp's tests do through the supported
  surface; the lab (`tools/lab`) builds with a consumer's include path.
- **Checked on every build.** Each supported and testing header compiles alone (a translation unit that includes only
  it, built with a consumer's include path), and ctest `amp_supported_headers_stand_alone` fails when a header under
  `include/` is marked internal (each internal header's first line says "Internal to pp-cpp-amp"), when a supported
  header's `amp/...` includes do not all resolve under `include/` (the compiler's `-MM`, with only `include/` on the
  path), or when an internal header is reachable from a consumer's include path (every Amp library's interface include
  directories).

## What the escapes were for, and their replacements

Until v8 the internal objects were reached through `AmpRuntime::Links()` / `AmpStack::Links()`, `WithLiveLink`,
`FindLink`, `ChannelSession::Mux()` and `AmpStack::GetEndpoint()`. Each use got an `AmpRuntime` method (step 3b); the
escapes left at v8 (§ v8):

| A host reaches for | Through | Replacement on `AmpRuntime` |
|---|---|---|
| Inbound admission, link counts, refused counts, listen-address disclosure | `Links()` (a host's node) | `SetInboundAdmission`, `CountLinks`, `InboundRefusedByAdmission`, `SetListenAddrDisclosure` |
| A peer's identity key | `WithLiveLink` (a DHT server; a hosted library) | `RemoteIdentity(LinkHandle)` |
| Binding a channel on a known link | `BindChannelOnLink` | `BindChannel(LinkHandle, …)` |
| A channel's state | `FindLink` then `Mux()->State` (punch, dial-back, relays, tests) | `GetChannelState(LinkHandle, channel_id)` |
| Accepting inbound associations | `GetEndpoint().SetAcceptEnabled` (relays, nodes) | `SetAcceptInbound` |
| Datagram counters | `GetEndpoint().Stats()` (a serving node's metrics, tests) | `DatagramStats` (its `EndpointStats` moves to the supported `L1/Types.h`) |
| Listen addresses, advertised protocols, nested-carrier accept | `Links()` | Already on `AmpRuntime`: `SetLocalListenMultiaddrs`, `SetAdvertisedProtocols`, `EnableNestedCarrierAccept` |

The callers outside this repo were the layers above: a host's node, DHT, punch, dial-back, circuit and media relay,
the libraries hosted on it (their servers, transports and public headers), a serving node's tools and metrics, an app's
call probe, and their tests; each moves when it takes v8.

## The rest of step 3

- **3c, one coded result** (built; the old forms left at v8):

  | What | New | Old form |
  |---|---|---|
  | A channel opening | `AmpRuntime::AwaitChannelOpen` (by dial key or link handle): the channel's id, or `ChannelOpenErr` `Refused` / `LinkGone` / `Timeout` (`link/Types.h`) | `WhenChannelOpen` / `WhenChannelOpenIn` (bool) |
  | A send | `ChannelSession::Send`: `ChannelSendErr` `Closed` / `TooLarge` / `Failed` (`L3/Types.h`); a failed write still closes the session | `EnqueueOutbound` (bool) |
  | A channel's end | The closed callback's `ChannelEnd` (v8): a `ChannelEndReason`, for a peer's RESET its code, and the log name (`L3/Types.h`) | Matching the `const char*` reason's strings |
  | A burst dial | `BurstDialResult::code`: a dial's `LinkErr` (no address: `EndpointNotRegistered`; the window ran out: `DialTimeout`; else the last dial's) | `BurstDialResult::error` (text, stays) |
  | A coded failure | `pp::adp::CodedFailure` / `pp::amp::CodedFailure` (and `CodedRoe`) are aliases of pp-cpp-common's `pp::CodedFailure`: one type everywhere. pp-cpp-amp now pins pp-cpp-common v1.8.0 | Two copies of the same template |

  `LinkErr` (then `PeerLinkManager::Err`) gained no value: a host switches on it exhaustively, so a new one would
  break its build on a minor. The new results have enums of their own. A layer category on `pp::CodedFailure` (so a wrapped error's layer
  is not only in its bracketed text) needs a pp-cpp-common change and is left for later.
- **3d, the budgets:** `PeerLinkConfig::budgets` (`PeerLinkBudgets`, [TUNING](ops/TUNING.md#budgets-peerlinkconfigbudgets)).
  Off by default in v7.x (every limit 0), when a host's role presets (phone, desktop, serving node)
  turned them on; **on by default since v8**, at the desktop preset (§ v8: two behaviour changes). No wire change: an
  old peer reads each refusal as one it already knew.

  | Budget | Threat | What happens past it |
  |--------|--------|----------------------|
  | `pre_session.per_source` | A-ADV-01: a stranger starting associations without end | Datagrams naming no association from one source (an IPv4 address, an IPv6 /64) past its count a window are dropped before the HMAC, the decode and the handshake |
  | `pre_session.per_association` | A-ADV-01: garbage on one association before it has keys | Its further plain datagrams are dropped unread; the handshake ends at its deadline |
  | `opens` | A-ADV-05: a peer opening channels without end | Each open past the count a window is refused (`kOpenAckTooManyChannels`); the link stays |
  | `min_rekey_interval` | A-ADV-07: a peer asking for rekeys without end | A request sooner than the interval since the last rekey is held and answered when it ends (an honest asker completes late, never fails); with it on, a rekey ack nobody asked for is ignored |

  What each turned away: `AmpRuntime::BudgetStats()` (`PeerLinkBudgetStats`), any thread; the datagram counts are in
  `DatagramStats()` too. What the link caps (`max_concurrent_dials`, `max_links`) turned away, and what yielding work
  gave up to the host's own: `AmpRuntime::CapStats()` (`PeerLinkCapStats`, v9.19; docs/architecture/YIELDING.md).
  `ValidatePeerLinkConfig` refuses a budget that is on with no window to count in.
- **The thread rule as a type** (later, after v8): the lock-taking calls take a token only the driver thread can mint.

## Step 3e: what a host still reached past the surface for (v7.2.0)

Found while the layer above moved onto this surface (Hongwei, 2026-12-09). **No user of Amp needs a mux, a `PeerLink`
or the `Endpoint`, the layer above included:** each use of one is a verb missing on one of the six things above. The
relays above Amp are its most demanding user; when they are written on this surface, it is complete, and v8 can remove
the escapes. Amp knows links and addresses; the layer above knows peers and paths.

Most of a host's uses already have a replacement (the table above; `AwaitChannelOpen` for why an open failed; link
events for peer-connected listeners). What is left, each added to the thing it belongs to:

| A host reached for | Where | Added to Amp |
|---|---|---|
| `OpenChannelOnLink` (open the target protocol on *that* link) | Circuit relay | **Channel:** `OpenChannel(LinkHandle, protocol, policy, …)` |
| `Mux()->ApplyChannelPolicy` on a bound channel (the near leg, once the request is read) | Circuit relay | **Channel:** `ChannelSession::SetPolicy` |
| `Mux()->SetTerminalHandler` to tell "the hop does not serve it" from other refusals | Media relay client | **Channel:** `ChannelOpenErr::RefusedNoHandler` (a split of `Refused`; switches that name `Refused` keep compiling) |
| `Mux()->ResetChannel` on a lane that did not open in time | Media relay client | **Channel:** `AwaitChannelOpen` resets the channel when its deadline passes: nobody leaves a half-open channel behind (a behaviour change only for an open nobody waits on any more) |
| `CountConnectedLinksForPeerId`, `FindConnectedLinkByPeerId`, `ResolveConnectedLink` | Relays, punch | **Snapshot:** `LinksOfPeer(peer_id)` (the connected links' `LinkSnapshotEx`) |
| `VerifyLink` (probe now; alive or dead) | The chat link port | **Dial:** `VerifyLink(peer key, …)` (a dial key or PeerId, as a host holds them): liveness is Amp's |
| `GetEndpoint().WaitReadable` / `WakeIdleWait` (the pump's idle wait) | The host's pump thread | **Driver:** the host's pump thread moves into Amp as **the driver** (claim, drive, idle wait on the socket until the next deadline, wake on a post); a standalone node uses it too |
| `SetReceiveErrorObserver`, `Io().Reopen()` | The host's node | **Node (v7.4):** `CheckSocket(reason)` — a probe to the socket's own port, a reopen on that port when nothing arrives, the links probed as after a network change; receive errors start one by themselves (at most every 5 s); outcomes to `SetSocketCheckObserver` |
| `SetRttObserver` | The host's link log | **Snapshot:** `SetRttObserver` on `AmpRuntime`, beside `DatagramStats` |
| `GetClock().NowMs()` | The host's node and its channel-open helper | **Node:** `AmpRuntime::NowMs()` |
| `SetMaxAcceptedConnections` | The host's node | **Budgets:** derived by Amp from `max_links` and `max_pending_inbound`; the host stops setting it |
| `PeerLinkManager::Err` / `Failure` in public headers | The host's link-error header, DHT, directory | **Dial:** the enum in the supported `link/Types.h` (`LinkErr`, same values; `PeerLinkManager::Err` was an alias until v8) |

**The port, Amp's half** (`link/ProtocolPort.h`, from `AmpRuntime::Port(protocol_id, policy)`): **a protocol on a
link**. A host's port may be the same shape for **a protocol to a peer** (it reaches the peer, then opens through
Amp's). A hosted library asks for a port, hosted (the serving node hands it over) or standalone (its own node); a
library above the host takes the host's. The port is the hand-off: a host does not hand out its Amp node.

- **Serve:** each channel a peer opens arrives bound (a `PortChannel`: link, PeerId, session); the server sets its
  handlers before returning, or `Reset`s it. One port of a runtime serves a protocol id at a time; destroying the port
  stops serving.
- **Open** by a dial key or PeerId (on a Connected link to the peer if there is one — a direct link to the peer over a
  relayed one under the key (v7.5; `OpenChannel`'s rule too since v8): a channel opened while relayed stays where it
  is, a new one goes direct once a direct link is up — else after dialing), or on a link handle (a relay's target
  link). The session is bound with the caller's handlers at once, so no frame the peer sends first is
  missed; the holder hears of the end only once the channel opened. `done` answers once, within the deadline.
- **Warm** / **ClearWarm** a peer.
- With it, `AmpRuntime::CountOpenChannelsByProtocol` (an operator's gauge; a serving node's metrics read it through
  `Links()` before).

| `PortOpenErr` | From | What a caller does |
|---|---|---|
| `NoAddress` | `EndpointNotRegistered` | Find an address first |
| `Busy` | `DialInBackoff`, `TooManyConcurrentDials`, `MaxLinksReached`, `ChannelOpenFailed` | Try later |
| `Unreachable` | `DialTimeout`, `TransportFailed`, `NestedCarrierIncomplete`, `DualDialLost`, `Generic` | Another path (a relay), or later |
| `HandshakeFailed` | `HandshakeFailed` | The peer is not who was dialed, or broken: do not retry blindly |
| `VersionMismatch` | `VersionMismatch` | The peer runs another wire version |
| `Refused`, `RefusedNoHandler`, `LinkGone`, `Timeout` | the channel's open (`ChannelOpenErr`; `LinkGone` also `LinkNotFound`, `AssociationNotReady`) | As there; a timed-out open is undone |

Local only: nothing here changes the wire. The dial's own `LinkErr` stays in the failure's message.

**v7.3: the runtime is Amp's.** `MeshRuntime` became **`AmpRuntime`** (`link/AmpRuntime.h`; Hongwei, 2026-12-09): a
class in Amp is not named for the layer above it — any host drives it, a standalone node with nothing above it too.
Until v8 the class itself kept the name `MeshRuntime` with `AmpRuntime` its alias, so a host's `class MeshRuntime;`
forward declaration kept building on a minor. Since v8 the class is `AmpRuntime` (`class AmpRuntime;` forward-declares
it) and the old name, `link/MeshRuntime.h` and `link/MeshPump.h` are gone.

**Also v7.3:** `AmpRuntime::AddPeerConnectedListener` / `RemovePeerConnectedListener` (and
`PeerConnectedListener` in `link/Types.h`), for a host's rendezvous park, which waited on the link manager's — told
at the same point, after the capability exchange started, later than `LinkEvent::Kind::Connected`. Not a new
`LinkEvent::Kind`: a host switching on the kinds would stop building on a minor. A multiaddr check is
`ParseAdpMultiaddr` (supported), not `DialBook::CheckEndpoint` (internal). And `AmpRuntime::SendPrimer(peer, ttl)`: a NAT primer (one
byte any endpoint drops, sent with a low IP TTL) that opens this side's NAT mapping before a punch's burst and dies
before the peer's NAT, so the peer's first datagram finds a mapping instead of taking our port (a host's NAT lab:
two Linux NATs lost the race about half the time). `DatagramIo::SendWithTtl` underneath; an IO without it sends nothing. A punch asks for them through **`BurstDial`'s
`BurstDialOptions`** (`primer_ttls`, sent at once; `hold`, before the burst): the peer is marked punched from the
primers until the burst settles, so a link to it that lands meanwhile — whichever dial took it — is
`LinkPathKind::Punched` (the NAT lab: 10/10 punched and usable, from 5/10 without).

**v9.12: an unasked inbound link, and the version.** `LinkEvent::unasked`: an inbound ADP link whose first datagram
came from an endpoint this host's socket had sent nothing to in the last 10 minutes (`Endpoint::kUnaskedWindowMs`):
no NAT state this host made let it in, so the remote reached it unasked. Every send counts — a datagram, a corked one,
a primer (so a punched link is never unasked) — and while the socket's memory is over its cap (8192 endpoints) every
endpoint counts as sent to for one window: the mark is never a guess. False for outbound, carrier-backed and relayed
links. Whether it proves reach of an address is the host's to judge. **`amp/AmpVersion.h`**, generated from the
project's version: `PP_AMP_VERSION_MAJOR`/`MINOR`/`PATCH` and `PP_AMP_VERSION` (major·10⁶ + minor·10³ + patch), so a
dependent that needs a later Amp than a consumer pinned stops with its own `#error` instead of a missing member. **`AmpRuntime::AddChannelOpenListener`**:
each channel opened on a link (`ChannelOpenEvent`: the link, its PeerId, the protocol, which side opened it) — every
one this host opens, and a peer's that a protocol handler took (not a refused one, not the capability channel); on the
io lane, off the open's stack. What a host's list of the parties it talks to reads "why" from.

**v9.22: what a failed dial or a lost link proves.** `RegisterEndpoint(s)` (runtime and guest) take an `AddressProof`:
`Proved`, the default, is the host's own word for the address; `Unproven` is an address nobody has proved for the peer
(another peer named it). An address is proved, too, once a dial of this host's to it completes, and an `Unproven`
registration never takes a proof back; a peer's own report of its addresses is unproven. `LinkEvent` gains, for
`DialFailed`, `proved_addresses_tried` (the proved addresses the dial tried; empty: only unproven ones) and, for
`DialFailed` and a connected link's `Dropped`, `heard_outside`: whether this host took an authenticated packet from a
peer past its local networks while the dial ran, or since the link last heard its peer, of the same address family.
Local networks are the fixed private, shared, link-local and loopback ranges, and the networks the host is attached to,
which it sets with **`AmpRuntime::SetAttachedNetworks`** (its interfaces' prefixes, at most 64, a prefix of 0
refused), so a neighbour on the host's own subnet or IPv6 prefix never counts. A packet counts only once its
association's binder key is upgraded. Not set for carried links. Additive: every existing call builds and behaves as
before.

**v9.23: what a proved address answered.** `LinkEvent::proved_answer`, for `DialFailed`: the last attempt of the dial
that went to an address proved for the peer as it started and ended on the peer's word, with what it said
(`DialAnswer`: the address; its `DialAnswerKind`; that attempt's failure; a Close's reason, or the reason byte as sent
when this release does not know it; the versions the peer named). The peer's word is a packet from the address the
attempt went to, on that attempt's own association (every packet the association took came from there, an
IPv4-mapped address read as its IPv4 address; a link-local IPv6 address dialed without a scope does not match a reply
that carries its interface's): a Close, a reply naming versions we do not speak, a handshake message from the peer that
failed (it did not decode or verify, it is of an MSH message type this release does not know, or its pieces do not
make a message), or a handshake completed as another identity. The last is authenticated; the other three are not
(before the session's keys). A failure on this side, a timeout and a send with no route are not the peer's word. A
later attempt that ended otherwise leaves it as it was. `adp::IsKnownCloseReason` says whether a Close reason is one
this release knows. Additive.

**v9.24: a path is learned once authenticated.** An association moves its peer's address to a fresh packet's only
once it is authenticated (its binder key upgraded at the handshake's end); before that it sends where it was opened to,
or, accepted, where its first datagram came from. A dial whose peer answers from another address than the one dialed
(a multi-homed host, a hairpinning router) completes all the same: its handshake goes to the address dialed,
`Connected` names that address, and a `PathChanged` follows at the first authenticated packet from the answering one.
A path change during the handshake is taken once the association is authenticated. A rebinding of a live link moves
it as before.

**v9.25: a burst dial's addresses are proved only as they are for the peer.** `BurstDial` dials each address under a
key of its own; an address counts as proved for that dial (`proved_addresses_tried`, `proved_answer`) only when it is
already proved under the peer's own key (its PeerId), in whichever form each is written: the same peer id and IP address
and port, an IPv4-mapped address read as its IPv4 address, or the same hostname in any letter case, family and port.
Any other burst address is unproven. A burst that completes proves its address under its burst key only.

**v9.26: an association starts only from a handshake packet.** An endpoint takes a new association only from a plain
handshake packet (`PlainReliable` or `PlainBestEffort`, HMAC'd with the pre-session key). An Ack, a Close or a
Keepalive naming an association the endpoint does not know is dropped, with no reply, and counted in
`EndpointStats::rx_rejected`. A sealed packet for an unknown association is dropped too.

**v9.27: a dial whose link is dropped ends with it.** A link dropped while its dial is under way (`RequestDropLink`,
a link displaced by another for its key, shutdown) ends that dial at once: its waiters hear the failure, which names
the drop (`LinkErr::Generic`, "the dial's link was dropped (requested)"), and the dial no longer counts toward
`max_concurrent_dials`. No backoff is armed, no `DialFailed` is reported, and the dial's other addresses are not tried.
When the link goes because another link to the same peer is connected (a dual dial's, or one taking its key), the
dial succeeds on that link: its waiters hear success, and the address it was trying is neither proved nor moved first,
as no handshake completed there. `Stop` discards what its drops post, the waiters' results with it.

**v9.28: a new link is elected against the peer's link of its own kind.** A link to a peer that comes up while the
peer already has a connected link of the same kind (direct with direct, relayed with relayed) goes through the
dual-dial election against that link, whatever order the link table holds them in: one of the two stays, and the other
is dropped with `DualDialLost`. A connected link of the other kind beside them is never a reason to skip it, and it
stays, as before.

**v9.29: a direct dial succeeds only on a direct link.** A direct dial whose link goes because another link to the
same peer is connected (a dual dial's lost link, or one displaced for its key) succeeds only when a direct link to that
peer is connected; beside a relayed link alone it ends as any dropped dial does: its waiters hear the failure, with no
backoff and no `DialFailed`. A relayed link to the peer never takes the dial's key. The key of a dial that lost the
election goes to the peer's connected link of its own kind (direct or relayed), the election's winner; with none, it
stays free, and an open or a read by it finds the peer's link by its PeerId (a direct link over a relayed one).

**v10.2: an address on another peer's word, and taken back.** **`AmpRuntime::AppendEndpoint(key, multiaddr)`** books
`multiaddr` last in the key's candidates, unproven, dialled after every address the key holds. The address dialled
first, a dial in flight and the backoff stay as they are. A key the book has not is taken only as the PeerId the
address names, and never in a full book (no other key is let go for it; `CapStats().dial_keys_refused` counts it).
**`AmpRuntime::RemoveEndpoint(key, multiaddr)`** takes back exactly what an append added, wherever it stands, unless
it has been registered since, taken among the peer's own addresses (one the peer names that is not dialable from
here, a loopback, link-local or unspecified one, is not), or proved by a dial of this host's. The key's
only address goes with the key, its backoff and its last error (as `UnregisterEndpoint`). Neither call judges whether
an address is dialable from here: a host booking another peer's word refuses loopback and link-local addresses itself.
Not on `AmpGuest`. Additive.

**v10.3: the address a key holds as its own.** `PreferredMultiaddr(peer)` answers the address a dial of the key tries
now, which may be one an append added on another peer's word. **`AmpRuntime::HeldMultiaddr(peer)`** (and `AmpGuest`'s,
and `LinkStateView`'s as published) answers by the same rule over the addresses each key holds as its own, passing over
every address an append added that nobody has registered, proved, taken among the peer's own, or kept since: a key's
active address when it is its own, else its first own one; a dial key whose record has none answers as a peer id, with
the first record naming it that has one. An append changes nothing it answers. A host that registers, puts back or
looks up a peer by an address of its own reads this one. **`PeerLinkSnapshot::has_own_endpoint`** (live and as
published) says the same of the key's own record alone, with no peer-id answer: a gate that asks whether the key has an
address of its own reads it, not `has_endpoint`. False by default. **`AmpRuntime::KeepEndpoint(key, multiaddr)`** keeps
an appended address as the key's own, where it stands (the host finds the peer's own link at it): `RemoveEndpoint`
takes it back no more. Each appended address's mark that goes raises the book's generation, so a published view
shows it. Additive.

**v10.4: a booked address leaves only by its own end.** `AppendEndpoint` sets a hold on an address; the address is
booked while one holds it. A booked address leaves the key's candidates only by its `RemoveEndpoint`, by a full book
letting the key go, or by the stop; what is registered or forgotten for the key meanwhile goes ahead of it or around
it. The calls' answers:

- **`AppendEndpoint(key, addr)`**: true when it sets the hold, on an address new to the key (behind its candidates)
  or on one the key holds as its own (where it stands, still the key's own); false when an append holds it already.
  A new address is refused when the key has 16 candidates; a hold on one it has takes no room.
- **`RemoveEndpoint(key, addr)`**: drops the hold. An address held only by the append leaves; one that is the key's
  own (registered, proved, taken among the peer's own or kept) stays where it stands. True: a hold was dropped;
  false: none held it.
- **`KeepEndpoint(key, addr)`**: makes a held address the key's own and drops its hold. True: a hold was there
  (held only, or the key's own and held); false: none.
- **`UnregisterEndpoint(key)`**: forgets the key's own addresses, its proved ones and its last error. A booked
  address stays, the key's own or not, held only from then on, in its order, the first dialled next; a dial waiting
  on a name's address goes on at once to it. The key's backoff stays as it is. With none booked, the key goes with
  its backoff.
- **`RegisterEndpoint` / `RegisterEndpoints`**: the addresses named are the key's own, and a hold on one stays. A
  booked address `RegisterEndpoints` does not name stays behind the list, held only, in its order. A list naming
  another PeerId than the key holds keeps none of its booked addresses: they leave with their holds.
- **Room, for both registrations and a proof:** a key holds 16 candidates. Past that the last held-only address
  goes first, then the last of the key's own; a hold goes with its address, and `RemoveEndpoint` finds nothing of
  it.

A registration that changes the address dialled first clears the key's backoff, booked addresses or not, so a booked
address may be dialled at once after a registration forgotten again. `HeldMultiaddr` and `has_own_endpoint` answer
over the key's own addresses through each. Changed answers of `AppendEndpoint`, `RemoveEndpoint` and `KeepEndpoint`,
and changed contracts of `UnregisterEndpoint` and both registrations; no new name.

**v10.5: a lossy channel opens through a lost OPEN or OPEN_ACK.** A Realtime channel's OPEN and OPEN_ACK go as lossy
frames; the opener sends its OPEN again, from 250 ms on at doubling waits, 5 more at most; the receiver answers each
repeat with its OPEN_ACK, at most 5 times a channel; and the peer's first DATA or FRAG on it opens the channel at the
opener (docs/contracts/AMP-CHANNEL.md § A lossy channel's open). A host's `AwaitChannelOpen` at an opener of this
release answers that the channel opened when its OPEN or OPEN_ACK is lost up to 5 times; toward a receiver before v10.5,
a lost OPEN_ACK is recovered when that receiver sends on the channel. An opener before v10.5 recovers neither. A
Reliable class's OPEN and OPEN_ACK go once, on the link's reliable path. Nothing on the wire changes; no new name.

**v10.5.1: an open under way at `Stop` gets no answer.** A wait for a channel's open (`AwaitChannelOpen`) and a wait
for an association (`EnsureAssociation`) under way when `Stop` is called get no callback, then or after a later
`Start`, and what their callbacks captured is released by the time `Stop` returns. A wait begun once `Stop` has
dropped those (after it returned, or from another thread as it runs) is answered as the lane runs again, as a post
made then is run. No new name.

The order: these docs (#69); the verbs above (#70); the driver (`AmpDriver`, #71, with the host's pump thread as the
internal `DriverThread` and its tests); the port (`ProtocolPort`); then v7.2.0. Each is additive.

## The guest view (v7.6)

Decided by Hongwei, 2026-12-09. A library **hosted** on another's Amp node — a ledger library inside a serving node —
needs ports, the lane and dial registration, and must not touch what is the host's: the driver, admission, advertising,
listen addresses, the refuse-unhandled switch, stopping. **`AmpGuest`** (`link/AmpGuest.h`, from `AmpRuntime::Guest()`)
is that view, a value from any thread:

| A guest has | From `AmpRuntime` |
|---|---|
| `Port(protocol_id, policy)` | `Port` |
| `PostToIo`, `PostDeferred`, `PostAfter`, `CancelTimer`, `IoExecutor`, `NowMs` | the same |
| `RegisterEndpoint(s)`, `UnregisterEndpoint` | the same (a port's open by that key dials it) |
| `LocalPeerId`, `CountLinks`, `IsConnected`, `SnapshotByDialKey`, `DatagramStats`, `BudgetStats` | the same, to read |
| `AddIoDueTick` / `RemoveIoTick`, `AddLinkEventListener` / `RemoveLinkEventListener` (v9.14) | the same; removed by the guest before it stops |
| `PublishedConnectionStats` (v9.14) | the same, to read (the read `SendBudget` makes) |
| `TryRunOnLane` (v9.14) | `OnDriverThread` and `WithIoLock` in one: on the lane's thread it runs now; elsewhere it does not run and never waits |

Its reads never touch the lane's table unlocked (v7.7.1): `CountLinks` and the counts take no io lock at all, and
`IsConnected` and `SnapshotByDialKey` off the lane answer as the lane last published while the host publishes link
state (`PublishLinkState`), else from the table between the lane's turns — they wait for a turn only when nothing is
published. A host whose guests read from threads that must not wait for the lane turns `PublishLinkState` on.

**Ticks and link events** (v9.14): a library hosted whole on the host's lane (a live session's paths) runs its
deadline sweep as a due tick and follows its links' events. What a guest adds it removes, by its id, before it stops,
so a stopped guest leaves no callback on the host's lane. A removal returns once what it removed can no longer run: on
the lane at once (a tick may remove itself or another; a listener removed by another listener of the same event is not
told it), off the lane after the lane's turn. Since v9.14 that holds for the runtime's own `RemoveLinkEventListener`
too: it waits for the lane's turn, as `RemoveIoTick` does, and a delivery posted before it skips the removed listener.
So a caller removing a tick or a listener off the lane must not hold a lock the lane takes: the lane's turn would wait
for that lock, and the removal for the turn. A guest cannot tell that its runtime is gone: the
host keeps the order.

A library that also runs its own node (standalone) does the host's part itself — the node, the driver,
advertising — and then takes its own runtime's guest, so it has one way in hosted or not. The runtime must outlive a
guest and every port it made: a host stops its guests before its node. A host can hand one
out, so a hosted library needs no `Amp()`.

## A policy per class on a port (v7.7)

Decided by Hongwei, 2026-12-09. A call's control and media share one protocol id (`/pp/realtime/1.0.0`), told apart by the channel class each open
carries on the wire. A port with one policy bound every inbound channel with it, which overwrote the class: the
answerer's media went reliable, or its control lost its keepalive. **`Port(id, PortPolicies)`** (`AmpRuntime`,
`AmpGuest`) takes a policy per class, each class once, the first the default:

- **Serve** binds each inbound channel with its class's policy; a class the port has none for is reset at once and
  never handed over. `PortChannel::cls` says the class.
- **Open** without a class takes the first policy; `Open(peer | link, cls, …)` takes that class's, and answers
  `Refused` at once for a class the port has none for. The channel it hands over says its class.
- A port made with one policy (`Port(id, policy)`) behaves as before: every inbound channel is bound with it.

## Traffic classes (v8.1)

Phase 1 of the cross-repo program [traffic-classes](https://github.com/people-post/pp-specs/tree/main/programs/traffic-classes) (TC001–TC003, TC012). A **traffic class** is a named
preset of a stream's scheduling attributes — tier, deadline, weight, rate cap (`L3/TrafficClass.h`). Local only:
nothing goes on the wire, and a peer on any release reads the same frames.

- **`ChannelPolicy::traffic`** names a channel's class; without one it is `DefaultTrafficClass(cls)`: Control and
  RealtimeControl → Control, Transactional → Messages, Bulk → ForegroundTransfer, Realtime → LiveVideo.
- **`ChannelSession::SetTrafficClass`** raises or lowers it while the channel lasts (a prefetch opened, a send whose
  screen was left); frames already waiting move with it. **`Send(body, cls)`** names one message's class: on a
  best-effort channel that message's own (a call's audio and video on one media channel), on a reliable one the
  channel's from then on.
- **What changes:** reliable frames waiting for window space no longer take turns round-robin. Tier 1 (Control, Audio,
  Interactive) goes earliest deadline first, tier 2 (LiveVideo, Messages, ForegroundTransfer, Forwarded) shares by
  weight, tier 3 (Background) only when nothing else waits. A stream past its rate cap yields to the others but still
  sends when nothing else waits: a cap never leaves the link idle. A channel's own frames keep their order.
- **`AmpRuntime::TrafficByClass()`** (any thread): per class since start, frames and bytes handed to the links, how
  many waited and for how long (a histogram; `DelayQuantileMs(0.5)`, `(0.95)`), refusals of a full send queue, and
  deadline drops (none until a pacer queues best-effort frames, the program's phase 2), when the class last sent.
- **`AmpRuntime::TransferBudget(cls)`** (TC010, any thread): what an HTTPS transfer of that class may take. A
  Background one is paused while audio or interactive frames went out in the last 2 s (`TrafficBudgetFor`); no rate
  yet (`bytes_per_s` 0) until the program's phase 2 estimates one.

- `AmpGuest` gives a guest the same: `TrafficByClass`, `TransferBudget`, `PostToIo(task, tier)`.
- **`AmpRuntime::PostToIo(task, tier)`** (TC014): a tier-1 task (`TrafficTier::Immediate` — an audio frame, a
  control reply) runs before the turn's other posts, and the turn budget does not hold it; other tiers are ordinary
  posts. Each kind keeps its own order.

Best-effort frames still go to the link at once, as before.

## The uplink (v8.2)

Phase 2's first step ([traffic-classes](https://github.com/people-post/pp-specs/tree/main/programs/traffic-classes)
§ 14): one pacer per runtime, shared by every link. **`PeerLinkConfig::uplink_bytes_per_s`** and
**`AmpRuntime::SetUplinkRate`** (any thread) set the device's rate; 0, the default, is no limit, and everything behaves
as in v8.1. With a rate:

- frames past it wait in their link's queue — best-effort ones too — and go as the bucket refills, the most urgent
  across links first (tier, then due time; equals take turns);
- a best-effort frame still waiting past its class's deadline is dropped, never sent late
  (`TrafficClassStats::deadline_drops`);
- a link whose reliable window is full still sends its best-effort frames.

No wire change. A congestion controller will set the rate from what each path carries (the next steps).

## Receiver reports (v8.3)

Phase 2's second step: each side tells the other when its best-effort packets arrived (AMP-CHANNEL § Channel 0,
leading byte 5), so the sender learns delay and loss on streams nothing acknowledges. Negotiated: an offer lists
`amp-receiver-reports/1` in **`CapabilityPayload::amp_features`**, Amp's own features beside the host's `features`
(appended to the offer only when not empty). What the reports said shows in `adp::ConnectionStats` —
`reports_received`, `reported_arrived`, `reported_lost`; the delay-based estimate (the next step) reads them. Nothing
for a host to do.

## Congestion control (v8.4)

Phase 2's third step (TC006): each path has a delay-based controller (`PathRateController`), loss its backstop. It
reads the queueing delay — one way from receiver reports, else the round trip — over the lowest of the last ten
seconds, and **acts only on congestion**: while the path is clear it sets no limit and nothing changes. Past ~50 ms of
queue (or 10 % loss) it limits the path to 85 % of what the reports show arriving, and makes no further cut until the
queue had time to drain; below ~15 ms it grows the limit again, and lets it go once the path sends well under it. It
never goes below 16 kB/s (a call's audio and control). **It budgets, it never judges**: nothing here says a path
failed; that stays with the path set above.

- The uplink's rate is the lower of `uplink_bytes_per_s` and the paths' limits together; a congested path beside clear
  ones counts their sending with room to grow.
- **Tier 3 is a scavenger**: as a path's delay passes ~10 ms, Background frames wait (the rest go past them) and
  `TransferBudget(Background)` says paused; `TransferBudget` of tiers 2 and 3 gives the uplink's rate as
  `bytes_per_s`.
- `adp::ConnectionStats::path_limit_bytes_per_s` and `queue_delay_ms` show each path's reading.
- `PeerLinkConfig::congestion_control` (default on) turns it off: the controllers still measure, set no limit.

Measured with the in-memory bottleneck (`MemoryDatagramIo::SetBottleneck`, testing): 150 kB/s of call video into a
100 kB/s uplink with 0.6 s of queue. Without the controller the queue stays full (~640 ms) and a third of the frames
are lost in it; with it the queue stays near 20 ms, the path settles at ~75 kB/s, the excess video is dropped at the
sender past its deadline, and nothing is lost on the way.

## Reliable send window (v9.10)

The controller above reads receiver reports, which cover best-effort packets only: Reliable loss never reached it, and
`reliable_window` (128 packets) went out at line rate whatever the path or the peer's socket took. A Bulk transfer of a
few MiB into a device's socket with the OS default receive buffer (208 KiB on Linux, about 90 full datagrams) lost part
of every window there, each loss waited out its own doubling timeout, and the transfer stalled for good; with an 8 MiB
buffer it took milliseconds. Now, on the sending side alone (no wire change):

- **A congestion limit under `reliable_window`.** A new connection puts 32 packets in flight
  (`adp::kInitialReliableCwnd`), adds one per ack (slow start) up to the window or its first loss, then one per round
  trip. A loss halves it, once per window of data, never below 4 (`kMinReliableCwnd`). It grows only while the sender
  fills it (an idle link's limit stays where it was), and losses before the session (a handshake resent to a peer not
  there yet) don't count.
- **Fast retransmit.** Acks are per packet, so a gap is plain: a packet still unacked when one sent three after it
  (`kFastRetransmitAfter`) is acked is resent at once, its timer restarted undoubled.
- `ReliableCreditsRemaining()` and `WindowFull` follow the limit, so a channel's sender is paced by it as before by the
  window. `adp::ConnectionStats` gains `reliable_cwnd` and `fast_retransmits`.

Measured with the in-memory socket buffer (`MemoryDatagramIo::SetReceiveBuffer`, testing): 4 × 1 MiB Bulk frames into
208 KiB took 24.9 s of virtual time (205 drops) and now take 0.52 s (39 drops); into 8 MiB, 0.30 s with no drop.

## After a stall (v9.11)

An app's IO lane can stop for seconds: a phone suspends the app, or a long task holds the lane. Two things went wrong
after one, both on the sending side alone (no wire change):

- **A round trip measured across the stall.** A reliable packet sent just before it was acked at once, but the ack waited
  in the socket until the lane was back: one 8 s sample. The path's controller read it as seconds of queueing and cut
  the path to its floor (16 KiB/s), where it stayed. Now an ack read more than `adp::kStalledAckSlackMs` (250 ms) after
  its packet's resend was due, with no resend sent, gives no sample: the resend timer could not fire either, so this
  side stalled, not the path. `adp::ConnectionStats::stalled_rtt_samples` counts them.
- **A nested handshake lost at the uplink.** Its messages go as bursts of pieces (ML-DSA keys and signatures, about
  eight full frames), and they went in the carrier's class. A call carrier's class is LiveVideo, which waits at most
  100 ms for the uplink. Near the floor rate, each burst's tail missed that deadline and was dropped, every resend lost
  the same tail, and the nested link never came up: a circuit to the phone failed until its link was replaced. Now
  handshake pieces go as Control: tier 1, no deadline.

Seen together in a consumer's lab: a node parked on a relay stalls its lane 8 s, after which a circuit to it through that
relay timed out.

## Send budgets (v8.5)

Phase 2's last step in Amp (TC006, "one controller per bitrate"): **`AmpRuntime::SendBudget(link)`** (and
`AmpGuest::SendBudget`), any thread, tells a producer streaming over a link what it may send now — a
**`LinkSendBudget`**: the path's limit and the uplink's rate, the lower (`bytes_per_s`; 0: no limit known),
`congested` (its controller limited it), and the facts behind it: `queue_delay_ms`, `loss_permille`,
`delivered_bytes_per_s`. For a nested link, the path carrying it. A call's adaptation takes its audio and video budget
from it instead of estimating from its jitter buffer; what to send within it stays the producer's. `ConnectionStats`
gains `path_loss_permille` and `delivered_bytes_per_s`.

## What v8.0 moved (drafted as v7.8)

Decided by Hongwei, 2026-12-09.
Drafted as an additive v7.8, which the hard cut folded into v8.0 (it was never tagged): what a host needs from the
internal headers moved into supported ones, so a host is written against supported headers and supported types alone.

**The supported types out of internal headers.**

| Type | Was in (internal) | Now in (supported) |
|---|---|---|
| `MshIdentity`, `ByteVector` | `L2/Types.h` | `link/Types.h` |
| `MuxTuning`, `OpenBudget` | `L3/ChannelMux.h` | `L3/Types.h` |
| `kChannelResetCodeDefault` (`ChannelSession::Reset`'s default) | `ChannelMux::kResetCodeDefault` | `L3/Types.h` |
| `adp::ConnectionStats` | `L1/Connection.h` | `L1/Types.h` (beside `EndpointStats`) |
| `ProtocolHandler`, `CapabilityHandler`, `ListenAddrDisclosure` | `PeerLinkManager.h` (and `ListenAddrDisclosure` again in `AmpRuntime.h`) | `link/Types.h`, one definition |

`MshIdentity` went to `link/Types.h`, not `link/LinkIdentity.h`: `link/Types.h` already uses `ByteVector` itself
(`PeerLinkConfig::peer_id_from_identity`, `IdentityPublicKeyFingerprint`) and is the base every supported link header
includes, while `LinkIdentity.h` (link ids and handles) includes `link/Types.h`, so `ByteVector` there would be a cycle.
A host meets the identity where it meets `PeerLinkConfig`: `AmpStack::Create`. The internal headers that held them
include the new homes.

**Supported signatures take supported types.** `BurstDialResult::code` is a `LinkErr`; `AmpRuntime`'s
`EnsureAssociation`, `OpenChannel`, `EstablishNestedOverCarrier`, `SetProtocolHandler`, `SetCapabilityHandler` and
`SetListenAddrDisclosure` name `LinkCb`, `ChannelCb`, `ProtocolHandler`, `CapabilityHandler` and
`ListenAddrDisclosure` from `link/Types.h` (the `PeerLinkManager::` names were aliases of them, gone at v8).

**Supported headers that stand alone.** `link/Types.h` no longer includes `L3/ChannelMux.h`, `L2/Types.h` or
`<sodium.h>` (only its .cpp uses libsodium); `L3/Capability.h` no longer includes `L3/ChannelWire.h`;
`link/LinkStatsView.h` no longer includes `L1/Connection.h`; `link/PeerId.h` no longer includes `L2/Types.h`. The eight
that held internal members or signatures (`AmpRuntime.h`, `AmpStack.h`, `MeshRuntime.h`, `AmpDriver.h`,
`ChannelSession.h`, and through it `ChannelBridge.h`, `ProtocolPort.h`, `AmpGuest.h`) stand alone with v8's pimpl
(§ The headers).

**Small supported reads** (what a host read of a `PeerLink` before):

| Read | Answers | Thread |
|---|---|---|
| `AmpRuntime::SnapshotOf(LinkHandle)` → `std::optional<LinkSnapshotEx>` | The link's PeerId, its own dial key, transport, path kind, phase, remote endpoint, keepalive tier; nullopt when that link (that generation of it) is gone. Replaces `WithLiveLink(handle, …)` to read `RemotePeerId()` / `PeerKey()` (the circuit relay's inbound channels) | Any, as the other link-state reads (v7.7.1): off the lane the published `LinkStatsView` (`Link::snapshot`, `LinkStatsView::SnapshotOf`) while `PublishLinkState` is on, else the table between turns (no wait); it waits only during a turn with nothing published |
| `LinkSnapshotEx::keepalive_tier` | What `PeerLink::GetKeepaliveTier` says: the highest of the host's mark, the open channels' policies and the nested links it carries | In every snapshot (`SnapshotOf`, `SnapshotByDialKey`, `SnapshotByPeerId`, `LinksOfPeer`) |
| `AmpRuntime::LocalCapability()` → `CapabilityPayload` | A copy of the offer this node makes (listen addresses before the disclosure policy picks who hears them) | Any; off the lane it waits for the turn (the io lock), as `CountOpenChannelsByProtocol` does: read it now and then |
| `AmpGuest::IsReachable`, `PreferredMultiaddr`, `GetLinkSnapshot`, `SnapshotByPeerId`, `LinksOfPeer`, `SnapshotOf` | The runtime's | The runtime's: lane-safe link-state reads (v7.7.1) |

And `ChannelSession::Send(std::span<const uint8_t>)`: a send from the caller's bytes (a relay's fan-out, no copy per
channel), so every `EnqueueOutbound` has a `Send` to move to.

**The testing header** `amp/testing/LinkFaults.h` (namespace `pp::amp::testing`; tests only): faults that come from
below the link plane, which no supported call makes on purpose. Both take the io lock (any thread; off the lane they
wait for the turn).

**`amp/testing/WireTesting.h`** (v8.0; tests only): `EncodeVersionNegotiation(received, versions)` — the datagram a node
of another wire version answers with, so a host's test fakes one on a `MemoryDatagramIo` hub without copying the
layout. And `adp::kMshWireVersion` (`L1/Types.h`, supported) is the MSH handshake's version, beside `kWireVersion`, for
a host that reports both.

| Call | Does | Replaces |
|---|---|---|
| `LoseAssociation(runtime, link, AssociationLoss::TellPeer)` | The link's association closes under it: this side drops the link (`ConnectionClosed`), the peer is sent a Close and drops its own. False when the link is gone, has lost it already, or is carrier-backed | `FindLink(key)->ConnectionOrNull()->Close()` |
| `LoseAssociation(runtime, link, AssociationLoss::Silent)` | As above, with no word to the peer: its link stays, stale (a NAT rebind) | The same with the Close dropped (`DropNext(1)`) |
| `CloseChannelFromBelow(runtime, link, channel_id)` | The mux closes the channel with no session asked: the peer's session ends `PeerClosed` | `FindLink(key)->Mux()->CloseChannel(id)` |

## v8: what left, and what to use instead

Decided by Hongwei, 2026-12-09, as a hard cut: every consumer is ours and pins exact tags, so there is no additive
v7.8 release and no compatibility shim: Amp v8.0, then the layer directly above on it, then each consumer once, its
migration and its pin bump in one PR. **Consumers break once; this table is their migration.**
Everything in the right-hand column is in v8.0.

| Left at v8 | Use instead |
|---|---|
| Internal headers on the include path (the 31 above, and `link/MeshPump.h`): a consumer that includes one stops building | The supported headers; the types they held are in supported ones (§ What v8.0 moved) |
| `AmpRuntime::Links()`, `AmpStack::Links()` (the `PeerLinkManager`), and with them `FindLink`, `FindLinkByPeerId`, `ResolveConnectedLink`, `CountConnectedLinksForPeerId`, `FindConnectedLinkByPeerId` | `ConnectedLinkFor`, `SnapshotByDialKey`, `SnapshotByPeerId`, `LinksOfPeer`, `SnapshotOf`, `IsConnected`, `IsReachable`; and the verbs of the tables below (`SetInboundAdmission`, `CountLinks`, `SetListenAddrDisclosure`, `OpenChannel(LinkHandle, …)`, `BindChannel(LinkHandle, …)`, `AwaitChannelOpen(LinkHandle, …)`, `VerifyLink`, `LocalCapability`, `RemoteCapability` …) |
| `AmpRuntime::WithLiveLink`, `WithLiveLinkByDialKey` | `SnapshotOf(handle)` (PeerId, dial key, path, keepalive tier), `RemoteIdentity(handle)`, `PublishedLinkByDialKey(key)` / `ConnectedLinkFor(key)` |
| `PeerLink::GetKeepaliveTier` (through `FindLink`) | `LinkSnapshotEx::keepalive_tier` |
| `ChannelSession::Mux()` | `AmpRuntime::GetChannelState(link, id)`, `ChannelSession::SetPolicy`, `ChannelSession::Reset(code)`, `ChannelOpenErr::RefusedNoHandler`, `AwaitChannelOpen` (it resets an open that ran out of time); in tests `testing::CloseChannelFromBelow` |
| `ChannelSession::Bind(ChannelMux&, …)`, `OrphanFromMux()` (Amp's plumbing, private now) | `AmpRuntime::BindChannel` (by key or `LinkHandle`), or the session a port hands over |
| `PeerLink::ConnectionOrNull()->Close()` (through `FindLink`) | In tests `testing::LoseAssociation`; in production `RequestDropLink` |
| `AmpRuntime::GetEndpoint()`, `AmpStack::GetEndpoint()` | `SetAcceptInbound`, `DatagramStats`, `NowMs`, `SendPrimer`, `CheckSocket`, `SetSocketCheckObserver`, `SetRttObserver`, `AmpStack::LocalEndpoint` |
| `AmpRuntime(adp::Endpoint&, MshIdentity, peer_id, config)` (the runtime made over an endpoint a host built) | `AmpStack::Create(io, clock, {identity, peer_id, config})`, then `Runtime()`; tests the same with `MemoryDatagramIo` and `VirtualClock` (and `SetAcceptInbound(true)` where the endpoint's `SetAcceptEnabled(true)` was) |
| The class name `MeshRuntime`, `link/MeshRuntime.h` | `AmpRuntime`, `link/AmpRuntime.h`; a forward declaration `class AmpRuntime;` works now |
| `link/MeshPump.h` / `MeshPump` (and the internal `EndpointPump`) | `AmpDriver` |
| `PeerLinkManager::Err`, `Failure`, `LinkRoe`, `ChannelRoe`, `LinkCb`, `ChannelCb`, `ProtocolHandler`, `CapabilityHandler`, `ListenAddrDisclosure`, `PeerConnectedListener`, `PeerConnectedListenerId`; `AmpRuntime::ListenAddrDisclosure` | `LinkErr`, `LinkFailure`, `LinkRoe`, `ChannelRoe`, `LinkCb`, `ChannelCb`, `ProtocolHandler`, `CapabilityHandler`, `ListenAddrDisclosure`, `PeerConnectedListener`, `PeerConnectedListenerId` (`link/Types.h`) |
| `ChannelMux::kResetCodeDefault` | `kChannelResetCodeDefault` (`L3/Types.h`) |
| `ChannelSession::EnqueueOutbound(vector)` / `(span)`, returning a bool (false only once closed) | `Send(vector)` / `Send(span)`, returning `CodedRoe<void, ChannelSendErr>`: `Closed`, or `TooLarge` / `Failed` for a write that failed (which closes the session, as before) |
| `AmpRuntime::WhenChannelOpen` / `WhenChannelOpenIn` (bool) | `AwaitChannelOpen(key or link, channel_id, remaining, ChannelOpenCb)`: the id, or `Refused` / `RefusedNoHandler` / `LinkGone` / `Timeout`. Unlike the bool form, an open that ran out of time is reset |
| The closed callback's `const char* reason` (`ChannelSession::ClosedCallback`, `PortHandlers::on_closed`) | `const ChannelEnd&` (below): branch on `end.reason`, log `end.text` (the string the callback was given before) |

**The closed callback's `ChannelEnd`** (`L3/Types.h`): `ChannelSession::ClosedCallback` is
`std::function<void(const ChannelEnd& end)>`.

```cpp
struct ChannelEnd {
  ChannelEndReason reason;              // Closed, Reset, PeerClosed, PeerReset, OpenRefused, OpenRefusedNoHandler,
                                        // ReadTimeout, BadMessage, UnknownFrameType, WriteFailed, LinkDropped,
                                        // MuxDestroyed, Other
  std::optional<uint32_t> reset_code;   // PeerReset: the peer's RESET code, when Amp can read it
  const char* text;                     // the log name ("close", "peer_reset: code 7", "link-dropped" …): never null,
                                        // lives as long as the process
};
```

A callback that matched strings switches on `reason`; one that logged the reason logs `text`. `DescribeChannelEnd(text)`
stays: it reads a reason's text (one a host kept, or logged) as a `ChannelEnd`.

## Forwarded traffic (v9.1)

Phase 4's first step (pp-specs traffic-classes TC008): what a relay forwards keeps its class. **`ChannelSession::Send(body,
cls, TrafficOrigin::Forwarded)`** (and the mux's `SendData`) marks a message as relayed for another:

- it is scheduled by its own class — a relayed call's audio before relayed video, as for this side's own;
- at a tier, this side's own frames go before what it relays;
- while the uplink is limited, relayed bytes take at most **`PeerLinkConfig::forwarded_share`** of its rate (0–1;
  1, the default, is no bound): a user's device bounds it, a relaying node sets its service's;
- `TrafficClassStats::forwarded_frames` and `forwarded_bytes` count them within their class.

`TrafficClass::Forwarded` stays for a relay that cannot tell what it carries.

## A request/reply server (v9.8)

Hosts served protocols to peers by hand, each its own way (pp-specs mesh-node-boundary MB004). `RequestServer`
(`amp/link/RequestServer.h`) is one server for them, on a guest's ports (`AmpRuntime::Guest()`, a host's guest), or for
channels from any port's Serve (`Accept`, e.g. a host's port to peers, which hands the same `PortChannel`).

- **One request per channel.** A channel's first frame is its request; later frames are ignored (the channel stays,
  no error). Each `ServedProtocol` gives its wire policy as the protocol has it (the server only clears `read_once`) and
  a `request_deadline`: no request in time closes the channel without a word.
- **At the open, on the io lane:** `admit(peer, protocol)` and `trusted(peer, protocol)` must not block (read a pushed
  snapshot). Caps `max_per_peer` and `max_total` (trusted peers outside the total) count a channel as receiving until
  its request arrived or its reply went (`count_until`). A refused open gets the host's bytes for the reason
  (`refusal`: NotAllowed, PeerBusy, NodeBusy), then the close — or a reset when it gives none.
- **The handler** gets the request (protocol, authenticated PeerId, link, bytes) and a `ServedReply`, on the host's
  executor (`run_handler`) or the io lane.
- **`ServedReply`, from any thread:** `Reply(bytes)` sends then closes, counted once, a no-op after the channel ended;
  `reply_policy` (a reply larger than a request may be) is applied just before it. `Hold()` makes the call a stream —
  `Send` frames as they come, the protocol's `held_keepalive` bytes every interval meanwhile, then `Close` or a final
  `Reply` — and answers false past `max_held_per_peer` / `max_held_total` (answer in the protocol instead) or after a
  reply. `OnClosed` is told once when the channel ends. When its last owner drops it unanswered, the channel closes.
- **`Stop`** ends new opens only: channels awaiting a reply or held stay with their holders.
- **Byte caps are the policies':** a request is capped by `policy.max_message_bytes` (larger is reset by Amp's
  reassembly), a reply by `reply_policy`'s (or `policy`'s) — no second cap.
- **A reply may outlive the node** (v9.8.1): its writes, close and drop go through the io lane's executor, no-ops once
  the runtime is gone.
- **Replies from another thread wake the lane only if the runtime has a wake handler.** `AmpDriver` sets one; a host
  that pumps the runtime on a thread of its own must set `AmpRuntime::SetWakeHandler`, or each reply waits for the next
  pump turn (a pump waiting up to its idle bound: replies late by up to that).

`InboundReply` (`amp/link/InboundReply.h`), the reply half alone, moved here too.

## A link that sends and hears nothing (v9.6, window v9.7)

A Connected link that sends data and hears nothing back for `PeerLinkConfig::unanswered_send_window` (15 s; v9.6 used
5 s), whatever its keepalive tier, is probed and evicted as **`unresponsive`** after `network_change_grace` (2 s) unless
something authenticated arrives: a vanished peer is let go in ~17 s, not after a hot link's 50 s, and a sender whose own
network is gone for less than the window rides through. Hosts see it as a link drop like any other; nothing to call. A
peer that only receives answers the probe. Tune the window alike for every role (an end that let go discards the other's
packets without a word); `probe_unanswered_sends` (on) turns it off (docs/architecture/KEEPALIVE.md, DECISIONS A032).

## A channel's keepalive tier, changed alone (v9.4)

**`ChannelSession::SetKeepaliveTier(tier)`** raises or lowers the tier a channel holds its link at
(`ChannelPolicy::keepalive`, docs/architecture/KEEPALIVE.md) while it lasts, and nothing else of its policy: unlike `SetPolicy`,
a message part-way through reassembly is kept. For a request kept waiting for its answer longer than a cold link's
liveness window (5 s): the request holds its link up while it waits and lets it go once answered, without a host mark
(`MarkWarm` / `ClearWarm`) that would undo another feature's. The link's next walk sends the keepalives, or the stop
notice when nothing else holds the link.

## The device's traffic policy (v9.3)

Phase 6 of pp-specs traffic-classes (TC013): a host's policy layer says which classes wait. **`AmpRuntime::SetTrafficPolicy(TrafficPolicy)`** holds them on every link of the runtime:

- a held class's reliable frames stay queued in their order (the queue's bound still applies: past it, a send is refused);
  its lossy frames wait until their deadline drops them;
- `TransferBudget(cls).paused` is true for a held class, so transfers outside the transport wait too;
- a class let go goes at once (every link's mux flushes, the uplink releases its waiters). `TrafficPolicyNow()` reads it.

The scheduler is unchanged: the policy says only which classes may go. Which ones to hold, and when (metered, low power,
the app in the background), is the host's.

## Carriers per tier (v9.2)

Phase 4's circuit step (pp-specs traffic-classes TC008; [A031](architecture/DECISIONS.md#a031--carriers-per-tier-on-a-nested-link-joined-with-a-sealed-join-lanes-hand-over-as-frames-arrive)):
a nested link can ride a carrier per tier, so the hop forwards a relayed call's control and audio first and a relayed
file last.

- **`AmpRuntime::AddNestedCarrier(peer_key, tier, carrier)`** — the dialing end, once the nested link is Connected: a
  second bridge to the same peer through the same hop carries `tier` (`Immediate` or `Leftover`) once it joins. The
  link owns the carrier and closes it when it gives it up or goes itself (ending the hop's bridge). A carrier that
  ends hands its tier back to the first.
- **`AmpRuntime::NestedPeerTakesCarrierTiers(peer_key)`** — whether the far end takes them (`amp-carrier-tiers/1`);
  nullopt until its offer came. Nested links now trade Amp's own features on channel 0 (nothing of the node).
- **`ChannelBridge::Attach(…, TrafficOrigin::Forwarded)`** — a hop's bridge sends each leg's bytes in that leg's class
  (set it with `ChannelSession::SetTrafficClass`), as forwarded traffic; `ChannelSession::Send(body, origin)` is the
  same for one message.

No API changed otherwise. A nested link's lanes now hand frames over as they arrive (each channel still keeps its own
order).

## v9: each channel keeps its own order

The one breaking change of v9.0.0 (pp-specs traffic-classes phase 3; AMP-CHANNEL § Order): reliable messages on
**different** channels of a link may arrive in another order than they were sent — a lost packet of one channel no
longer holds every other channel back by a resend timeout. Within a channel, order is as before; a channel's data never
comes before its open. No API changed and nothing changed on the wire: a host that sends on one channel and expects the
peer to have read it before a message on another channel must say so in its own protocol (wait for a reply, or carry
both on one channel).

## v8: two behaviour changes

**One rule for a key's link.** `OpenChannel` by a dial key or PeerId takes the port's rule (`ProtocolPort`'s since
v7.5): the key's own Connected link — but when that is relayed (carrier-backed) and a direct link to the same peer is
up, the direct one; else the peer's best Connected link (direct, then relayed). It is the one rule across Amp: an
open, a bind (`BindChannel`), a wait (`AwaitChannelOpen`) and a read (`ConnectedLinkFor` live and published,
`GetLinkSnapshot`, `VerifyLink`) by key all take the same link, so a channel opened by key is bound and awaited where it
was opened. The key-own-link-first rule goes: before, an open by a key whose own link was relayed stayed relayed though a
punch or a dial had brought a direct link up. A channel already open on the relayed link stays there; a new one goes
direct. To open on the relayed link itself, open on its `LinkHandle`. (Tests: `ProtocolPortTest.OpenChannelByAKeyWhose
LinkIsRelayedTakesTheDirectLinkToo`, `…AnOpenByAKeyWhoseLinkIsRelayedTakesADirectLinkToTheSamePeer`.)

**Budgets on by default.** `PeerLinkConfig::budgets` defaults to a desktop's preset (the defaults:
[TUNING](ops/TUNING.md#budgets-peerlinkconfigbudgets)): a source's pre-session datagrams 64 a second (counting 4096 sources
a window), an association's plain datagrams before it has keys 256, a peer's channel opens 64 a second, a peer's rekeys
at most every 10 s. A host overrides them by its role (a phone, a serving node); `PeerLinkBudgets::Off()` is
v7.x's all-off. No wire change: an old peer reads each refusal as one it already knew. (Tests:
`PeerLinkConfigTest.TheBudgetsAreOnByDefault`, `AmpIntegrationTest.OpenBudgetIsOnByDefault`.)
