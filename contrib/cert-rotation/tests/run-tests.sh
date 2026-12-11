#!/usr/bin/env bash

set -euo pipefail

HERE="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=lib-lab.sh
source "$HERE/lib-lab.sh"

TEST_FAILURES=0
ROOTS=()

pass_check() {
    printf 'PASS: %s\n' "$*"
}

fail_check() {
    printf 'FAIL: %s\n' "$*" >&2
    TEST_FAILURES=$((TEST_FAILURES + 1))
}

cleanup_labs() {
    local root
    for root in "${ROOTS[@]:-}"; do
        lab_stop "$root" >/dev/null 2>&1 || true
    done
}

trap cleanup_labs EXIT

ROT_ROOT="${LAB_ROOT:-/tmp/cert-rotation-safe-$$}"
WORKERS="${LOAD_WORKERS:-16}"
ROTATIONS="${ROTATIONS:-10}"
BENCH_SAMPLES="${BENCH_SAMPLES:-80}"
REPRO_CYCLES="${REPRO_CYCLES:-2}"

ROOTS+=("$ROT_ROOT")

ensure_nginx
lab_setup "$ROT_ROOT"
lab_start "$ROT_ROOT"
edge_port="$(lab_port "$ROT_ROOT" edge)"
printf '== lab setup (root: %s, nginx: %s)\n' "$ROT_ROOT" "$NGINX_BIN"
printf '== lab up: client -> edge:%s -> mid:%s -> origin:%s\n' \
    "$edge_port" "$(lab_port "$ROT_ROOT" mid)" "$(lab_port "$ROT_ROOT" origin)"

"$PYTHON_BIN" "$TESTS_DIR/load_client.py" \
    --host 127.0.0.1 \
    --port "$edge_port" \
    --cafile "$ROT_ROOT/trust/client.bundle.pem" \
    --workers "$WORKERS" \
    bench \
    --requests-per-worker "$BENCH_SAMPLES" \
    --summary "$ROT_ROOT/logs/baseline.json" \
    > "$ROT_ROOT/logs/baseline.stdout"

STOP_FILE="$ROT_ROOT/run/load.stop"
LOAD_JSONL="$ROT_ROOT/logs/rotation-load.jsonl"
printf '== starting load: %s concurrent full-handshake workers\n' "$WORKERS"
"$PYTHON_BIN" "$TESTS_DIR/load_client.py" \
    --host 127.0.0.1 \
    --port "$edge_port" \
    --cafile "$ROT_ROOT/trust/client.bundle.pem" \
    --workers "$WORKERS" \
    load \
    --duration "${LOAD_DURATION:-180}" \
    --stop-file "$STOP_FILE" \
    --output "$LOAD_JSONL" \
    --summary "$ROT_ROOT/logs/rotation-summary.json" \
    > "$ROT_ROOT/logs/load.stdout" 2>&1 &
LOAD_PID=$!

wait_for_jsonl_count "$LOAD_JSONL" "$WORKERS" 20 || true
printf '== running %s consecutive rotations under load\n' "$ROTATIONS"

rotation_failed=0
for index in $(seq 1 "$ROTATIONS"); do
    target=b
    if (( index % 2 == 0 )); then
        target=a
    fi
    rotation_log="$ROT_ROOT/logs/rotate-$index.log"
    if "$CERT_ROT_DIR/cert-rotate.sh" rotate \
        --root "$ROT_ROOT" \
        --to "$target" \
        --nginx "$NGINX_BIN" \
        > "$rotation_log" 2>&1; then
        printf '   rotation %s/%s -> CA %s: ok\n' "$index" "$ROTATIONS" "$target"
    else
        printf 'FAIL: rotation %s/%s -> CA %s failed\n' "$index" "$ROTATIONS" "$target" >&2
        tail -120 "$rotation_log" >&2 || true
        fail_check "ten consecutive rotations completed without interruption"
        rotation_failed=1
        break
    fi
done

touch "$STOP_FILE"
wait "$LOAD_PID" || true

if (( rotation_failed == 0 )); then
    success_count="$(awk -F '\t' '$4 == "success" { count++ } END { print count + 0 }' "$ROT_ROOT/state/rotation-audit.tsv")"
    if (( success_count >= ROTATIONS )); then
        pass_check "$ROTATIONS consecutive rotations completed without interruption (audit=$success_count)"
    else
        fail_check "rotation audit recorded $success_count success entries, expected $ROTATIONS"
    fi

    if "$PYTHON_BIN" "$TESTS_DIR/check_results.py" "$ROT_ROOT"; then
        :
    else
        fail_check "primary rotation and link verification assertions"
    fi

    perf_dir="$ROT_ROOT/logs/perf"
    mkdir -p "$perf_dir"
    PERF_WORKERS="${PERF_WORKERS:-8}"
    PERF_SAMPLES="${PERF_SAMPLES:-60}"

    run_perf_round() {
        local phase=$1 round=$2 link port cafile
        for link in origin mid edge; do
            port="$(lab_port "$ROT_ROOT" "$link")"
            case "$link" in
                origin) cafile="$ROT_ROOT/trust/mid.bundle.pem" ;;
                mid) cafile="$ROT_ROOT/trust/edge.bundle.pem" ;;
                edge) cafile="$ROT_ROOT/trust/client.bundle.pem" ;;
            esac
            "$PYTHON_BIN" "$TESTS_DIR/load_client.py" \
                --host 127.0.0.1 --port "$port" --cafile "$cafile" --workers "$PERF_WORKERS" \
                bench --requests-per-worker "$PERF_SAMPLES" \
                --summary "$perf_dir/$phase-$round-$link.json" \
                > "$perf_dir/$phase-$round-$link.stdout"
        done
    }

    lab_set_trust_generation "$ROT_ROOT" a
    run_perf_round baseline 1
    lab_expand_trust_generations "$ROT_ROOT" a b
    run_perf_round rotation 1
    lab_set_trust_generation "$ROT_ROOT" a
    run_perf_round baseline 2
    lab_expand_trust_generations "$ROT_ROOT" a b
    run_perf_round rotation 2
    lab_set_trust_generation "$ROT_ROOT" a

    if "$PYTHON_BIN" "$TESTS_DIR/compare_perf.py" \
        "$perf_dir" "$ROT_ROOT/logs/rotation-summary.json" "$ROT_ROOT/logs/baseline.json"; then
        pass_check "paired handshake overhead for all three links within 1.2x baseline"
    else
        fail_check "paired handshake overhead threshold"
    fi
fi

NEG_KEY_ROOT="$ROT_ROOT-negative-key"
ROOTS+=("$NEG_KEY_ROOT")
lab_setup "$NEG_KEY_ROOT"
lab_start "$NEG_KEY_ROOT"
cp "$NEG_KEY_ROOT/certs/origin/slot-a/cert.pem" "$NEG_KEY_ROOT/certs/origin/slot-b/cert.pem"
set +e
"$CERT_ROT_DIR/cert-rotate.sh" rotate \
    --root "$NEG_KEY_ROOT" --to b --nginx "$NGINX_BIN" \
    > "$NEG_KEY_ROOT/logs/bad-key.log" 2>&1
bad_key_rc=$?
set -e
if [[ "$bad_key_rc" -ne 0 ]] \
    && grep -q 'certificate/key pair mismatch' "$NEG_KEY_ROOT/logs/bad-key.log" \
    && [[ "$(readlink "$NEG_KEY_ROOT/certs/origin/current")" == "slot-a" ]] \
    && lab_health "$NEG_KEY_ROOT" >/dev/null 2>&1; then
    pass_check "mismatched cert/key pair rejected before switch"
else
    fail_check "mismatched cert/key pair rejection (rc=$bad_key_rc)"
    tail -80 "$NEG_KEY_ROOT/logs/bad-key.log" >&2 || true
fi

UNTRUST_ROOT="$ROT_ROOT-untrusted-ca"
ROOTS+=("$UNTRUST_ROOT")
lab_setup "$UNTRUST_ROOT"
lab_start "$UNTRUST_ROOT"
openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 \
    -out "$UNTRUST_ROOT/pki/evil-ca.key.pem" >/dev/null 2>&1
openssl req -x509 -new \
    -key "$UNTRUST_ROOT/pki/evil-ca.key.pem" \
    -sha256 -days 1 -subj "/CN=evil-untrusted-ca" \
    -config "$UNTRUST_ROOT/pki/openssl.cnf" -extensions v3_ca \
    -out "$UNTRUST_ROOT/pki/ca-evil.pem" >/dev/null 2>&1
openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 \
    -out "$UNTRUST_ROOT/certs/edge/slot-b/key.pem" >/dev/null 2>&1
openssl req -new \
    -key "$UNTRUST_ROOT/certs/edge/slot-b/key.pem" \
    -sha256 -subj "/CN=localhost" \
    -config "$UNTRUST_ROOT/pki/openssl.cnf" \
    -out "$UNTRUST_ROOT/pki/evil-edge.csr" >/dev/null 2>&1
openssl x509 -req \
    -in "$UNTRUST_ROOT/pki/evil-edge.csr" \
    -CA "$UNTRUST_ROOT/pki/ca-evil.pem" \
    -CAkey "$UNTRUST_ROOT/pki/evil-ca.key.pem" \
    -CAserial "$UNTRUST_ROOT/pki/evil-ca.srl" \
    -CAcreateserial \
    -out "$UNTRUST_ROOT/certs/edge/slot-b/cert.pem" \
    -days 1 -sha256 \
    -extfile "$UNTRUST_ROOT/pki/openssl.cnf" -extensions v3_leaf >/dev/null 2>&1
set +e
"$CERT_ROT_DIR/cert-rotate.sh" rotate \
    --root "$UNTRUST_ROOT" --to b --nginx "$NGINX_BIN" \
    > "$UNTRUST_ROOT/logs/untrusted-ca.log" 2>&1
untrusted_rc=$?
set -e
if [[ "$untrusted_rc" -ne 0 ]] \
    && grep -q 'not trusted by' "$UNTRUST_ROOT/logs/untrusted-ca.log" \
    && [[ "$(readlink "$UNTRUST_ROOT/certs/edge/current")" == "slot-a" ]] \
    && lab_health "$UNTRUST_ROOT" >/dev/null 2>&1; then
    pass_check "certificate from untrusted CA rejected before switch"
else
    fail_check "untrusted CA rejection (rc=$untrusted_rc)"
    tail -80 "$UNTRUST_ROOT/logs/untrusted-ca.log" >&2 || true
fi

ROLLBACK_ROOT="$ROT_ROOT-rollback"
ROOTS+=("$ROLLBACK_ROOT")
lab_setup "$ROLLBACK_ROOT"
lab_start "$ROLLBACK_ROOT"
fault_wrapper="$ROLLBACK_ROOT/bin/nginx-reload-fail-3"
cat > "$fault_wrapper" <<EOF
#!/usr/bin/env bash
count_file="$ROLLBACK_ROOT/run/reload-count"
if [[ "\$*" != *"-s reload"* ]]; then
    exec "$NGINX_BIN" "\$@"
fi
count=0
if [[ -f "\$count_file" ]]; then
    count="\$(cat "\$count_file")"
fi
count=\$((count + 1))
printf '%s\n' "\$count" > "\$count_file"
if [[ "\$count" -eq 3 ]]; then
    echo "injected reload failure on reload attempt \$count" >&2
    exit 1
fi
exec "$NGINX_BIN" "\$@"
EOF
chmod +x "$fault_wrapper"
set +e
"$CERT_ROT_DIR/cert-rotate.sh" rotate \
    --root "$ROLLBACK_ROOT" --to b --nginx "$fault_wrapper" \
    > "$ROLLBACK_ROOT/logs/rollback-rotate.log" 2>&1
rollback_rc=$?
set -e
if [[ "$rollback_rc" -ne 0 ]] \
    && grep -q 'injected reload failure' "$ROLLBACK_ROOT/logs/rollback-rotate.log" \
    && grep -q 'rotating origin to slot-b' "$ROLLBACK_ROOT/logs/rollback-rotate.log" \
    && grep -q 'rollback complete' "$ROLLBACK_ROOT/logs/rollback-rotate.log" \
    && [[ "$(readlink "$ROLLBACK_ROOT/certs/origin/current")" == "slot-a" ]] \
    && [[ "$(readlink "$ROLLBACK_ROOT/certs/mid/current")" == "slot-a" ]] \
    && [[ "$(readlink "$ROLLBACK_ROOT/certs/edge/current")" == "slot-a" ]] \
    && [[ "$(cat "$ROLLBACK_ROOT/state/current-gen")" == "a" ]] \
    && [[ "$(cat "$ROLLBACK_ROOT/run/reload-count")" == "6" ]] \
    && lab_health "$ROLLBACK_ROOT" >/dev/null 2>&1; then
    pass_check "reload failure detected, rotation aborted"
    pass_check "rollback restored previous slot ($ROLLBACK_ROOT/certs/origin/slot-a)"
    pass_check "service healthy after rollback"
else
    fail_check "automatic rollback after reload failure (rc=$rollback_rc)"
    tail -120 "$ROLLBACK_ROOT/logs/rollback-rotate.log" >&2 || true
fi

reproduce_log="$ROT_ROOT/logs/reproduce-bug.log"
if "$HERE/reproduce-bug.sh" "$REPRO_CYCLES" > "$reproduce_log" 2>&1 \
    && grep -q 'BUG_REPRODUCED' "$reproduce_log"; then
    pass_check "naive trust-before-cert ordering reproduces the chain failure"
else
    fail_check "naive rotation reproduction script"
    tail -120 "$reproduce_log" >&2 || true
fi

printf '\n'
if (( TEST_FAILURES == 0 )); then
    echo "ALL CHECKS PASSED"
    exit 0
fi
echo "SOME CHECKS FAILED: $TEST_FAILURES" >&2
exit 1
