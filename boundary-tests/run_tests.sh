#!/usr/bin/env bash
#
# Build and run the request-boundary validator tests.
#
# Usage: ./boundary-tests/run_tests.sh
#
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TEST_C="$ROOT/boundary-tests/boundary_core_test.c"
CORE_C="$ROOT/src/http/ngx_http_req_boundary_core.c"
BUILD_DIR="$ROOT/boundary-tests/build"

CC="${CC:-cc}"

mkdir -p "$BUILD_DIR"

run_build() {
    local name="$1"; shift
    local bin="$BUILD_DIR/boundary_test_$name"

    echo "== building $name: $CC $* =="
    "$CC" -std=c11 -D_POSIX_C_SOURCE=200809L \
        -I"$ROOT/src/http" \
        -Wall -Wextra -Wpedantic -Werror \
        "$@" \
        "$TEST_C" "$CORE_C" -pthread -o "$bin"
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

if [ "${BOUNDARY_RUN_ASAN:-1}" = "1" ]; then
    run_build asan -O1 -g -fsanitize=address,undefined \
        -fno-omit-frame-pointer -DBOUNDARY_SKIP_PERF_GATE || rc=1
fi

if [ "${BOUNDARY_RUN_TSAN:-1}" = "1" ]; then
    run_build tsan -O1 -g -fsanitize=thread \
        -fno-omit-frame-pointer -DBOUNDARY_SKIP_PERF_GATE || rc=1
fi

if [ "$rc" -eq 0 ]; then
    echo
    echo "ALL REQUEST BOUNDARY TEST BUILDS PASSED"
else
    echo
    echo "REQUEST BOUNDARY TESTS FAILED (rc=$rc)"
fi

exit "$rc"
