#!/usr/bin/env bash

if [[ -z "${CERT_ROT_LIB_SOURCED:-}" ]]; then
    CERT_ROT_LIB_SOURCED=1
    TESTS_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
    CERT_ROT_DIR="$(cd -- "$TESTS_DIR/.." && pwd)"
    REPO_ROOT="$(cd -- "$CERT_ROT_DIR/../.." && pwd)"
    PYTHON_BIN="${PYTHON_BIN:-python3}"
fi

lab_log() {
    printf '%s lab: %s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$*" >&2
}

resolve_nginx() {
    if [[ -n "${NGINX_BIN:-}" && -x "$NGINX_BIN" ]]; then
        return 0
    fi
    if [[ -x "$REPO_ROOT/objs/nginx" ]]; then
        NGINX_BIN="$REPO_ROOT/objs/nginx"
        export NGINX_BIN
        return 0
    fi
    if command -v nginx >/dev/null 2>&1; then
        NGINX_BIN="$(command -v nginx)"
        export NGINX_BIN
        return 0
    fi
    return 1
}

ensure_nginx() {
    if resolve_nginx; then
        "$NGINX_BIN" -v 2>&1 | head -1 >&2 || true
        return 0
    fi
    lab_log "nginx not found; building from $REPO_ROOT"
    (
        cd "$REPO_ROOT"
        ./auto/configure \
            --with-http_ssl_module \
            --with-http_v2_module \
            --with-stream \
            --with-stream_ssl_module \
            --prefix=/tmp/cert-rotation-nginx-install
        make -j"$(nproc)"
    )
    NGINX_BIN="$REPO_ROOT/objs/nginx"
    export NGINX_BIN
    [[ -x "$NGINX_BIN" ]] || { lab_log "nginx build failed"; return 1; }
}

allocate_ports() {
    "$PYTHON_BIN" - <<'PY'
import socket

ports = []
for _ in range(3):
    sock = socket.socket()
    sock.bind(("127.0.0.1", 0))
    ports.append(str(sock.getsockname()[1]))
    sock.close()
print("\n".join(ports))
PY
}

lab_port() {
    local root=$1 node=$2
    # shellcheck disable=SC1090
    source "$root/ports.env"
    case "$node" in
        origin) printf '%s\n' "$ORIGIN_PORT" ;;
        mid) printf '%s\n' "$MID_PORT" ;;
        edge) printf '%s\n' "$EDGE_PORT" ;;
        *) return 1 ;;
    esac
}

write_openssl_config() {
    local root=$1
    cat > "$root/pki/openssl.cnf" <<'EOF'
[req]
default_bits = 2048
prompt = no
default_md = sha256
distinguished_name = dn
x509_extensions = v3_leaf

[dn]
CN = localhost

[v3_ca]
basicConstraints = critical,CA:TRUE
keyUsage = critical,keyCertSign,cRLSign
subjectKeyIdentifier = hash
authorityKeyIdentifier = keyid:always

[v3_leaf]
basicConstraints = critical,CA:FALSE
keyUsage = critical,digitalSignature,keyEncipherment
extendedKeyUsage = serverAuth
subjectKeyIdentifier = hash
authorityKeyIdentifier = keyid,issuer
subjectAltName = @san

[san]
DNS.1 = localhost
IP.1 = 127.0.0.1
EOF
}

generate_ca() {
    local root=$1 generation=$2 pki="$root/pki"
    openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 \
        -out "$pki/ca-$generation.key.pem" >/dev/null 2>&1
    openssl req -x509 -new \
        -key "$pki/ca-$generation.key.pem" \
        -sha256 -days 30 \
        -subj "/CN=cert-rotation-lab-ca-$generation" \
        -config "$pki/openssl.cnf" \
        -extensions v3_ca \
        -out "$pki/ca-$generation.pem" >/dev/null 2>&1
}

generate_leaf() {
    local root=$1 generation=$2 node=$3 pki="$root/pki" cert_dir="$root/certs/$node/slot-$generation"
    mkdir -p "$cert_dir"
    openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 \
        -out "$cert_dir/key.pem" >/dev/null 2>&1
    openssl req -new \
        -key "$cert_dir/key.pem" \
        -sha256 \
        -subj "/CN=localhost" \
        -config "$pki/openssl.cnf" \
        -out "$pki/$node-$generation.csr" >/dev/null 2>&1
    openssl x509 -req \
        -in "$pki/$node-$generation.csr" \
        -CA "$pki/ca-$generation.pem" \
        -CAkey "$pki/ca-$generation.key.pem" \
        -CAserial "$pki/ca-$generation.srl" \
        -CAcreateserial \
        -out "$cert_dir/cert.pem" \
        -days 30 -sha256 \
        -extfile "$pki/openssl.cnf" \
        -extensions v3_leaf >/dev/null 2>&1
}

write_nginx_config() {
    local root=$1 node=$2 port=$3 upstream_port=${4:-} trust=${5:-}
    local temp_dir="$root/run/$node"
    mkdir -p "$temp_dir"/{client_body_temp,proxy_temp,fastcgi_temp,scgi_temp,uwsgi_temp,logs}

    if [[ "$node" == "origin" ]]; then
        cat > "$temp_dir/nginx.conf" <<EOF
worker_processes 2;
pid $temp_dir/nginx.pid;
error_log $temp_dir/error.log error;
worker_shutdown_timeout 3s;

events {
    worker_connections 512;
}

http {
    access_log off;
    default_type application/octet-stream;
    ssl_session_cache off;
    ssl_protocols TLSv1.2 TLSv1.3;

    server {
        listen 127.0.0.1:$port ssl;
        server_name localhost;
        ssl_certificate $root/certs/origin/current/cert.pem;
        ssl_certificate_key $root/certs/origin/current/key.pem;
        ssl_protocols TLSv1.2 TLSv1.3;

        location / {
            return 200 "ok\n";
        }
    }
}
EOF
        return 0
    fi

    cat > "$temp_dir/nginx.conf" <<EOF
worker_processes 2;
pid $temp_dir/nginx.pid;
error_log $temp_dir/error.log error;
worker_shutdown_timeout 3s;

events {
    worker_connections 512;
}

http {
    access_log off;
    default_type application/octet-stream;
    ssl_session_cache off;
    ssl_protocols TLSv1.2 TLSv1.3;

    server {
        listen 127.0.0.1:$port ssl;
        server_name localhost;
        ssl_certificate $root/certs/$node/current/cert.pem;
        ssl_certificate_key $root/certs/$node/current/key.pem;
        ssl_protocols TLSv1.2 TLSv1.3;

        location / {
            proxy_pass https://127.0.0.1:$upstream_port;
            proxy_http_version 1.1;
            proxy_set_header Connection "close";
            proxy_ssl_verify on;
            proxy_ssl_verify_depth 2;
            proxy_ssl_trusted_certificate $root/trust/$trust;
            proxy_ssl_server_name on;
            proxy_ssl_name localhost;
            proxy_ssl_protocols TLSv1.2 TLSv1.3;
            proxy_ssl_session_reuse off;
            proxy_connect_timeout 5s;
            proxy_read_timeout 10s;
        }
    }
}
EOF
}

lab_setup() {
    local root=$1
    mkdir -p "$root"/{pki,certs,trust,state,logs,bin,run}
    local ports edge_port mid_port origin_port
    mapfile -t ports < <(allocate_ports)
    edge_port="${EDGE_PORT:-${ports[0]}}"
    mid_port="${MID_PORT:-${ports[1]}}"
    origin_port="${ORIGIN_PORT:-${ports[2]}}"
    cat > "$root/ports.env" <<EOF
EDGE_PORT=$edge_port
MID_PORT=$mid_port
ORIGIN_PORT=$origin_port
EOF

    write_openssl_config "$root"
    generate_ca "$root" a
    generate_ca "$root" b
    for generation in a b; do
        for node in origin mid edge; do
            generate_leaf "$root" "$generation" "$node"
        done
    done

    for node in origin mid edge; do
        ln -sfn slot-a "$root/certs/$node/current"
    done
    cp "$root/pki/ca-a.pem" "$root/trust/client.bundle.pem"
    cp "$root/pki/ca-a.pem" "$root/trust/mid.bundle.pem"
    cp "$root/pki/ca-a.pem" "$root/trust/edge.bundle.pem"
    printf 'a\n' > "$root/state/current-gen"

    printf 'origin\nmid\nedge\n' > "$root/topology.nodes"
    printf 'origin\t%s\ttrust/mid.bundle.pem\tmid\n' "$origin_port" > "$root/topology.links"
    printf 'mid\t%s\ttrust/edge.bundle.pem\tedge\n' "$mid_port" >> "$root/topology.links"
    printf 'edge\t%s\ttrust/client.bundle.pem\t-\n' "$edge_port" >> "$root/topology.links"

    write_nginx_config "$root" origin "$origin_port"
    write_nginx_config "$root" mid "$mid_port" "$origin_port" "mid.bundle.pem"
    write_nginx_config "$root" edge "$edge_port" "$mid_port" "edge.bundle.pem"
    lab_log "initialized $root (edge=$edge_port mid=$mid_port origin=$origin_port)"
}

lab_wait_port() {
    local port=$1 attempts=${2:-80}
    "$PYTHON_BIN" - "$port" "$attempts" <<'PY'
import socket
import sys
import time

port = int(sys.argv[1])
attempts = int(sys.argv[2])
for _ in range(attempts):
    sock = socket.socket()
    sock.settimeout(0.2)
    try:
        sock.connect(("127.0.0.1", port))
        sock.close()
        sys.exit(0)
    except OSError:
        time.sleep(0.1)
    finally:
        try:
            sock.close()
        except OSError:
            pass
sys.exit(1)
PY
}

lab_health() {
    local root=$1 edge_port
    edge_port="$(lab_port "$root" edge)"
    curl -fsS --max-time 5 \
        --cacert "$root/trust/client.bundle.pem" \
        --resolve "localhost:$edge_port:127.0.0.1" \
        "https://localhost:$edge_port/" | grep -qx 'ok'
}

lab_start() {
    local root=$1 node port
    resolve_nginx || { lab_log "nginx binary unavailable"; return 1; }
    for node in origin mid edge; do
        "$NGINX_BIN" -t -p "$root/run/$node/" -c "$root/run/$node/nginx.conf" >/dev/null 2>&1
        "$NGINX_BIN" -p "$root/run/$node/" -c "$root/run/$node/nginx.conf"
        port="$(lab_port "$root" "$node")"
        lab_wait_port "$port" || { lab_log "port $port for $node did not open"; return 1; }
    done
    for _ in $(seq 1 50); do
        if lab_health "$root" >/dev/null 2>&1; then
            lab_log "lab is healthy at $root"
            return 0
        fi
        sleep 0.1
    done
    lab_log "end-to-end health check failed"
    return 1
}

lab_stop() {
    local root=$1 node pid
    [[ -d "$root/run" ]] || return 0
    for node in edge mid origin; do
        if [[ -s "$root/run/$node/nginx.pid" ]]; then
            "$NGINX_BIN" -s quit -p "$root/run/$node/" -c "$root/run/$node/nginx.conf" >/dev/null 2>&1 || true
            pid="$(cat "$root/run/$node/nginx.pid" 2>/dev/null || true)"
            if [[ -n "$pid" ]]; then
                for _ in $(seq 1 30); do
                    kill -0 "$pid" 2>/dev/null || break
                    sleep 0.1
                done
                if kill -0 "$pid" 2>/dev/null; then
                    kill -TERM "$pid" 2>/dev/null || true
                    sleep 0.5
                    kill -KILL "$pid" 2>/dev/null || true
                fi
            fi
        fi
    done
}

lab_reload_node() {
    local root=$1 node=$2 old_pids
    "$NGINX_BIN" -t -p "$root/run/$node/" -c "$root/run/$node/nginx.conf" >/dev/null 2>&1
    old_pids="$(lab_worker_pids "$root" "$node" 2>/dev/null || true)"
    "$NGINX_BIN" -s reload -p "$root/run/$node/" -c "$root/run/$node/nginx.conf"
    lab_wait_workers_drained "$root" "$node" "$old_pids" 8 || true
}

lab_worker_pids() {
    local root=$1 node=$2 pid_file="$root/run/$node/nginx.pid" master
    [[ -s "$pid_file" ]] || return 0
    master="$(cat "$pid_file")"
    ps -eo pid=,ppid=,comm= | awk -v master="$master" '$2 == master && $3 == "nginx" { print $1 }'
}

lab_wait_workers_drained() {
    local root=$1 node=$2 old_pids=${3:-} timeout=${4:-8} deadline pid alive
    [[ -z "$old_pids" ]] && return 0
    deadline=$((SECONDS + timeout))
    while (( SECONDS < deadline )); do
        alive=0
        for pid in $old_pids; do
            kill -0 "$pid" 2>/dev/null && alive=1
        done
        (( alive == 0 )) && return 0
        sleep 0.1
    done
    return 1
}

lab_switch_slot() {
    local root=$1 node=$2 generation=$3
    local link="$root/certs/$node/current"
    local tmp="$root/certs/$node/.current.tmp.$$.$RANDOM"
    ln -s "slot-$generation" "$tmp"
    mv -Tf "$tmp" "$link"
}

lab_set_trust_generation() {
    local root=$1 generation=$2 bundle
    for bundle in client mid edge; do
        cp "$root/pki/ca-$generation.pem" "$root/trust/$bundle.bundle.pem"
    done
    lab_reload_node "$root" mid
    lab_reload_node "$root" edge
}

lab_expand_trust_generations() {
    local root=$1 previous=$2 target=$3 bundle
    for bundle in client mid edge; do
        cat "$root/pki/ca-$previous.pem" "$root/pki/ca-$target.pem" \
            > "$root/trust/$bundle.bundle.pem"
    done
    lab_reload_node "$root" mid
    lab_reload_node "$root" edge
}

wait_for_jsonl_count() {
    local path=$1 minimum=$2
    local timeout=${3:-15}
    local deadline=$((SECONDS + timeout)) count
    while (( SECONDS < deadline )); do
        if [[ -f "$path" ]]; then
            count="$(wc -l < "$path")"
            [[ "$count" -ge "$minimum" ]] && return 0
        fi
        sleep 0.2
    done
    return 1
}
