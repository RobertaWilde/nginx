#!/usr/bin/env bash
#
# End-to-end check for request-boundary rejection and pipelining.
#
# Usage: ./boundary-tests/e2e/smoke.sh [/path/to/nginx]
#
set -u

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
NGINX="${1:-$ROOT/objs/nginx}"
CLIENT="$ROOT/boundary-tests/e2e/client.py"
TMP="$(mktemp -d)"

cleanup() {
    if [ -f "$TMP/nginx.pid" ]; then
        kill "$(cat "$TMP/nginx.pid")" 2>/dev/null || true
        wait 2>/dev/null || true
    fi
    rm -rf "$TMP"
}

trap cleanup EXIT

if [ ! -x "$NGINX" ]; then
    echo "nginx binary not found: $NGINX" >&2
    exit 1
fi

PORT="$(python3 - <<'PY'
import socket
s = socket.socket()
s.bind(("127.0.0.1", 0))
print(s.getsockname()[1])
s.close()
PY
)"

mkdir -p "$TMP/html" "$TMP/logs" "$TMP/client"
printf 'a\n' >"$TMP/html/a"
printf 'b\n' >"$TMP/html/b"

cat >"$TMP/nginx.conf" <<EOF
daemon off;
master_process off;
worker_processes 1;
pid $TMP/nginx.pid;
error_log $TMP/logs/error.log info;

events {
    worker_connections 64;
}

http {
    log_format boundary '\$status \$request_boundary_rejected '
                        '\$request_boundary_reason';
    access_log $TMP/logs/access.log boundary;

    server {
        listen 127.0.0.1:$PORT;
        root $TMP/html;
        index index.html;
    }
}
EOF

"$NGINX" -p "$TMP" -c "$TMP/nginx.conf" &
NginxPid=$!

for _ in $(seq 1 100); do
    if python3 - "$PORT" <<'PY'
import socket, sys
s = socket.socket()
s.settimeout(0.05)
try:
    s.connect(("127.0.0.1", int(sys.argv[1])))
except OSError:
    raise SystemExit(1)
finally:
    s.close()
PY
    then
        break
    fi
    sleep 0.02
done

fail() {
    echo "E2E FAILED: $*" >&2
    echo "--- error log ---" >&2
    cat "$TMP/logs/error.log" >&2 || true
    echo "--- access log ---" >&2
    cat "$TMP/logs/access.log" >&2 || true
    exit 1
}

python3 "$CLIENT" --port "$PORT" --mode pipeline || fail "pipeline"
python3 "$CLIENT" --port "$PORT" --mode half || fail "half packet"
python3 "$CLIENT" --port "$PORT" --mode chunked || fail "chunked pipeline"
python3 "$CLIENT" --port "$PORT" --mode duplicate || fail "duplicate CL"
python3 "$CLIENT" --port "$PORT" --mode longheader || fail "long header"
python3 "$CLIENT" --port "$PORT" --mode early || fail "early close"
python3 "$CLIENT" --port "$PORT" --mode pipeline || fail "pipeline after early close"

grep -q "1 duplicate_content_length" "$TMP/logs/access.log" \
    || fail "missing access-log boundary marker"

kill -0 "$NginxPid" || fail "nginx exited during boundary tests"

echo "request boundary e2e checks passed"
