
/*
 * Copyright (C) Nginx, Inc.
 */


#include "ngx_http_gunzip_budget_core.h"


static uint64_t
ngx_http_gunzip_add(uint64_t a, uint64_t b)
{
    if (UINT64_MAX - a < b) {
        return UINT64_MAX;
    }

    return a + b;
}


static uint64_t
ngx_http_gunzip_mul(uint64_t a, uint64_t b)
{
    if (a != 0 && b > UINT64_MAX / a) {
        return UINT64_MAX;
    }

    return a * b;
}


static uint64_t
ngx_http_gunzip_current_budget(ngx_http_gunzip_budget_t *budget)
{
    uint64_t  ratio_budget;

    ratio_budget = budget->max_ratio
                   ? ngx_http_gunzip_mul(budget->compressed, budget->max_ratio)
                   : UINT64_MAX;

    if (budget->max_size != 0 && budget->max_size < ratio_budget) {
        return budget->max_size;
    }

    return ratio_budget;
}


void
ngx_http_gunzip_budget_init(ngx_http_gunzip_budget_t *budget, void *request,
    uint64_t max_ratio, uint64_t max_size)
{
    budget->request = request;
    budget->compressed = 0;
    budget->decompressed = 0;
    budget->max_ratio = max_ratio;
    budget->max_size = max_size;
    budget->limit_events = 0;
    budget->exceeded = 0;

    budget->budget = ngx_http_gunzip_current_budget(budget);
}


int
ngx_http_gunzip_budget_account(ngx_http_gunzip_budget_t *budget,
    uint64_t compressed_delta, uint64_t decompressed_delta)
{
    budget->compressed = ngx_http_gunzip_add(budget->compressed,
                                             compressed_delta);
    budget->decompressed = ngx_http_gunzip_add(budget->decompressed,
                                               decompressed_delta);

    budget->budget = ngx_http_gunzip_current_budget(budget);

    if (budget->decompressed > budget->budget) {
        budget->exceeded = 1;
        budget->limit_events++;

        return NGX_HTTP_GUNZIP_BUDGET_LIMIT;
    }

    return NGX_HTTP_GUNZIP_BUDGET_OK;
}
