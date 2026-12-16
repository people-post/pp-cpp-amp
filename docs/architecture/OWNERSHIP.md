# Amp ownership boundary

**Role:** Amp is the shared **transport stack** (L1 ADP, L2 MSH, L3 channel mux, link).  
It is the one transport the apps and nodes above it share. It is **not** a shared application or sync library.

## Owns (stay here)

| Concern | Notes |
|---------|--------|
| Association, session crypto, rekey | L1–L2 |
| Channel OPEN / CLOSE, `protocol_id`, QoS classes | L3 |
| FRAG + reassembly, reliable send queue (waits for window credits) | Large Reliable messages |
| Neutral policy factories | `ControlJsonChannelPolicy`, `CapabilityChannelPolicy`, `MakeBulkChannelPolicy` / `BulkChannelPolicy`, `CallMediaChannelPolicy`, `CircuitCarrierChannelPolicy` |
| Amp-owned plumbing ids | `/pp-amp/capability/1.0.0`, `/pp-amp/circuit-carrier/1.0.0` — see [Protocol ids](#protocol-ids) |
| Link dial / warm / keepalive | `PeerLinkManager`, `AmpStack` |

## Protocol ids

The prefix names the repo that owns the protocol: `/pp-amp/` (link plumbing, here); each layer above takes a prefix of
its own, and `/pp/` is for protocols any PP app speaks (chat, calls, broadcast). No id names an app. Tests use `/test/`
ids.

## Link composition vocabulary

Lower peers must not embed higher concepts:

- **`PeerLink` (lower)** speaks its own language and defines `PeerLinkHostPorts` (clock, derive PeerId, on_established, schedule_drop).
- **`PeerLinkManager` (higher)** installs those ports via `MakeHostPorts()` — no `PeerLink` → `PeerLinkManager` include, no mutual `friend`.
- Index helpers (`SetLinkIdentity`, `RebindDialKey`) are public on `PeerLink` so `LinkTable` needs no friendship.

## Does not own (a host's L4)

| Concern | Home |
|---------|------|
| Chat envelopes, history pull, payment promises | the app's **rpc** |
| Content-addressed blob fetch/push, DEK, CDN ladder | the app's **blob** |
| Piece / bitfield / have-want / multi-peer swarm | the app (future **blob** ops) — not Amp |
| Call-media / media-relay session machines | the app's **realtime** |
| Punch / circuit tunnel product coordinators | a host |
| A ledger's RPC request types, tip/range sync, checkpoints | the ledger |
| Gateway hop policy, what a node advertises | a host / a serving node |

## Anti-duplication rules

1. **Share transport, not protocols** — Every host calls Amp Bulk/FRAG; each keeps its own `protocol_id` and conversation SM.
2. **Prefer thin product glue twice** over a fat Amp L4 service (no Amp “TorrentService” / “LedgerSync”).
3. **Product channel policies** may wrap `MakeBulkChannelPolicy()` (e.g. `read_once`, timeouts). Do not re-copy Bulk class/size defaults in product headers.
4. **An embedded library** (a ledger client in an app) brings its own types and its transport over Amp OPEN — do not reimplement its codecs in Amp or in the app.

## Related

- This repo: [contracts/AMP-CHANNEL.md](../contracts/AMP-CHANNEL.md) (L3)
- Link plane: [ADR_LINK_PLANE.md](ADR_LINK_PLANE.md)
