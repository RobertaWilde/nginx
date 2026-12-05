#!/usr/bin/env bash
#
# End-to-end HPACK dynamic-table isolation smoke test.
#
# Build nginx first (./configure ... && make), then run:
#   ./hpack-tests/e2e/smoke.sh [path-to-nginx-binary]
set -u

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
E2E="$ROOT/hpack-tests/e2e"
RUN="$E2E/run"
NGINX="${1:-${NGINX:-$ROOT/objs/nginx}}"

PORT=18080

fail() { echo "SMOKE FAIL: $*" >&2; exit 1; }

[ -x "$NGINX" ] || fail "nginx binary not found/executable: $NGINX"

rm -rf "$RUN"
mkdir -p "$RUN"/{client_body_temp,proxy_temp,fastcgi_temp,uwsgi_temp,scgi_temp,html}
printf 'ok\n' > "$RUN/html/index.html"

sed -e "s#__ROOT__#$ROOT#g" -e "s#__RUN__#$RUN#g" \
    "$E2E/nginx-hpack.conf" > "$RUN/nginx.conf"

NG_PID=""

cleanup() {
    if [ -n "$NG_PID" ] && kill -0 "$NG_PID" 2>/dev/null; then
        kill -TERM "$NG_PID" 2>/dev/null || true
        sleep 0.5
        kill -KILL "$NG_PID" 2>/dev/null || true
    fi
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

echo "== nginx -t =="
"$NGINX" -t -c "$RUN/nginx.conf" 2>&1 | tee "$RUN/nginx-t.log" \
    || fail "nginx -t failed"

echo "== starting nginx on $PORT (h2c prior knowledge) =="
"$NGINX" -c "$RUN/nginx.conf" || fail "nginx failed to start"
NG_PID="$(cat "$RUN/nginx.pid" 2>/dev/null || true)"
wait_port "$PORT" || fail "nginx h2 port did not open"

echo "== raw HTTP/2 isolation checks =="
python3 "$E2E/raw_h2.py" --port "$PORT" | tee "$RUN/client.out"
rc=${PIPESTATUS[0]}

if [ "$rc" -ne 0 ]; then
    echo "--- nginx error log ---" >&2
    cat "$RUN/error.log" >&2 || true
    fail "raw HTTP/2 checks failed"
fi

echo
echo "HPACK E2E SMOKE PASSED"
