#!/usr/bin/env bash
#
# Build and run gunzip decompression-budget boundary and performance tests.
#
# Usage: ./gunzip-tests/run_tests.sh
#
# Exit code is non-zero if any check fails or the 100 MiB / 50 ms gate is
# violated.
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CORE_H="$ROOT/src/http/modules/ngx_http_gunzip_budget_core.h"
CORE_C="$ROOT/src/http/modules/ngx_http_gunzip_budget_core.c"
TEST_C="$ROOT/gunzip-tests/gunzip_budget_test.c"
BUILD_DIR="$ROOT/gunzip-tests/build"

CC="${CC:-cc}"

mkdir -p "$BUILD_DIR"

run_build() {
    local name="$1"; shift
    local bin="$BUILD_DIR/gunzip_budget_test_$name"

    echo "== building $name: $CC $* =="
    "$CC" -std=c11 -D_POSIX_C_SOURCE=200809L \
        -I"$ROOT/src/http/modules" \
        -Wall -Wextra -Wpedantic -Werror \
        "$@" \
        "$TEST_C" "$CORE_C" -lz -o "$bin"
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

run_build opt -O2 || rc=1
run_build O0 -O0 || rc=1

if [ "${GUNZIP_RUN_ASAN:-1}" = "1" ]; then
    run_build asan -O1 -g -fsanitize=address,undefined \
        -fno-omit-frame-pointer || rc=1
fi

if [ "$rc" -eq 0 ]; then
    echo
    echo "ALL GUNZIP BUDGET TEST BUILDS PASSED"
else
    echo
    echo "GUNZIP BUDGET TESTS FAILED (rc=$rc)"
fi

exit "$rc"
