/*
 * Standalone correctness, boundary and performance harness for the
 * HTTP/2 connection-stream-priority-quota engine.
 *
 * Build/run:  ./pq-tests/run_tests.sh
 *
 * Covers the four required boundary cases one by one:
 *   B1  all streams have identical priority (strict FIFO, no preemption)
 *   B2  streams are reset concurrently with scheduling (reset storm)
 *   B3  new streams arrive after the connection quota is exhausted
 *   B4  connection and streams close simultaneously
 * plus the performance gate: scheduling 1000 streams on one connection
 * must stay under 5 ms.
 */

#define _POSIX_C_SOURCE 200809L

#include "ngx_http_v2_pq_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>


static unsigned long g_checks;
static unsigned long g_failures;

#define CHECK(cond, ...)                                                     \
    do {                                                                     \
        g_checks++;                                                          \
        if (!(cond)) {                                                       \
            g_failures++;                                                    \
            printf("  FAIL %s:%d: ", __FILE__, __LINE__);                   \
            printf(__VA_ARGS__);                                             \
            printf("\n");                                                    \
        }                                                                    \
    } while (0)

#define CHECK_RC(rc, what)                                                    \
    do {                                                                     \
        int _rc = (rc);                                                      \
        g_checks++;                                                          \
        if (_rc != 0) {                                                      \
            g_failures++;                                                    \
            printf("  FAIL %s:%d: %s returned %d\n", __FILE__, __LINE__,    \
                   what, _rc);                                               \
        }                                                                    \
    } while (0)

#define CHECK_RCF(rc, fmt, ...)                                               \
    do {                                                                     \
        int _rc = (rc);                                                      \
        g_checks++;                                                          \
        if (_rc != 0) {                                                      \
            g_failures++;                                                    \
            printf("  FAIL %s:%d: %s rc=%d: ", __FILE__, __LINE__, #rc,      \
                   _rc);                                                     \
            printf(fmt, __VA_ARGS__);                                        \
            printf("\n");                                                    \
        }                                                                    \
    } while (0)


static uint64_t
now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);

    return (uint64_t) ts.tv_sec * 1000000000ull + (uint64_t) ts.tv_nsec;
}


static uint32_t
lcg(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return *state;
}


/* ------------------------------------------------------------------ */
/* B1: every stream has the same priority                              */
/* ------------------------------------------------------------------ */

static void
test_all_equal_priority(void)
{
    ngx_http_v2_pq_table_t    *t;
    ngx_http_v2_pq_result_t     res;
    ngx_http_v2_pq_event_t      ev[2048];
    ngx_http_v2_pq_row_t       *row;
    uint32_t                    i;
    uint64_t                    t0, elapsed;

    printf("[B1] all priorities equal: FIFO sharing, zero preemption\n");

    /* Enough quota for all 1000 streams. */
    t = ngx_http_v2_pq_table_create(1, 1024, 1000 * 100);
    CHECK(t != NULL, "table create");

    for (i = 0; i < 1000; i++) {
        row = ngx_http_v2_pq_stream_add(t, 2 * i + 1, 3, 0);
        CHECK(row != NULL, "add stream %u", i);
        ngx_http_v2_pq_stream_demand(t, 2 * i + 1, 100);
    }

    t0 = now_ns();
    (void) ngx_http_v2_pq_table_schedule(t, 0, &res, ev,
                                         sizeof(ev) / sizeof(ev[0]));
    elapsed = now_ns() - t0;

    CHECK_RC(ngx_http_v2_pq_table_check(t), "invariant after full grant");
    CHECK(res.granted_rows == 1000, "granted=%u want 1000", res.granted_rows);
    CHECK(res.waiting_rows == 0, "waiting=%u", res.waiting_rows);
    CHECK(res.preempted_rows == 0, "preempted=%u", res.preempted_rows);
    CHECK(res.event_total == 0, "events=%u", res.event_total);
    CHECK(t->preempt_events == 0, "counter preempt=%u",
          (unsigned) t->preempt_events);
    CHECK(t->quota_used == 100000, "quota_used=%llu",
          (unsigned long long) t->quota_used);

    for (i = 0; i < 1000; i++) {
        row = ngx_http_v2_pq_stream_find(t, 2 * i + 1);
        CHECK(row != NULL && row->grant == 100, "row %u grant", i);
    }

    printf("     full-pass 1000 streams: %.3f ms\n", elapsed / 1e6);
    ngx_http_v2_pq_table_destroy(t);

    /* Tight quota: exactly half the demand can be served, no preemption
     * among equal-priority peers; registration order decides FIFO. */
    t = ngx_http_v2_pq_table_create(1, 1024, 500 * 100);
    CHECK(t != NULL, "table create tight");

    for (i = 0; i < 1000; i++) {
        ngx_http_v2_pq_stream_add(t, 2 * i + 1, 3, 0);
        ngx_http_v2_pq_stream_demand(t, 2 * i + 1, 100);
    }

    (void) ngx_http_v2_pq_table_schedule(t, 0, &res, ev,
                                         sizeof(ev) / sizeof(ev[0]));

    CHECK_RC(ngx_http_v2_pq_table_check(t), "invariant tight");
    CHECK(t->preempt_events == 0, "equal priorities must not preempt");
    CHECK(res.event_total == 0, "no events under equal contention");
    CHECK(t->quota_used == 50000, "quota fully used=%llu",
          (unsigned long long) t->quota_used);
    CHECK(res.granted_rows == 500, "granted=%u", res.granted_rows);
    CHECK(res.waiting_rows == 500, "waiting=%u", res.waiting_rows);

    for (i = 0; i < 1000; i++) {
        row = ngx_http_v2_pq_stream_find(t, 2 * i + 1);
        if (i < 500) {
            CHECK(row->grant == 100 && row->state
                  == NGX_HTTP_V2_PQ_ROW_GRANTED,
                  "FIFO winner %u grant=%llu state=%u", i,
                  (unsigned long long) row->grant, row->state);
        } else {
            CHECK(row->grant == 0 && row->state
                  == NGX_HTTP_V2_PQ_ROW_WAITING,
                  "FIFO loser %u grant=%llu state=%u", i,
                  (unsigned long long) row->grant, row->state);
        }
    }

    ngx_http_v2_pq_table_destroy(t);
}


/* ------------------------------------------------------------------ */
/* Performance gate: 1000 streams scheduled within 5 ms                */
/* ------------------------------------------------------------------ */

static void
test_performance_1000(void)
{
    enum { N = 1000 };
    ngx_http_v2_pq_table_t    *t;
    ngx_http_v2_pq_result_t     res;
    ngx_http_v2_pq_event_t      ev[2048];
    uint64_t                    best = UINT64_MAX, worst = 0, sum = 0;
    uint64_t                    t0, dt;
    uint32_t                    iter, i;
    uint32_t                    seed = 0x12345678u;

    printf("[PERF] scheduling %d streams on one connection (limit 5 ms)\n",
           N);

    /* Measure isolated scheduling passes; table construction is outside the
     * timed region.  Each iteration rebuilds a fresh 1000-stream table so
     * every pass exercises the full allocation path. */
    for (iter = 0; iter < 64; iter++) {
        t = ngx_http_v2_pq_table_create(7, N + 8, (uint64_t) 1 << 40);
        CHECK(t != NULL, "perf table");

        for (i = 0; i < N; i++) {
            uint8_t urgency = (uint8_t) (lcg(&seed) % 8);
            ngx_http_v2_pq_stream_add(t, 2 * i + 1, urgency, 0);
            ngx_http_v2_pq_stream_demand(t, 2 * i + 1,
                                         1024 + lcg(&seed) % 4096);
        }

        t0 = now_ns();
        (void) ngx_http_v2_pq_table_schedule(t, 0, &res, ev,
                                             sizeof(ev) / sizeof(ev[0]));
        dt = now_ns() - t0;

        CHECK_RC(ngx_http_v2_pq_table_check(t), "perf invariant");
        CHECK(res.granted_rows == N, "perf granted=%u", res.granted_rows);

        if (dt < best) {
            best = dt;
        }
        if (dt > worst) {
            worst = dt;
        }
        sum += dt;

        ngx_http_v2_pq_table_destroy(t);
    }

    printf("       mixed priority: best %.3f ms  avg %.3f ms  "
           "worst %.3f ms\n",
           best / 1e6, (sum / 64) / 1e6, worst / 1e6);
    CHECK(worst < 5ull * 1000000ull,
          "worst pass %.3f ms exceeds 5 ms gate", worst / 1e6);

    /* Contested pass with preemption across 1000 streams. */
    t = ngx_http_v2_pq_table_create(7, N + 8, (uint64_t) (N - 1) * 1000);
    for (i = 0; i < N - 1; i++) {
        ngx_http_v2_pq_stream_add(t, 2 * i + 1, 7, 0);
        ngx_http_v2_pq_stream_demand(t, 2 * i + 1, 1000);
    }
    (void) ngx_http_v2_pq_table_schedule(t, 0, &res, ev,
                                         sizeof(ev) / sizeof(ev[0]));
    CHECK_RC(ngx_http_v2_pq_table_check(t), "setup grant invariant");

    ngx_http_v2_pq_stream_add(t, 2 * N + 1, 0, 0);
    ngx_http_v2_pq_stream_demand(t, 2 * N + 1, 100000);

    t0 = now_ns();
    (void) ngx_http_v2_pq_table_schedule(t, 0, &res, ev,
                                         sizeof(ev) / sizeof(ev[0]));
    dt = now_ns() - t0;

    CHECK_RC(ngx_http_v2_pq_table_check(t), "contested invariant");
    CHECK(t->preempt_events >= 100, "preemptions=%llu",
          (unsigned long long) t->preempt_events);
    CHECK(ngx_http_v2_pq_stream_find(t, 2 * N + 1)->grant == 100000,
          "winner fully granted");
    printf("       contested preemption pass: %.3f ms "
           "(%llu preempt events)\n",
           dt / 1e6, (unsigned long long) t->preempt_events);
    CHECK(dt < 5ull * 1000000ull, "contested pass %.3f ms > 5 ms",
          dt / 1e6);

    ngx_http_v2_pq_table_destroy(t);
}


/* ------------------------------------------------------------------ */
/* B2: streams reset concurrently with scheduling                       */
/* ------------------------------------------------------------------ */

static void
test_concurrent_reset(void)
{
    ngx_http_v2_pq_table_t    *t;
    ngx_http_v2_pq_result_t     res;
    ngx_http_v2_pq_event_t      ev[512];
    uint32_t                    seed = 0x0ABCDEF0u;
    uint32_t                    round, k;
    uint32_t                    sids[128];

    printf("[B2] concurrent RST_STREAM / reset storm interleaved with "
           "scheduling\n");

    t = ngx_http_v2_pq_table_create(2, 256, 64 * 1024);
    CHECK(t != NULL, "reset table");

    for (round = 0; round < 300; round++) {
        uint32_t n = 40 + lcg(&seed) % 80;

        for (k = 0; k < n; k++) {
            uint32_t sid = 1000 + lcg(&seed) % 20000;
            uint8_t  urgency = (uint8_t) (lcg(&seed) % 8);

            /* sid may already exist (still live or recycled): add is
             * allowed to fail; the operation must stay consistent. */
            if (ngx_http_v2_pq_stream_add(t, sid, urgency, round) != NULL) {
                ngx_http_v2_pq_stream_demand(t, sid,
                                               lcg(&seed) % 4096);
            }
            sids[k] = sid;
        }

        (void) ngx_http_v2_pq_table_schedule(t, round, &res, ev,
                                             sizeof(ev) / sizeof(ev[0]));
        CHECK_RCF(ngx_http_v2_pq_table_check(t), "storm pass %u", round);

        /* Simulate RST_STREAM frames arriving mid-flight: reset a random
         * subset, including sids that were preempted and duplicate resets
         * and unknown sids. */
        for (k = 0; k < n; k++) {
            if (lcg(&seed) % 2 == 0) {
                (void) ngx_http_v2_pq_stream_remove(t, sids[k]);
            }
        }

        (void) ngx_http_v2_pq_stream_remove(t, 999999); /* unknown */
        (void) ngx_http_v2_pq_stream_remove(t, sids[0]); /* double reset */

        (void) ngx_http_v2_pq_table_schedule(t, round, &res, ev,
                                             sizeof(ev) / sizeof(ev[0]));
        CHECK_RCF(ngx_http_v2_pq_table_check(t), "post-reset pass %u",
                  round);
    }

    ngx_http_v2_pq_table_destroy(t);

    /*
     * Deterministic two-pass scenario per round: low-priority holders fill
     * the connection quota in pass 1; a high-priority newcomer triggers
     * preemption in pass 2; every preempted victim is then RST-removed
     * immediately (concurrent reset against hot scheduler state) and the
     * table is scheduled again.  A fresh table per round also exercises
     * create/destroy churn.
     */
    for (round = 0; round < 50; round++) {
        t = ngx_http_v2_pq_table_create(2, 256, 90u * 500);
        CHECK(t != NULL, "event-reset table %u", round);

        for (k = 0; k < 100; k++) {
            uint32_t sid = 5000 + round * 1000 + k;
            ngx_http_v2_pq_stream_add(t, sid, 7, 0);
            ngx_http_v2_pq_stream_demand(t, sid, 500);
        }
        (void) ngx_http_v2_pq_table_schedule(t, 0, &res, ev,
                                             sizeof(ev) / sizeof(ev[0]));
        CHECK_RCF(ngx_http_v2_pq_table_check(t), "holders %u", round);

        CHECK(ngx_http_v2_pq_stream_add(t, 90000 + round, 0, 0) != NULL,
              "winner add %u", round);
        ngx_http_v2_pq_stream_demand(t, 90000 + round, 20000);

        (void) ngx_http_v2_pq_table_schedule(t, 0, &res, ev,
                                             sizeof(ev) / sizeof(ev[0]));
        CHECK_RCF(ngx_http_v2_pq_table_check(t), "preempt pass %u", round);
        CHECK(res.event_total > 0, "round %u produced preempt events",
              round);

        for (k = 0; k < res.events; k++) {
            if (ev[k].kind == NGX_HTTP_V2_PQ_EVENT_PREEMPT) {
                (void) ngx_http_v2_pq_stream_remove(t, ev[k].victim_sid);
            }
        }
        CHECK_RCF(ngx_http_v2_pq_table_check(t), "event-driven reset %u",
                  round);

        (void) ngx_http_v2_pq_table_schedule(t, 0, &res, ev,
                                             sizeof(ev) / sizeof(ev[0]));
        CHECK_RCF(ngx_http_v2_pq_table_check(t), "re-pass after reset %u",
                  round);

        ngx_http_v2_pq_table_destroy(t);
    }

    /* Idempotent remove + slot recycling. */
    t = ngx_http_v2_pq_table_create(2, 8, 1024);
    CHECK(ngx_http_v2_pq_stream_remove(t, 424242) == 0, "unknown remove");
    CHECK(ngx_http_v2_pq_stream_add(t, 424242, 3, 0) != NULL, "add");
    CHECK(ngx_http_v2_pq_stream_remove(t, 424242) == 1, "first remove");
    CHECK(ngx_http_v2_pq_stream_remove(t, 424242) == 0, "second remove");

    /* Fill the small table, remove all, then refill via recycled slots. */
    for (k = 0; k < 8; k++) {
        CHECK(ngx_http_v2_pq_stream_add(t, 7000 + k, 2, 0) != NULL,
              "fill %u", k);
    }
    CHECK(ngx_http_v2_pq_stream_add(t, 7999, 2, 0) == NULL,
          "table full rejects");
    for (k = 0; k < 8; k++) {
        CHECK(ngx_http_v2_pq_stream_remove(t, 7000 + k) == 1,
              "drain %u", k);
    }
    for (k = 0; k < 8; k++) {
        CHECK(ngx_http_v2_pq_stream_add(t, 8000 + k, 2, 0) != NULL,
              "recycle %u", k);
    }
    CHECK_RC(ngx_http_v2_pq_table_check(t), "recycled table invariant");

    ngx_http_v2_pq_table_destroy(t);
}


/* ------------------------------------------------------------------ */
/* B3: new streams after quota exhaustion                              */
/* ------------------------------------------------------------------ */

static void
test_quota_exhausted_new_streams(void)
{
    ngx_http_v2_pq_table_t    *t;
    ngx_http_v2_pq_result_t     res;
    ngx_http_v2_pq_event_t      ev[256];
    ngx_http_v2_pq_row_t       *row;
    uint32_t                    i;
    uint32_t                    preempt_before;

    printf("[B3] quota exhausted: new equal/low streams wait, a higher "
           "stream preempts\n");

    /* 10 lowest-priority holders consume the whole 1000-credit bucket. */
    t = ngx_http_v2_pq_table_create(3, 128, 1000);
    CHECK(t != NULL, "b3 table");

    for (i = 1; i <= 10; i++) {
        ngx_http_v2_pq_stream_add(t, i, 7, 0);
        ngx_http_v2_pq_stream_demand(t, i, 100);
    }

    (void) ngx_http_v2_pq_table_schedule(t, 0, &res, ev,
                                         sizeof(ev) / sizeof(ev[0]));
    CHECK_RC(ngx_http_v2_pq_table_check(t), "holders granted");
    CHECK(t->quota_used == 1000, "bucket full=%llu",
          (unsigned long long) t->quota_used);
    CHECK(t->preempt_events == 0, "no preemption yet");

    /* New stream at the SAME lowest priority: no strictly-lower victim,
     * so it must wait and the connection deduction must not exceed quota. */
    ngx_http_v2_pq_stream_add(t, 11, 7, 0);
    ngx_http_v2_pq_stream_demand(t, 11, 100);

    (void) ngx_http_v2_pq_table_schedule(t, 0, &res, ev,
                                         sizeof(ev) / sizeof(ev[0]));
    CHECK_RC(ngx_http_v2_pq_table_check(t), "equal newcomer invariant");
    CHECK(t->quota_used <= 1000, "never over-deduct: used=%llu",
          (unsigned long long) t->quota_used);
    CHECK(t->preempt_events == 0, "equal priority never preempts");
    row = ngx_http_v2_pq_stream_find(t, 11);
    CHECK(row->grant == 0 && row->state == NGX_HTTP_V2_PQ_ROW_WAITING,
          "equal newcomer waits (grant=%llu state=%u)",
          (unsigned long long) row->grant, row->state);

    /* A new HIGH-priority stream arrives: it preempts the low holders. */
    preempt_before = (uint32_t) t->preempt_events;
    ngx_http_v2_pq_stream_add(t, 12, 0, 0);
    ngx_http_v2_pq_stream_demand(t, 12, 300);

    (void) ngx_http_v2_pq_table_schedule(t, 0, &res, ev,
                                         sizeof(ev) / sizeof(ev[0]));
    CHECK_RC(ngx_http_v2_pq_table_check(t), "preemption invariant");
    CHECK(t->preempt_events - preempt_before >= 3,
          "at least 3 victims preempted, events=%llu",
          (unsigned long long) t->preempt_events - preempt_before);
    CHECK(t->quota_used == 1000, "ledger still balances=%llu",
          (unsigned long long) t->quota_used);

    row = ngx_http_v2_pq_stream_find(t, 12);
    CHECK(row->grant == 300 && row->state == NGX_HTTP_V2_PQ_ROW_GRANTED,
          "high newcomer fully granted grant=%llu",
          (unsigned long long) row->grant);

    for (i = 1; i <= 3; i++) {
        row = ngx_http_v2_pq_stream_find(t, i);
        CHECK(row->preempts >= 1 && row->grant == 0,
              "victim %u preempted count=%u grant=%llu", i,
              row->preempts, (unsigned long long) row->grant);
    }

    /* The winner drains and releases quota; preempted waiters resume. */
    ngx_http_v2_pq_stream_demand(t, 12, 0);
    (void) ngx_http_v2_pq_table_schedule(t, 0, &res, ev,
                                         sizeof(ev) / sizeof(ev[0]));
    CHECK_RC(ngx_http_v2_pq_table_check(t), "resume invariant");
    CHECK(t->resume_events > 0, "resume events=%llu",
          (unsigned long long) t->resume_events);

    /* A high stream demanding more than the whole bucket preempts everyone
     * and receives a partial grant without breaking the ledger. */
    ngx_http_v2_pq_stream_remove(t, 12);
    ngx_http_v2_pq_stream_add(t, 13, 0, 0);
    ngx_http_v2_pq_stream_demand(t, 13, 100000);

    (void) ngx_http_v2_pq_table_schedule(t, 0, &res, ev,
                                         sizeof(ev) / sizeof(ev[0]));
    CHECK_RC(ngx_http_v2_pq_table_check(t), "oversized winner invariant");
    CHECK(t->quota_used == 1000, "bucket saturated=%llu",
          (unsigned long long) t->quota_used);
    row = ngx_http_v2_pq_stream_find(t, 13);
    CHECK(row->grant == 1000, "partial grant == quota total=%llu",
          (unsigned long long) row->grant);

    ngx_http_v2_pq_table_destroy(t);
}


/* ------------------------------------------------------------------ */
/* B4: connection and streams closed simultaneously                    */
/* ------------------------------------------------------------------ */

static void
test_connection_and_stream_close(void)
{
    ngx_http_v2_pq_table_t    *t;
    ngx_http_v2_pq_result_t     res;
    ngx_http_v2_pq_event_t      ev[2048];
    uint32_t                    i;

    printf("[B4] simultaneous connection close and stream close\n");

    /* Variant A: finalize walks every stream and closes it, then the
     * connection pool cleanup destroys the table. */
    t = ngx_http_v2_pq_table_create(4, 1024, 1u << 30);
    CHECK(t != NULL, "b4 table A");
    for (i = 0; i < 1000; i++) {
        ngx_http_v2_pq_stream_add(t, 2 * i + 1, (uint8_t) (i % 8), 0);
        ngx_http_v2_pq_stream_demand(t, 2 * i + 1, 2048);
    }
    (void) ngx_http_v2_pq_table_schedule(t, 0, &res, ev,
                                         sizeof(ev) / sizeof(ev[0]));
    CHECK_RC(ngx_http_v2_pq_table_check(t), "A schedule");

    for (i = 0; i < 1000; i++) {
        CHECK(ngx_http_v2_pq_stream_remove(t, 2 * i + 1) == 1,
              "close stream %u", i);
    }
    CHECK(t->live == 0 && t->quota_used == 0,
          "all rows gone live=%u used=%llu", t->live,
          (unsigned long long) t->quota_used);
    CHECK_RC(ngx_http_v2_pq_table_check(t), "A after all close");
    ngx_http_v2_pq_table_destroy(t);

    /* Variant B: connection teardown destroys the table while all streams
     * are still live and granted (pool cleanup path, no per-stream
     * detach).  Under ASan/UBSan this must be clean. */
    t = ngx_http_v2_pq_table_create(4, 1024, 1u << 30);
    for (i = 0; i < 1000; i++) {
        ngx_http_v2_pq_stream_add(t, 2 * i + 1, (uint8_t) (i % 8), 0);
        ngx_http_v2_pq_stream_demand(t, 2 * i + 1, 2048);
    }
    (void) ngx_http_v2_pq_table_schedule(t, 0, &res, ev,
                                         sizeof(ev) / sizeof(ev[0]));
    ngx_http_v2_pq_table_destroy(t);

    /* Variant C: removal driven by scanning the fixed slot array while
     * the table is being torn down (mirrors finalize's index traversal). */
    t = ngx_http_v2_pq_table_create(4, 512, 1u << 30);
    for (i = 0; i < 300; i++) {
        ngx_http_v2_pq_stream_add(t, 10000 + i, (uint8_t) (i % 8), 0);
        ngx_http_v2_pq_stream_demand(t, 10000 + i, 512);
    }
    (void) ngx_http_v2_pq_table_schedule(t, 0, &res, ev,
                                         sizeof(ev) / sizeof(ev[0]));
    for (i = 0; i < t->capacity; i++) {
        if (t->rows[i].state != NGX_HTTP_V2_PQ_ROW_FREE) {
            (void) ngx_http_v2_pq_stream_remove(t, t->rows[i].sid);
        }
    }
    CHECK_RC(ngx_http_v2_pq_table_check(t), "C slot-scan teardown");
    ngx_http_v2_pq_table_destroy(t);

    /* destroy(NULL) must be a safe no-op. */
    ngx_http_v2_pq_table_destroy(NULL);
}


/* ------------------------------------------------------------------ */
/* Additional policy and safety checks                                 */
/* ------------------------------------------------------------------ */

static void
test_policy_and_event_cap(void)
{
    ngx_http_v2_pq_table_t    *t;
    ngx_http_v2_pq_result_t     res;
    ngx_http_v2_pq_event_t      small[2];
    ngx_http_v2_pq_event_t      ev[128];
    ngx_http_v2_pq_row_t       *row;
    uint32_t                    i;

    printf("[POLICY] priority ordering, victim choice, event cap\n");

    /* Tight quota: urgency 1 stream beats urgency 3 streams. */
    t = ngx_http_v2_pq_table_create(5, 64, 100);
    ngx_http_v2_pq_stream_add(t, 1, 3, 0);
    ngx_http_v2_pq_stream_demand(t, 1, 100);
    ngx_http_v2_pq_stream_add(t, 2, 3, 0);
    ngx_http_v2_pq_stream_demand(t, 2, 100);
    (void) ngx_http_v2_pq_table_schedule(t, 0, &res, ev,
                                         sizeof(ev) / sizeof(ev[0]));
    CHECK_RC(ngx_http_v2_pq_table_check(t), "policy setup");
    row = ngx_http_v2_pq_stream_find(t, 1);
    CHECK(row->grant == 100, "first u=3 stream wins FIFO grant");

    ngx_http_v2_pq_stream_add(t, 3, 1, 0);
    ngx_http_v2_pq_stream_demand(t, 3, 100);
    (void) ngx_http_v2_pq_table_schedule(t, 0, &res, ev,
                                         sizeof(ev) / sizeof(ev[0]));
    CHECK_RC(ngx_http_v2_pq_table_check(t), "priority preemption");
    row = ngx_http_v2_pq_stream_find(t, 3);
    CHECK(row->grant == 100, "higher priority granted");
    CHECK(t->preempt_events == 1, "exactly one victim, got %llu",
          (unsigned long long) t->preempt_events);
    row = ngx_http_v2_pq_stream_find(t, 1);
    CHECK(row->grant == 0 && row->preempts == 1, "old holder preempted");

    /* Priority change re-orders a row for the next pass. */
    CHECK(ngx_http_v2_pq_stream_priority(t, 2, 0) == 0, "reprioritize");
    (void) ngx_http_v2_pq_table_schedule(t, 0, &res, ev,
                                         sizeof(ev) / sizeof(ev[0]));
    CHECK_RC(ngx_http_v2_pq_table_check(t), "after reprioritize");

    /* Event buffer smaller than generated events must not overflow and
     * must report the true total. */
    ngx_http_v2_pq_table_destroy(t);
    t = ngx_http_v2_pq_table_create(5, 256, 100u * 10);
    for (i = 0; i < 100; i++) {
        ngx_http_v2_pq_stream_add(t, 1000 + i, 7, 0);
        ngx_http_v2_pq_stream_demand(t, 1000 + i, 10);
    }
    (void) ngx_http_v2_pq_table_schedule(t, 0, &res, ev,
                                         sizeof(ev) / sizeof(ev[0]));
    CHECK_RC(ngx_http_v2_pq_table_check(t), "cap setup");

    ngx_http_v2_pq_stream_add(t, 9999, 0, 0);
    ngx_http_v2_pq_stream_demand(t, 9999, 5000);
    (void) ngx_http_v2_pq_table_schedule(t, 0, &res, small, 2);
    CHECK(res.events == 2, "stored events capped at 2, got %u",
          res.events);
    CHECK(res.event_total >= 2, "total reported=%u", res.event_total);
    CHECK_RC(ngx_http_v2_pq_table_check(t), "after capped event pass");

    ngx_http_v2_pq_table_destroy(t);
}


int
main(void)
{
    printf("== nginx HTTP/2 priority quota core tests ==\n\n");

    test_all_equal_priority();
    test_performance_1000();
    test_concurrent_reset();
    test_quota_exhausted_new_streams();
    test_connection_and_stream_close();
    test_policy_and_event_cap();

    printf("\n%lu checks, %lu failures\n", g_checks, g_failures);

    if (g_failures != 0) {
        printf("PQ CORE TESTS: FAILED\n");
        return 1;
    }

    printf("PQ CORE TESTS: PASSED\n");
    return 0;
}
