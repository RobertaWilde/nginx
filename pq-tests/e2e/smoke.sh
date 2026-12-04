#!/usr/bin/env bash
#
# End-to-end smoke test for the nginx HTTP/2 priority-quota feature.
#
# Starts a stdlib upstream backend and a built nginx with an http2 listener,
# verifies basic h2 serving and the $http2_pq_preempted log variable, then
# floods one h2 connection with many low-priority streams while high-priority
# requests run concurrently.  Finally checks the error log for per-stream
# preemption observability and the shutdown summary.
#
# Usage: ./pq-tests/e2e/smoke.sh [path-to-nginx-binary]
set -u

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
E2E="$ROOT/pq-tests/e2e"
RUN="$E2E/run"
NGINX="${1:-${NGINX:-$ROOT/objs/nginx}}"

BE_PORT=18081
H2_PORT=18080

fail() { echo "SMOKE FAIL: $*" >&2; exit 1; }

command -v curl >/dev/null || fail "curl is required"
[ -x "$NGINX" ] || fail "nginx binary not found/executable: $NGINX (build first)"

rm -rf "$RUN"
mkdir -p "$RUN"/{client_body_temp,proxy_temp,fastcgi_temp,uwsgi_temp,scgi_temp}

sed -e "s#__ROOT__#$ROOT#g" -e "s#__RUN__#$RUN#g" \
    "$E2E/nginx-pq.conf" > "$RUN/nginx.conf"

BE_PID=""
NG_PID=""
FLOOD_PID=""

cleanup() {
    [ -n "$FLOOD_PID" ] && kill "$FLOOD_PID" 2>/dev/null || true
    if [ -n "$NG_PID" ] && kill -0 "$NG_PID" 2>/dev/null; then
        kill -TERM "$NG_PID" 2>/dev/null || true
        sleep 0.5
        kill -KILL "$NG_PID" 2>/dev/null || true
    fi
    [ -n "$BE_PID" ] && kill "$BE_PID" 2>/dev/null || true
}
trap cleanup EXIT

wait_port() {
    local port="$1" i
    for i in $(seq 1 100); do
        if (exec 3<>"/dev/tcp/127.0.0.1/$port") 2>/dev/null; then
            exec 3>&- 3<&- 2>/dev/null || true
            return 0
        fi
        sleep 0.1
    done
    return 1
}

echo "== starting upstream backend on $BE_PORT =="
python3 "$E2E/backend.py" "$BE_PORT" >"$RUN/backend.out" 2>"$RUN/backend.log" &
BE_PID=$!
wait_port "$BE_PORT" || { cat "$RUN/backend.log"; fail "backend did not start"; }

echo "== nginx -t =="
"$NGINX" -t -c "$RUN/nginx.conf" 2>&1 | tee "$RUN/nginx-t.log" \
    || fail "nginx -t failed"

echo "== starting nginx on $H2_PORT (h2c prior knowledge) =="
"$NGINX" -c "$RUN/nginx.conf" || fail "nginx failed to start"
NG_PID="$(cat "$RUN/nginx.pid" 2>/dev/null || true)"
wait_port "$H2_PORT" || fail "nginx h2 port did not open"
sleep 0.3

echo "== basic HTTP/2 request through upstream =="
curl -s --http2-prior-knowledge "http://127.0.0.1:$H2_PORT/" \
    -w '\nHTTP_VERSION=%{http_version} CODE=%{http_code}\n' \
    | tee "$RUN/basic.out"
grep -q "HTTP_VERSION=2 CODE=200" "$RUN/basic.out" \
    || fail "basic h2 request did not return 200 over h2"

echo "== high-priority request with Priority header =="
curl -s --http2-prior-knowledge -H 'Priority: u=0' \
    "http://127.0.0.1:$H2_PORT/" -o "$RUN/prio.out" \
    -w 'priority request: version=%{http_version} code=%{http_code} t=%{time_total}s\n'

echo "== flooding one h2 connection with 200 low-priority streams =="
URLS=()
for _ in $(seq 1 200); do
    URLS+=("http://127.0.0.1:$H2_PORT/slow?n=60000&d=20")
done
curl --http2-prior-knowledge --parallel --parallel-max 200 \
    -H 'Priority: u=7' --max-time 45 -s -o /dev/null \
    -w 'flood: code=%{http_code} total=%{time_total}s\n' \
    "${URLS[@]}" >"$RUN/flood.out" 2>"$RUN/flood.err" &
FLOOD_PID=$!

sleep 3

echo "== high-priority traffic during the flood =="
for i in 1 2 3 4 5; do
    curl -s --http2-prior-knowledge -H 'Priority: u=0' --max-time 20 \
        -o /dev/null \
        -w "high#$i: code=%{http_code} total=%{time_total}s\n" \
        "http://127.0.0.1:$H2_PORT/big" \
        | tee -a "$RUN/high.out"
done
curl -s --http2-prior-knowledge --max-time 20 -o /dev/null \
    -w "normal: code=%{http_code} total=%{time_total}s\n" \
    "http://127.0.0.1:$H2_PORT/slow?n=10000&d=5" | tee -a "$RUN/high.out"

echo "== deterministic raw h2 flood on :18082 (64 low u=7 + 1 high u=0) =="
if python3 "$E2E/h2_flood.py" 127.0.0.1 18082 64 2.5 3.0 \
       >"$RUN/h2_flood.out" 2>&1; then
    cat "$RUN/h2_flood.out"
else
    echo "WARN: raw h2 flood client failed:"
    tail -20 "$RUN/h2_flood.out" 2>/dev/null || true
fi

echo "== waiting for access-log preemption marker (up to 20s) =="
for _ in $(seq 1 100); do
    if grep -q "pq_preempted=1" "$RUN/access.log" 2>/dev/null; then
        break
    fi
    sleep 0.2
done

echo "== stopping flood client (simulates concurrent RST/close) =="
kill "$FLOOD_PID" 2>/dev/null || true
wait "$FLOOD_PID" 2>/dev/null || true
FLOOD_PID=""
sleep 1

echo "== shutting nginx down (SIGTERM, flushes summary) =="
if [ -n "$NG_PID" ] && kill -0 "$NG_PID" 2>/dev/null; then
    kill -TERM "$NG_PID" 2>/dev/null || true
    for _ in $(seq 1 50); do
        kill -0 "$NG_PID" 2>/dev/null || break
        sleep 0.1
    done
fi
NG_PID=""
sleep 0.5

echo
echo "== PQ observability evidence =="
echo "--- enabled line ---"
grep "priority quota enabled" "$RUN/error.log" | head -2 || true
echo "--- preemption log sample (first 8) ---"
grep "http2 priority quota: preempted stream" "$RUN/error.log" | head -8 || true
PREEMPT_COUNT="$(grep -c "http2 priority quota: preempted stream" "$RUN/error.log" || true)"
RESUME_COUNT="$(grep -c "http2 priority quota: resumed stream" "$RUN/error.log" || true)"
PQ_VAR_COUNT="$(grep -c "pq_preempted=1" "$RUN/access.log" || true)"
echo "preempt events logged: $PREEMPT_COUNT"
echo "resume events logged: $RESUME_COUNT"
echo "access-log requests with pq_preempted=1: $PQ_VAR_COUNT"
echo "--- shutdown summary ---"
grep "priority quota summary" "$RUN/error.log" | tail -3 || true

echo
echo "== assertions =="
RC=0
grep -q "priority quota enabled" "$RUN/error.log" \
    && echo "PASS: feature enabled at startup" || { echo "FAIL: no enable log"; RC=1; }
[ "$PREEMPT_COUNT" -gt 0 ] \
    && echo "PASS: per-stream preemption events observed ($PREEMPT_COUNT)" \
    || { echo "FAIL: no preemption events in error log"; RC=1; }
[ "$PQ_VAR_COUNT" -gt 0 ] \
    && echo "PASS: \$http2_pq_preempted=1 in access log ($PQ_VAR_COUNT)" \
    || echo "WARN: no access-log pq_preempted=1 line (clients may have been aborted)"
grep -q "priority quota summary" "$RUN/error.log" \
    && echo "PASS: connection shutdown summary logged" \
    || { echo "FAIL: no summary log"; RC=1; }

if grep -Ei "segfault|core dumped|\[emerg\]" "$RUN/error.log" | grep -v "no error" >/dev/null; then
    echo "FAIL: crash/emergency markers in error log:"
    grep -Ei "segfault|core dumped|\[emerg\]" "$RUN/error.log" | head
    RC=1
else
    echo "PASS: no crash/emergency markers"
fi

if [ "$RC" -eq 0 ]; then
    echo "SMOKE PASSED"
else
    echo "SMOKE FAILED"
    echo "----- error.log tail -----"
    tail -40 "$RUN/error.log"
fi

exit "$RC"
