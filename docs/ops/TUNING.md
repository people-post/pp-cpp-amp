# TUNING

Transport policy a deployment may tune, set on `PeerLinkConfig` (passed to
`AmpStack::Create`). Defaults are today's constants, so an untouched config behaves
exactly as before — but the budgets, on by default since v8 (below). The surface is kept small on
purpose: every knob is a support cost. Values not listed here are fixed.

## Tunables

`PeerLinkConfig::adp` (`adp::AdpTuning`, applied to every link's ADP connection,
dialed or accepted):

| Field | Default | Meaning |
|-------|---------|---------|
| `reliable_window` | 128 | Unacked Reliable packets in flight per connection, at most: a congestion limit under it starts at 32 and follows loss (v9.10) |
| `replay_window` | 128 | Reliable replay window (must cover the send window) |
| `rtx_interval_ms` | 50 | Retransmit interval until a round trip is measured, then the floor of the adaptive one (below) |
| `max_rtx` | 20 | Retransmits before a packet is given up |
| `skew_ms` | 60 000 | Accepted clock difference on packet timestamps |
| `alive_timeout_ms` | 5 000 | A cold link (no keepalive cadence) silent this long is dead |

An authenticated connection resends a Reliable packet after its own round trip (RFC 6298:
SRTT + 4 × RTTVAR, `kRtoGranularityMs` at least), never sooner than `rtx_interval_ms`, and each
resend of the same packet waits twice as long as the one before, up to `kMaxRtoMs` (2 s).
`ConnectionStats` carries `srtt_ms` and `rttvar_ms`. A fixed 50 ms on a 200 ms phone path resent
every packet about four times; the copies filled the uplink and real traffic stopped getting
through (an app lab: a group call on the road).

A new packet starts from the most any resend has backed off since the last clean round trip (RFC
6298 §5.7), and a packet acked without a resend clears it. Before that, each new packet started
from `rtx_interval_ms` again: on a path slower than 50 ms every packet was resent before its ack,
so Karn's rule never took a sample, the link never learned its round trip and resent everything
(`link_rtt_ms=-1`, `link_resend_pct=100` on a US ↔ China relayed call).

`PeerLinkConfig::mux` (`MuxTuning`, applied to every link's channel mux):

| Field | Default | Meaning |
|-------|---------|---------|
| `max_concurrent_channels` | 256 | Open channels per link; further OPENs are refused |
| `max_queued_bytes` | 32 MiB | Reliable bytes waiting for window space; sends beyond fail |
| `frag_assembly_timeout_ms` | 30 000 | A fragmented message not completed in time is dropped (Reliable channels; a lossy — BestEffort — channel drops its own after `kLossyFragAssemblyTimeoutMs`, 1 s, and drops the oldest incomplete one past the 64-partial cap instead of failing the channel) |

### Budgets (`PeerLinkConfig::budgets`)

`PeerLinkBudgets`: what a stranger or a peer may make this node do ([HOST_API](../HOST_API.md) 3d). **On by default since
v8**, at a desktop's preset (the defaults below); a host overrides them by its role (a phone, a serving node). 0 turns a limit off; `PeerLinkBudgets::Off()` turns them all off (v7.x's default). The layers' own
`PreSessionBudget` and `OpenBudget` are off when made bare: these are what a node gets.

| Field | Default | Meaning |
|-------|---------|---------|
| `pre_session.per_source` | 64 | Datagrams naming no association one source may send per window (each may start one). A source is an IPv4 address or an IPv6 /64; ports do not count. Past it they are dropped before the HMAC and the handshake (A-ADV-01) |
| `pre_session.max_sources` | 4 096 | Sources counted in one window; a further source waits for the next window (the count cannot grow without bound) |
| `pre_session.window_ms` | 1 000 | The window `per_source` counts in |
| `pre_session.per_association` | 256 | Plain datagrams one association takes before it has keys; the rest are dropped unread. An honest handshake's need grows with the RTT: the link seals only once the whole handshake is done, and its chunks are resent and acked plain until then. Measured (a host's park tests): 64 is enough at 100 ms RTT, not at 200; 96 at 1.5 s; 128 at 2 s; 256 leaves room |
| `opens.per_window` | 64 | Channel opens a peer may send per window; past it each is refused as "too many channels" (A-ADV-05) |
| `opens.window_ms` | 1 000 | The window `opens.per_window` counts in |
| `min_rekey_interval` | 10 s | A peer's rekey request sooner than this since the last rekey waits until then; with it on, a rekey ack nobody asked for is ignored (A-ADV-07) |

The existing `PeerLinkConfig` fields (dial timeouts, keepalive intervals, link
caps, `network_change_grace`) are tunable as before. `probe_unanswered_sends` (on, v9.6) probes a link whose sends go
unanswered for `unanswered_send_window` (15 s, v9.7), whatever its keepalive tier; tune it alike at both ends
(docs/architecture/KEEPALIVE.md § Sending and hearing nothing).
Links behave like TCP connections:

| Field | Default | Meaning |
|-------|---------|---------|
| `max_links` | 48 | Links held at once (TCP: connections). Full: the longest-idle inbound link is closed to make room (connected, not warm, no channel open but the capability channel, nothing received for 1 s; its peer is told); failing that, the newcomer is refused at once — a `Close` its dialer takes as a refusal, like a reset |
| `max_pending_inbound` | 16 | Inbound handshakes in progress (TCP: the listen backlog). Full: the hello is dropped silently; the dialer resends it |
| `dial_failure_backoff_initial`, `dial_failure_backoff` | 1 s, 30 s | A key's failed dial backs off from the first, doubling with each failure in a row up to the second, ±20 % jitter; a success or a fresh address starts it over |

A dialer resends its handshake before it authenticates up to 6 times, the interval doubling from
`rtx_interval_ms` (50 ms … 3.2 s, ~6.3 s in all, like SYN retries), and takes the peer's
pre-authentication `Close` as a refusal. An accepted association still caps its pre-auth resends at
two and ignores a pre-auth `Close` (reflection, forgery): only the dialer, which chose its peer, trusts
it — and only someone who sees the association id on the path could forge it.

**Socket buffers** (`UdpSocketOptions`, passed to `OsUdpDatagramIo::Bind`; 0 = the OS default).
A node's one UDP socket carries every peer: when its receive buffer overflows, the kernel drops
datagrams of all peers alike — handshakes, keepalives, other peers' requests — which a few peers
sending large messages at once can cause (a load test: over a million datagrams
dropped in 8 s on Linux's default 208 KiB). A product sizing its socket asks for more; Linux grants
at most `net.core.rmem_max` / `wmem_max` unless the process may force it (CAP_NET_ADMIN), so hosts
raise those (`sysctl -w net.core.rmem_max=16777216 net.core.wmem_max=16777216`). A container
cannot: those sysctls exist only in the host's network namespace. There, give the binary
`CAP_NET_ADMIN` as permitted only (`setcap cap_net_admin+p`, and the container the capability,
e.g. compose `cap_add: [NET_ADMIN]`): `Bind` makes it effective for the buffer call alone and puts
the effective set back. (`+ep` keeps it effective throughout, and the binary will not start where
the capability is not granted.) Not with rootless containers, nor under `no-new-privileges`. `Stats()` reports
what was granted and, on Linux, the kernel's count of datagrams dropped for want of buffer
(`SO_RXQ_OVFL`; it rides on each received datagram, so it moves as datagrams arrive).

`uplink_bytes_per_s` (default 0: no limit) is the device's uplink, shared by every link
([traffic-classes](https://github.com/people-post/pp-specs/tree/main/programs/traffic-classes) phase 2; `AmpRuntime::SetUplinkRate` changes it while running). Past it frames wait in
their link's queue — best-effort ones too — and go as it refills, the most urgent across links first (tier, then due
time); a best-effort frame past its class's deadline is dropped there, never sent late. The bucket holds a tenth of a
second's worth (at least two full packets). The paths' congestion controllers lower it while they see congestion
(`congestion_control`, default on: HOST_API § Congestion control); `uplink_bytes_per_s` stays the ceiling.

`forwarded_share` (default 1: no bound) is the share of the uplink's rate what this side relays for others may take
while the uplink is limited (HOST_API § Forwarded traffic); its own traffic of a tier goes first.

`host_resolution_ttl` (default 60 s) is how long a hostname multiaddr's resolved
address is reused before the name is looked up again (a failed dial drops it at
once).

## Rules (`ValidatePeerLinkConfig`)

`AmpStack::Create` refuses a config that breaks these; a host may call the
validator first to say why.

- `replay_window >= reliable_window` — otherwise a packet the peer may have in
  flight is "too far" after a loss and delivery stalls (fixed in v2.13.2).
- `reliable_window`, `rtx_interval_ms`, `max_rtx`, `skew_ms`,
  `max_concurrent_channels` > 0.
- `alive_timeout_ms >= 2 × rtx_interval_ms` — a live link survives a couple of
  retransmit rounds of silence.
- `frag_assembly_timeout_ms >= rtx_interval_ms × max_rtx` — a fragment may need
  the whole retransmit budget.
- `max_queued_bytes` holds at least one control message (64 KiB).
- A budget that is on counts in a window: `pre_session.window_ms` and `pre_session.max_sources` > 0 when
  `per_source` is set, `opens.window_ms` > 0 when `opens.per_window` is; `min_rekey_interval` >= 0.

## Between peers

Tunables are local; peers need not match. A peer sending a larger window than
our replay window costs resends, not a stall (since v2.13.2 a packet we cannot
keep is not ACKed). Keep `skew_ms` and `alive_timeout_ms` comparable across a
deployment, or one side may judge the other dead or out of time first.

## Not tunable

Wire-format facts peers must agree on: key / tag / MAC sizes, the nonce layout, ADP
headers, `kMaxDatagramBytes` (and the payloads and frame budgets it leaves), `kMshVersion`. Per-class message caps
(`AmpChannelLimits`) are part of each channel policy, not deployment tuning;
so is `ChannelPolicy::read_timeout` (enforced since v2.15.0: a channel with
nothing inbound for that long is reset), which each protocol sets for its own
request/response timing.
