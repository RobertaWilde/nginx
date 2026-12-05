# HPACK per-connection dynamic-table tests

This directory validates the per-connection HPACK dynamic-table core in
[`../src/http/v2/ngx_http_v2_hpack_core.c`](../src/http/v2/ngx_http_v2_hpack_core.c).

The core keeps an explicit `entry - sequence - size` index.  Each successful
insertion is assigned a monotonically increasing sequence number; a decode
validates that number against both the newest insertion and the eviction
watermark before any stored bytes are exposed.  A table instance belongs to
exactly one HTTP/2 connection, so entries from one connection are never
visible through another connection's table.

`hpack_core_test.c` covers:

- `[B1]` sequence/index out of range, including `UINT32_MAX`;
- `[B2]` reference to an entry after it has been evicted;
- `[B3]` FIFO eviction after the table is full, plus oversized-entry clearing;
- `[B4]` empty-table decode and dynamic-table size updates;
- `[ISO]` two independent per-connection tables;
- `[CAP]` hard capacity limit and ring-buffer wrap correctness;
- `[PERF]` 10000 decodes on one connection within 20 ms.

Run:

```sh
./run_tests.sh              # -O2 + -O0 + ASan/UBSan, -Werror
HPACK_RUN_ASAN=0 ./run_tests.sh   # skip the sanitizer build
```

## End-to-end isolation smoke test

After building the real `objs/nginx`, run:

```sh
./e2e/smoke.sh [/path/to/nginx]
```

The raw HTTP/2 client inserts `x-secret: alice` with incremental indexing on
one connection, reuses dynamic index 62 from a second stream on that
connection, then verifies that a new connection referencing index 62 is
closed with `COMPRESSION_ERROR`.  It also verifies that dynamic index 63
after a single insertion is rejected on the original connection.
