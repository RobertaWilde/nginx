#!/usr/bin/env bash
#
# End-to-end gunzip expansion-budget smoke test.  Requires a built
# objs/nginx with --with-http_gunzip_module and curl.
#
# Usage: ./gunzip-tests/e2e/smoke.sh [/path/to/nginx]
set -u

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
NGINX="${1:-$ROOT/objs/nginx}"
BACKEND="$ROOT/gunzip-tests/e2e/backend.py"
TMP="$(mktemp -d)"
FAILS=0
mkdir -p "$TMP/logs"

free_port() {
    python3 - <<'PY'
import socket
s = socket.socket()
s.bind(("127.0.0.1", 0))
print(s.getsockname()[1])
s.close()
PY
}

HTTP_PORT="$(free_port)"
BACKEND_PORT="$(free_port)"

cleanup() {
    if [ -f "$TMP/nginx.pid" ]; then
        "$NGINX" -p "$TMP" -c "$TMP/nginx.conf" -s quit >/dev/null 2>&1 || true
    fi
    if [ -n "${BACKEND_PID:-}" ]; then
        kill "$BACKEND_PID" >/dev/null 2>&1 || true
        wait "$BACKEND_PID" >/dev/null 2>&1 || true
    fi
    rm -rf "$TMP"
}
trap cleanup EXIT

check() {
    local name="$1"; shift
    if "$@"; then
        echo "ok: $name"
    else
        echo "FAIL: $name" >&2
        FAILS=$((FAILS + 1))
    fi
}

wait_port() {
    local port="$1"
    for _ in $(seq 1 100); do
        if nc -z 127.0.0.1 "$port" >/dev/null 2>&1; then
            return 0
        fi
        sleep 0.05
    done
    return 1
}

python3 "$BACKEND" "$BACKEND_PORT" >"$TMP/backend.log" 2>&1 &
BACKEND_PID=$!

if ! wait_port "$BACKEND_PORT"; then
    echo "backend failed to start" >&2
    cat "$TMP/backend.log" >&2
    exit 1
fi

cat >"$TMP/nginx.conf" <<EOF
worker_processes 1;
pid $TMP/nginx.pid;
error_log $TMP/error.log notice;

events {
    worker_connections 64;
}

http {
    log_format guard '\$request \$status c=\$gunzip_compressed_bytes '
                      'd=\$gunzip_decompressed_bytes '
                      'b=\$gunzip_budget_bytes '
                      'over=\$gunzip_limit_exceeded';
    access_log $TMP/access.log guard;

    server {
        listen 127.0.0.1:$HTTP_PORT;
        gunzip on;
        gunzip_buffers 1 256;
        gunzip_max_ratio 100;
        gunzip_max_size 4096;

        location = /empty {
            proxy_pass http://127.0.0.1:$BACKEND_PORT/empty;
            gunzip_max_ratio 1000;
            gunzip_max_size 4096;
        }

        location = /exact {
            proxy_pass http://127.0.0.1:$BACKEND_PORT/exact;
            gunzip_max_ratio 1000;
            gunzip_max_size 4096;
        }

        location = /size-over {
            proxy_pass http://127.0.0.1:$BACKEND_PORT/size-over;
            gunzip_max_ratio 0;
            gunzip_max_size 4096;
        }

        location = /ratio-over {
            proxy_pass http://127.0.0.1:$BACKEND_PORT/ratio-over;
            gunzip_max_ratio 100;
            gunzip_max_size 0;
        }

        location = /invalid {
            proxy_pass http://127.0.0.1:$BACKEND_PORT/invalid;
            gunzip_max_ratio 1000;
            gunzip_max_size 4096;
        }

        location = /plain {
            proxy_pass http://127.0.0.1:$BACKEND_PORT/plain;
        }
    }
}
EOF

if ! "$NGINX" -p "$TMP" -c "$TMP/nginx.conf"; then
    echo "nginx failed to start" >&2
    cat "$TMP/error.log" >&2
    exit 1
fi

if ! wait_port "$HTTP_PORT"; then
    echo "nginx failed to listen" >&2
    cat "$TMP/error.log" >&2
    exit 1
fi

curl_get() {
    local path="$1" body="$2" codefile="$3"
    curl --max-time 5 -sS -o "$body" -w '%{http_code}' \
         "http://127.0.0.1:$HTTP_PORT$path" >"$codefile" || true
}

curl_get /empty "$TMP/empty.body" "$TMP/empty.code"
curl_get /exact "$TMP/exact.body" "$TMP/exact.code"
curl_get /size-over "$TMP/size.body" "$TMP/size.code"
curl_get /ratio-over "$TMP/ratio.body" "$TMP/ratio.code"
curl_get /invalid "$TMP/invalid.body" "$TMP/invalid.code"

if [ -f "$TMP/nginx.pid" ]; then
    "$NGINX" -p "$TMP" -c "$TMP/nginx.conf" -s quit >/dev/null 2>&1 || true
fi

check "empty body passes" \
    test "$(cat "$TMP/empty.code")" = "200" -a ! -s "$TMP/empty.body"

check "exact expansion budget passes at chunk boundary" \
    test "$(wc -c <"$TMP/exact.body")" -eq 4096

check "size overrun is cut short" \
    test "$(wc -c <"$TMP/size.body")" -le 4096

check "ratio overrun is cut short" \
    test "$(wc -c <"$TMP/ratio.body")" -lt 1048576

check "two limit events are logged" \
    test "$(grep -c 'gunzip limit exceeded:' "$TMP/error.log")" -eq 2

check "invalid stream is rejected, not counted as a limit event" \
    grep -q 'inflate() failed' "$TMP/error.log"

check "limit marker is visible in access log" \
    test "$(grep -c 'over=1' "$TMP/access.log")" -eq 2

check "exact request is marked within budget" \
    grep -q 'GET /exact .*over=0' "$TMP/access.log"

check "empty request is marked within budget" \
    grep -q 'GET /empty .*over=0' "$TMP/access.log"

if [ "$FAILS" -ne 0 ]; then
    echo
    echo "--- error.log ---"
    cat "$TMP/error.log"
    echo "--- access.log ---"
    cat "$TMP/access.log"
    echo "E2E SMOKE FAILED ($FAILS failures)" >&2
    exit 1
fi

echo
echo "E2E GUNZIP BUDGET SMOKE PASSED"
