
/*
 * Copyright (C) Nginx, Inc.
 */


#ifndef _NGX_HTTP_GUNZIP_BUDGET_CORE_H_INCLUDED_
#define _NGX_HTTP_GUNZIP_BUDGET_CORE_H_INCLUDED_


#include <stdint.h>


#define NGX_HTTP_GUNZIP_BUDGET_OK      0
#define NGX_HTTP_GUNZIP_BUDGET_LIMIT   1


/*
 * One record belongs to exactly one HTTP request.  "request" is an opaque
 * owner pointer; the HTTP glue fills it with ngx_http_request_t *.
 *
 * "compressed" counts bytes admitted to the inflater, and "budget" is
 * derived incrementally from those bytes.  An absolute max_size, when
 * non-zero, caps the derived ratio budget.
 */
typedef struct {
    void       *request;

    uint64_t    compressed;
    uint64_t    decompressed;
    uint64_t    budget;

    uint64_t    max_ratio;
    uint64_t    max_size;

    uint64_t    limit_events;

    unsigned    exceeded:1;
} ngx_http_gunzip_budget_t;


void ngx_http_gunzip_budget_init(ngx_http_gunzip_budget_t *budget,
    void *request, uint64_t max_ratio, uint64_t max_size);

int ngx_http_gunzip_budget_account(ngx_http_gunzip_budget_t *budget,
    uint64_t compressed_delta, uint64_t decompressed_delta);


#endif /* _NGX_HTTP_GUNZIP_BUDGET_CORE_H_INCLUDED_ */
