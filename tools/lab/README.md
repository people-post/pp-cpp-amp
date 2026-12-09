# Amp's lab

What Amp does on real sockets, routers and time — which its in-memory tests (MemoryDatagramIo, LossyDatagramIo)
cannot show. Run nightly on `main` (`.github/workflows/lab-nightly.yml`); soft-required before a tag, as the mesh's
lab (pp-dude capability-repos CR031).

- **`pp-amp-lab-node`** (`AmpLabNode.cpp`; `-DPP_AMP_BUILD_LAB=ON`): an `AmpRuntime` on a real UDP socket, driven by
  `AmpDriver`, serving an echo protocol on a `ProtocolPort`. Commands on stdin, answers on stdout, one JSON object
  per line: `register` (key, multiaddr), `dial` (key), `echo` (key, count), `prime` (ip, port, ttl — a NAT primer),
  `check_socket` (`AmpRuntime::CheckSocket`), `snapshot`, `quit`. It prints `ready` (peer_id, port) first.
- **The shared machinery**, which pp-cpp-mesh's lab uses too (it points `LAB_LIB` here): `netlab.py` (namespaces,
  bridges, NAT routers — cone and symmetric — core routers, netem, conntrack, the runner with `--repeat`),
  `labnode.py` (drives a node), `Dockerfile` and `run.sh` (one privileged container), `nightly_issues.py` (an issue
  per failing scenario, closed when it passes again).
- **`lab.py`**: Amp's scenarios. `tools/lab/run.sh <pp-amp-lab-node> [--repeat N] [scenario …]`.

| Scenario | Shape | Checks |
|---|---|---|
| A3 | A behind a cone NAT, the peer's NAT four hops away (two core routers between) | A primer at TTL 2 or 3 maps our NAT and never reaches the peer's (its conntrack); TTL 1 dies before our NAT; a TTL of 8 does reach the peer's NAT (the control) |
| A5 | Two hosts on a LAN, linked | A socket that receives nothing (nft drops its port, loopback included) is found dead and reopened; once traffic flows it answers, and the link carries data again |

Next (after pp-cpp-mesh v11.1.0): A1 a NAT's UDP timeout against keepalive cadence; A2 the NAT rebinding a session
(path migration); A4 delivery under 200 ms RTT and loss; A6 a 1280 path MTU; A7 IPv6.
