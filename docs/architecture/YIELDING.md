# Yielding work

**Status:** v1 (v9.19.0); v9.21.0: silent addresses given up sooner, a backoff of its own, named in link events

## Purpose

A host does work for itself, and some hosts also do work for others: what a peer asked of it, run with the host's own
dials and links. That work must never cost the host its own. Two caps decide whether a dial starts:
`PeerLinkConfig::max_concurrent_dials` (6) and `max_links` (48). Over either, a dial fails at once
(`TooManyConcurrentDials`, `MaxLinksReached`), and a host's own dial has no way to make room in its table by itself.
Work done for others, dialing as much as the caps allow, would make the host's own dials fail.

So a host marks such work **yielding** (`LinkWork::Yielding`), and Amp gives it way to the host's own.

## Marking work

- `EnsureAssociation(key, LinkWork::Yielding, done)`: a yielding dial, if there is no link to `key`.
- `ChannelPolicy::yielding`: an open with it, to a key with no link, dials as yielding work. An open without it is the
  host's own.
- Everything else is the host's own: `EnsureAssociation(key, done)`, `OpenChannel` without the flag, nested dials the
  host starts, inbound links.

## Dials

A yielding dial starts only with room to spare: while the dials in flight (the host's own and yielding ones together)
are fewer than `max_concurrent_dials` less `kYieldingDialHeadroom` (2), and more than `kYieldingLinkHeadroom` (4) of
the `max_links` slots are free. Otherwise it fails at once, `LinkErr::Yielded`. So with `max_concurrent_dials` of 2 or
less, or `max_links` of 4 or less, no yielding dial ever starts.

The host's own dials are counted apart: `max_concurrent_dials` counts only them, so yielding dials in flight never
keep one of the host's own from starting. The dials in flight together therefore stay under twice the cap less the
headroom (10 at the defaults). The other way to keep the host's dials free, cancelling a yielding dial in flight when
the host's own reaches the cap, was not taken: it ends a handshake from inside the dial path for every dial at the
cap, where counting apart changes nothing in flight.

A yielding dial gives up an address that has not answered at `dial_attempt_timeout` (800 ms), even when it is the
key's last candidate (v9.21). The host's own dial gives a last candidate the whole `dial_timeout` (8 s), and so did a
yielding one before: an address that never answers (a peer gone, a stale record) then held a yielding dial slot, and
the work waiting on it, for 8 s, and work for others meets many such addresses. An address that answers is the peer,
only slow, and keeps `dial_timeout` as the host's own does; a yielding dial the host's own work claims in flight keeps
it too. The cost: yielding work does not reach a peer whose first answer takes longer than 800 ms (several hellos fit in
it, so it takes a slow or busy peer, not one lost packet).

A yielding dial that fails backs off as any dial does (1 s, doubling to 30 s), but in a backoff of its own: only
yielding dials see it. The host's own dial to that key is never refused for it (`DialInBackoff`), so a peer that
answers late, or a target someone else chose, never holds back the host's own reach; a later yielding dial to the key
waits it out, so yielding work does not hammer an address that is gone. The host's own failures hold back both. A
success clears both.

Link events say whose work it was: `LinkEvent::yielding` is set when the link (or, for `DialFailed`, the dial) was
yielding work's. A yielding failure or drop says less about the peer than the host's own does (a short budget, a link
taken for room), so a consumer judging a peer's reachability can leave such events out. A dial the host's own work
claimed in flight is the host's own and says so.

## Links

A link a yielding dial made is a **yielding link** until the host's own work claims it:

- **The host's own claims it for good:** its own open on it (`OpenChannel` without the flag), its own
  `EnsureAssociation` for its key (also joining a yielding dial in flight), or `MarkWarm` / `MarkHot`.
- **A channel the far side opens** does not claim it. While such a channel is open and bound without
  `ChannelPolicy::yielding` (or not bound yet), the link is busy: it holds work that is not yielding. When that channel
  closes, the link is yielding work's again. Answering a peer is not the host choosing to keep a link, and claiming
  for good would let any peer that opens one channel turn a yielding link into the host's.
- A yielding open on any link claims nothing; on a link that is the host's own it stays the host's.

`LinkSnapshotEx::yielding` says whether a link is yielding now.

## A full table

When the table is full, the host's own dial (ADP, or nested as the initiator) takes a slot that only yielding work
holds, in this order:

1. an idle yielding link (no open channel but the capability channel), the one quiet longest;
2. a yielding dial still in flight: its waiters fail `Yielded`, and it arms no backoff;
3. a yielding link whose open channels are all yielding work: they end with it.

The link taken is closed at once (its peer is told `TableFull`), so it holds no slot, and it is dropped with
`LinkDropReason::Yielded` (a dial in flight: `DialAborted`). With none to take, the host's own dial fails
`MaxLinksReached` as before.

An inbound association at a full table is the host's own too: whoever dials in is a peer the host answers. It takes
rule 1 only: an idle yielding link (no open channel but the capability channel), quiet at least
`kMinIdleForEvictionMs` (1 s), as for an idle inbound link: since the later of its last authenticated receive and the
moment this side let it go (v9.20, KEEPALIVE.md). Never a dial in flight, never one with a channel open.
With none, it evicts the inbound link idle longest, or is refused, as before. So a flood of newcomers clears only links
nothing is using, and leftover links from finished yielding work do not push a real peer's idle link out first. A peer
dialing in over a carrier (the far side of a nested association) takes an idle yielding link the same way; with none,
it is refused, as before.

## Counts

`AmpRuntime::CapStats()` (`PeerLinkCapStats`), any thread, since start:

| Count | What |
|-------|------|
| `dials_refused_at_cap` | the host's own dials refused at `max_concurrent_dials` |
| `dials_refused_table_full` | the host's own dials refused at a full table with no yielding link to take |
| `inbound_refused_table_full` | inbound hellos refused at a full table (a dialer that resent counts again) |
| `yielding_dials_refused` | yielding dials refused for want of headroom |
| `yielding_links_taken` | yielding links and yielding dials in flight taken at a full table: by the host's own dials, or (idle links only) by peers dialing in |
