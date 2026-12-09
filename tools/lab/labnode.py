"""Drive a lab node (pp-amp-lab-node, pp-mesh-lab-node, …): one JSON object per line in and out. A lab subclasses it
with its own commands.

The lab's scenarios start nodes (in network namespaces, through `prefix`), send them commands and assert on what they
answer. Each node's stderr (the mesh's log) goes to `log_path` for when a scenario fails.
"""

import json
import queue
import subprocess
import threading
import time


class LabNodeError(Exception):
    pass


class LabNode:
    def __init__(self, binary, name, args=(), prefix=(), log_path=None):
        self.name = name
        self._events = queue.Queue()
        self._log = open(log_path, "w") if log_path else subprocess.DEVNULL
        self.proc = subprocess.Popen(
            [*prefix, binary, *args],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=self._log,
            text=True,
            bufsize=1,
        )
        threading.Thread(target=self._read, daemon=True).start()
        self.ready = self.wait("ready", 60)
        if not self.ready.get("ok"):
            raise LabNodeError(f"{name}: did not start: {self.ready.get('error')}")
        self.peer_id = self.ready["peer_id"]

    def _read(self):
        for line in self.proc.stdout:
            line = line.strip()
            if line.startswith("{"):
                try:
                    self._events.put(json.loads(line))
                except json.JSONDecodeError:
                    pass
        self._events.put({"event": "exited"})

    def wait(self, event, timeout):
        end = time.monotonic() + timeout
        while True:
            left = end - time.monotonic()
            if left <= 0:
                raise LabNodeError(f"{self.name}: no '{event}' within {timeout}s")
            try:
                message = self._events.get(timeout=left)
            except queue.Empty:
                continue
            if message.get("event") == event:
                return message
            if message.get("event") == "exited":
                raise LabNodeError(f"{self.name}: exited while waiting for '{event}'")

    def command(self, event, timeout, **fields):
        self.proc.stdin.write(json.dumps(fields) + "\n")
        self.proc.stdin.flush()
        return self.wait(event, timeout)

    def multiaddr(self, ip):
        """This node's address at `ip` (the port it listens on, its PeerId)."""
        for listen in self.ready.get("listen", []):
            parts = listen.split("/")
            if "udp" in parts:
                port = parts[parts.index("udp") + 1]
                return f"/ip4/{ip}/udp/{port}/adp/2/p2p/{self.peer_id}"
        raise LabNodeError(f"{self.name}: no listen address")

    def quit(self, timeout=20):
        try:
            self.proc.stdin.write(json.dumps({"cmd": "quit"}) + "\n")
            self.proc.stdin.flush()
        except (BrokenPipeError, ValueError):
            pass
        try:
            return self.proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            return self.proc.wait()
