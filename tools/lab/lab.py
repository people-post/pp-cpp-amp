#!/usr/bin/env python3
"""Amp's lab (tools/lab/README.md): what Amp does on real sockets, routers and time, which its in-memory tests cannot
show. Runs inside the lab's privileged container (run.sh) on netlab's shapes; exits non-zero when a scenario fails."""

import subprocess
import sys

from labnode import LabNode
from netlab import PORT, run


class AmpNode(LabNode):
    """pp-amp-lab-node's commands (AmpLabNode.cpp)."""

    def register(self, peer, multiaddr):
        return self.command("register", 10, cmd="register", key=peer.peer_id, multiaddr=multiaddr)

    def dial(self, peer, timeout_ms=15000):
        return self.command("dial", timeout_ms / 1000 + 5, cmd="dial", key=peer.peer_id, timeout_ms=timeout_ms)

    def echo(self, peer, count=20, timeout_ms=10000):
        return self.command(
            "echo", 2 * timeout_ms / 1000 + 5, cmd="echo", key=peer.peer_id, count=count, timeout_ms=timeout_ms
        )

    def prime(self, ip, port, ttl):
        return self.command("prime", 10, cmd="prime", ip=ip, port=port, ttl=ttl)

    def check_socket(self):
        return self.command("check_socket", 15, cmd="check_socket")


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


SCENARIOS = {"A3": primers, "A5": socket_check}

if __name__ == "__main__":
    sys.exit(run(SCENARIOS, AmpNode))
