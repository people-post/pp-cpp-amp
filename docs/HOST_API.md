# The host API: what Amp gives a host

**Status:** the supported surface, from v7.1.0 (pp-dude capability-repos
[CR031](https://github.com/people-post/pp-dude/blob/main/projects/capability-repos/DECISIONS.md), step 3; the design was
proposed in #63, not merged). Builds on [ADR_LINK_PLANE](ADR_LINK_PLANE.md) (`MeshRuntime` is the product entry) and
[STACK § Product entry](STACK.md#product-entry).

A host embedding Amp gets six things, and nothing else:

1. **A node** — `AmpStack` owns the socket, the identity and the peer table for one local peer.
2. **One driver** — one thread calls `ClaimDriver` / `Drive`; any other thread queues with `PostToIo`, `PostDeferred`,
   `PostAfter`, which never wait for the turn.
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
headers are test doubles consumers' tests may use.

| Kind | Headers |
|---|---|
| **Supported** (23) | `link/AmpStack.h`, `link/MeshRuntime.h`, `link/Types.h`, `link/LinkIdentity.h`, `link/LinkEvents.h`, `link/LinkStateView.h`, `link/LinkStatsView.h`, `link/CodedFailure.h`, `link/NamedTask.h`, `link/IoLaneMutex.h`, `link/AdpMultiaddr.h`, `link/PeerId.h`, `L3/ChannelSession.h`, `L3/ChannelPolicy.h`, `L3/ChannelBridge.h`, `L3/Capability.h`, `L3/AmpChannelLimits.h`, `L3/Types.h`, `L1/Clock.h`, `L1/CodedFailure.h`, `L1/Types.h`, `L1/DatagramIo.h`, `L1/OsUdpDatagramIo.h` |
| **Testing** (2) | `L1/MemoryDatagramIo.h`, `L1/LossyDatagramIo.h` |
| **Internal** (27) | `link/PeerLink.h`, `link/PeerLinkManager.h`, `link/MeshPump.h`, `link/DialBook.h`, `link/LinkTable.h`, `link/DualDialElector.h`, `link/CarrierLane.h`, `link/AmpAdpCarrier.h`, `link/HostResolver.h`, `link/MshAdpHandshake.h`, `L3/ChannelMux.h`, `L3/ChannelWire.h`, `L3/MessageReassembly.h`, `L2/Session.h`, `L2/SessionAead.h`, `L2/SessionControl.h`, `L2/SessionCrypto.h`, `L2/SessionKeys.h`, `L2/MshHandshake.h`, `L2/MshMessages.h`, `L2/Types.h`, `L1/Connection.h`, `L1/Endpoint.h`, `L1/HmacBinder.h`, `L1/PacketProtection.h`, `L1/ReplayWindow.h`, `L1/WireCodec.h` |

`ChannelBridge` stays supported: it is the splice a relay uses to forward opaque bytes between two sessions.

**Before v8, these supported types move out of internal headers** (so a host needs no internal include):
`ConnectionStats` (in `L1/Connection.h`; `MeshRuntime::PublishedConnectionStats` returns it); `ChannelRoe`, `LinkCb`,
`ProtocolHandler` and `CapabilityHandler` (in `PeerLinkManager.h`; `MeshRuntime`'s signatures use them).
`MeshRuntime.h` and `AmpStack.h` still include internal headers until then.

## What the escapes are for, and their replacements

The internal objects are reached today through `MeshRuntime::Links()` / `AmpStack::Links()`, `WithLiveLink`,
`FindLink`, `ChannelSession::Mux()` and `AmpStack::GetEndpoint()`. Each use gets a `MeshRuntime` method (step 3b) before
the escapes leave at v8:

| A host reaches for | Through | Replacement on `MeshRuntime` |
|---|---|---|
| Inbound admission, link counts, refused counts, listen-address disclosure | `Links()` (pp-cpp-mesh `MeshHost`) | `SetInboundAdmission`, `CountLinks`, `InboundRefusedByAdmission`, `SetListenAddrDisclosure` |
| A peer's identity key | `WithLiveLink` (pp-cpp-mesh `DhtServer`; pp-ledger) | `RemoteIdentity(LinkHandle)` |
| Binding a channel on a known link | `BindChannelOnLink` | `BindChannel(LinkHandle, …)` |
| A channel's state | `FindLink` then `Mux()->State` (punch, dial-back, relays, tests) | `GetChannelState(LinkHandle, channel_id)` |
| Accepting inbound associations | `GetEndpoint().SetAcceptEnabled` (relays, nodes) | `SetAcceptInbound` |
| Datagram counters | `GetEndpoint().Stats()` (pp-node's metrics, tests) | `DatagramStats` (its `EndpointStats` moves to the supported `L1/Types.h`) |
| Listen addresses, advertised protocols, nested-carrier accept | `Links()` | Already on `MeshRuntime`: `SetLocalListenMultiaddrs`, `SetAdvertisedProtocols`, `EnableNestedCarrierAccept` |

Callers today, outside this repo: pp-cpp-mesh (`MeshHost`, `DhtServer`, punch, dial-back, circuit, media relay, tests),
pp-cpp-comms (`LiveLinkCoordinator`, delivery's transports, tests), pp-ledger (`AmpLedgerServer`,
`AmpLedgerTransport`, `LedgerAmpRuntime`, its public `AmpHost.h`), pp-node (tools, metrics), pp-dude (the call probe),
pp-cpp-core (`NodeMeshServices`). Each moves in its own CR031 step, while still on v7.x.

## The rest of step 3

- **3c, one coded result** (built; additions only — the old forms leave at v8):

  | What | New | Old form |
  |---|---|---|
  | A channel opening | `MeshRuntime::AwaitChannelOpen` (by dial key or link handle): the channel's id, or `ChannelOpenErr` `Refused` / `LinkGone` / `Timeout` (`link/Types.h`) | `WhenChannelOpen` / `WhenChannelOpenIn` (bool) |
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

  What each turned away: `MeshRuntime::BudgetStats()` (`PeerLinkBudgetStats`), any thread; the datagram counts are in
  `DatagramStats()` too. `ValidatePeerLinkConfig` refuses a budget that is on with no window to count in.
- **The thread rule as a type** (later, after v8): the lock-taking calls take a token only the driver thread can mint.
