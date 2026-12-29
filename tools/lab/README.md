# Amp's lab

What Amp does on real sockets, routers and time — which its in-memory tests (MemoryDatagramIo, LossyDatagramIo)
cannot show. Run nightly on `main` (`.github/workflows/lab-nightly.yml`); soft-required before a tag.

- **`pp-amp-lab-node`** (`AmpLabNode.cpp`; `-DPP_AMP_BUILD_LAB=ON`): an `AmpRuntime` on a real UDP socket, driven by
  `AmpDriver`, serving an echo protocol on a `ProtocolPort`. Commands on stdin, answers on stdout, one JSON object
  per line: `register` (key, multiaddr), `dial` (key), `echo` (key, count, bytes — each frame's size), `prime` (ip,
  port, ttl — a NAT primer), `mark` (key, tier — cold, warm or hot), `check_socket` (`AmpRuntime::CheckSocket`),
  `snapshot`, `quit`. It prints `ready` (peer_id, port) first. Options: `--port N`, `--warm-ms N` (the warm
  keepalive cadence; Amp's default otherwise), `--ipv6` (bind [::], dual-stack; 0.0.0.0 otherwise).
- **The shared machinery**, which a host's lab can use too (it points `LAB_LIB` here): `netlab.py` (namespaces,
  bridges, IPv4 and IPv6 addresses, NAT routers — cone and symmetric — and their rebinding, a router's port mapping (miniupnpd: UPnP-IGD, NAT-PMP, PCP; the image's must take `ext_allow_private_ipv4`, as Debian 13's 2.3.9 does and Ubuntu 24.04's 2.3.4 does not, or the router fails with miniupnpd's own words), core routers, netem, MTU
  and ICMP black holes, conntrack, ping, the runner with `--repeat`), `labnode.py` (drives a node), `Dockerfile` and
  `run.sh` (one privileged container), `nightly_issues.py` (an issue per failing scenario, closed when it passes
  again).
- **`lab.py`**: Amp's scenarios. `tools/lab/run.sh <pp-amp-lab-node> [--repeat N] [scenario …]`.
- **One lab a machine at a time.** `run.sh` takes a file lock (`/tmp/pp-lab.lock`, `LAB_LOCK` for another) before it
  builds the image and holds it until the container is gone. A lab's namespaces going down make the machine's interface
  listing wait, which would show in another lab's timings. A run that waits says whom for (`pp-lab.lock.who`). A host's
  own runner takes the same lock.

| Scenario | Shape | Checks |
|---|---|---|
| A1 | Four nodes behind a NAT that forgets an idle UDP mapping after 30 s (a carrier's), linked to b outside: a1 hot (a keepalive every 20 s), a2 and a3 warm (every 60 s, Amp's default), a4 warm at 25 s (`--warm-ms`) | Between keepalives the hot link and the 25 s warm link keep their mappings and b reaches a1 and a4. A warm link's mapping is gone 30 s after its last packet (the control). Its next keepalive maps it anew, on another port, and b reaches a2 again. Recorded, not checked: b sending to a3 while it is unmapped (b's sends go unanswered, and b lets the link go). Then a3's next keepalive goes unanswered, and a3 lets the link go too within 17 s, not half-open for its 150 s window (v9.9) |
| A2 | a and a2 behind a NAT, linked to b outside; mid-link the NAT forgets its mappings and maps anew on other ports (`rebind`) | a's next frames reach b from its new address and b answers there; b then reaches a. a2 (hot) stays unmapped until it sends (the control); its next keepalive maps it anew, and b reaches it there |
| A3 | A behind a cone NAT, the peer's NAT four hops away (two core routers between) | A primer at TTL 2 or 3 maps our NAT and never reaches the peer's (its conntrack); TTL 1 dies before our NAT; a TTL of 8 does reach the peer's NAT (the control) |
| A4 | A router between a and b that holds each packet 100 ms and drops 5 % of them, each way (200 ms RTT) | The handshake completes; a reliable channel delivers 20 small frames and 20 frames of 60 KB (50 fragments each), both ways, within 60 s (they take 3–16 s). Recorded, not checked: the same at 15 % loss (c, d), and each transfer's time |
| A5 | Two hosts on a LAN, linked | A socket that receives nothing (nft drops its port, loopback included) is found dead and reopened; once traffic flows it answers, and the link carries data again |
| A6 | A router between a and b whose next hop takes 1280 B (IPv6's smallest MTU) and that sends no "fragmentation needed" | The handshake, small frames and 60 KB frames (many fragments) cross both ways: Amp's datagrams are at most 1232 B, 1260 B with IPv4's and UDP's headers. The control: the same shape at 1240 B loses Amp's largest packets |
| A7 | a and b dual-stack (bound to [::]), linked over IPv6 across a router whose hop towards b takes 1280 B and that sends no "packet too big"; c IPv4 only | Amp's largest datagram is 1280 B with IPv6's and UDP's headers: the handshake, small frames and 60 KB frames cross, both ways (the control: a 1280 B ping crosses, a 1281 B one is lost). The same sockets speak IPv4: c reaches b at its IPv4 address, a reaches c at its |

