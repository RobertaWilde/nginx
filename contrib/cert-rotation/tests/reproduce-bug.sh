#!/usr/bin/env bash

set -euo pipefail

HERE="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=lib-lab.sh
source "$HERE/lib-lab.sh"

CYCLES="${1:-4}"
ROOT="${LAB_ROOT:-/tmp/cert-rotation-repro-$$}"

cleanup() {
    lab_stop "$ROOT" >/dev/null 2>&1 || true
}

trap cleanup EXIT

ensure_nginx
lab_setup "$ROOT"
lab_start "$ROOT"
edge_port="$(lab_port "$ROOT" edge)"

printf '== reproduce naive rotation in %s (cycles=%s, edge=%s)\n' "$ROOT" "$CYCLES" "$edge_port"

lab_switch_slot "$ROOT" origin b
lab_reload_node "$ROOT" origin

deterministic_code="$(curl -sS -o /dev/null -w '%{http_code}' --max-time 8 \
    --cacert "$ROOT/trust/client.bundle.pem" \
    --resolve "localhost:$edge_port:127.0.0.1" \
    "https://localhost:$edge_port/" || true)"
printf '== deterministic certificate-first switch without expanded trust: HTTP %s\n' "$deterministic_code"

if [[ "$deterministic_code" != "502" ]]; then
    echo "BUG_NOT_REPRODUCED: expected HTTP 502 after origin presented CA-b while mid trusted only CA-a" >&2
    exit 1
fi
if ! grep -q 'upstream SSL certificate verify error' "$ROOT/run/mid/error.log"; then
    echo "BUG_NOT_REPRODUCED: missing upstream verification error in mid log" >&2
    exit 1
fi

lab_switch_slot "$ROOT" origin a
lab_reload_node "$ROOT" origin
lab_health "$ROOT" >/dev/null
printf '== deterministic failure reproduced and restored to CA-a\n'

STOP_FILE="$ROOT/run/repro-stop"
SUMMARY="$ROOT/logs/repro-summary.json"
"$PYTHON_BIN" "$TESTS_DIR/load_client.py" \
    --host 127.0.0.1 \
    --port "$edge_port" \
    --cafile "$ROOT/trust/client.bundle.pem" \
    --workers "${LOAD_WORKERS:-16}" \
    load \
    --duration 120 \
    --stop-file "$STOP_FILE" \
    --output "$ROOT/logs/repro-load.jsonl" \
    --summary "$SUMMARY" \
    > "$ROOT/logs/repro-load.stdout" 2>&1 &
LOAD_PID=$!

wait_for_jsonl_count "$ROOT/logs/repro-load.jsonl" 16 20 || true
sleep 0.5

for index in $(seq 1 "$CYCLES"); do
    target=b
    if (( index % 2 == 0 )); then
        target=a
    fi
    printf '== naive cycle %s/%s -> %s: switch certificates first\n' "$index" "$CYCLES" "$target"
    for node in origin mid edge; do
        lab_switch_slot "$ROOT" "$node" "$target"
        lab_reload_node "$ROOT" "$node"
    done
    sleep 0.8
    printf '== naive cycle %s: update trust bundles after the serving certificates\n' "$index"
    lab_set_trust_generation "$ROOT" "$target"
    sleep 0.3
done

touch "$STOP_FILE"
wait "$LOAD_PID" || true

"$PYTHON_BIN" - "$ROOT" <<'PY'
import json
import pathlib
import sys

root = pathlib.Path(sys.argv[1])
summary = json.loads((root / "logs" / "repro-summary.json").read_text(encoding="utf-8"))
verify_errors = 0
for log_path in (root / "run").glob("*/error.log"):
    verify_errors += sum(
        1 for line in log_path.read_text(encoding="utf-8", errors="replace").splitlines()
        if "upstream SSL certificate verify error" in line
    )
total = int(summary.get("total", 0))
failed = int(summary.get("failed", 0))
rate = failed / total if total else 0.0
print(f"== concurrent naive load: requests={total} failures={failed} failure_rate={rate:.2%} verify_errors={verify_errors}")
if failed > 0 and verify_errors > 0:
    print("BUG_REPRODUCED: new certificates were propagated before the matching trust chain")
    raise SystemExit(0)
print("BUG_NOT_REPRODUCED: concurrent window did not expose a trust-chain failure")
raise SystemExit(1)
PY
