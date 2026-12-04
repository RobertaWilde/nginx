# HTTP/2 priority-quota tests

This directory contains the validation harnesses for the
connection-stream-priority-quota feature described in
[`../docs/http2_priority_quota.md`](../docs/http2_priority_quota.md).

## Core boundary + performance tests

`pq_core_test.c` compiles the dependency-free engine
(`../src/http/v2/ngx_http_v2_pq_core.c`) directly and covers:

- `[B1]` all priorities identical: strict FIFO sharing, zero preemption;
- `[B2]` streams concurrently reset with scheduling (reset storm +
  event-driven victim removal + slot recycling), also under ASan/UBSan;
- `[B3]` new streams after the connection quota is exhausted (equal/low
  wait, high preempts, resume after drain);
- `[B4]` connection and streams closed simultaneously (remove-all,
  destroy-with-live-rows, slot-scan teardown);
- policy ordering / victim choice / event-buffer cap;
- `[PERF]` 1000 streams scheduled on one connection must stay under 5 ms.

Run:

```sh
./run_tests.sh            # -O2 + -O0 + ASan/UBSan, -Werror
PQ_RUN_ASAN=0 ./run_tests.sh   # skip the sanitizer build
```

The script exits non-zero on any check failure or performance-gate breach.

## End-to-end smoke test

`e2e/smoke.sh` builds on the real `objs/nginx` binary (run `make` first),
starts the stdlib backend `e2e/backend.py` and an nginx config rendered from
`e2e/nginx-pq.conf` (which includes an `upstream` block and the new
directives), then runs curl HTTP/2 traffic and the raw stdlib h2 flood client
`e2e/h2_flood.py`.  It asserts preemption/resume observability in the error
log, `$http2_pq_preempted=1` in the access log, the shutdown summary and a
crash-free run.

```sh
make
./pq-tests/e2e/smoke.sh [/path/to/nginx]
```

Runtime artifacts (`build/`, `e2e/run/`, `e2e/manual/`, `e2e/flood-run*/`,
`e2e/smoke-run*.log`) are generated locally and ignored by git.
