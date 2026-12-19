"""The labs' network shapes (pp-cpp-amp tools/lab; a host's lab may import it): namespaces, bridges, NAT routers,
core routers, netem — built inside the lab's privileged container — and the scenario runner. A repository's lab is
its node and its scenarios: `run(SCENARIOS, node_class)`.

The "internet" has public-looking addresses (11.0.0.0/16: public to Amp and its hosts; they never leave the container).
A flat one is a bridge on 11.0.0.0/24; a routed one puts two core routers between two edges, as the real one has hops
between two homes — what a NAT primer needs to die on before the peer's NAT. A LAN is a bridge behind a router
namespace doing NAT with nftables: cone (Linux's masquerade keeps the port: the same mapping for every destination)
or symmetric (`fully-random`: a new port per destination). Every node listens on 4001.
"""

import argparse
import json
import os
import subprocess
import sys
import time
import traceback

PORT = 4001
# veth names are unique for the whole run: a namespace's removal takes its pairs with it, but not at once.
_veth_count = 0


def sh(cmd):
    subprocess.run(cmd, shell=True, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)


class Topology:
    """Namespaces, bridges and veth pairs; all removed on close."""

    def __init__(self):
        self.namespaces = []
        self.routers = []
        self.bridges = []
        self.host_veths = []
        self.daemons = []  # processes inside a namespace (a router's miniupnpd): stopped on close

    def bridge(self, name):
        sh(f"ip link add {name} type bridge && ip link set {name} up")
        self.bridges.append(name)

    def namespace(self, name):
        sh(f"ip netns add {name} && ip -n {name} link set lo up")
        self.namespaces.append(name)

    def attach(self, ns, ifname, bridge, cidr, gateway=None):
        global _veth_count
        _veth_count += 1
        host, peer = f"vh{_veth_count}", f"vp{_veth_count}"
        self.host_veths.append(host)
        sh(f"ip link add {host} type veth peer name {peer}")
        sh(f"ip link set {peer} netns {ns} && ip -n {ns} link set {peer} name {ifname}")
        self.address(ns, ifname, cidr)
        sh(f"ip -n {ns} link set {ifname} up")
        sh(f"ip link set {host} master {bridge} && ip link set {host} up")
        if gateway:
            self.gateway(ns, gateway)

    @staticmethod
    def address(ns, ifname, cidr):
        """Another address on `ifname` in `ns`, IPv4 or IPv6 (an IPv6 one usable at once: no duplicate detection)."""
        sh(f"ip -n {ns} addr add {cidr} dev {ifname}" + (" nodad" if ":" in cidr else ""))

    @staticmethod
    def gateway(ns, via):
        sh(f"ip -n {ns} {'-6 ' if ':' in via else ''}route add default via {via}")

    def host(self, name, bridge, cidr, gateway=None):
        self.namespace(name)
        self.attach(name, "eth0", bridge, cidr, gateway)

    def router(self, name, wan_bridge, wan_cidr, lan_bridge, lan_cidr, nat, wan_gateway=None):
        """A NAT router: `nat` is "cone" or "symmetric"."""
        self.namespace(name)
        self.routers.append(name)
        self.attach(name, "wan", wan_bridge, wan_cidr, wan_gateway)
        self.attach(name, "lan", lan_bridge, lan_cidr)
        sh(f"ip netns exec {name} sysctl -qw net.ipv4.ip_forward=1")
        flags = " fully-random" if nat == "symmetric" else ""
        rules = (
            "table ip nat {\n"
            "  chain post {\n"
            "    type nat hook postrouting priority 100;\n"
            f'    oifname "wan" masquerade{flags}\n'
            "  }\n"
            "}\n"
        )
        subprocess.run(["ip", "netns", "exec", name, "nft", "-f", "-"], input=rules, text=True, check=True)

    def mapping(self, router, out, upnp=True, pcp=True):
        """Router mapping on `router` (made by `router`): miniupnpd answering its LAN with UPnP-IGD (v2, its IPv6
        firewall control included) and, with `pcp`, PCP and NAT-PMP (miniupnpd serves both on 5351; it cannot serve
        one without the other). It maps any LAN host's ports 1024 and up, and answers even when the router's own WAN
        address is private (a router behind another NAT, or behind a carrier NAT in 100.64.0.0/10): what that router
        hands out is a mapping nobody outside can reach, as a real one's would be. Its log is `out`/<router>-miniupnpd.log."""
        rules = (
            "table inet filter {\n"
            "  chain forward {\n"
            "    type filter hook forward priority 0; policy accept;\n"
            "    jump miniupnpd\n"
            "  }\n"
            "  chain miniupnpd {\n  }\n"
            "  chain prerouting {\n"
            "    type nat hook prerouting priority -100; policy accept;\n"
            "    jump prerouting_miniupnpd\n"
            "  }\n"
            "  chain prerouting_miniupnpd {\n  }\n"
            # Before the router's masquerade (100): a mapped port leaves with its mapped port.
            "  chain postrouting {\n"
            "    type nat hook postrouting priority 99; policy accept;\n"
            "    jump postrouting_miniupnpd\n"
            "  }\n"
            "  chain postrouting_miniupnpd {\n  }\n"
            "}\n"
        )
        subprocess.run(["ip", "netns", "exec", router, "nft", "-f", "-"], input=rules, text=True, check=True)
        conf = os.path.join("/tmp", f"{router}-miniupnpd.conf")
        with open(conf, "w") as f:
            f.write(
                "ext_ifname=wan\n"
                "listening_ip=lan\n"
                "port=0\n"
                f"enable_upnp={'yes' if upnp else 'no'}\n"
                f"enable_pcp_pmp={'yes' if pcp else 'no'}\n"
                "ext_allow_private_ipv4=yes\n"
                "secure_mode=yes\n"
                "system_uptime=yes\n"
                f"lease_file=/tmp/{router}-miniupnpd.leases\n"
                "uuid=6d5c0b6e-3c6e-4d0c-9a51-0c2f6a7b1e01\n"
                "allow 1024-65535 0.0.0.0/0 1024-65535\n"
                "deny 0-65535 0.0.0.0/0 0-65535\n"
            )
        log_path = os.path.join(out, f"{router}-miniupnpd.log")
        log = open(log_path, "w")
        daemon = subprocess.Popen(
            ["ip", "netns", "exec", router, "miniupnpd", "-d", "-f", conf, "-P", f"/tmp/{router}-miniupnpd.pid"],
            stdout=log,
            stderr=subprocess.STDOUT,
        )
        self.daemons.append(daemon)
        time.sleep(0.5)  # listening before the first request
        if daemon.poll() is not None:
            # A miniupnpd that refuses its config (an older one without ext_allow_private_ipv4) exits at once: say so,
            # not the reach failure it would turn into.
            with open(log_path) as f:
                said = " | ".join(line.strip() for line in f if line.strip())
            raise RuntimeError(f"{router}'s miniupnpd exited ({daemon.returncode}): {said}")

    def core(self, name, links, routes):
        """A core router: `links` are (bridge, cidr) it sits on, `routes` (prefix, via) it adds."""
        self.namespace(name)
        for index, (bridge, cidr) in enumerate(links):
            self.attach(name, f"c{index}", bridge, cidr)
        sh(f"ip netns exec {name} sysctl -qw net.ipv4.ip_forward=1")
        sh(f"ip netns exec {name} sysctl -qw net.ipv6.conf.all.forwarding=1")
        for prefix, via in routes:
            sh(f"ip -n {name} route add {prefix} via {via}")

    def routed_internet(self):
        """Edges A (11.0.1.0/24) and B (11.0.2.0/24), joined through core1 – mid (11.0.0.0/24) – core2: an edge is
        four hops from the other's router. Services sit on mid (11.0.0.10, …): `service_routes` reach both edges."""
        for bridge in ("edgea", "mid", "edgeb"):
            self.bridge(bridge)
        self.core("core1", [("edgea", "11.0.1.1/24"), ("mid", "11.0.0.1/24")], [("11.0.2.0/24", "11.0.0.2")])
        self.core("core2", [("edgeb", "11.0.2.1/24"), ("mid", "11.0.0.2/24")], [("11.0.1.0/24", "11.0.0.1")])

    def service_routes(self, ns):
        sh(f"ip -n {ns} route add 11.0.1.0/24 via 11.0.0.1")
        sh(f"ip -n {ns} route add 11.0.2.0/24 via 11.0.0.2")

    def netem(self, ns, ifname, spec):
        sh(f"ip netns exec {ns} tc qdisc add dev {ifname} root netem {spec}")

    def mtu(self, ns, ifname, mtu):
        """`ifname`'s MTU in `ns`: a narrower hop on the path (a tunnel, a VPN, IPv6's minimum)."""
        sh(f"ip -n {ns} link set {ifname} mtu {mtu}")

    def black_hole_pmtu(self, ns):
        """`ns` sends no "fragmentation needed" nor IPv6's "packet too big" (a router or firewall that drops ICMP): a
        packet too large for its next hop is lost without a word, and the sender never learns the path's MTU."""
        rules = (
            "table ip pmtu {\n"
            "  chain out {\n"
            "    type filter hook output priority 0;\n"
            "    icmp type destination-unreachable icmp code frag-needed drop\n"
            "  }\n"
            "}\n"
            "table ip6 pmtu {\n"
            "  chain out {\n"
            "    type filter hook output priority 0;\n"
            "    icmpv6 type packet-too-big drop\n"
            "  }\n"
            "}\n"
        )
        subprocess.run(["ip", "netns", "exec", ns, "nft", "-f", "-"], input=rules, text=True, check=True)

    @staticmethod
    def ping(ns, ip, packet_bytes):
        """Whether a ping of `packet_bytes` (IP header included) from `ns` to `ip`, sent unfragmented, comes back (any
        of three: a fresh network's first can wait on neighbour discovery)."""
        header = 48 if ":" in ip else 28  # IP's and ICMP's headers
        out = subprocess.run(
            ["ip", "netns", "exec", ns, "ping", "-c", "3", "-i", "0.5", "-W", "2", "-M", "do", "-s",
             str(packet_bytes - header), ip],
            capture_output=True, text=True,
        ).stdout
        return " 0 received" not in out and " received" in out

    def udp_timeout(self, router, seconds):
        """How long `router`'s NAT keeps an idle UDP mapping, one-way and answered alike (a carrier NAT: 20–30 s)."""
        sh(f"ip netns exec {router} sysctl -qw net.netfilter.nf_conntrack_udp_timeout={seconds}")
        sh(f"ip netns exec {router} sysctl -qw net.netfilter.nf_conntrack_udp_timeout_stream={seconds}")

    def rebind(self, router):
        """`router`'s NAT forgets every mapping and maps anew on other ports (40000–40999): a NAT that restarted, or a
        carrier that moved the flows. A host behind it is seen from another address, without a word."""
        rules = (
            "flush chain ip nat post\n"
            "table ip nat {\n"
            "  chain post {\n"
            '    oifname "wan" meta l4proto udp masquerade to :40000-40999\n'
            '    oifname "wan" masquerade\n'
            "  }\n"
            "}\n"
        )
        subprocess.run(["ip", "netns", "exec", router, "nft", "-f", "-"], input=rules, text=True, check=True)
        subprocess.run(["ip", "netns", "exec", router, "conntrack", "-F"], stderr=subprocess.DEVNULL, check=True)

    def close(self):
        for daemon in self.daemons:
            daemon.terminate()  # miniupnpd removes its mappings and leases on the way out
            try:
                daemon.wait(timeout=5)
            except subprocess.TimeoutExpired:
                daemon.kill()
        for ns in reversed(self.namespaces):
            subprocess.run(["ip", "netns", "del", ns], stderr=subprocess.DEVNULL)
        for veth in self.host_veths:
            subprocess.run(["ip", "link", "del", veth], stderr=subprocess.DEVNULL)
        for bridge in self.bridges:
            subprocess.run(["ip", "link", "del", bridge], stderr=subprocess.DEVNULL)


    def conntrack(self, router):
        """`router`'s UDP conntrack entries, as text lines (what its NAT mapped and saw)."""
        out = subprocess.run(
            ["ip", "netns", "exec", router, "conntrack", "-L", "-p", "udp"], capture_output=True, text=True
        ).stdout
        return [line for line in out.splitlines() if line.startswith("udp")]


class Scenario:
    """A topology, its nodes, and the checks; `failures` says what did not hold."""

    def __init__(self, name, binary, out, node_class):
        self.name, self.binary, self.out = name, binary, out
        self.node_class = node_class
        self.net = Topology()
        self.nodes = []
        self.failures = []
        self.results = {}

    def node(self, name, ns, *args):
        node = self.node_class(
            self.binary,
            name,
            ["--port", str(PORT), *args],
            prefix=["ip", "netns", "exec", ns],
            log_path=os.path.join(self.out, f"{self.name}-{name}.log"),
        )
        self.nodes.append(node)
        return node

    @staticmethod
    def addr(node, ip):
        return f"/{'ip6' if ':' in ip else 'ip4'}/{ip}/udp/{PORT}/adp/2/p2p/{node.peer_id}"

    def expect(self, what, ok, detail):
        self.results[what] = detail
        if not ok:
            self.failures.append(f"{what}: {detail}")

    def close(self):
        if self.failures:  # what each NAT mapped, for the failure's reader (e.g. a port changed under a race)
            for router in self.net.routers:
                with open(os.path.join(self.out, f"{self.name}-{router}.conntrack"), "w") as f:
                    subprocess.run(["ip", "netns", "exec", router, "conntrack", "-L", "-p", "udp"], stdout=f,
                                   stderr=subprocess.STDOUT)
        for node in self.nodes:
            node.quit()
        self.net.close()

def run(scenarios, node_class):
    """The lab's command line: --node, --out, --repeat, scenario names (all when none)."""
    parser = argparse.ArgumentParser()
    parser.add_argument("--node", required=True)
    parser.add_argument("--out", required=True)
    parser.add_argument("--repeat", type=int, default=1, help="run each scenario this many times; every run must pass")
    parser.add_argument("scenarios", nargs="*")
    args = parser.parse_args()
    names = args.scenarios or list(scenarios)
    runs = [name if args.repeat == 1 else f"{name}#{i + 1}" for name in names for i in range(args.repeat)]
    summary = {}
    for run_name in runs:
        name = run_name.split("#")[0]
        s = Scenario(run_name.replace("#", "-"), args.node, args.out, node_class)
        began = time.monotonic()
        try:
            scenarios[name](s)
        except Exception:  # a scenario that breaks is a failure, with its trace
            s.failures.append(traceback.format_exc().strip().splitlines()[-1])
        finally:
            s.close()
        summary[run_name] = {
            "ok": not s.failures,
            "seconds": round(time.monotonic() - began, 1),
            "failures": s.failures,
            "results": s.results,
        }
        print(f"{run_name}: {'ok' if not s.failures else 'FAILED'} ({summary[run_name]['seconds']} s)", flush=True)
        for failure in s.failures:
            print(f"  {failure}", flush=True)
    with open(os.path.join(args.out, "summary.json"), "w") as f:
        json.dump(summary, f, indent=2, default=str)
    return 0 if all(r["ok"] for r in summary.values()) else 1
