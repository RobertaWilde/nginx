# HTTP/2 Stream Priority Quota and Preemption

## Problem

A client can open a large number of low-priority HTTP/2 streams on one
connection and keep the server's output scheduling occupied, so that normal
(higher-priority) requests wait for resources.  nginx already orders output
frames by RFC 9218 urgency (`ngx_http_v2_stream_precedes()`), but ordering
alone does not bound how much scheduling quota a flood of low-priority
streams can hold, and there is no per-connection quota ledger, no preemption
of already-admitted low-priority streams, and no dedicated observability for
preempted streams.

This change adds a connection-scoped priority quota table with deterministic
preemption, observability (error log + access-log variable + shutdown
counters), and configuration directives.  It is implemented entirely in the
HTTP/2 layer in front of the existing request/upstream pipeline; `proxy_pass`,
upstream blocks, load balancing and all other modules are untouched.

## Structure: the connection - stream - priority - quota table

The engine is a dependency-free C core:

- `src/http/v2/ngx_http_v2_pq_core.h`
- `src/http/v2/ngx_http_v2_pq_core.c`

The nginx lifecycle glue is:

- `src/http/v2/ngx_http_v2_pq.h`
- `src/http/v2/ngx_http_v2_pq.c`

The table is explicitly three levels:

| Level | Type | Role |
| --- | --- | --- |
| Connection | `ngx_http_v2_pq_table_t` (one per HTTP/2 connection, `h2c->pq`) | Owns the single connection-wide quota bucket `quota_total` / `quota_used` and all counters |
| Stream | `ngx_http_v2_pq_row_t` (one row per stream, keyed by stream id, hash + 8 urgency FIFO buckets + slot free list) | Carries `sid`, `urgency` (RFC 9218, 0 highest .. 7 lowest), state and the quota tag `grant` |
| Priority / quota | `row->urgency` and `row->grant` / `row->demand` | Priority drives ordering and victim choice; quota is accounted against the connection bucket |

**Quota is deducted only at connection granularity.**  There is no per-stream
spendable balance: every grant is a reservation tag added to
`table->quota_used` through the scheduler, and every preemption/refund
returns the tag to the same connection bucket.  The per-row `grant` is the
portion of the connection deduction tagged to that stream; `charged` is
cumulative metering only.  `ngx_http_v2_pq_table_check()` verifies the
invariants `quota_used == sum(row.grant)` and `quota_used <= quota_total`
after every nginx-driven pass (a violation is logged as `[alert]` but never
takes the connection down; the gate fails open).

The table is created in `ngx_http_v2_pq_init()` from the server
configuration, rows are attached in `ngx_http_v2_run_request()` after the
`Priority` header / buffered `PRIORITY_UPDATE` has been applied, reprioritized
on priority changes, and removed in `ngx_http_v2_close_stream()` for every
teardown path (normal completion, client RST, timeout, connection
finalization).  The core table is freed by a connection-pool cleanup handler
which also emits the summary counters.

## Scheduling and preemption semantics

A scheduling pass (`ngx_http_v2_pq_table_schedule()`) visits rows from
urgency 0 to 7, FIFO within an urgency (registration sequence).  Each row's
grant is reconciled to its demand (queued response bytes plus a one-credit
baseline so a parked stream stays reschedulable).  When the connection bucket
cannot cover a higher-priority candidate, the scheduler preempts the
lowest-priority quota holders:

- only holders with a **strictly lower priority** (`victim.urgency >
  winner.urgency`) are eligible;
- victim order is lowest priority first, then largest reclaimable grant,
  then oldest registration (fully deterministic);
- a victim's whole grant is returned to the connection bucket, the row is
  marked preempted and its `preempts` counter increments;
- the winner is granted from the reclaimed quota; a stream that recovers in a
  later pass emits a resume event and its fake connection write event is
  posted so response production continues.

Boundary behavior:

- **All priorities equal:** no preemption ever occurs; streams share the
  connection quota in strict FIFO order and excess streams wait.
- **Streams reset concurrently:** row removal is idempotent, releases the
  tagged grant, unlinks hash/bucket chains and recycles the slot; passes are
  safe against removal between passes (the standalone stress test hammers
  interleaved add/schedule/remove under ASan/UBSan).
- **New streams after quota exhausted:** an equal/lower-priority newcomer
  waits without over-deducting the connection bucket; a higher-priority
  newcomer preempts lower holders.
- **Connection and stream close together:** removing all rows then
  destroying the table, destroying with live rows (pool cleanup), and
  slot-array-scan teardown are all covered.

The output-path gate `ngx_http_v2_pq_runnable()` is consulted in
`ngx_http_v2_handle_stream()` before posting a stream's write event: a row
parked with zero grant (`WAITING`/`PREEMPTED`) is not woken to produce more
frames, which applies back-pressure to the upstream response path without
altering the existing frame queue or flow-control logic.  Already-queued
frames still drain normally.  When the scheduler resumes a row, the glue
posts the same fake-connection write event used by the stock v2 filter.

## Configuration

Both directives are valid in `http` and `server` context (and merge across
server blocks like the other `http2_*` directives).

```nginx
http {
    # Connection-wide quota budget in bytes used by the priority scheduler.
    # Default: 1m (1 MiB).  Set to 0 to disable the subsystem entirely.
    http2_priority_quota  64k;

    # on (default): enforce the quota gate and preemption.
    # off: evaluate and log policy decisions only (observe-only), never gate.
    http2_priority_preempt on;

    server {
        listen 127.0.0.1:443 ssl http2;
        ...

        # Existing upstream configuration is fully compatible.
        location / {
            proxy_pass http://backend;
        }
    }
}
```

The per-connection table capacity is derived from
`http2_max_concurrent_streams` (`concurrent_streams + 64`, capped at 65536),
so the table tracks exactly the streams nginx admits.

## Observability

- Error log lines use the stable prefix `http2 priority quota:`:
  - `... enabled: quota=... bytes, table_capacity=..., preemption=on|observe-only`
  - `[warn] ... preempted stream <sid> (urgency <u>) by stream <sid>
    (urgency <u>); reclaimed <n> quota bytes; victim preemptions now <n>`
  - `[info] ... resumed stream <sid> (urgency <u>) after preemption;
    granted <n> quota bytes`
  - `[info] ... summary: live_streams=..., passes=..., preemptions=...,
    resumes=..., quota_exhausted_passes=...` at connection teardown.
- New access-log variable `$http2_pq_preempted` is `1` for a request whose
  stream was selected as a preemption victim at least once and `0` otherwise,
  so it can be added to any `log_format`:

  ```nginx
  log_format pq '$remote_addr "$request" status=$status '
               'pq_preempted=$http2_pq_preempted rt=$request_time';
  access_log /var/log/nginx/access.log pq;
  ```
- `ngx_log_debug` lines (`NGX_LOG_DEBUG_HTTP`) report per-pass candidates /
  granted / waiting / preempted counts and ledger usage.

## Compatibility with upstream configuration

The feature hooks only the HTTP/2 output scheduling and lifecycle.  It does
not change request parsing, upstream selection, proxy/ fastcgi/ grpc
behavior, SSL, or the existing HTTP/2 flow-control and priority ordering.
All new behavior is behind configuration with conservative defaults and
fails open if the table is unavailable; setting
`http2_priority_quota 0;` restores the exact stock scheduling path (the
table is not even created).

## Testing and performance

- Boundary / unit / performance harness (no nginx event loop needed;
  compiles the pure core directly):

  ```sh
  ./pq-tests/run_tests.sh
  ```

  It builds with `-Wall -Wextra -Wpedantic -Werror` at `-O2` and `-O0`, plus
  an AddressSanitizer + UndefinedBehaviorSanitizer build, and covers the four
  required boundaries plus the 1000-stream / 5 ms gate.  Measured on the
  reference container (gcc 15, `-O2`): a 1000-stream scheduling pass is
  ~0.003 ms typical / ~0.01 ms worst for mixed priorities; a contested pass
  that preempts 100 holders is ~0.2 ms; all far below the 5 ms threshold.
- End-to-end smoke test (builds nothing itself; uses `objs/nginx`):

  ```sh
  make
  ./pq-tests/e2e/smoke.sh
  ```

  It starts a stdlib upstream backend and nginx with an `upstream` block,
  checks basic h2 serving and the `$http2_pq_preempted` variable, runs a
  200-stream curl `--parallel` flood, and drives a deterministic raw-h2
  client (`pq-tests/e2e/h2_flood.py`) that opens 64 `u=7` streams with a
  deep backlog and one `u=0` stream, then asserts preemption/resume log
  events, access-log markers, the shutdown summary and absence of crashes.
