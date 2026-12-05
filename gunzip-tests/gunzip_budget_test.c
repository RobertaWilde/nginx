
/*
 * Copyright (C) Nginx, Inc.
 */


#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <zlib.h>

#include "ngx_http_gunzip_budget_core.h"


static int  checks;
static int  failures;


#define CHECK(cond)                                                           \
    do {                                                                      \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            failures++;                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
        }                                                                     \
    } while (0)


static void
test_exact_ratio(void)
{
    int                        owner;
    ngx_http_gunzip_budget_t   budget;

    printf("[RATIO] ratio exactly at the limit\n");

    ngx_http_gunzip_budget_init(&budget, &owner, 10, 0);

    CHECK(budget.request == &owner);
    CHECK(ngx_http_gunzip_budget_account(&budget, 100, 1000)
          == NGX_HTTP_GUNZIP_BUDGET_OK);
    CHECK(budget.compressed == 100);
    CHECK(budget.decompressed == 1000);
    CHECK(budget.budget == 1000);
    CHECK(budget.exceeded == 0);

    CHECK(ngx_http_gunzip_budget_account(&budget, 0, 1)
          == NGX_HTTP_GUNZIP_BUDGET_LIMIT);
    CHECK(budget.decompressed == 1001);
    CHECK(budget.budget == 1000);
    CHECK(budget.exceeded == 1);
    CHECK(budget.limit_events == 1);
}


static void
test_chunk_boundaries(void)
{
    ngx_http_gunzip_budget_t   budget;

    printf("[CHUNK] decisions at chunk boundaries and banked input\n");

    ngx_http_gunzip_budget_init(&budget, NULL, 4, 0);

    CHECK(ngx_http_gunzip_budget_account(&budget, 10, 40)
          == NGX_HTTP_GUNZIP_BUDGET_OK);
    CHECK(ngx_http_gunzip_budget_account(&budget, 10, 40)
          == NGX_HTTP_GUNZIP_BUDGET_OK);
    CHECK(ngx_http_gunzip_budget_account(&budget, 10, 40)
          == NGX_HTTP_GUNZIP_BUDGET_OK);
    CHECK(ngx_http_gunzip_budget_account(&budget, 10, 40)
          == NGX_HTTP_GUNZIP_BUDGET_OK);

    CHECK(budget.compressed == 40);
    CHECK(budget.decompressed == 160);
    CHECK(budget.budget == 160);

    /* Input admitted in one chunk may fund output in a later chunk. */
    CHECK(ngx_http_gunzip_budget_account(&budget, 10, 0)
          == NGX_HTTP_GUNZIP_BUDGET_OK);
    CHECK(budget.budget == 200);

    CHECK(ngx_http_gunzip_budget_account(&budget, 0, 40)
          == NGX_HTTP_GUNZIP_BUDGET_OK);
    CHECK(budget.decompressed == 200);
    CHECK(budget.budget == 200);

    CHECK(ngx_http_gunzip_budget_account(&budget, 0, 1)
          == NGX_HTTP_GUNZIP_BUDGET_LIMIT);
    CHECK(budget.exceeded == 1);
}


static void
test_empty_body(void)
{
    ngx_http_gunzip_budget_t   budget;

    printf("[EMPTY] zero compressed and zero decompressed bytes\n");

    ngx_http_gunzip_budget_init(&budget, NULL, 8, 4096);

    CHECK(ngx_http_gunzip_budget_account(&budget, 0, 0)
          == NGX_HTTP_GUNZIP_BUDGET_OK);
    CHECK(budget.compressed == 0);
    CHECK(budget.decompressed == 0);
    CHECK(budget.budget == 0);
    CHECK(budget.exceeded == 0);
}


static void
test_absolute_budget(void)
{
    ngx_http_gunzip_budget_t   budget;

    printf("[SIZE] exact absolute budget, ratio disabled\n");

    ngx_http_gunzip_budget_init(&budget, NULL, 0, 100);

    CHECK(ngx_http_gunzip_budget_account(&budget, 50, 100)
          == NGX_HTTP_GUNZIP_BUDGET_OK);
    CHECK(budget.decompressed == 100);
    CHECK(budget.budget == 100);

    CHECK(ngx_http_gunzip_budget_account(&budget, 0, 1)
          == NGX_HTTP_GUNZIP_BUDGET_LIMIT);
    CHECK(budget.limit_events == 1);
}


static void
test_invalid_stream(void)
{
    int           rc;
    z_stream      zstream;
    unsigned char invalid[] = "this is not a gzip stream";
    unsigned char output[4096];

    printf("[INVALID] zlib rejects an invalid compressed stream\n");

    memset(&zstream, 0, sizeof(zstream));

    rc = inflateInit2(&zstream, MAX_WBITS + 16);
    CHECK(rc == Z_OK);

    zstream.next_in = invalid;
    zstream.avail_in = (unsigned int) sizeof(invalid) - 1;
    zstream.next_out = output;
    zstream.avail_out = sizeof(output);

    rc = inflate(&zstream, Z_FINISH);
    CHECK(rc == Z_DATA_ERROR);

    CHECK(inflateEnd(&zstream) == Z_OK);
}


static void
test_performance(void)
{
    int                        round;
    uint64_t                   chunks, i;
    double                     best, elapsed;
    struct timespec            start, end;
    ngx_http_gunzip_budget_t   budget;

    chunks = (100ULL * 1024 * 1024) / 16384;
    best = 1e9;

    printf("[PERF] 100 MiB decompressed through 16 KiB chunks\n");

    for (round = 0; round < 7; round++) {
        ngx_http_gunzip_budget_init(&budget, NULL, 1000, 0);

        clock_gettime(CLOCK_MONOTONIC, &start);

        for (i = 0; i < chunks; i++) {
            (void) ngx_http_gunzip_budget_account(&budget, 32, 16384);
        }

        clock_gettime(CLOCK_MONOTONIC, &end);

        elapsed = (double) (end.tv_sec - start.tv_sec) * 1000.0
                  + (double) (end.tv_nsec - start.tv_nsec) / 1000000.0;

        if (elapsed < best) {
            best = elapsed;
        }
    }

    printf("       best %.3f ms (limit 50.000 ms)\n", best);

    CHECK(budget.decompressed == 100ULL * 1024 * 1024);
    CHECK(budget.exceeded == 0);
    CHECK(best <= 50.0);
}


int
main(void)
{
    test_exact_ratio();
    test_chunk_boundaries();
    test_empty_body();
    test_absolute_budget();
    test_invalid_stream();
    test_performance();

    printf("\n%d checks, %d failures\n", checks, failures);

    return failures ? 1 : 0;
}
