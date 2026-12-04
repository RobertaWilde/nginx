#!/usr/bin/env bash
#
# Build and run the HTTP/2 priority-quota core boundary + performance tests.
#
# Usage: ./pq-tests/run_tests.sh [--asan]
#
# Exit code is non-zero if any check fails or the 5 ms/1000-stream gate
# is violated.
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CORE_H="$ROOT/src/http/v2/ngx_http_v2_pq_core.h"
CORE_C="$ROOT/src/http/v2/ngx_http_v2_pq_core.c"
TEST_C="$ROOT/pq-tests/pq_core_test.c"
BUILD_DIR="$ROOT/pq-tests/build"

CC="${CC:-cc}"

mkdir -p "$BUILD_DIR"

run_build() {
    local name="$1"; shift
    local bin="$BUILD_DIR/pq_core_test_$name"

    echo "== building $name: $CC $* =="
    "$CC" -std=c11 -D_POSIX_C_SOURCE=200809L \
        -I"$ROOT/src/http/v2" \
        -Wall -Wextra -Wpedantic -Werror \
        "$@" \
        "$TEST_C" "$CORE_C" -o "$bin"
    local rc=$?
    if [ $rc -ne 0 ]; then
        echo "BUILD ($name) FAILED"
        return $rc
    fi

    echo "== running $name =="
    "$bin"
    return $?
}

rc=0

# Optimized build: the performance gate is measured here.
run_build opt -O2 || rc=1

# Unoptimized build: proves the algorithm has enough margin even at -O0.
run_build O0 -O0 || rc=1

# Sanitizer build: catches reset/close lifetime bugs (B2/B4).
if [ "${1:-}" = "--asan" ] || [ "${PQ_RUN_ASAN:-1}" = "1" ]; then
    run_build asan -O1 -g -fsanitize=address,undefined \
        -fno-omit-frame-pointer || rc=1
fi

if [ "$rc" -eq 0 ]; then
    echo
    echo "ALL PQ TEST BUILDS PASSED"
else
    echo
    echo "PQ TESTS FAILED (rc=$rc)"
fi

exit "$rc"
