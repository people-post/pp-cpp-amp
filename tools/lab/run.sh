#!/usr/bin/env bash
# Run a lab: tools/lab/run.sh <path to the lab node> [--repeat N] [scenario ...] (all scenarios when none named).
# Needs Docker. The node runs inside the container, so the image uses this machine's distribution (LAB_BASE_IMAGE to
# choose another). Logs and summary.json: LAB_OUT (default ./lab-out). LAB_LIB: where netlab.py and labnode.py are
# (default: beside this script — a host's lab points it at Amp's, which it fetches anyway).
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
lib="$(realpath "${LAB_LIB:-${here}}")"
node="$(realpath "$1")"
shift
# One lab on a machine at a time: a lab's network namespaces going down make the machine's interface listing wait, which
# would show in another lab's timings. Every lab runner takes this lock (LAB_LOCK to name another file) and holds it
# until its container is gone (docker run below inherits it).
lock="${LAB_LOCK:-/tmp/pp-lab.lock}"
exec 9>>"${lock}"
if ! flock -n 9; then
  echo "lab: waiting for the lab running now: $(cat "${lock}.who" 2>/dev/null || echo "(it did not say)")" >&2
  flock 9
fi
echo "pid $$, node ${node}, from ${PWD}, since $(date -u +%Y-%m-%dT%H:%M:%SZ)" >"${lock}.who"
base="${LAB_BASE_IMAGE:-$(. /etc/os-release && echo "${ID}:${VERSION_ID}")}"
docker build -q -t pp-lab --build-arg "BASE=${base}" "${lib}" >/dev/null
out="${LAB_OUT:-${PWD}/lab-out}"
mkdir -p "${out}"
exec docker run --rm --privileged -e PYTHONPATH=/lab/lib:/lab/tools \
  -v "${node}:/lab/bin/node:ro" -v "${lib}:/lab/lib:ro" -v "${here}:/lab/tools:ro" -v "${out}:/lab/out" \
  pp-lab --node /lab/bin/node --out /lab/out "$@"
