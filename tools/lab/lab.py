#!/usr/bin/env python3
"""Amp's lab (tools/lab/README.md): what Amp does on real sockets, routers and time, which its in-memory tests cannot
show. Runs inside the lab's privileged container (run.sh) on netlab's shapes; exits non-zero when a scenario fails."""

import subprocess
import sys
import time

from labnode import LabNode
from netlab import PORT, run


class AmpNode(LabNode):
    """pp-amp-lab-node's commands (AmpLabNode.cpp)."""

    def register(self, peer, multiaddr):
        return self.command("register", 10, cmd="register", key=peer.peer_id, multiaddr=multiaddr)

    def dial(self, peer, timeout_ms=15000):
        return self.command("dial", timeout_ms / 1000 + 5, cmd="dial", key=peer.peer_id, timeout_ms=timeout_ms)

    def echo(self, peer, count=20, timeout_ms=10000, size=0):
        return self.command(
            "echo", 2 * timeout_ms / 1000 + 5, cmd="echo", key=peer.peer_id, count=count, bytes=size,
            timeout_ms=timeout_ms
        )

    def mark(self, peer, tier):
        return self.command("mark", 10, cmd="mark", key=peer.peer_id, tier=tier)

    def prime(self, ip, port, ttl):
        return self.command("prime", 10, cmd="prime", ip=ip, port=port, ttl=ttl)

    def check_socket(self):
        return self.command("check_socket", 15, cmd="check_socket")

    def snapshot(self):
        return self.command("snapshot", 10, cmd="snapshot")


def mapped(entries, src, dst, dport):
    """A conntrack entry for a flow from `src` to `dst`:`dport` (its original direction)."""
    return any(f"src={src} dst={dst} " in e and f"dport={dport} " in e.split("src=")[1] for e in entries)


def primers(s):
    """A3 — a NAT primer opens this side's NAT and dies before the peer's: a at 10.1.0.2 behind ra (11.0.1.2), b's NAT
    rb (11.0.2.2) four hops away. TTL 1 dies at our own NAT (nothing mapped); TTL 2 and 3 map our NAT and never reach
    rb; a TTL of 8 (the control) does reach rb, so the check can tell."""
    n = s.net
    n.routed_internet()
    n.bridge("lana")
    n.bridge("lanb")
    n.router("ra", "edgea", "11.0.1.2/24", "lana", "10.1.0.1/24", "cone", wan_gateway="11.0.1.1")
    n.router("rb", "edgeb", "11.0.2.2/24", "lanb", "10.2.0.1/24", "cone", wan_gateway="11.0.2.1")
    n.host("a", "lana", "10.1.0.2/24", "10.1.0.1")
    a = s.node("a", "a")
    # A target port per TTL, so each primer's flow is its own conntrack entry.
    for ttl, port in ((1, 4101), (2, 4102), (3, 4103), (8, 4108)):
        s.expect(f"prime ttl {ttl}", a.prime("11.0.2.2", port, ttl).get("ok"), "")
    ra, rb = n.conntrack("ra"), n.conntrack("rb")
    s.expect("ttl 1 dies at our own NAT", not mapped(ra, "10.1.0.2", "11.0.2.2", 4101), ra)
    for ttl, port in ((2, 4102), (3, 4103)):
        s.expect(f"ttl {ttl} maps our NAT", mapped(ra, "10.1.0.2", "11.0.2.2", port), ra)
        s.expect(f"ttl {ttl} never reaches the peer's NAT", not mapped(rb, "11.0.1.2", "11.0.2.2", port), rb)
    s.expect("the control (ttl 8) reaches the peer's NAT", mapped(rb, "11.0.1.2", "11.0.2.2", 4108), rb)


def socket_check(s):
    """A5 — a socket that receives nothing is found dead and reopened; once traffic flows again it answers, and the
    link carries data again."""
    n = s.net
    n.bridge("lan")
    n.host("a", "lan", "10.9.0.2/24")
    n.host("b", "lan", "10.9.0.3/24")
    a = s.node("a", "a")
    b = s.node("b", "b")
    a.register(b, s.addr(b, "10.9.0.3"))
    s.expect("dial", a.dial(b).get("ok"), "")
    s.expect("echo before", a.echo(b, 10).get("received") == 10, "")
    healthy = a.check_socket()
    s.expect("a healthy socket answers the first probe", healthy.get("was_alive") and not healthy.get("reopened"),
             healthy)
    # Nothing reaches a's socket now, its own probe included (the input hook sees loopback too).
    block = "table inet lab {\n  chain in {\n    type filter hook input priority 0;\n    udp dport 4001 drop\n  }\n}\n"
    subprocess.run(["ip", "netns", "exec", "a", "nft", "-f", "-"], input=block, text=True, check=True)
    dead = a.check_socket()
    s.expect("a deaf socket is found dead and reopened",
             not dead.get("was_alive") and dead.get("reopened") and not dead.get("alive"), dead)
    subprocess.run(["ip", "netns", "exec", "a", "nft", "delete", "table", "inet", "lab"], check=True)
    healed = a.check_socket()
    s.expect("once traffic flows it answers", healed.get("was_alive"), healed)
    echoed = a.echo(b, 10)
    s.expect("the link carries data again", echoed.get("received") == 10, echoed)


def path_mtu(s):
    """A6 — a link crosses a path of IPv6's smallest MTU (1280) whole, where the path drops what is too large without a
    word: a router between a and b whose next hop takes 1280 B and that sends no "fragmentation needed". Amp's
    datagrams are at most 1232 B (1260 B with IPv4's and UDP's headers), so the handshake, small frames and frames of
    many fragments all cross, both ways. The control: the same shape at 1240 B loses Amp's largest packets, so the
    check can tell."""
    n = s.net
    for side in ("pa", "pb", "pc", "pd"):
        n.bridge(side)
    # r: 1280 towards b; r2: the control, 1240 towards d. Neither says when a packet is too large.
    n.core("r", [("pa", "10.6.1.1/24"), ("pb", "10.6.2.1/24")], [])
    n.core("r2", [("pc", "10.7.1.1/24"), ("pd", "10.7.2.1/24")], [])
    for router, mtu in (("r", 1280), ("r2", 1240)):
        n.mtu(router, "c1", mtu)
        n.black_hole_pmtu(router)
    n.host("a", "pa", "10.6.1.2/24", "10.6.1.1")
    n.host("b", "pb", "10.6.2.2/24", "10.6.2.1")
    n.host("c", "pc", "10.7.1.2/24", "10.7.1.1")
    n.host("d", "pd", "10.7.2.2/24", "10.7.2.1")
    for ns, ifname in (("b", "eth0"), ("d", "eth0")):  # the far host's own link is as narrow as its router's
        n.mtu(ns, ifname, 1280 if ns == "b" else 1240)
    a, b, c, d = (s.node(name, name) for name in ("a", "b", "c", "d"))

    a.register(b, s.addr(b, "10.6.2.2"))
    s.expect("dial across 1280", a.dial(b).get("ok"), "")
    small = a.echo(b, 20)
    s.expect("small frames cross", small.get("received") == 20, small)
    large = a.echo(b, 20, timeout_ms=15000, size=60000)
    s.expect("60 KB frames cross (as fragments)", large.get("received") == 20, large)
    back = b.echo(a, 20, timeout_ms=15000, size=60000)
    s.expect("and back the other way", back.get("received") == 20, back)

    c.register(d, s.addr(d, "10.7.2.2"))
    dialed = c.dial(d, timeout_ms=8000)
    control = dialed.get("ok") and c.echo(d, 5, timeout_ms=5000, size=60000).get("received") == 5
    s.expect("the control: a 1240 B path loses Amp's largest packets", not control, dialed)


def mapped_port(entries, src, dst, dport):
    """The port a NAT gave a flow from `src` to `dst`:`dport` (its reply direction's dport), or None."""
    for e in entries:
        if f"src={src} dst={dst} " in e and f"dport={dport} " in e.split("src=")[1]:
            reply = e.split("src=")[2]
            return int(reply.split("dport=")[1].split()[0])
    return None


def rebinding(s):
    """A2 — a NAT rebinds a live session: mid-link, the NAT in front of a forgets its mappings and maps anew on another
    port (a NAT that restarted, a carrier moving flows), so b sees a at another address without a word. The link
    survives: a's next packets reach b from the new address, b answers there, and b reaches a from then on. a2, a hot
    link behind the same NAT that sends nothing but its keepalives, moves the same way: after its next keepalive b
    reaches it at its new address."""
    n = s.net
    n.bridge("inet")
    n.bridge("lan")
    n.router("ra", "inet", "11.0.0.2/24", "lan", "10.2.0.1/24", "cone")
    n.host("b", "inet", "11.0.0.3/24")
    ips = {"a": "10.2.0.2", "a2": "10.2.0.3"}
    for name, ip in ips.items():
        n.host(name, "lan", f"{ip}/24", "10.2.0.1")
    b = s.node("b", "b")
    a, a2 = (s.node(name, name) for name in ips)
    for node in (a, a2):
        node.register(b, s.addr(b, "11.0.0.3"))
        s.expect(f"{node.name}: dial", node.dial(b).get("ok"), "")
    s.expect("a2: mark hot", a2.mark(b, "hot").get("ok"), "")
    marked = time.monotonic()
    before = b.echo(a, 5, timeout_ms=5000)
    s.expect("b reaches a before", before.get("received") == 5, before)
    entries = n.conntrack("ra")
    s.results["before: a's mapped port"] = mapped_port(entries, ips["a"], "11.0.0.3", PORT)

    n.rebind("ra")
    moved = a.echo(b, 5, timeout_ms=5000)
    s.expect("after rebinding: a's frames reach b, and b's answers reach a", moved.get("received") == 5, moved)
    entries = n.conntrack("ra")
    port = mapped_port(entries, ips["a"], "11.0.0.3", PORT)
    s.expect("a is mapped on another port (the rebinding took)", port is not None and 40000 <= port <= 40999, entries)
    s.expect("a2 is not mapped until it sends (the control)",
             mapped_port(entries, ips["a2"], "11.0.0.3", PORT) is None, entries)
    back = b.echo(a, 5, timeout_ms=5000)
    s.expect("b reaches a at its new address", back.get("received") == 5, back)

    # a2 sends nothing until its next hot keepalive (20 s after its mark), which moves its path too.
    time.sleep(max(0.0, marked + 24 - time.monotonic()))
    entries = n.conntrack("ra")
    port = mapped_port(entries, ips["a2"], "11.0.0.3", PORT)
    s.expect("a2: its keepalive mapped it on another port", port is not None and 40000 <= port <= 40999, entries)
    hot = b.echo(a2, 5, timeout_ms=5000)
    s.expect("a2: b reaches it at its new address", hot.get("received") == 5, hot)


def rtt_loss(s):
    """A4 — a long, lossy path: a router between a and b that holds each packet 100 ms and drops 5 % of them, each way
    (200 ms RTT). The handshake still completes, and a reliable channel delivers everything — small frames, and 60 KB
    frames of 50 fragments each, both ways — in bounded time. Recorded, not checked: the same at 15 % loss (c, d),
    and how long each transfer took."""
    n = s.net
    for side in ("pa", "pb", "pc", "pd"):
        n.bridge(side)
    n.core("r", [("pa", "10.4.1.1/24"), ("pb", "10.4.2.1/24")], [])
    n.core("r2", [("pc", "10.5.1.1/24"), ("pd", "10.5.2.1/24")], [])
    for router, loss in (("r", 5), ("r2", 15)):
        for ifname in ("c0", "c1"):  # each way: what leaves towards a, and what leaves towards b
            n.netem(router, ifname, f"delay 100ms loss {loss}%")
    n.host("a", "pa", "10.4.1.2/24", "10.4.1.1")
    n.host("b", "pb", "10.4.2.2/24", "10.4.2.1")
    n.host("c", "pc", "10.5.1.2/24", "10.5.1.1")
    n.host("d", "pd", "10.5.2.2/24", "10.5.2.1")
    a, b, c, d = (s.node(name, name) for name in ("a", "b", "c", "d"))

    def timed(call):
        started = time.monotonic()
        answer = call()
        answer["seconds"] = round(time.monotonic() - started, 1)
        return answer

    a.register(b, s.addr(b, "10.4.2.2"))
    dialed = timed(lambda: a.dial(b, timeout_ms=15000))
    s.expect("dial across 200 ms RTT and 5 % loss", dialed.get("ok"), dialed)
    small = timed(lambda: a.echo(b, 20, timeout_ms=20000))
    s.expect("small frames all arrive", small.get("received") == 20, small)
    large = timed(lambda: a.echo(b, 20, timeout_ms=60000, size=60000))
    s.expect("60 KB frames all arrive (as fragments)", large.get("received") == 20, large)
    back = timed(lambda: b.echo(a, 20, timeout_ms=60000, size=60000))
    s.expect("and back the other way", back.get("received") == 20, back)

    c.register(d, s.addr(d, "10.5.2.2"))
    harsh = timed(lambda: c.dial(d, timeout_ms=15000))
    s.results["15 %: dial"] = harsh
    if harsh.get("ok"):
        s.results["15 %: 60 KB frames"] = timed(lambda: c.echo(d, 20, timeout_ms=60000, size=60000))


def ipv6(s):
    """A7 — IPv6. a and b, each on its own network and both dual-stack (bound to [::]), linked over IPv6 across a router
    whose next hop towards b takes IPv6's smallest MTU (1280) and that says nothing when a packet is too large (no
    "packet too big"). Amp's largest datagram is 1232 B, 1280 B with IPv6's and UDP's headers: the handshake, small
    frames and 60 KB frames cross, both ways (the control: a 1281 B ping is lost on that hop, a 1280 B one crosses). The
    same sockets speak IPv4 too: c, IPv4 only, reaches b at its IPv4 address, and a reaches c at its."""
    n = s.net
    n.bridge("pa")
    n.bridge("pb")
    n.core("r", [("pa", "10.9.1.1/24"), ("pb", "10.9.2.1/24")], [])
    n.address("r", "c0", "fd00:9:1::1/64")
    n.address("r", "c1", "fd00:9:2::1/64")
    n.mtu("r", "c1", 1280)
    n.black_hole_pmtu("r")
    n.host("a", "pa", "10.9.1.2/24", "10.9.1.1")
    n.host("b", "pb", "10.9.2.2/24", "10.9.2.1")
    n.host("c", "pa", "10.9.1.3/24", "10.9.1.1")
    n.mtu("b", "eth0", 1280)
    for ns, ip, via in (("a", "fd00:9:1::2/64", "fd00:9:1::1"), ("b", "fd00:9:2::2/64", "fd00:9:2::1")):
        n.address(ns, "eth0", ip)
        n.gateway(ns, via)
    s.expect("the control: a 1280 B packet crosses the hop", n.ping("a", "fd00:9:2::2", 1280), "")
    s.expect("and a 1281 B one is lost without a word", not n.ping("a", "fd00:9:2::2", 1281), "")
    a = s.node("a", "a", "--ipv6")
    b = s.node("b", "b", "--ipv6")
    c = s.node("c", "c")

    a.register(b, s.addr(b, "fd00:9:2::2"))
    s.expect("dial over IPv6", a.dial(b).get("ok"), "")
    small = a.echo(b, 20)
    s.expect("small frames cross", small.get("received") == 20, small)
    large = a.echo(b, 20, timeout_ms=15000, size=60000)
    s.expect("60 KB frames cross a 1280 hop (as fragments)", large.get("received") == 20, large)
    back = b.echo(a, 20, timeout_ms=15000, size=60000)
    s.expect("and back the other way", back.get("received") == 20, back)

    c.register(b, s.addr(b, "10.9.2.2"))
    s.expect("c (IPv4 only) dials b's IPv4 address: a dual-stack socket answers", c.dial(b).get("ok"), "")
    v4 = c.echo(b, 5, timeout_ms=5000)
    s.expect("and carries its frames", v4.get("received") == 5, v4)
    a.register(c, s.addr(c, "10.9.1.3"))
    s.expect("a dials c's IPv4 address from its dual-stack socket", a.dial(c).get("ok"), "")
    out = a.echo(c, 5, timeout_ms=5000)
    s.expect("and carries its frames too", out.get("received") == 5, out)


def nat_timeout(s):
    """A1 — a NAT that forgets an idle UDP mapping after 30 s (a carrier's), against Amp's keepalive tiers. Behind it,
    each linked to b outside: a1 hot (a keepalive every 20 s), a2 and a3 warm (every 60 s). Between two keepalives the
    hot link keeps its mapping and b reaches a1. A warm link's mapping is gone 30 s after its last packet; its next
    keepalive maps it anew (on another port: the NAT gives the old one to no one twice) and tells b where it is now,
    so b reaches a2 again. a3 is a warm link b sends to while it is unmapped: what b sees is recorded, not checked (its
    sends go unanswered, and it lets the link go); a3's next keepalive then goes unanswered, and a3 lets it go too. a4
    is warm at 25 s, a cadence a host sets for such networks (KEEPALIVE.md § Cadences and NAT timeouts): like the hot
    link, it keeps its mapping and b reaches it between keepalives."""
    n = s.net
    n.bridge("inet")
    n.bridge("lan")
    n.router("ra", "inet", "11.0.0.2/24", "lan", "10.1.0.1/24", "cone")
    n.udp_timeout("ra", 30)
    n.host("b", "inet", "11.0.0.3/24")
    tiers = {"a1": "hot", "a2": "warm", "a3": "warm", "a4": "warm"}
    ips = {"a1": "10.1.0.2", "a2": "10.1.0.3", "a3": "10.1.0.4", "a4": "10.1.0.5"}
    args = {"a4": ["--warm-ms", "25000"]}
    for name, ip in ips.items():
        n.host(name, "lan", f"{ip}/24", "10.1.0.1")
    b = s.node("b", "b")
    nodes = {name: s.node(name, name, *args.get(name, [])) for name in ips}
    for name, a in nodes.items():
        a.register(b, s.addr(b, "11.0.0.3"))
        s.expect(f"{name}: dial", a.dial(b).get("ok"), "")
        s.expect(f"{name}: mark {tiers[name]}", a.mark(b, tiers[name]).get("ok"), "")
    marked = time.monotonic()

    def at(seconds):
        time.sleep(max(0.0, marked + seconds - time.monotonic()))

    # 42 s: past the NAT's 30 s since a warm link's last packet (its mark's keepalive), before its next (60 s).
    at(42)
    entries = n.conntrack("ra")
    s.expect("a1 (hot): its mapping is kept", mapped(entries, ips["a1"], "11.0.0.3", PORT), entries)
    hot = b.echo(nodes["a1"], 5, timeout_ms=5000)
    s.expect("a1 (hot): b reaches it between keepalives", hot.get("received") == 5, hot)
    s.expect("a4 (warm, 25 s): its mapping is kept", mapped(entries, ips["a4"], "11.0.0.3", PORT), entries)
    short = b.echo(nodes["a4"], 5, timeout_ms=5000)
    s.expect("a4 (warm, 25 s): b reaches it between keepalives", short.get("received") == 5, short)
    s.expect("a2 (warm): its mapping is gone (the NAT's timeout is in effect)",
             not mapped(entries, ips["a2"], "11.0.0.3", PORT), entries)
    s.results["a3 (warm): b sends to it unmapped"] = b.echo(nodes["a3"], 5, timeout_ms=5000)
    # 70 s: a warm link's next keepalive (60 s) mapped it again, and told b where it is now.
    at(70)
    entries = n.conntrack("ra")
    s.expect("a2 (warm): its next keepalive maps it again", mapped(entries, ips["a2"], "11.0.0.3", PORT), entries)
    again = b.echo(nodes["a2"], 5, timeout_ms=5000)
    s.expect("a2 (warm): b reaches it again", again.get("received") == 5, again)
    s.results["a3 (warm): b after its next keepalive"] = b.echo(nodes["a3"], 5, timeout_ms=5000)
    # b let a3's link go (its sends went unanswered), so a3's next keepalive (60 s) goes unanswered too: a3 learns so
    # within the unanswered-send window and grace (15 s + 2 s) and lets it go, not half-open for its window (150 s).
    at(82)
    snap = nodes["a3"].snapshot()
    s.expect("a3 (warm): learns b let the link go", snap.get("links") == 0, snap)


SCENARIOS = {
    "A1": nat_timeout,
    "A2": rebinding,
    "A3": primers,
    "A4": rtt_loss,
    "A5": socket_check,
    "A6": path_mtu,
    "A7": ipv6,
}

if __name__ == "__main__":
    sys.exit(run(SCENARIOS, AmpNode))
