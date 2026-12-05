/*
 * Standalone boundary, isolation and performance harness for the
 * per-connection HPACK dynamic-table core.
 *
 * Build/run: ./hpack-tests/run_tests.sh
 *
 * Required boundaries:
 *   B1  sequence/index out of range
 *   B2  reference to an evicted entry
 *   B3  eviction after the table is full
 *   B4  decoding against an empty table
 *
 * Plus per-connection isolation, the hard capacity limit, ring-buffer
 * wrapping and the 10000 decodes / 20 ms performance gate.
 */


#define _POSIX_C_SOURCE 200809L

#include "ngx_http_v2_hpack_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>


static unsigned long  g_checks;
static unsigned long  g_failures;


#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        g_checks++;                                                            \
        if (!(cond)) {                                                         \
            g_failures++;                                                      \
            printf("  FAIL %s:%d: ", __FILE__, __LINE__);                     \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
        }                                                                      \
    } while (0)


#define TABLE_STORAGE(name)                                                    \
    static ngx_http_v2_hpack_row_t                                          \
        name##_rows[NGX_HTTP_V2_HPACK_MAX_ENTRIES];                         \
    static uint8_t name##_storage[NGX_HTTP_V2_HPACK_MAX_TABLE_SIZE]


static uint64_t
now_ns(void)
{
    struct timespec  ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);

    return (uint64_t) ts.tv_sec * 1000000000ull + (uint64_t) ts.tv_nsec;
}


static int
init_max(ngx_http_v2_hpack_table_t *table,
    ngx_http_v2_hpack_row_t *rows, uint8_t *storage)
{
    return ngx_http_v2_hpack_table_init(
        table, rows, NGX_HTTP_V2_HPACK_MAX_ENTRIES,
        storage, NGX_HTTP_V2_HPACK_MAX_TABLE_SIZE,
        NGX_HTTP_V2_HPACK_MAX_TABLE_SIZE,
        NGX_HTTP_V2_HPACK_MAX_TABLE_SIZE);
}


static int
expect_text(const ngx_http_v2_hpack_view_t *view,
    const char *name, const char *value)
{
    uint8_t  nbuf[256], vbuf[256];
    size_t   n, v;

    n = ngx_http_v2_hpack_view_copy_name(view, nbuf, sizeof(nbuf));
    v = ngx_http_v2_hpack_view_copy_value(view, vbuf, sizeof(vbuf));

    if (n == (size_t) -1 || v == (size_t) -1) {
        return 0;
    }

    return n == strlen(name) && v == strlen(value)
        && memcmp(nbuf, name, n) == 0
        && memcmp(vbuf, value, v) == 0;
}


/* B1: sequence and index out of range. */
static void
test_out_of_range(void)
{
    ngx_http_v2_hpack_table_t  t;
    ngx_http_v2_hpack_view_t   view;

    TABLE_STORAGE(b1);

    printf("[B1] sequence/index out of range\n");

    CHECK(init_max(&t, b1_rows, b1_storage) == NGX_HTTP_V2_HPACK_OK,
          "init b1");

    CHECK(ngx_http_v2_hpack_table_get(&t, 0, &view)
          == NGX_HTTP_V2_HPACK_OUT_OF_RANGE, "empty index 0");
    CHECK(ngx_http_v2_hpack_table_get(&t, UINT32_MAX, &view)
          == NGX_HTTP_V2_HPACK_OUT_OF_RANGE, "empty UINT32_MAX");
    CHECK(!ngx_http_v2_hpack_table_validate_seq(&t, 1), "empty seq 1");

    CHECK(ngx_http_v2_hpack_table_add(&t, (const uint8_t *) "x-cache",
                                      7, (const uint8_t *) "hit", 3)
          == NGX_HTTP_V2_HPACK_OK, "add first");
    CHECK(t.insert_count == 1, "insert_count=%u", t.insert_count);
    CHECK(t.rows[1 % t.row_cap].seq == 1, "row seq");

    CHECK(ngx_http_v2_hpack_table_get(&t, 0, &view)
          == NGX_HTTP_V2_HPACK_OK, "get newest");
    CHECK(view.seq == 1 && expect_text(&view, "x-cache", "hit"),
          "newest content");

    CHECK(ngx_http_v2_hpack_table_get(&t, 1, &view)
          == NGX_HTTP_V2_HPACK_OUT_OF_RANGE, "one past newest");
    CHECK(ngx_http_v2_hpack_table_get(&t, UINT32_MAX, &view)
          == NGX_HTTP_V2_HPACK_OUT_OF_RANGE, "UINT32_MAX after insert");
    CHECK(ngx_http_v2_hpack_table_get_seq(&t, 0, &view)
          == NGX_HTTP_V2_HPACK_OUT_OF_RANGE, "seq 0");
    CHECK(ngx_http_v2_hpack_table_get_seq(&t, 2, &view)
          == NGX_HTTP_V2_HPACK_OUT_OF_RANGE, "future seq");
}


/* B2: reference after the entry was evicted. */
static void
test_evicted_reference(void)
{
    ngx_http_v2_hpack_table_t  t;
    ngx_http_v2_hpack_view_t   view;

    TABLE_STORAGE(b2);

    printf("[B2] reference to an evicted entry\n");

    CHECK(init_max(&t, b2_rows, b2_storage) == NGX_HTTP_V2_HPACK_OK,
          "init b2");

    CHECK(ngx_http_v2_hpack_table_add(&t, (const uint8_t *) "a", 1,
                                      (const uint8_t *) "one", 3)
          == NGX_HTTP_V2_HPACK_OK, "add a");
    CHECK(ngx_http_v2_hpack_table_add(&t, (const uint8_t *) "b", 1,
                                      (const uint8_t *) "two", 3)
          == NGX_HTTP_V2_HPACK_OK, "add b");

    CHECK(ngx_http_v2_hpack_table_get_seq(&t, 1, &view)
          == NGX_HTTP_V2_HPACK_OK && view.seq == 1, "seq 1 live");

    /* Shrink to two 36-byte entries; the older one must be evicted. */
    CHECK(ngx_http_v2_hpack_table_set_capacity(&t, 36)
          == NGX_HTTP_V2_HPACK_OK, "shrink capacity");
    CHECK(t.size == 36, "size=%u want 36", t.size);
    CHECK(t.evicted == 1, "evicted=%u want 1", t.evicted);

    CHECK(ngx_http_v2_hpack_table_get_seq(&t, 1, &view)
          == NGX_HTTP_V2_HPACK_OUT_OF_RANGE, "evicted seq 1 rejected");
    CHECK(ngx_http_v2_hpack_table_get_seq(&t, 2, &view)
          == NGX_HTTP_V2_HPACK_OK && expect_text(&view, "b", "two"),
          "live seq 2 still readable");

    CHECK(ngx_http_v2_hpack_table_get(&t, 1, &view)
          == NGX_HTTP_V2_HPACK_OUT_OF_RANGE, "evicted index rejected");
    CHECK(ngx_http_v2_hpack_table_get(&t, 0, &view)
          == NGX_HTTP_V2_HPACK_OK && expect_text(&view, "b", "two"),
          "live index readable");
}


/* B3: eviction after the table is full, including oversized entries. */
static void
test_full_eviction(void)
{
    uint32_t                    i;
    uint8_t                     huge_name[64];
    ngx_http_v2_hpack_table_t   t;
    ngx_http_v2_hpack_view_t    view;

    TABLE_STORAGE(b3);

    printf("[B3] eviction after the table is full\n");

    CHECK(init_max(&t, b3_rows, b3_storage) == NGX_HTTP_V2_HPACK_OK,
          "init b3");
    CHECK(ngx_http_v2_hpack_table_set_capacity(&t, 82)
          == NGX_HTTP_V2_HPACK_OK, "capacity 82");

    /* Each entry is 41 bytes: exactly two fit. */
    for (i = 0; i < 10; i++) {
        CHECK(ngx_http_v2_hpack_table_add(&t,
                                          (const uint8_t *) "name",
                                          4, (const uint8_t *) "value", 5)
              == NGX_HTTP_V2_HPACK_OK, "add %u", i);
        CHECK(t.size <= t.capacity, "size=%u cap=%u", t.size, t.capacity);
    }

    CHECK(t.insert_count == 10, "insert_count=%u", t.insert_count);
    CHECK(t.evicted == 8, "evicted=%u want 8", t.evicted);
    CHECK(t.size == 82, "size=%u want 82", t.size);

    CHECK(ngx_http_v2_hpack_table_get_seq(&t, 8, &view)
          == NGX_HTTP_V2_HPACK_OUT_OF_RANGE, "evicted oldest");
    CHECK(ngx_http_v2_hpack_table_get_seq(&t, 9, &view)
          == NGX_HTTP_V2_HPACK_OK && view.seq == 9, "live seq 9");
    CHECK(ngx_http_v2_hpack_table_get_seq(&t, 10, &view)
          == NGX_HTTP_V2_HPACK_OK && view.seq == 10, "live seq 10");
    CHECK(ngx_http_v2_hpack_table_get(&t, 0, &view)
          == NGX_HTTP_V2_HPACK_OK && view.seq == 10, "index 0 newest");
    CHECK(ngx_http_v2_hpack_table_get(&t, 1, &view)
          == NGX_HTTP_V2_HPACK_OK && view.seq == 9, "index 1 older");

    /* An entry larger than the whole table clears it and is not inserted. */
    memset(huge_name, 'x', sizeof(huge_name));

    CHECK(ngx_http_v2_hpack_table_add(&t, huge_name, sizeof(huge_name),
                                      (const uint8_t *) "value", 5)
          == NGX_HTTP_V2_HPACK_DECLINED, "oversized entry declined");
    CHECK(t.size == 0, "size after oversized=%u", t.size);
    CHECK(t.evicted == t.insert_count, "cleared watermark");
    CHECK(ngx_http_v2_hpack_table_get(&t, 0, &view)
          == NGX_HTTP_V2_HPACK_OUT_OF_RANGE, "empty after oversized");
}


/* B4: decoding against an empty table, including size updates. */
static void
test_empty_table(void)
{
    ngx_http_v2_hpack_table_t  t;
    ngx_http_v2_hpack_view_t   view;

    TABLE_STORAGE(b4);

    printf("[B4] empty-table decode and size updates\n");

    CHECK(init_max(&t, b4_rows, b4_storage) == NGX_HTTP_V2_HPACK_OK,
          "init b4");
    CHECK(t.capacity == NGX_HTTP_V2_HPACK_MAX_TABLE_SIZE,
          "initial capacity=%u", t.capacity);

    CHECK(ngx_http_v2_hpack_table_set_capacity(&t, 0)
          == NGX_HTTP_V2_HPACK_OK, "size update to 0 on empty table");
    CHECK(t.size == 0 && t.insert_count == 0 && t.evicted == 0,
          "empty state after zero capacity");

    CHECK(ngx_http_v2_hpack_table_get(&t, 0, &view)
          == NGX_HTTP_V2_HPACK_OUT_OF_RANGE, "decode dynamic 0 on empty");
    CHECK(ngx_http_v2_hpack_table_add(&t,
                                      (const uint8_t *) "x", 1,
                                      (const uint8_t *) "y", 1)
          == NGX_HTTP_V2_HPACK_DECLINED, "add with zero capacity");

    CHECK(ngx_http_v2_hpack_table_set_capacity(&t, 64)
          == NGX_HTTP_V2_HPACK_OK, "grow empty table");
    CHECK(ngx_http_v2_hpack_table_add(&t,
                                      (const uint8_t *) "x", 1,
                                      (const uint8_t *) "y", 1)
          == NGX_HTTP_V2_HPACK_OK, "add after grow");
    CHECK(ngx_http_v2_hpack_table_get(&t, 0, &view)
          == NGX_HTTP_V2_HPACK_OK && expect_text(&view, "x", "y"),
          "decode after grow");

    CHECK(ngx_http_v2_hpack_table_set_capacity(&t, 0)
          == NGX_HTTP_V2_HPACK_OK, "shrink to empty");
    CHECK(ngx_http_v2_hpack_table_get(&t, 0, &view)
          == NGX_HTTP_V2_HPACK_OUT_OF_RANGE, "decode after shrink");
}


/* Per-connection isolation: separate index, storage and watermark. */
static void
test_connection_isolation(void)
{
    ngx_http_v2_hpack_table_t  a, b;
    ngx_http_v2_hpack_view_t   view;

    TABLE_STORAGE(iso_a);
    TABLE_STORAGE(iso_b);

    printf("[ISO] per-connection table isolation\n");

    CHECK(init_max(&a, iso_a_rows, iso_a_storage) == NGX_HTTP_V2_HPACK_OK,
          "init A");
    CHECK(init_max(&b, iso_b_rows, iso_b_storage) == NGX_HTTP_V2_HPACK_OK,
          "init B");

    CHECK(ngx_http_v2_hpack_table_add(&a, (const uint8_t *) "secret-a", 8,
                                      (const uint8_t *) "alice", 5)
          == NGX_HTTP_V2_HPACK_OK, "insert into A");

    CHECK(ngx_http_v2_hpack_table_get(&a, 0, &view)
          == NGX_HTTP_V2_HPACK_OK && expect_text(&view, "secret-a", "alice"),
          "A sees its entry");
    CHECK(ngx_http_v2_hpack_table_get(&b, 0, &view)
          == NGX_HTTP_V2_HPACK_OUT_OF_RANGE, "B must not see A's entry");
    CHECK(ngx_http_v2_hpack_table_get_seq(&b, 1, &view)
          == NGX_HTTP_V2_HPACK_OUT_OF_RANGE, "B seq namespace empty");
    CHECK(b.insert_count == 0 && b.evicted == 0, "B counters untouched");

    CHECK(ngx_http_v2_hpack_table_set_capacity(&a, 0)
          == NGX_HTTP_V2_HPACK_OK, "evict all in A");
    CHECK(ngx_http_v2_hpack_table_get(&b, 0, &view)
          == NGX_HTTP_V2_HPACK_OUT_OF_RANGE, "B still empty");
}


/* Hard capacity bound and ring-buffer wrap correctness. */
static void
test_capacity_and_wrap(void)
{
    char                        name[64], value[64];
    uint32_t                    i, seq;
    ngx_http_v2_hpack_table_t   t;
    ngx_http_v2_hpack_view_t    view;

    TABLE_STORAGE(cap);

    printf("[CAP] hard capacity limit and storage wrap\n");

    CHECK(init_max(&t, cap_rows, cap_storage) == NGX_HTTP_V2_HPACK_OK,
          "init cap");
    CHECK(ngx_http_v2_hpack_table_set_capacity(&t,
              NGX_HTTP_V2_HPACK_MAX_TABLE_SIZE + 1)
          == NGX_HTTP_V2_HPACK_ERROR, "capacity above hard limit rejected");
    CHECK(t.capacity == NGX_HTTP_V2_HPACK_MAX_TABLE_SIZE, "capacity intact");

    CHECK(ngx_http_v2_hpack_table_set_capacity(&t, 1024)
          == NGX_HTTP_V2_HPACK_OK, "capacity 1024");

    /*
     * Alternate long and short values so storage positions wrap many times
     * while the two live entries span the end/start boundary.
     */
    for (i = 0; i < 400; i++) {
        snprintf(name, sizeof(name), "wrap-%u", i % 7);
        memset(value, 'a' + (int) (i % 26), sizeof(value) - 1);
        value[sizeof(value) - 1] = '\0';

        CHECK(ngx_http_v2_hpack_table_add(&t, (const uint8_t *) name,
                                          strlen(name), (const uint8_t *) value,
                                          20 + (i % 40))
              == NGX_HTTP_V2_HPACK_OK, "wrap add %u", i);
        CHECK(t.size <= t.capacity, "wrap size %u", i);
    }

    seq = t.insert_count;

    CHECK(ngx_http_v2_hpack_table_get_seq(&t, seq, &view)
          == NGX_HTTP_V2_HPACK_OK, "newest after wrap");
    CHECK(view.value_len > 0, "value present after wrap");

    CHECK(ngx_http_v2_hpack_view_copy_name(&view, (uint8_t *) name,
                                           sizeof(name)) == view.name_len,
          "wrapped name copy");
    CHECK(ngx_http_v2_hpack_view_copy_value(&view, (uint8_t *) value,
                                            sizeof(value)) == view.value_len,
          "wrapped value copy");
    CHECK(view.name_len == 6 && memcmp(name, "wrap-0", 6) == 0,
          "latest wrapped name");
    CHECK(view.value_len == 20 + (399 % 40)
          && (uint8_t) value[0] == (uint8_t) ('a' + (399 % 26)),
          "latest wrapped value");
}


/* Performance gate: 10000 dynamic-table decodes on one connection. */
static void
test_performance(void)
{
    enum { ENTRIES = 64, DECODES = 10000, ROUNDS = 200 };

    uint32_t                    i, round, index;
    uint64_t                    t0, best = UINT64_MAX, worst = 0, sum = 0;
    uint8_t                     name[32], value[32];
    ngx_http_v2_hpack_table_t   t;
    ngx_http_v2_hpack_view_t    view;

    TABLE_STORAGE(perf);

    printf("[PERF] %d decodes on one connection (limit 20 ms)\n", DECODES);

    CHECK(init_max(&t, perf_rows, perf_storage) == NGX_HTTP_V2_HPACK_OK,
          "init perf");

    for (i = 0; i < ENTRIES; i++) {
        CHECK(ngx_http_v2_hpack_table_add(&t,
                                          (const uint8_t *) "perf-name", 9,
                                          (const uint8_t *) "perf-value", 10)
              == NGX_HTTP_V2_HPACK_OK, "perf add %u", i);
    }

    CHECK(t.insert_count == ENTRIES, "perf entries=%u", t.insert_count);

    for (round = 0; round < ROUNDS; round++) {
        uint64_t  accumulator = 0, dt;

        t0 = now_ns();

        for (i = 0; i < DECODES; i++) {
            index = (i * 17u + round) % ENTRIES;

            CHECK(ngx_http_v2_hpack_table_get(&t, index, &view)
                  == NGX_HTTP_V2_HPACK_OK, "perf get");

            CHECK(ngx_http_v2_hpack_view_copy_name(&view, name, sizeof(name))
                  == view.name_len, "perf copy name");
            CHECK(ngx_http_v2_hpack_view_copy_value(&view, value,
                                                    sizeof(value))
                  == view.value_len, "perf copy value");

            accumulator += view.seq + view.name_len + view.value_len;
        }

        dt = now_ns() - t0;
        sum += dt;

        if (dt < best) {
            best = dt;
        }

        if (dt > worst) {
            worst = dt;
        }

        CHECK(accumulator != 0, "perf reads not optimized away");
    }

    printf("       best %.3f ms  avg %.3f ms  worst %.3f ms\n",
           (double) best / 1e6,
           (double) sum / ROUNDS / 1e6,
           (double) worst / 1e6);

    CHECK(worst <= 20000000ull,
          "worst 10000-decode pass %.3f ms exceeds 20 ms",
          (double) worst / 1e6);
}


int
main(void)
{
    test_out_of_range();
    test_evicted_reference();
    test_full_eviction();
    test_empty_table();
    test_connection_isolation();
    test_capacity_and_wrap();
    test_performance();

    printf("\n%lu checks, %lu failures\n", g_checks, g_failures);

    return g_failures == 0 ? 0 : 1;
}
