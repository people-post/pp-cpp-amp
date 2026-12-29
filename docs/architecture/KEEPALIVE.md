# ADP keepalive (NAT / association maintenance)

**Status:** v2 (2026-09-24) — cadence-aware liveness + echo + dead-peer eviction; the let-go window (v9.20)

## Purpose

UDP associations behind NAT lose router mappings after idle periods (cellular CGNAT can be 20–30 s, home routers 30–120 s). Links that must survive idle (relay reservations, standby paths, warm chat peers) keep a **keepalive cadence**; everything else is **cold** and is evicted quickly when silent.

## Liveness window

Each `adp::Connection` judges liveness against

```
window = max(kAliveTimeoutMs (5 s), 5/2 × max(local cadence, peer cadence))
```

- *local cadence* — the interval we announced in our last scheduled keepalive (0 after `StopKeepalive`);
- *peer cadence* — the interval the peer announced in its last keepalive (0 = none / stopped).

`LooksAlive(now)` = authenticated RX within `window`, or this side let go of its cadence less than the cold window ago
(below, v9.20). The 5/2 factor tolerates ~2 lost keepalives.

v1 used a fixed 5 s window on the receiver whatever the sender's tier, so a warm/hot sender (60 s / 20 s) was evicted by its cold peer after 5 s (dogfood 2026-09-24: relay reservations dropped).

## Wire

| Field | Value |
|-------|-------|
| `PacketType` | `Keepalive` (4) |
| seq | 0 |
| Payload | `u32` BE sender cadence ms (0 = stopped) · `u8` flags |
| Flags | `0x01` echo request |

On receipt: record the peer cadence; if echo is requested, reply at once with a keepalive carrying our own cadence and **no** echo request (no ping-pong loops). The echo gives the sender RX (so silence means a dead peer / path) and refreshes NAT mappings in both directions.

## Link policy

| Tier | API | Cadence (Amp default) | Eviction |
|------|-----|-----------------------|----------|
| Cold | (default) / `ClearWarm` | none | Silent > 5 s (or peer cadence window) |
| Warm | `AmpRuntime::MarkWarm` | `keepalive_warm_interval` (60 s) | Silent > window (dead-peer) |
| Hot | `AmpRuntime::MarkHot` | `keepalive_hot_interval` (20 s) | Silent > window (dead-peer) |

A link keeps the **highest** of three sources (the first two since v3.5.0):

- **The product mark** — `MarkWarm` / `MarkHot` / `ClearWarm`, one slot per link (last write wins).
- **Its open channels** — `ChannelPolicy::keepalive`: while a channel asking for a tier is open (or opening) on the link, at either end that bound it, the link keeps at least that tier; it goes when the channel closes, or when the channel lowers it (`ChannelSession::SetKeepaliveTier`, v9.4: a request held for its answer keeps its link up until answered). A link kept up because of what rides it says so by the channel (a call's paths: a host's call-control policy, on every path of a call), so links shared by several features (chat warms a peer, a call rides the same link) never undo each other: a call ending leaves chat's warm mark, and `ClearWarm` leaves an open channel's tier.

- **The links it carries** — a nested (carrier-backed) link sends no keepalives of its own, so its tier (its mark and
  its channels) goes to the link whose mux carries it, recomputed every sweep (`PeerLink::CarriedKeepaliveTier`). A
  peer reached through a relay that chat warms keeps the relay link warm, a call through it keeps it hot. Before,
  the relay link fell to the cold window as soon as the call's media stopped (or the park on that relay lapsed),
  died 5 s later, and took the carrier with it, so the next call to the same peer started cold.

- **Any** Connected ADP link with a warm/hot tier sends scheduled keepalives — inbound too.
- Warm/hot links are **not** exempt from eviction: with echoes, silence past the window means dead (reason `connection-dead` in `LinkEvent`). A closed Connection is evicted immediately.
- `ClearWarm` — and the last channel asking for a tier closing — sends a stop notice (cadence 0, no echo) so both ends return to the cold window, unless the other source still keeps the link up.
- `PeerLinkManager::Tick` sends due keepalives **before** eviction, so a freshly warmed link announces its cadence before it is judged against the cold window.
- A link **let go** is judged against the cold window from the moment it was let go (v9.20): when this side's cadence
  stops (`StopKeepalive`: `ClearWarm`, or the last channel asking for a tier closing or lowering it), the connection
  keeps the let-go time, and `LooksAlive` holds until the later of its last authenticated RX plus its window and the
  let-go plus the cold window (`Connection::AliveUntilMs`). Letting go never shortens a link's life. Before, the
  window fell back at once and was measured from the last RX: a link quiet under its hold for longer than the cold
  window (a request held for its answer) was evicted at the next sweep, with what it had just sent (the answer, as
  the hold ended) still queued.
  - *What bounds it:* only the first let-go since the last authenticated RX counts. A hold taken and dropped again
    with nothing heard between adds nothing: while held, the hold's own window (from the last RX) applies, and once
    let go again the first let-go's cold window does. So past its last RX a link lives at most the longer of its
    hold's window and the first let-go's delay plus the cold window. A peer that is gone still goes, within one cold
    window of being let go; a new hold's keepalive asks for an echo and starts the unanswered-send window too
    (below).
  - It reaches any holder that sends its last data as it lets go (the answer to a held request, a final message on a
    channel that held its link). Test: `PeerLinkTest.ALinkLetGoAfterAQuietHoldGetsTheColdWindowFromTheLetGo`.
  - A full table's idle picks count from the let-go too: an idle link is one quiet `kMinIdleForEvictionMs` (1 s)
    since the later of its last authenticated RX and the let-go (`Connection::QuietSinceMs`), for both the inbound
    link evicted for a newcomer and the idle yielding link a newcomer takes. So a newcomer in the second after a
    hold ends does not close the link with the answer still queued. *Bound:* the let-go is this side's own act, and
    only the first since the last RX counts, so a link is held from idleness at most 1 s past it; a peer moves the
    start only by sending, as before, and cannot make its link unevictable by never acknowledging. Tests:
    `PeerLinkTest.AnAnswerSentAsTheHoldEndsArrivesWhenANewcomerDialsAFullTable`,
    `YieldingWorkTest.AnInboundAssociationAtAFullTableDoesNotTakeAYieldingLinkJustLetGo`.

Configure cadences via `PeerLinkConfig::keepalive_hot_interval` / `keepalive_warm_interval`; products choose tiers.

### Cadences and NAT timeouts

A warm or hot link stays reachable from outside only if its cadence is shorter than the NAT's UDP timeout: between
two keepalives the mapping must not lapse. Amp's defaults (warm 60 s, hot 20 s) fit home routers (30–120 s); behind a
carrier NAT (20–30 s) a 60 s warm link loses its mapping between keepalives, and its peer cannot reach it until its
next keepalive maps it anew. So a host sets its own cadences below the shortest timeout it expects — e.g. warm 25 s,
hot 10 s. Lab A1 (`tools/lab`) shows both sides: behind a 30 s NAT the 60 s warm link is unreachable between
keepalives, the 25 s one and the hot one are not.

## Network change

A link's liveness window can be long (5/2 × a 20 s hot cadence = 50 s), and a local network change — Wi-Fi ↔ cellular, new address, sleep / wake — can kill every path at once or leave them reachable only from the new address. The product reports it with `AmpRuntime::NotifyNetworkChanged()` (any thread; runs `PeerLinkManager::OnNetworkChanged()` on the IO lane):

- Every Connected ADP link is marked **suspect** and sent a **probe** at once: a keepalive at the link's current cadence (unchanged) with the echo flag. Sent from our new address, it also moves the peer's path to that address (the peer learns paths from fresh authenticated packets).
- An authenticated packet received after the change clears the suspicion. Otherwise the probe is resent every `network_change_grace / 4`, and after `PeerLinkConfig::network_change_grace` (2 s) the link is evicted with reason **`network-changed`** — instead of lingering for its liveness window.
- Dial backoffs are cleared: a peer that failed from the old network may be reachable from the new one.
- Nested (carrier-backed) links are not probed; they live and die with their carrier.

Tests: `PeerLinkTest.NetworkChangeEvictsASilentLinkWithinTheGrace`, `NetworkChangeKeepsALinkThatAnswers`, `NetworkChangeResendsALostProbe`.

## Sending and hearing nothing (v9.6, window v9.7)

A warm or hot link's window is long (5/2 × its cadence: 50 s hot), sized to keep a NAT mapping with few packets. While
a link **sends**, that is too long: a peer that vanished — killed, its network gone without a word — is sent to for
the whole window, and whatever rides the link (a relay's forwarding, a call's media) learns of it last.

So a link that sends data and hears nothing authenticated back for **`unanswered_send_window`** (15 s), whatever its
tier, is probed as below (`VerifyLink`): an echo or any authenticated packet clears it, and silence for
`network_change_grace` (2 s) evicts it with reason **`unresponsive`** — about 17 s after the peer went, not 50. "Heard"
is anything authenticated: an ack, a receiver report (v8.3), data, a keepalive. A peer that only receives and sends no
reports answers the probe, at most one every window. Nothing new on the wire (the probe is the keepalive with the echo
flag); `probe_unanswered_sends` turns it off. Carrier-backed links are judged by their carrier lane, as before.

**Both ends must be as patient.** An end that let a link go discards the other's later sealed packets without a word
(an unknown association gets no reply), so the other learns only from its own window. The window is the same at both
ends by default, and a host that tunes it tunes it for every role alike.

**Why 15 s** (Hongwei, 2026-12-11): v9.6 used the cold window (5 s, so ~7 s in all). A serving node's lab then showed
a device whose own network went for 8 s while sending lose its link and its relay seat — where it had ridden through —
and rejoin once back. 15 s rides through a short outage of the sender's own network (a tunnel, a lift, a slow
Wi-Fi ↔ cellular handover) and still frees a vanished peer three times sooner than the hot window. Shorter frees faster
and turns a longer outage into a redial.

**An idle link's keepalive counts too** (v9.9): it asks for an echo, so it is a send that expects an answer. An idle
warm or hot link whose peer let it go — the peer's own unanswered sends evicted it, or it vanished — learns within the
window and the grace after its next keepalive, not its liveness window (150 s warm). The lab found the case (A1): a
warm device behind a carrier's NAT, unmapped between its 60 s keepalives, whose peer gave up on it while it could not
be reached; the device stayed half-linked for its whole window. A live peer's echo answers every keepalive.

"Heard since" counts authenticated packets (`Connection::AuthRxCount`), not milliseconds: an echo in the same
millisecond as the mark (a LAN round trip, or a test's jumping clock) clears it too.

Tests: `PeerLinkTest.AHotLinkWhoseSendsGoUnansweredIsEvictedAfterTheWindowAndTheGrace`,
`ALinkThatSendsToALivePeerThatOnlyReceivesIsKept`, `AShortOutageWhileSendingIsRiddenThrough`,
`TheUnansweredSendWindowIsTunable`, `UnansweredSendsAreNotProbedWhenTurnedOff` (FAULT_CASES N17);
`AnIdleLinkWhoseKeepalivesGoUnansweredIsEvictedAsUnresponsive`, `AnIdleLinkToALivePeerIsKept` (N18).

## Verifying one link

A product that is about to rely on one link — a relay it will bridge through, a seed it parks on —
can ask `PeerLinkManager::VerifyLink(peer, heard_within, done)` instead of trusting a link that
may have been silent for most of its liveness window. Heard from within `heard_within`: `done(true)`
at once. Otherwise the link is probed exactly as after a network change; an authenticated packet
answers `done(true)`, silence for `network_change_grace` evicts it with reason **`unresponsive`**
and answers `done(false)` (as does any other drop meanwhile, or no Connected link to begin with).
Carrier-backed links answer `true` — their carrier lane judges them.

Tests: `PeerLinkTest.VerifyLinkEvictsASilentLinkAndSaysSo`, `VerifyLinkKeepsALinkThatAnswers`.

## Integration

Drive via an `AmpDriver` (or `AmpRuntime::Drive()` by hand); an idle driver wakes for the next keepalive or window end, which the walk reports (`PeerLinkManager::SweepDueMs`, STACK.md § When to drive). Tests: `AdpConnTest.KeepaliveAnnouncesCadenceAndEchoes`, `AmpIntegrationTest.HotDialerKeepsColdInboundAlive`, `AmpIntegrationTest.HotLinkEvictedWhenPeerGoesSilent`.
