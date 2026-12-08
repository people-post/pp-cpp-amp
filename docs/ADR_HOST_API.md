# ADR: What Amp provides a host

**Status:** Proposed — design only; this change adds no code  
**Date:** 2026-12-07  
**Builds on:** [ADR_LINK_PLANE](ADR_LINK_PLANE.md) (MeshRuntime is the product entry; no product `PeerLink*`), [STACK § Product entry](STACK.md#product-entry), [OWNERSHIP](OWNERSHIP.md), [STATUS](STATUS.md) (A-ADV-01, A-ADV-05, A-ADV-07)

## Context

A host that embeds Amp needs a private, long-lived conversation with a peer over UDP: start a node, run it, reach a peer, talk on a channel, see who is up, and set a few budgets. The stack underneath (handshake, packet layout, retransmission, replay window, dial book, the object that is one link) is Amp's.

v7.0.0 publishes more than that. `install(DIRECTORY include/)` installs every header under `include/amp/` (52 headers), and each layer target exposes that directory as a PUBLIC include, so a consumer that `add_subdirectory`s the repo can include it too. [ADR_LINK_PLANE](ADR_LINK_PLANE.md) already says product code receives a `LinkHandle`, a snapshot, or a channel callback, and that `MeshRuntime` is the only product entry. The headers do not hold that line:

- `MeshRuntime::Links()` and `AmpStack::Links()` return a mutable `PeerLinkManager`.
- `WithLiveLink` invokes the caller with a live `PeerLink&` while the strand lock is held. The comment says the reference must not escape.
- `FindLink` returns a `PeerLink*`. From it, `Mux()`, `GetSession()` and `ConnectionOrNull()` are raw pointers the owner may null on close.
- `ChannelSession::Mux()` is the same kind of pointer. `ChannelSession::ClosedCallback` and `ChannelMux::TerminalHandler` take `const char*`. The stable reasons are `link-dropped`, `mux-destroyed`, `read-timeout`, `bad-message`, `peer_reset`, and `open rejected: no handler`. A non-default RESET is `peer_reset` plus a suffix, which `PeerResetCode` parses back. `WhenChannelOpen` finishes with `bool`. `EnqueueOutbound` returns `bool`. `BurstDialResult::error` is a `std::string`. Dial and `OpenChannel` already finish with `CodedRoe`. Two identical `CodedFailure` templates (`pp::adp` and `pp::amp`) leave `category` at 0, so a wrapped error's layer is the bracketed text `AppendFrom` adds.
- Which calls take the io lock is written on each method. `PostToIo` never waits. `WithIoLock`, `CancelTimer`, and the snapshot getters do. The probes (`IoLaneMutex::SetLockProbe`, `SetOffLaneReporter`) report a bad lock after it happens. `MeshRuntime.h` also holds the drive loop's queues, so a private-field change rebuilds every embedder.

Current product code uses the escapes. In pp-cpp-mesh, `MeshHost` calls `Links()` for listen addresses, advertised protocols, nested-carrier accept, inbound admission, `CountLinks`, `InboundRefusedByAdmission` and listen-addr disclosure. Several of those methods already exist on `MeshRuntime`; admission, the counts and disclosure do not. `DhtServer` uses `WithLiveLink` to read `RemoteIdentityPublicKey`, then `BindChannelOnLink`. Punch, dial-back, circuit and media relay call `FindLink` and then `Mux()->State` or bind through the mux. pp-dude's live link coordinator includes `PeerLink.h`. Tests use `FindLink` as an oracle.

Two production gaps are already specified and unbuilt ([STATUS](STATUS.md)): drop obvious pre-session garbage before the ML-KEM work, per source address and per association (A-ADV-01, [AMP-SESSION § Rate limiting](contracts/AMP-SESSION.md#rate-limiting-pre-decrypt), "required for production UDP"); cap a peer that opens channels without end (A-ADV-05); cap a peer that asks for rekeys without end (A-ADV-07).

pp-cpp-mesh's `MeshHost` already turns `SetRefuseUnhandledOpens` on. pp-dude already calls `PublishLinkState` and `SetTurnBudget`. A bare `AmpStack::Create` leaves all three off.

## Decision (proposed)

Amp provides a host six things, and nothing else.

1. **A node.** `AmpStack` owns the socket, the identity and the peer table for one local peer. `Start` brings it up. `Stop` drops every link with reason `local-shutdown` and sends each ADP peer a Close, as `STACK` already promises.
2. **One driver.** One thread calls `ClaimDriver` and `Drive`. Any other thread queues with `PostToIo`, `PostDeferred` and `PostAfter`, and those calls do not wait for the turn. `DriveResult::next_due` and `SetWakeHandler` tell the driver when to wake.
3. **A dial.** The host gives an address, including a DNS name. Amp dials, handshakes, and completes with a coded result: backoff, version mismatch, handshake failed, timeout, refused, or up. `BurstDial` is the same contract for a short parallel punch.
4. **A channel.** Open a protocol id with a `ChannelPolicy` (control, bulk, or realtime, via the factories already in `ChannelPolicy.h`). Send a message, receive a message, and be told when the channel ends. Open, send and close each report a code a program can switch on. The strings above stay as the log names of those codes, so a v6 peer's `peer_reset` still reads as the default RESET code.
5. **A snapshot.** From any thread, including a UI thread: who is connected, who dropped, and why. That is `LinkEvent` (its `LinkDropReason` is already an enum) and the published `LinkStateView` / `LinkStatsView`. The host does not walk Amp's tables.
6. **Budgets.** How many peers, how large a message, how fast a stranger may attempt a handshake, how many channels one peer may open, how often it may rekey. They ship on, and a host can raise or disable each one in `PeerLinkConfig`.

`ChannelBridge` stays public. It is the splice a relay uses to forward opaque bytes between two sessions. The circuit coordinator stays in pp-cpp-mesh ([OWNERSHIP](OWNERSHIP.md)).

A caller names a peer and a channel. It does not receive a `PeerLink`, a `PeerLinkManager`, a `ChannelMux`, a session, or a connection.

### What stays inside

The handshake and its messages, packet codecs, the HMAC binder, the replay window, session crypto, `DialBook`, `LinkTable`, `DualDialElector`, `CarrierLane`, `AmpAdpCarrier`, `HostResolver`, `MeshPump`, `PeerLink`, `PeerLinkManager` and `ChannelMux`. `MemoryDatagramIo` and `LossyDatagramIo` stay available to this repo's tests. `VirtualClock` stays, because a test constructs the stack with it; it is not a second product clock.

Internal headers are PRIVATE on the CMake targets (included from `src/`, or from a directory that is not PUBLIC). They are not installed. A downstream `add_subdirectory` then cannot include them through the target. This repo's tests still can.

### Suggested changes

Land them in this order. Steps 1–4 are source-compatible additions. Step 5 is the break, and it is a major version: [ADR_LINK_PLANE](ADR_LINK_PLANE.md) already says a break of the `FindLink` / handler surface bumps the major.

1. **Mark the surface.** On acceptance, this ADR is the supported list. Each public header that is not on it says, in its first comment, that it is internal and will leave the public include at the next major. No behavior change.
2. **Add the return values the escapes exist for.** On `MeshRuntime`, taking the same locks the manager methods take today:
   - `SetInboundAdmission`, `CountLinks`, `InboundRefusedByAdmission`, `SetListenAddrDisclosure` (what `MeshHost` still reaches through `Links()`).
   - `RemoteIdentity(LinkHandle)` → the peer's ML-DSA public key, or empty when the link is gone (what `DhtServer` reads inside `WithLiveLink`).
   - `BindChannel` on a `LinkHandle`, next to the dial-key overload (what `BindChannelOnLink` does).
   - `ChannelState(LinkHandle, channel_id)` (what punch, dial-back and the relay tests read from `Mux()->State`).
   `SetLocalListenMultiaddrs`, `SetAdvertisedProtocols` and `EnableNestedCarrierAccept` are already on `MeshRuntime`. Callers move to them in the same step; Amp does not add a second copy.
3. **One result for open, send and close.** Add it beside the current callbacks, then remove the old forms at step 5:
   - `WhenChannelOpen` completes with the manager's `ChannelRoe` (timeout, no handler, link gone, version mismatch), not `bool`.
   - `EnqueueOutbound` returns closed, too large, or queue full, not `bool`.
   - The closed callback receives an enum plus the RESET code. `peer_reset`, `read-timeout`, `link-dropped`, `mux-destroyed`, `bad-message` and `open rejected: no handler` remain the names `LinkDropReasonName`-style helpers return.
   - `BurstDialResult` carries the same coded failure as a dial.
   - One `CodedFailure`, with a layer category, so a wrapped error does not depend on the bracketed message. `pp::adp::CodedFailure` becomes an alias of it until step 5.
4. **Turn the budgets on.** Build A-ADV-01, A-ADV-05 and A-ADV-07, configured from `PeerLinkConfig`, default on in `AmpStack::Create`. A test that wants today's unlimited behavior sets the field. `AmpStack::Create` also turns on `SetRefuseUnhandledOpens`, calls `PublishLinkState`, and sets a turn budget, matching what `MeshHost` and pp-dude already opt into. A host that binds a channel by id with no protocol handler turns the refuse off. A bare `MeshRuntime`, as the unit tests construct it, keeps today's defaults.
5. **Remove the escapes, and hide the drive loop.** Delete `Links()`, `AmpStack::Links()`, `WithLiveLink`, `FindLink` and `ChannelSession::Mux()` from the public headers. Move the internal headers off the PUBLIC include and out of the install tree. Move `MeshRuntime`'s queues, timer entries and atomics out of the header. This is the major. pp-cpp-mesh and pp-dude update in the same cutover: product code uses the step-2 methods; tests that today assert through `FindLink` assert through snapshots, `ChannelState` and link events.
6. **Make the thread rule a type.** After step 5, the public methods are either wait-free (`PostToIo`, `PostDeferred`, `PostAfter`, `LinkState`, `LinkStats`) or they take the io lock. A later change, still under this decision, gives the lock-taking calls a token that only the driver thread can mint, so a UI thread cannot call them. The probes stay as the backstop for a host callback that takes the lock from inside the lane.

### Callers this moves

| Caller | Today | After step 2, and only that after step 5 |
|--------|-------|------------------------------------------|
| pp-cpp-mesh `MeshHost` | `Links()` for admission, counts, disclosure, listen addresses, protocols, nested-carrier accept | The `MeshRuntime` methods. Listen addresses, protocols and nested-carrier accept need no new method |
| pp-cpp-mesh `DhtServer` | `WithLiveLink` for the identity key, `BindChannelOnLink` | `RemoteIdentity`, `BindChannel(handle, …)` |
| pp-cpp-mesh punch, dial-back, circuit, media relay | `FindLink` then `Mux()->State` or bind on the mux | `ChannelState`, `BindChannel` |
| pp-dude live link coordinator | includes `PeerLink.h` | The same channel and snapshot methods |
| Tests in both repos | `FindLink` as an oracle | Snapshots, `ChannelState`, link events. A test that needs a `PeerLink` lives in this repo |

## Consequences

- Accepting this ADR records it as the next decision id. Until then nothing here is scheduled, and [STATUS](STATUS.md) does not treat it as open work.
- Steps 1–4 ship in v7. The behavior change in step 4 is the `AmpStack::Create` defaults and the new limiters; the release notes name both, and `PeerLinkConfig` can restore the old unlimited, refuse-off behavior.
- Step 5 is a major. No wire change: peers on v7 keep talking to a v8 node. The break is the include list and the removed methods.
- `ChannelSession` stays the L4 pipe, with the lifetime `STACK` already states: close drops the handlers, so a handler may capture the session.

## Alternatives

- **Leave the headers public and treat the comments as the contract.** This is v7. `MeshHost` and the punch path show the comments are not holding: a later edit of `PeerLink` is already an API break.
- **Hide `PeerLink` now and make the callers follow in a later release.** The identity key, channel state and admission have no other getter, so those callers would not build. Step 2 comes first so step 5 is a move, not a gap.
- **A new facade type beside `MeshRuntime`, deprecating `MeshRuntime` itself.** `MeshRuntime` is already the entry [ADR_LINK_PLANE](ADR_LINK_PLANE.md) named. A second type gives hosts two composers, which is the problem `AmpStack::Links()` has today.
