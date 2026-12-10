# The host API: what Amp gives a host

**Status:** the supported surface, from v7.1.0; step 3e's additions in v7.2.0 (pp-dude capability-repos
[CR031](https://github.com/people-post/pp-dude/blob/main/projects/capability-repos/DECISIONS.md), step 3; the design was
proposed in #63, not merged). Builds on [ADR_LINK_PLANE](ADR_LINK_PLANE.md) (`AmpRuntime` is the product entry) and
[STACK § Product entry](STACK.md#product-entry).

A host embedding Amp gets six things, and nothing else:

1. **A node** — `AmpStack` owns the socket, the identity and the peer table for one local peer.
2. **One driver** — one thread calls `ClaimDriver` / `Drive`; any other thread queues with `PostToIo`, `PostDeferred`,
   `PostAfter`, which never wait for the turn. `AmpDriver` (v7.2) is that thread: it claims and drives a runtime and
   waits idle on its socket until the next deadline, a datagram or posted work.
3. **A dial** — an address in, a coded result out (`EnsureAssociation`, `BurstDial`).
4. **A channel** — open or bind a protocol id with a `ChannelPolicy`; send, receive, be told when it ends.
5. **A snapshot** — who is up, who dropped and why, from any thread (`LinkEvent`, `LinkStateView`, `LinkStatsView`,
   `LinkSnapshotEx`); the host does not walk Amp's tables.
6. **Budgets** — limits a host configures in `PeerLinkConfig`.

A caller names a peer and a channel. It does not receive a `PeerLink`, a `PeerLinkManager`, a `ChannelMux`, a session or
a connection.

## The headers

Supported headers are the host API: a change that breaks a host's build is a major version. **Internal** headers carry a
first comment saying so; they stay installed until the next major (v8), then leave the public include. **Testing**
headers are test doubles and faults consumers' tests may use (never their production code).

| Kind | Headers |
|---|---|
| **Supported** (26) | `link/AmpStack.h`, `link/AmpRuntime.h`, `link/AmpDriver.h`, `link/ProtocolPort.h`, `link/AmpGuest.h`, `link/Types.h`, `link/LinkIdentity.h`, `link/LinkEvents.h`, `link/LinkStateView.h`, `link/LinkStatsView.h`, `link/CodedFailure.h`, `link/NamedTask.h`, `link/IoLaneMutex.h`, `link/AdpMultiaddr.h`, `link/PeerId.h`, `L3/ChannelSession.h`, `L3/ChannelPolicy.h`, `L3/ChannelBridge.h`, `L3/Capability.h`, `L3/AmpChannelLimits.h`, `L3/Types.h`, `L1/Clock.h`, `L1/CodedFailure.h`, `L1/Types.h`, `L1/DatagramIo.h`, `L1/OsUdpDatagramIo.h` |
| **Testing** (3) | `L1/MemoryDatagramIo.h`, `L1/LossyDatagramIo.h`, `testing/LinkFaults.h` (v7.8) |
| **Old names** (1, v7.3; leave at v8) | `link/MeshRuntime.h` (includes `link/AmpRuntime.h`) |
| **Internal** (29) | `link/PeerLink.h`, `link/PeerLinkManager.h`, `link/EndpointPump.h`, `link/MeshPump.h` (its old name), `link/DriverThread.h`, `link/DialBook.h`, `link/LinkTable.h`, `link/DualDialElector.h`, `link/CarrierLane.h`, `link/AmpAdpCarrier.h`, `link/HostResolver.h`, `link/MshAdpHandshake.h`, `L3/ChannelMux.h`, `L3/ChannelWire.h`, `L3/MessageReassembly.h`, `L2/Session.h`, `L2/SessionAead.h`, `L2/SessionControl.h`, `L2/SessionCrypto.h`, `L2/SessionKeys.h`, `L2/MshHandshake.h`, `L2/MshMessages.h`, `L2/Types.h`, `L1/Connection.h`, `L1/Endpoint.h`, `L1/HmacBinder.h`, `L1/PacketProtection.h`, `L1/ReplayWindow.h`, `L1/WireCodec.h` |

`ChannelBridge` stays supported: it is the splice a relay uses to forward opaque bytes between two sessions.

Since v7.8 a host can be written against supported headers and supported types alone (§ v7.8 below); v8 then takes
the internal headers out of the install (§ v8 below).

## What the escapes are for, and their replacements

The internal objects are reached today through `AmpRuntime::Links()` / `AmpStack::Links()`, `WithLiveLink`,
`FindLink`, `ChannelSession::Mux()` and `AmpStack::GetEndpoint()`. Each use gets a `AmpRuntime` method (step 3b) before
the escapes leave at v8:

| A host reaches for | Through | Replacement on `AmpRuntime` |
|---|---|---|
| Inbound admission, link counts, refused counts, listen-address disclosure | `Links()` (pp-cpp-mesh `MeshHost`) | `SetInboundAdmission`, `CountLinks`, `InboundRefusedByAdmission`, `SetListenAddrDisclosure` |
| A peer's identity key | `WithLiveLink` (pp-cpp-mesh `DhtServer`; pp-ledger) | `RemoteIdentity(LinkHandle)` |
| Binding a channel on a known link | `BindChannelOnLink` | `BindChannel(LinkHandle, …)` |
| A channel's state | `FindLink` then `Mux()->State` (punch, dial-back, relays, tests) | `GetChannelState(LinkHandle, channel_id)` |
| Accepting inbound associations | `GetEndpoint().SetAcceptEnabled` (relays, nodes) | `SetAcceptInbound` |
| Datagram counters | `GetEndpoint().Stats()` (pp-node's metrics, tests) | `DatagramStats` (its `EndpointStats` moves to the supported `L1/Types.h`) |
| Listen addresses, advertised protocols, nested-carrier accept | `Links()` | Already on `AmpRuntime`: `SetLocalListenMultiaddrs`, `SetAdvertisedProtocols`, `EnableNestedCarrierAccept` |

Callers today, outside this repo: pp-cpp-mesh (`MeshHost`, `DhtServer`, punch, dial-back, circuit, media relay, tests),
pp-cpp-comms (`LiveLinkCoordinator`, delivery's transports, tests), pp-ledger (`AmpLedgerServer`,
`AmpLedgerTransport`, `LedgerAmpRuntime`, its public `AmpHost.h`), pp-node (tools, metrics), pp-dude (the call probe),
pp-cpp-core (`NodeMeshServices`). Each moves in its own CR031 step, while still on v7.x.

## The rest of step 3

- **3c, one coded result** (built; additions only — the old forms leave at v8):

  | What | New | Old form |
  |---|---|---|
  | A channel opening | `AmpRuntime::AwaitChannelOpen` (by dial key or link handle): the channel's id, or `ChannelOpenErr` `Refused` / `LinkGone` / `Timeout` (`link/Types.h`) | `WhenChannelOpen` / `WhenChannelOpenIn` (bool) |
  | A send | `ChannelSession::Send`: `ChannelSendErr` `Closed` / `TooLarge` / `Failed` (`L3/Types.h`); a failed write still closes the session | `EnqueueOutbound` (bool) |
  | A channel's end | `DescribeChannelEnd(reason)` → `ChannelEnd`: a `ChannelEndReason` and, for a peer's RESET, its code (`L3/Types.h`); the reason strings stay the log names | Matching the strings; the closed callback switches to `ChannelEnd` at v8 |
  | A burst dial | `BurstDialResult::code`: a dial's `PeerLinkManager::Err` (no address: `EndpointNotRegistered`; the window ran out: `DialTimeout`; else the last dial's) | `BurstDialResult::error` (text, stays) |
  | A coded failure | `pp::adp::CodedFailure` / `pp::amp::CodedFailure` (and `CodedRoe`) are aliases of pp-cpp-common's `pp::CodedFailure`: one type everywhere. pp-cpp-amp now pins pp-cpp-common v1.8.0 | Two copies of the same template |

  `PeerLinkManager::Err` gains no value: pp-cpp-mesh switches on it exhaustively, so a new one would break its build on
  a minor. The new results have enums of their own. A layer category on `pp::CodedFailure` (so a wrapped error's layer
  is not only in its bracketed text) needs a pp-cpp-common change and is left for later.
- **3d, the budgets:** `PeerLinkConfig::budgets` (`PeerLinkBudgets`, [TUNING](TUNING.md#budgets-peerlinkconfigbudgets)).
  **Built but off by default** in v7.x (every limit 0): pp-cpp-mesh's role presets (phone, desktop, serving node; CR031
  step 4) turn them on; on by default at v8. No wire change: an old peer reads each refusal as one it already knew.

  | Budget | Threat | What happens past it |
  |--------|--------|----------------------|
  | `pre_session.per_source` | A-ADV-01: a stranger starting associations without end | Datagrams naming no association from one source (an IPv4 address, an IPv6 /64) past its count a window are dropped before the HMAC, the decode and the handshake |
  | `pre_session.per_association` | A-ADV-01: garbage on one association before it has keys | Its further plain datagrams are dropped unread; the handshake ends at its deadline |
  | `opens` | A-ADV-05: a peer opening channels without end | Each open past the count a window is refused (`kOpenAckTooManyChannels`); the link stays |
  | `min_rekey_interval` | A-ADV-07: a peer asking for rekeys without end | A request sooner than the interval since the last rekey is held and answered when it ends (an honest asker completes late, never fails); with it on, a rekey ack nobody asked for is ignored |

  What each turned away: `AmpRuntime::BudgetStats()` (`PeerLinkBudgetStats`), any thread; the datagram counts are in
  `DatagramStats()` too. `ValidatePeerLinkConfig` refuses a budget that is on with no window to count in.
- **The thread rule as a type** (later, after v8): the lock-taking calls take a token only the driver thread can mint.

## Step 3e: what the mesh still reaches past the surface for (v7.2.0)

Found at CR031 step 4 (Hongwei, 2026-12-09; pp-dude capability-repos NETWORK_LAYERS § *Decided at step 4*). **No user
of Amp needs a mux, a `PeerLink` or the `Endpoint`, pp-cpp-mesh included:** each use of one is a verb missing on one of
the six things above. The mesh's relays are Amp's most demanding user; when they are written on this surface, it is
complete, and v8 can remove the escapes. Amp knows links and addresses; the mesh knows peers and paths.

Most of the mesh's uses already have a replacement (the table above; `AwaitChannelOpen` for why an open failed; link
events for peer-connected listeners). What is left, each added to the thing it belongs to:

| The mesh reaches for | Where | Added to Amp |
|---|---|---|
| `OpenChannelOnLink` (open the target protocol on *that* link) | Circuit relay | **Channel:** `OpenChannel(LinkHandle, protocol, policy, …)` |
| `Mux()->ApplyChannelPolicy` on a bound channel (the near leg, once the request is read) | Circuit relay | **Channel:** `ChannelSession::SetPolicy` |
| `Mux()->SetTerminalHandler` to tell "the hop does not serve it" from other refusals | Media relay client | **Channel:** `ChannelOpenErr::RefusedNoHandler` (a split of `Refused`; switches that name `Refused` keep compiling) |
| `Mux()->ResetChannel` on a lane that did not open in time | Media relay client | **Channel:** `AwaitChannelOpen` resets the channel when its deadline passes: nobody leaves a half-open channel behind (a behaviour change only for an open nobody waits on any more) |
| `CountConnectedLinksForPeerId`, `FindConnectedLinkByPeerId`, `ResolveConnectedLink` | Relays, punch | **Snapshot:** `LinksOfPeer(peer_id)` (the connected links' `LinkSnapshotEx`) |
| `VerifyLink` (probe now; alive or dead) | The chat link port | **Dial:** `VerifyLink(peer key, …)` (a dial key or PeerId, as the mesh holds them): liveness is Amp's |
| `GetEndpoint().WaitReadable` / `WakeIdleWait` (the pump's idle wait) | `MeshHost`'s pump thread | **Driver:** the mesh's pump thread moves into Amp as **the driver** (claim, drive, idle wait on the socket until the next deadline, wake on a post); pp-ledger's standalone node uses it too |
| `SetReceiveErrorObserver`, `Io().Reopen()` | `MeshHost` | **Node (v7.4):** `CheckSocket(reason)` — a probe to the socket's own port, a reopen on that port when nothing arrives, the links probed as after a network change; receive errors start one by themselves (at most every 5 s); outcomes to `SetSocketCheckObserver` |
| `SetRttObserver` | `MeshHost`'s link log | **Snapshot:** `SetRttObserver` on `AmpRuntime`, beside `DatagramStats` |
| `GetClock().NowMs()` | `MeshHost`, `AmpChannelOpen.h` | **Node:** `AmpRuntime::NowMs()` |
| `SetMaxAcceptedConnections` | `MeshHost` | **Budgets:** derived by Amp from `max_links` and `max_pending_inbound`; the host stops setting it |
| `PeerLinkManager::Err` / `Failure` in public headers | `AmpLinkErr.h`, DHT, directory | **Dial:** the enum in the supported `link/Types.h` (`LinkErr`, same values; `PeerLinkManager::Err` an alias until v8) |

**The port, Amp's half** (`link/ProtocolPort.h`, from `AmpRuntime::Port(protocol_id, policy)`): **a protocol on a
link**. The mesh's port is the same shape for **a protocol to a peer** (it reaches the peer, then opens through
Amp's). pp-ledger asks for a port, hosted (pp-node hands it over) or standalone (its own node); comms takes the mesh's.
The port is the hand-off: a mesh does not hand out its Amp node.

- **Serve:** each channel a peer opens arrives bound (a `PortChannel`: link, PeerId, session); the server sets its
  handlers before returning, or `Reset`s it. One port of a runtime serves a protocol id at a time; destroying the port
  stops serving.
- **Open** by a dial key or PeerId (on a Connected link to the peer if there is one — `OpenChannel`'s rule, except that
  a direct link to the peer is taken over a relayed one under the key (v7.5): a channel opened while relayed stays where
  it is, a new one goes direct once a direct link is up — else after dialing), or on a link handle (a
  relay's target link). The session is bound with the caller's handlers at once, so no frame the peer sends first is
  missed; the holder hears of the end only once the channel opened. `done` answers once, within the deadline.
- **Warm** / **ClearWarm** a peer.
- With it, `AmpRuntime::CountOpenChannelsByProtocol` (an operator's gauge; pp-node's metrics read it through
  `Links()`).

| `PortOpenErr` | From | What a caller does |
|---|---|---|
| `NoAddress` | `EndpointNotRegistered` | Find an address first |
| `Busy` | `DialInBackoff`, `TooManyConcurrentDials`, `MaxLinksReached`, `ChannelOpenFailed` | Try later |
| `Unreachable` | `DialTimeout`, `TransportFailed`, `NestedCarrierIncomplete`, `DualDialLost`, `Generic` | Another path (the mesh: a relay), or later |
| `HandshakeFailed` | `HandshakeFailed` | The peer is not who was dialed, or broken: do not retry blindly |
| `VersionMismatch` | `VersionMismatch` | The peer runs another wire version |
| `Refused`, `RefusedNoHandler`, `LinkGone`, `Timeout` | the channel's open (`ChannelOpenErr`; `LinkGone` also `LinkNotFound`, `AssociationNotReady`) | As there; a timed-out open is undone |

Local only: nothing here changes the wire. The dial's own `LinkErr` stays in the failure's message.

**v7.3: the runtime is Amp's.** `MeshRuntime` is now **`AmpRuntime`** (`link/AmpRuntime.h`; Hongwei, 2026-12-09): a
class in Amp is not named for the layer above it — any host drives it, pp-ledger's standalone node with no mesh at all.
Until v8 the class itself keeps the name `MeshRuntime` and `AmpRuntime` is the alias (`using AmpRuntime =
MeshRuntime;`): a host's `class MeshRuntime;` forward declaration keeps building (an alias cannot be forward-declared,
pp-cpp-mesh's `MeshPorts.h` has one), so no build breaks on a minor. Write `AmpRuntime` and include
`link/AmpRuntime.h` (do not forward-declare it until v8); `link/MeshRuntime.h` only includes it. At v8 the class is
`AmpRuntime` and the old name and header leave. The
internal `MeshPump` is `EndpointPump` (its old name an alias too). Each consumer moves at its CR031 step.

**Also v7.3** (found at CR031 step 4c-1): `AmpRuntime::AddPeerConnectedListener` / `RemovePeerConnectedListener` (and
`PeerConnectedListener` in `link/Types.h`), for the mesh's rendezvous park, which waited on the link manager's — told
at the same point, after the capability exchange started, later than `LinkEvent::Kind::Connected`. Not a new
`LinkEvent::Kind`: a host switching on the kinds would stop building on a minor. A multiaddr check is
`ParseAdpMultiaddr` (supported), not `DialBook::CheckEndpoint`. And `AmpRuntime::SendPrimer(peer, ttl)`: a NAT primer (one
byte any endpoint drops, sent with a low IP TTL) that opens this side's NAT mapping before a punch's burst and dies
before the peer's NAT, so the peer's first datagram finds a mapping instead of taking our port (pp-cpp-mesh's lab, L2:
two Linux NATs lost the race about half the time). `DatagramIo::SendWithTtl` underneath; an IO without it sends nothing. A punch asks for them through **`BurstDial`'s
`BurstDialOptions`** (`primer_ttls`, sent at once; `hold`, before the burst): the peer is marked punched from the
primers until the burst settles, so a link to it that lands meanwhile — whichever dial took it — is
`LinkPathKind::Punched` (the lab, L2: 10/10 punched and usable, from 5/10 without).

The order: these docs (#69); the verbs above (#70); the driver (`AmpDriver`, #71, with the mesh's pump thread as the
internal `DriverThread` and its tests); the port (`ProtocolPort`); then v7.2.0. Each is additive.

## The guest view (v7.6)

Decided at CR031 step 6 (Hongwei, 2026-12-09; pp-dude capability-repos NETWORK_LAYERS § *Decided at step 6*). A library
**hosted** on another's Amp node — pp-ledger inside pp-node — needs ports, the lane and dial registration, and must
not touch what is the host's: the driver, admission, advertising, listen addresses, the refuse-unhandled switch,
stopping. **`AmpGuest`** (`link/AmpGuest.h`, from `AmpRuntime::Guest()`) is that view, a value from any thread:

| A guest has | From `AmpRuntime` |
|---|---|
| `Port(protocol_id, policy)` | `Port` |
| `PostToIo`, `PostDeferred`, `PostAfter`, `CancelTimer`, `IoExecutor`, `NowMs` | the same |
| `RegisterEndpoint(s)`, `UnregisterEndpoint` | the same (a port's open by that key dials it) |
| `LocalPeerId`, `CountLinks`, `IsConnected`, `SnapshotByDialKey`, `DatagramStats`, `BudgetStats` | the same, to read |

Its reads never touch the lane's table unlocked (v7.7.1): `CountLinks` and the counts take no io lock at all, and
`IsConnected` and `SnapshotByDialKey` off the lane answer as the lane last published while the host publishes link
state (`PublishLinkState`), else from the table between the lane's turns — they wait for a turn only when nothing is
published. A host whose guests read from threads that must not wait for the lane turns `PublishLinkState` on.

A library that also runs its own node (pp-ledger standalone) does the host's part itself — the node, the driver,
advertising — and then takes its own runtime's guest, so it has one way in hosted or not. The runtime must outlive a
guest and every port it made: a host stops its guests before its node. pp-cpp-mesh hands one out
(`MeshHost::AmpGuest()`, v11.2), so a hosted library needs no `Amp()`.

## A policy per class on a port (v7.7)

Decided at CR031 step 8 (Hongwei, 2026-12-09; pp-dude capability-repos NETWORK_LAYERS § *Decided at step 8*). A
call's control and media share one protocol id (`/pp/realtime/1.0.0`), told apart by the channel class each open
carries on the wire. A port with one policy bound every inbound channel with it, which overwrote the class: the
answerer's media went reliable, or its control lost its keepalive. **`Port(id, PortPolicies)`** (`AmpRuntime`,
`AmpGuest`) takes a policy per class, each class once, the first the default:

- **Serve** binds each inbound channel with its class's policy; a class the port has none for is reset at once and
  never handed over. `PortChannel::cls` says the class.
- **Open** without a class takes the first policy; `Open(peer | link, cls, …)` takes that class's, and answers
  `Refused` at once for a class the port has none for. The channel it hands over says its class.
- A port made with one policy (`Port(id, policy)`) behaves as before: every inbound channel is bound with it.

## v7.8: a host on supported headers alone

Decided at CR031 step 9 (Hongwei, 2026-12-09; pp-dude capability-repos NETWORK_LAYERS § *Decided at step 9*, point 1).
Additive: nothing removed, no behaviour changed, every consumer builds as it did. After it a consumer can be written
entirely against supported headers and supported types, so v8 can drop the escapes and the internal headers; the
consumers move in CR031 steps 9.2–9.6, while still on v7.x.

**The supported types out of internal headers.** Each old name still works: the internal header includes the new home
or aliases it.

| Type | Was in (internal) | Now in (supported) | The old name |
|---|---|---|---|
| `MshIdentity`, `ByteVector` | `L2/Types.h` | `link/Types.h` | `L2/Types.h` includes `link/Types.h` |
| `MuxTuning`, `OpenBudget` | `L3/ChannelMux.h` | `L3/Types.h` | `L3/ChannelMux.h` includes `L3/Types.h` |
| `kChannelResetCodeDefault` (`ChannelSession::Reset`'s default) | `ChannelMux::kResetCodeDefault` | `L3/Types.h` | `ChannelMux::kResetCodeDefault` is it |
| `adp::ConnectionStats` | `L1/Connection.h` | `L1/Types.h` (beside `EndpointStats`) | `L1/Connection.h` includes `L1/Types.h` |
| `ProtocolHandler`, `CapabilityHandler`, `ListenAddrDisclosure` | `PeerLinkManager.h` (and `ListenAddrDisclosure` again in `AmpRuntime.h`) | `link/Types.h`, one definition | `PeerLinkManager::`… and `AmpRuntime::ListenAddrDisclosure` are aliases |

`MshIdentity` goes to `link/Types.h`, not `link/LinkIdentity.h`: `link/Types.h` already uses `ByteVector` itself
(`PeerLinkConfig::peer_id_from_identity`, `IdentityPublicKeyFingerprint`) and is the base every supported link header
includes, while `LinkIdentity.h` (link ids and handles) includes `link/Types.h`, so `ByteVector` there would be a cycle.
A host meets the identity where it meets `PeerLinkConfig`: `AmpStack::Create`.

**Supported signatures take supported types.** `BurstDialResult::code` is a `LinkErr`; `AmpRuntime`'s
`EnsureAssociation`, `OpenChannel`, `EstablishNestedOverCarrier`, `SetProtocolHandler`, `SetCapabilityHandler` and
`SetListenAddrDisclosure` name `LinkCb`, `ChannelCb`, `ProtocolHandler`, `CapabilityHandler` and
`ListenAddrDisclosure` from `link/Types.h`. Each is the same type as the `PeerLinkManager::` name it replaces (an
alias), so a caller or a switch that spells the old one compiles.

**Supported headers that stand alone.** `link/Types.h` no longer includes `L3/ChannelMux.h`, `L2/Types.h` or
`<sodium.h>` (only its .cpp uses libsodium); `L3/Capability.h` no longer includes `L3/ChannelWire.h`;
`link/LinkStatsView.h` no longer includes `L1/Connection.h`; `link/PeerId.h` no longer includes `L2/Types.h`. So 22
supported and testing headers reach no internal header: every one but the eight below. `tests/supported_headers`
checks it on every build: each supported header compiles alone (a translation unit that includes only it), and ctest
`amp_supported_headers_stand_alone` asks the compiler which headers each includes (`-MM`) and fails when a supported
one reaches a header marked internal, or when one of the eight no longer does (the list stays what v8 has left).

The eight hold internal members or signatures, and stand alone with v8's pimpl:

| Header | Still needs | Because of |
|---|---|---|
| `link/AmpRuntime.h` | `PeerLinkManager.h` (with it `PeerLink.h`, `DialBook.h`, `LinkTable.h`, the L2 session and handshake headers, `L3/ChannelMux.h`), `EndpointPump.h`, `HostResolver.h`, `L1/Endpoint.h` | Members `PeerLinkManager links_`, `EndpointPump pump_`, `HostResolver resolver_`, `adp::Endpoint& endpoint_`; `Links()`, `GetEndpoint()`, the `adp::Endpoint&` constructor; `WithLiveLink` / `WithLiveLinkByDialKey`, templates over `PeerLink&` |
| `link/AmpStack.h` | `link/AmpRuntime.h`, `L1/Endpoint.h` | `std::unique_ptr<adp::Endpoint>`, `GetEndpoint()`, `Links()` |
| `link/MeshRuntime.h` | `link/AmpRuntime.h` | The old name's header; it leaves at v8 |
| `link/AmpDriver.h` | `link/DriverThread.h` | Member `DriverThread thread_` (and `kMaxIdleWait` is its) |
| `L3/ChannelSession.h` | `L3/ChannelMux.h` (with it `ChannelWire.h`, `MessageReassembly.h`, `L1/PacketProtection.h`) | `ChannelMux* mux_`, `Bind(ChannelMux&, …)`, `Mux()`, `OrphanFromMux()`. A forward declaration would do for the class itself, but a host that calls `Mux()->…` gets the mux's definition through this include: dropping it would break that build on a minor |
| `L3/ChannelBridge.h`, `link/ProtocolPort.h`, `link/AmpGuest.h` | `L3/ChannelSession.h` | Sessions in their signatures; nothing internal of their own. They stand alone when `ChannelSession.h` does |

**Small supported reads** (what a host read of a `PeerLink`):

| Read | Answers | Thread |
|---|---|---|
| `AmpRuntime::SnapshotOf(LinkHandle)` → `std::optional<LinkSnapshotEx>` | The link's PeerId, its own dial key, transport, path kind, phase, remote endpoint, keepalive tier; nullopt when that link (that generation of it) is gone. Replaces `WithLiveLink(handle, …)` to read `RemotePeerId()` / `PeerKey()` (the circuit relay's inbound channels) | Any, as the other link-state reads (v7.7.1): off the lane the published `LinkStatsView` (`Link::snapshot`, `LinkStatsView::SnapshotOf`) while `PublishLinkState` is on, else the table between turns (no wait); it waits only during a turn with nothing published |
| `LinkSnapshotEx::keepalive_tier` | What `PeerLink::GetKeepaliveTier` says: the highest of the host's mark, the open channels' policies and the nested links it carries | In every snapshot (`SnapshotOf`, `SnapshotByDialKey`, `SnapshotByPeerId`, `LinksOfPeer`) |
| `AmpRuntime::LocalCapability()` → `CapabilityPayload` | A copy of the offer this node makes (listen addresses before the disclosure policy picks who hears them) | Any; off the lane it waits for the turn (the io lock), as `CountOpenChannelsByProtocol` does: read it now and then |
| `AmpGuest::IsReachable`, `PreferredMultiaddr`, `GetLinkSnapshot`, `SnapshotByPeerId`, `LinksOfPeer`, `SnapshotOf` | The runtime's | The runtime's: lane-safe link-state reads (v7.7.1) |

And `ChannelSession::Send(std::span<const uint8_t>)`: the coded form of `EnqueueOutbound(span)` (a relay's fan-out, no
copy per channel), so every `EnqueueOutbound` has a `Send` to move to.

**The testing header** `amp/testing/LinkFaults.h` (namespace `pp::amp::testing`; tests only): faults that come from
below the link plane, which no supported call makes on purpose. Both take the io lock (any thread; off the lane they
wait for the turn).

| Call | Does | Replaces |
|---|---|---|
| `LoseAssociation(runtime, link, AssociationLoss::TellPeer)` | The link's association closes under it: this side drops the link (`ConnectionClosed`), the peer is sent a Close and drops its own. False when the link is gone, has lost it already, or is carrier-backed | `FindLink(key)->ConnectionOrNull()->Close()` |
| `LoseAssociation(runtime, link, AssociationLoss::Silent)` | As above, with no word to the peer: its link stays, stale (a NAT rebind) | The same with the Close dropped (`DropNext(1)`) |
| `CloseChannelFromBelow(runtime, link, channel_id)` | The mux closes the channel with no session asked: the peer's session ends `PeerClosed` | `FindLink(key)->Mux()->CloseChannel(id)` |

## v8: what leaves, and what to use instead

Decided at CR031 step 9 (point 7). One major, consumers break once; each moves onto the right-hand column while still
on v7.x (steps 9.2–9.6), so v8 needs only a pin bump.

| Leaves at v8 | Use instead (all on v7.8) |
|---|---|
| Internal headers in the install (the 29 above): a consumer that includes one stops building | The supported headers; the types they held are in supported ones (§ v7.8) |
| `AmpRuntime::Links()`, `AmpStack::Links()` (the `PeerLinkManager`), and with them `FindLink`, `FindLinkByPeerId`, `ResolveConnectedLink`, `CountConnectedLinksForPeerId`, `FindConnectedLinkByPeerId` | `ConnectedLinkFor`, `SnapshotByDialKey`, `SnapshotByPeerId`, `LinksOfPeer`, `SnapshotOf`, `IsConnected`, `IsReachable`; and the verbs of the tables above (`SetInboundAdmission`, `CountLinks`, `SetListenAddrDisclosure`, `OpenChannel(LinkHandle, …)`, `BindChannel(LinkHandle, …)`, `AwaitChannelOpen(LinkHandle, …)`, `VerifyLink`, `LocalCapability`, `RemoteCapability` …) |
| `AmpRuntime::WithLiveLink`, `WithLiveLinkByDialKey` | `SnapshotOf(handle)` (PeerId, dial key, path, keepalive tier), `RemoteIdentity(handle)`, `PublishedLinkByDialKey(key)` / `ConnectedLinkFor(key)` |
| `PeerLink::GetKeepaliveTier` (through `FindLink`) | `LinkSnapshotEx::keepalive_tier` |
| `ChannelSession::Mux()` | `AmpRuntime::GetChannelState(link, id)`, `ChannelSession::SetPolicy`, `ChannelSession::Reset(code)`, `ChannelOpenErr::RefusedNoHandler`, `AwaitChannelOpen` (it resets an open that ran out of time); in tests `testing::CloseChannelFromBelow` |
| `ChannelSession::Bind(ChannelMux&, …)`, `OrphanFromMux()` (Amp's plumbing) | `AmpRuntime::BindChannel`, or the session a port hands over |
| `PeerLink::ConnectionOrNull()->Close()` (through `FindLink`) | In tests `testing::LoseAssociation`; in production `RequestDropLink` |
| `AmpRuntime::GetEndpoint()`, `AmpStack::GetEndpoint()` | `SetAcceptInbound`, `DatagramStats`, `NowMs`, `SendPrimer`, `CheckSocket`, `SetSocketCheckObserver`, `SetRttObserver`, `AmpStack::LocalEndpoint` |
| `AmpRuntime(adp::Endpoint&, MshIdentity, peer_id, config)` (the runtime made over an endpoint a host built) | `AmpStack::Create(io, clock, {identity, peer_id, config})`, then `Runtime()`; tests the same with `MemoryDatagramIo` and `VirtualClock` |
| The class name `MeshRuntime`, `link/MeshRuntime.h` | `AmpRuntime`, `link/AmpRuntime.h`; a forward declaration `class AmpRuntime;` only from v8 (until then include the header) |
| `link/MeshPump.h` / `MeshPump` (and the internal `EndpointPump`) | `AmpDriver` |
| `PeerLinkManager::Err`, `Failure`, `LinkRoe`, `ChannelRoe`, `LinkCb`, `ChannelCb`, `ProtocolHandler`, `CapabilityHandler`, `ListenAddrDisclosure`, `PeerConnectedListener` | `LinkErr`, `LinkFailure`, `LinkRoe`, `ChannelRoe`, `LinkCb`, `ChannelCb`, `ProtocolHandler`, `CapabilityHandler`, `ListenAddrDisclosure`, `PeerConnectedListener` (`link/Types.h`) |
| `ChannelMux::kResetCodeDefault` | `kChannelResetCodeDefault` (`L3/Types.h`) |
| `ChannelSession::EnqueueOutbound(vector)` / `(span)`, returning a bool | `Send(vector)` / `Send(span)`, returning `CodedRoe<void, ChannelSendErr>` |
| `WhenChannelOpen` / `WhenChannelOpenIn` (bool) | `AwaitChannelOpen(key or link, channel_id, remaining, ChannelOpenCb)` |
| The closed callback's `const char* reason` (`ChannelSession::ClosedCallback`) | It takes a `ChannelEnd` at v8. Until then read the reason only through `DescribeChannelEnd(reason)` and branch on the `ChannelEnd`, so the v8 change is the parameter's type alone |

Also at v8, behaviour rather than names: the runtime, the stack and the driver go behind a pimpl (the eight headers
above stand alone); `OpenChannel` by key takes the port's link rule (a direct link over a relayed one); the budgets are
on by default.

