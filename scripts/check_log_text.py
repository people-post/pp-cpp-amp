#!/usr/bin/env python3
"""A log line writes a person's id and an address only through their helpers (pp-specs cpp-source-layout CS029 and
CS031, § 17; common/LogText.h).

The canonical copy is pp-cpp-common's scripts/check_log_text.py; every repository copies it unchanged (any path; it
finds the repository's root through git). A fix goes to pp-cpp-common first.

  python3 scripts/check_log_text.py            # fails on a line that writes an id or an address bare
  python3 scripts/check_log_text.py --report   # lists them and passes: the survey before a repository turns it on
  python3 scripts/check_log_text.py --self-test

It reads every stream log statement (`<logger>.debug|info|warning|error|critical << ...;`) in the repository's C++
sources outside tests, fuzz targets and third-party code, and looks at each `<<` operand: one that names an account,
device or peer id (`peer_id`, `accountId()`, `contact.id`, ...) and is not passed through LogId, or names an address
(`addr`, `remote_address`, `endpoint`, `multiaddr`, `host`, ...) and is not passed through LogAddress, LogIpv4 or
LogIpv6, fails. Counts and kinds (`peer_ids.size()`, `addr_count`, `endpoint_kind`) are free. A line the reading
gets wrong carries `// log-text: <why>` anywhere in its statement.

What it cannot see: text built earlier and logged as one variable, and log calls of other shapes. Review still asks.
"""

from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path

SOURCE_SUFFIXES = {".cpp", ".cc", ".cxx", ".h", ".hpp", ".hh", ".mm", ".m"}
SKIPPED_DIRS = {"tests", "test", "third_party", "vendor", "fuzz", "_deps", "build"}
HELPERS = ("LogId(", "LogAddress(", "LogIpv4(", "LogIpv6(")
MARKER = "log-text:"

LOG_START = re.compile(r"\.\s*(debug|info|warning|error|critical)\s*<<")
IDENT = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
# `peer.id`, `contact->id()`, `device_.id`: an id read off a person's record.
ID_MEMBER = re.compile(r"\b(account|device|peer|contact|member|sender|recipient|owner|friend)s?_?\s*(?:\.|->)\s*id\b",
                       re.IGNORECASE)
ID_WORDS = ("accountid", "deviceid", "peerid", "personid", "contactid", "memberid", "senderid", "recipientid",
            "identity")
# A token that is the whole name: `<< peer`, `<< account`.
ID_TOKENS = {"account", "peer", "device", "sender", "recipient", "member", "contact", "person"}
ADDRESS_WORDS = ("addr", "endpoint", "hostname", "remotehost")
ADDRESS_TOKENS = {"host", "ip", "ep", "remote", "peerhost"}
# A token holding one of these is a count, a size or a kind, not the value.
FREE_WORDS = ("count", "size", "len", "num", "kind", "type", "family", "bytes", "total", "index", "idx", "limit",
              "port")
FREE_CALLS = re.compile(r"\.\s*(size|length|empty|count|has_value)\s*\(\s*\)\s*$")


def strip_code(text: str) -> str:
    """Blank comments and string / char literals, keeping every newline (line numbers hold)."""
    out = []
    i = 0
    n = len(text)
    while i < n:
        c = text[i]
        if text.startswith("//", i):
            j = text.find("\n", i)
            j = n if j < 0 else j
            out.append(" " * (j - i))
            i = j
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append("".join(ch if ch == "\n" else " " for ch in text[i:j]))
            i = j
        elif c == 'R' and text.startswith('R"', i):
            m = re.match(r'R"([^(\s]{0,16})\(', text[i:])
            if not m:
                out.append(c)
                i += 1
                continue
            end = ")" + m.group(1) + '"'
            j = text.find(end, i + m.end())
            j = n if j < 0 else j + len(end)
            out.append('""' + "".join(ch if ch == "\n" else " " for ch in text[i + 2:j]))
            i = j
        elif c in "\"'":
            j = i + 1
            while j < n and text[j] != c and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            j = min(j + 1, n)
            out.append(c + " " * (j - i - 2) + c if j - i >= 2 else c)
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


def statement_end(code: str, start: int) -> int:
    depth = 0
    for i in range(start, len(code)):
        ch = code[i]
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            if depth == 0:
                return i
            depth -= 1
        elif ch == ";" and depth == 0:
            return i
    return len(code)


def operands(stmt: str) -> list[str]:
    parts = []
    depth = 0
    last = 0
    i = 0
    while i < len(stmt):
        ch = stmt[i]
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        elif depth == 0 and stmt.startswith("<<", i):
            parts.append(stmt[last:i])
            last = i + 2
            i += 2
            continue
        i += 1
    parts.append(stmt[last:])
    return [p.strip() for p in parts if p.strip()]


def is_free(token: str) -> bool:
    lower = token.lower()
    return any(word in lower.replace("_", "") for word in FREE_WORDS) or lower.startswith(("is_", "has_"))


def finding(operand: str) -> tuple[str, str] | None:
    """(kind, the name that gave it away) for an operand that writes an id or an address bare."""
    if any(helper in operand for helper in HELPERS) or FREE_CALLS.search(operand):
        return None
    member = ID_MEMBER.search(operand)
    if member:
        return "id", member.group(0)
    for token in IDENT.findall(operand):
        lower = token.lower().replace("_", "")
        if is_free(token):
            continue
        if any(word in lower for word in ID_WORDS) or lower in ID_TOKENS:
            return "id", token
        if any(word in lower for word in ADDRESS_WORDS) or lower in ADDRESS_TOKENS:
            return "address", token
    return None


def check_text(raw: str) -> list[tuple[int, str, str]]:
    """(line, kind and name, statement) for each log statement that writes an id or an address bare."""
    code = strip_code(raw)
    raw_lines = raw.split("\n")
    found = []
    for m in LOG_START.finditer(code):
        end = statement_end(code, m.end())
        first = code.count("\n", 0, m.start())
        last = code.count("\n", 0, end)
        if any(MARKER in raw_lines[k] for k in range(first, min(last + 1, len(raw_lines)))):
            continue
        for operand in operands(code[m.end():end]):
            found_here = finding(operand)
            if found_here:
                found.append((first + 1, f"{found_here[0]} ({found_here[1]})", " ".join(raw[m.start():end].split())[:160]))
                break
    return found


def repo_files(root: Path) -> list[Path]:
    listed = subprocess.run(["git", "-C", str(root), "ls-files", "-z"], check=True, capture_output=True).stdout
    files = []
    for name in listed.decode().split("\0"):
        if not name:
            continue
        path = Path(name)
        if path.suffix not in SOURCE_SUFFIXES or any(part in SKIPPED_DIRS for part in path.parts[:-1]):
            continue
        files.append(root / path)
    return files


SELF_TEST = [
    ('log.info << "dial " << peer_id;', ["id"]),
    ('log.info << "dial " << LogId(peer_id) << " at " << LogAddress(addr);', []),
    ('log().warning << "from " << msg.sender_id << " size " << body.size();', ["id"]),
    ('logger.debug << "peers=" << peer_ids.size() << " addrs=" << addr_count;', []),
    ('log.error << "reach " << remote_address << " failed";', ["address"]),
    ('log.error << "reach " << endpoint.ToString();', ["address"]),
    ('log.info << "contact " << contact.id;', ["id"]),
    ('log.info << "relay " << relay_id << " kind " << endpoint_kind;', []),
    ('log.info << "the peer_id in text is fine";', []),
    ('log.info << account_id; // log-text: the operator\'s own account, on their screen', []),
    ('log.info << "x"\n         << device_id\n         << "y";', ["id"]),
    ('log.info << "x" << LogIpv4(ip, port) << " " << host;', ["address"]),
    ('// log.info << peer_id;\nint peer_id = 0;', []),
    ('if (ok) log.info << "n=" << f(peer_id).size();', []),
    ('log.info << "call from " << peer << " as " << peer_identity;', ["id"]),
    ('log.info << "peer=" << remote;', ["address"]),
]


def self_test() -> int:
    failed = 0
    for text, expected in SELF_TEST:
        got = [kind.split(" ")[0] for _, kind, _ in check_text(text)]
        if got != expected:
            print(f"self-test: {text!r}: expected {expected}, got {got}")
            failed += 1
    print(f"self-test: {len(SELF_TEST) - failed}/{len(SELF_TEST)} pass")
    return 1 if failed else 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--report", action="store_true", help="list the lines and pass")
    parser.add_argument("--self-test", action="store_true", help="check the reading against fixed cases")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    root = Path(subprocess.run(["git", "rev-parse", "--show-toplevel"], check=True, capture_output=True,
                               text=True).stdout.strip())
    total = 0
    for path in repo_files(root):
        try:
            raw = path.read_text(encoding="utf-8", errors="replace")
        except OSError:
            continue
        for line, kind, stmt in check_text(raw):
            total += 1
            print(f"{path.relative_to(root)}:{line}: a bare {kind}: {stmt}")
    if total == 0:
        print("check_log_text: every id and address in a log line goes through its helper")
        return 0
    print(f"check_log_text: {total} log line(s) write an id or an address bare (common/LogText.h: LogId, LogAddress)")
    return 0 if args.report else 1


if __name__ == "__main__":
    sys.exit(main())
