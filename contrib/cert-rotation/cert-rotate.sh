#!/usr/bin/env bash

set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
DEFAULT_NGINX_BIN="${NGINX_BIN:-nginx}"
LOCK_TIMEOUT="${CERT_ROT_LOCK_TIMEOUT:-30}"
DRAIN_TIMEOUT="${CERT_ROT_DRAIN_TIMEOUT:-12}"
PROBE_TIMEOUT="${CERT_ROT_PROBE_TIMEOUT:-8}"

log() {
    printf '%s cert-rotate: %s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$*" >&2
}

fail() {
    log "ERROR: $*"
    exit 1
}

usage() {
    cat <<'EOF'
Usage: cert-rotate.sh <command> [options]

Commands:
  rotate     Perform one trust-first, slot-based rotation.
  rollback   Restore the most recent backup, or the backup named by --backup.
  status     Show the current generation, slot pointers, and last backup.

Rotate options:
  --root DIR        Lab or deployment state root containing topology files.
  --to GEN          Target certificate generation, for example a or b.
  --nginx PATH      nginx binary or test wrapper.
  --lock-timeout S  Wait for the global rotation lock (default: 30).
  --drain-timeout S Wait for old nginx workers to exit (default: 12).

Rollback options:
  --root DIR        State root.
  --backup DIR      Backup directory created by a failed rotation.

The root must contain:
  topology.nodes   One serving node per line, ordered from origin to edge.
  topology.links   TSV: node, listen port, trust bundle, reload nginx node.
  pki/ca-GEN.pem   CA certificate for generation GEN.
  certs/NODE/slot-GEN/{cert.pem,key.pem}
  run/NODE/nginx.conf
EOF
}

ROOT=""
NGINX_BIN="$DEFAULT_NGINX_BIN"
PKI=""
CERTS=""
RUN_DIR=""
TRUST_DIR=""
STATE_DIR=""
BACKUP_DIR=""
NODES=()
LINK_NODE=()
LINK_PORT=()
LINK_TRUST=()
LINK_RELOAD=()

load_topology() {
    [[ -f "$ROOT/topology.nodes" ]] || fail "missing $ROOT/topology.nodes"
    [[ -f "$ROOT/topology.links" ]] || fail "missing $ROOT/topology.links"

    NODES=()
    while IFS= read -r line || [[ -n "$line" ]]; do
        line="${line%$'\r'}"
        [[ -z "$line" || "$line" == \#* ]] && continue
        NODES+=("$line")
    done < "$ROOT/topology.nodes"

    LINK_NODE=()
    LINK_PORT=()
    LINK_TRUST=()
    LINK_RELOAD=()
    while IFS=$'\t' read -r node port trust reload || [[ -n "${node:-}" ]]; do
        node="${node%$'\r'}"
        [[ -z "${node:-}" || "$node" == \#* ]] && continue
        LINK_NODE+=("$node")
        LINK_PORT+=("$port")
        LINK_TRUST+=("$trust")
        LINK_RELOAD+=("$reload")
    done < "$ROOT/topology.links"

    [[ ${#NODES[@]} -gt 0 ]] || fail "topology.nodes has no nodes"
    [[ ${#LINK_NODE[@]} -gt 0 ]] || fail "topology.links has no links"
}

init_paths() {
    PKI="$ROOT/pki"
    CERTS="$ROOT/certs"
    RUN_DIR="$ROOT/run"
    TRUST_DIR="$ROOT/trust"
    STATE_DIR="$ROOT/state"
    BACKUP_DIR="$STATE_DIR/backups"
    mkdir -p "$STATE_DIR" "$BACKUP_DIR"
}

current_generation() {
    if [[ -s "$STATE_DIR/current-gen" ]]; then
        tr -d '[:space:]' < "$STATE_DIR/current-gen"
    else
        echo a
    fi
}

acquire_lock() {
    exec 9>"$STATE_DIR/rotation.lock"
    flock -w "$LOCK_TIMEOUT" 9 || fail "timed out waiting for rotation lock"
}

atomic_symlink() {
    local target=$1 link=$2 tmp
    tmp="${link}.tmp.$$.$RANDOM"
    ln -s -- "$target" "$tmp"
    mv -Tf -- "$tmp" "$link"
}

write_atomic() {
    local destination=$1 content=$2 tmp
    tmp="$(mktemp "$(dirname -- "$destination")/.state.XXXXXX")"
    printf '%s\n' "$content" > "$tmp"
    mv -f -- "$tmp" "$destination"
}

install_bundle() {
    local destination=$1
    shift
    local tmp
    tmp="$(mktemp "$(dirname -- "$destination")/.bundle.XXXXXX")"
    cat "$@" > "$tmp"
    chmod 0644 "$tmp"
    mv -f -- "$tmp" "$destination"
}

link_index_for_node() {
    local node=$1 index
    for index in "${!LINK_NODE[@]}"; do
        if [[ "${LINK_NODE[$index]}" == "$node" ]]; then
            echo "$index"
            return 0
        fi
    done
    return 1
}

nginx_test() {
    local node=$1 output
    output=$("$NGINX_BIN" -t -p "$RUN_DIR/$node/" -c "$RUN_DIR/$node/nginx.conf" 2>&1) || {
        printf '%s\n' "$output" >&2
        return 1
    }
}

master_pid() {
    local node=$1 pid_file="$RUN_DIR/$node/nginx.pid"
    [[ -s "$pid_file" ]] || return 1
    cat "$pid_file"
}

worker_pids() {
    local node=$1 master
    master="$(master_pid "$node" 2>/dev/null || true)"
    [[ -n "$master" ]] || return 0
    ps -eo pid=,ppid=,comm= | awk -v master="$master" '$2 == master && $3 == "nginx" { print $1 }'
}

wait_workers_drained() {
    local node=$1 old_pids=${2:-} strict=${3:-0} pid deadline alive
    [[ -z "$old_pids" ]] && return 0
    deadline=$((SECONDS + DRAIN_TIMEOUT))
    while (( SECONDS < deadline )); do
        alive=0
        for pid in $old_pids; do
            if kill -0 "$pid" 2>/dev/null; then
                alive=1
            fi
        done
        (( alive == 0 )) && return 0
        sleep 0.2
    done
    if [[ "$strict" == "1" ]]; then
        log "ERROR: old workers for $node remained after ${DRAIN_TIMEOUT}s"
        return 1
    fi
    log "WARNING: old workers for $node remained after ${DRAIN_TIMEOUT}s"
}

nginx_reload() {
    local node=$1 old_pids=${2:-} strict=${3:-0} output
    nginx_test "$node" || return 1
    if ! output=$("$NGINX_BIN" -s reload -p "$RUN_DIR/$node/" -c "$RUN_DIR/$node/nginx.conf" 2>&1); then
        printf '%s\n' "$output" >&2
        return 1
    fi
    wait_workers_drained "$node" "$old_pids" "$strict"
}

probe_tls() {
    local port=$1 cafile=$2 expected_issuer=${3:-} output verify_line certificate issuer
    output=$(timeout "$PROBE_TIMEOUT" openssl s_client \
        -connect "127.0.0.1:$port" \
        -servername localhost \
        -CAfile "$cafile" \
        -showcerts </dev/null 2>&1) || {
        printf '%s\n' "$output" | tail -20 >&2
        return 1
    }
    verify_line=$(printf '%s\n' "$output" | grep 'Verify return code:' | tail -1 || true)
    [[ "$verify_line" == *'Verify return code: 0 (ok)'* ]] || {
        printf '%s\n' "$output" | tail -30 >&2
        return 1
    }
    if [[ -n "$expected_issuer" ]]; then
        certificate=$(awk '
            /BEGIN CERTIFICATE/ { active = 1 }
            active { print }
            /END CERTIFICATE/ { if (active) exit }
        ' <<<"$output")
        issuer=$(printf '%s' "$certificate" | openssl x509 -noout -issuer 2>/dev/null || true)
        [[ "$issuer" == *"$expected_issuer"* ]] || {
            log "unexpected issuer for port $port: $issuer (expected *$expected_issuer*)"
            return 1
        }
    fi
}

probe_link() {
    local index=$1 generation=$2
    probe_tls "${LINK_PORT[$index]}" "$ROOT/${LINK_TRUST[$index]}" "ca-$generation"
}

health_http() {
    local edge_index
    edge_index="$(link_index_for_node edge)"
    curl -fsS --max-time "$PROBE_TIMEOUT" \
        --cacert "$ROOT/trust/client.bundle.pem" \
        --resolve "localhost:${LINK_PORT[$edge_index]}:127.0.0.1" \
        "https://localhost:${LINK_PORT[$edge_index]}/" | grep -qx 'ok'
}

validate_generation() {
    local generation=$1 ca cert key cert_hash key_hash node
    ca="$PKI/ca-$generation.pem"
    [[ -s "$ca" ]] || { log "missing CA certificate: $ca"; return 1; }
    openssl x509 -in "$ca" -noout >/dev/null 2>&1 || { log "invalid CA certificate: $ca"; return 1; }

    for node in "${NODES[@]}"; do
        cert="$CERTS/$node/slot-$generation/cert.pem"
        key="$CERTS/$node/slot-$generation/key.pem"
        [[ -s "$cert" ]] || { log "missing certificate: $cert"; return 1; }
        [[ -s "$key" ]] || { log "missing private key: $key"; return 1; }

        openssl x509 -in "$cert" -noout -checkend 3600 >/dev/null 2>&1 || {
            log "certificate is invalid or expires within one hour: $cert"
            return 1
        }
        cert_hash=$(openssl x509 -in "$cert" -noout -pubkey 2>/dev/null |
            openssl pkey -pubin -outform DER 2>/dev/null | sha256sum | awk '{print $1}')
        key_hash=$(openssl pkey -in "$key" -pubout -outform DER 2>/dev/null |
            sha256sum | awk '{print $1}')
        [[ -n "$cert_hash" && -n "$key_hash" && "$cert_hash" == "$key_hash" ]] || {
            log "certificate/key pair mismatch for $node slot-$generation"
            return 1
        }
        openssl verify -CAfile "$ca" "$cert" >/dev/null 2>&1 || {
            log "certificate for $node slot-$generation is not trusted by $ca"
            return 1
        }
    done
}

create_backup() {
    local previous=$1 target=$2 run_id backup node index trust_rel
    run_id="$(date +%Y%m%d%H%M%S)-$$-$RANDOM"
    backup="$BACKUP_DIR/$run_id"
    mkdir -p "$backup/symlinks" "$backup/trust"
    printf '%s\n' "$previous" > "$backup/prev-gen"
    printf '%s\n' "$target" > "$backup/target-gen"

    for node in "${NODES[@]}"; do
        if [[ -L "$CERTS/$node/current" ]]; then
            readlink "$CERTS/$node/current" > "$backup/symlinks/$node"
        else
            printf 'slot-%s\n' "$previous" > "$backup/symlinks/$node"
        fi
    done
    for index in "${!LINK_TRUST[@]}"; do
        trust_rel="${LINK_TRUST[$index]}"
        cp "$ROOT/$trust_rel" "$backup/trust/$(basename "$trust_rel")"
    done
    write_atomic "$STATE_DIR/last-backup" "$backup"
    echo "$backup"
}

restore_backup() {
    local backup=$1 previous node saved index trust_rel
    [[ -d "$backup" ]] || fail "backup directory does not exist: $backup"
    previous="$(tr -d '[:space:]' < "$backup/prev-gen")"

    for node in "${NODES[@]}"; do
        saved="$(tr -d '[:space:]' < "$backup/symlinks/$node")"
        atomic_symlink "$saved" "$CERTS/$node/current"
    done
    for index in "${!LINK_TRUST[@]}"; do
        trust_rel="${LINK_TRUST[$index]}"
        install_bundle "$ROOT/$trust_rel" "$backup/trust/$(basename "$trust_rel")"
    done

    for node in "${NODES[@]}"; do
        if ! nginx_reload "$node" "" 0; then
            log "WARNING: rollback reload failed for $node; running workers may still hold the previous configuration"
        fi
    done

    write_atomic "$STATE_DIR/current-gen" "$previous"
    for index in "${!LINK_NODE[@]}"; do
        probe_link "$index" "$previous" || {
            log "rollback link probe failed for ${LINK_NODE[$index]}"
            return 1
        }
    done
    health_http || {
        log "rollback end-to-end health check failed"
        return 1
    }
    log "rollback complete; restored generation $previous from $backup"
}

expand_trust() {
    local previous=$1 target=$2 index reload_node old_pids
    for index in "${!LINK_NODE[@]}"; do
        install_bundle "$ROOT/${LINK_TRUST[$index]}" \
            "$PKI/ca-$previous.pem" "$PKI/ca-$target.pem"
        log "trust expanded: ${LINK_TRUST[$index]##*/} += ca-$target"

        reload_node="${LINK_RELOAD[$index]}"
        if [[ "$reload_node" != "-" ]]; then
            old_pids="$(worker_pids "$reload_node" 2>/dev/null || true)"
            nginx_reload "$reload_node" "$old_pids" 1 || return 1
        fi
        probe_link "$index" "$previous" || return 1
    done
    health_http || return 1
}

switch_node() {
    local node=$1 target=$2 index old_pids
    index="$(link_index_for_node "$node")"
    log "rotating $node to slot-$target"
    atomic_symlink "slot-$target" "$CERTS/$node/current"

    old_pids="$(worker_pids "$node" 2>/dev/null || true)"
    nginx_reload "$node" "$old_pids" 0 || return 1
    probe_link "$index" "$target" || return 1
    log "$node rotated to slot-$target"
}

contract_trust() {
    local target=$1 index reload_node old_pids
    for index in "${!LINK_NODE[@]}"; do
        install_bundle "$ROOT/${LINK_TRUST[$index]}" "$PKI/ca-$target.pem"
        log "trust contracted to: $PKI/ca-$target.pem"

        reload_node="${LINK_RELOAD[$index]}"
        if [[ "$reload_node" != "-" ]]; then
            old_pids="$(worker_pids "$reload_node" 2>/dev/null || true)"
            nginx_reload "$reload_node" "$old_pids" 0 || return 1
        fi
        probe_link "$index" "$target" || return 1
    done
    health_http || return 1
}

append_audit() {
    local previous=$1 target=$2 status=$3 elapsed=$4 backup=$5
    printf '%s\t%s\t%s\t%s\t%s\t%s\n' \
        "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$previous" "$target" "$status" "$elapsed" "$backup" \
        >> "$STATE_DIR/rotation-audit.tsv"
}

perform_rotation() {
    local target=$1 previous backup started elapsed
    previous="$(current_generation)"
    if [[ "$previous" == "$target" ]]; then
        log "current generation is already $target; nothing to rotate"
        return 0
    fi

    validate_generation "$target" || return 1
    backup="$(create_backup "$previous" "$target")"
    started=$SECONDS
    log "rotation $previous -> $target started (backup $backup)"

    if ! expand_trust "$previous" "$target" \
        || ! switch_node origin "$target" \
        || ! switch_node mid "$target" \
        || ! switch_node edge "$target" \
        || ! contract_trust "$target"; then
        elapsed=$((SECONDS - started))
        log "rotation $previous -> $target failed after ${elapsed}s"
        append_audit "$previous" "$target" failed "$elapsed" "$backup"
        restore_backup "$backup" || return 1
        append_audit "$previous" "$target" rolled_back "$elapsed" "$backup"
        return 1
    fi

    write_atomic "$STATE_DIR/current-gen" "$target"
    elapsed=$((SECONDS - started))
    append_audit "$previous" "$target" success "$elapsed" "$backup"
    log "rotation $previous -> $target complete in ${elapsed}s"
}

cmd_rotate() {
    local target="" nginx_bin="$DEFAULT_NGINX_BIN"
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --root)
                [[ $# -ge 2 ]] || fail "--root requires a value"
                ROOT=$2; shift 2 ;;
            --to)
                [[ $# -ge 2 ]] || fail "--to requires a value"
                target=$2; shift 2 ;;
            --nginx)
                [[ $# -ge 2 ]] || fail "--nginx requires a value"
                nginx_bin=$2; shift 2 ;;
            --lock-timeout)
                [[ $# -ge 2 ]] || fail "--lock-timeout requires a value"
                LOCK_TIMEOUT=$2; shift 2 ;;
            --drain-timeout)
                [[ $# -ge 2 ]] || fail "--drain-timeout requires a value"
                DRAIN_TIMEOUT=$2; shift 2 ;;
            -h|--help)
                usage
                return 0 ;;
            *)
                fail "unknown rotate option: $1" ;;
        esac
    done
    [[ -n "$ROOT" && -n "$target" ]] || { usage; fail "--root and --to are required"; }
    ROOT="$(cd -- "$ROOT" && pwd)"
    NGINX_BIN="$nginx_bin"
    load_topology
    init_paths
    acquire_lock
    perform_rotation "$target"
}

cmd_rollback() {
    local backup=""
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --root)
                [[ $# -ge 2 ]] || fail "--root requires a value"
                ROOT=$2; shift 2 ;;
            --backup)
                [[ $# -ge 2 ]] || fail "--backup requires a value"
                backup=$2; shift 2 ;;
            -h|--help)
                usage
                return 0 ;;
            *)
                fail "unknown rollback option: $1" ;;
        esac
    done
    [[ -n "$ROOT" ]] || { usage; fail "--root is required"; }
    ROOT="$(cd -- "$ROOT" && pwd)"
    load_topology
    init_paths
    acquire_lock
    if [[ -z "$backup" ]]; then
        backup="$(cat "$STATE_DIR/last-backup" 2>/dev/null || true)"
    fi
    [[ -n "$backup" && -d "$backup" ]] || fail "no rollback backup found"
    restore_backup "$backup"
}

cmd_status() {
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --root)
                [[ $# -ge 2 ]] || fail "--root requires a value"
                ROOT=$2; shift 2 ;;
            -h|--help)
                usage
                return 0 ;;
            *)
                fail "unknown status option: $1" ;;
        esac
    done
    [[ -n "$ROOT" ]] || { usage; fail "--root is required"; }
    ROOT="$(cd -- "$ROOT" && pwd)"
    load_topology
    init_paths
    printf 'root=%s\n' "$ROOT"
    printf 'generation=%s\n' "$(current_generation)"
    for node in "${NODES[@]}"; do
        printf 'slot.%s=%s\n' "$node" "$(readlink "$CERTS/$node/current" 2>/dev/null || echo missing)"
    done
    printf 'last_backup=%s\n' "$(cat "$STATE_DIR/last-backup" 2>/dev/null || echo none)"
    if [[ -f "$STATE_DIR/rotation-audit.tsv" ]]; then
        tail -10 "$STATE_DIR/rotation-audit.tsv"
    fi
}

main() {
    [[ $# -gt 0 ]] || { usage; exit 2; }
    local command=$1
    shift
    case "$command" in
        rotate) cmd_rotate "$@" ;;
        rollback) cmd_rollback "$@" ;;
        status) cmd_status "$@" ;;
        -h|--help|help) usage ;;
        *) fail "unknown command: $command" ;;
    esac
}

main "$@"
