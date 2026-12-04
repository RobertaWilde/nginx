/*
 * Copyright (C) Nginx, Inc.
 *
 * Glue between the HTTP/2 connection/stream lifecycle and the
 * connection-stream-priority-quota engine in ngx_http_v2_pq_core.[ch].
 */


#ifndef _NGX_HTTP_V2_PQ_H_INCLUDED_
#define _NGX_HTTP_V2_PQ_H_INCLUDED_


#include <ngx_config.h>
#include <ngx_core.h>
#include <ngx_http.h>

#include "ngx_http_v2_pq_core.h"


typedef struct ngx_http_v2_pq_ctx_s  ngx_http_v2_pq_ctx_t;

struct ngx_http_v2_pq_ctx_s {
    ngx_http_v2_pq_table_t   *table;
    ngx_http_v2_pq_event_t   *events;
    uint32_t                  event_cap;
    ngx_msec_t                last_pass;
    ngx_flag_t                enforce;
    ngx_flag_t                dirty;
};


/* Create the per-connection quota table from the server configuration.
 * No-op (returns NGX_OK with h2c->pq == NULL) when the quota is disabled. */
ngx_int_t ngx_http_v2_pq_init(ngx_http_v2_connection_t *h2c);

/* Pool cleanup handler: free the core table and log a final summary. */
void ngx_http_v2_pq_pool_cleanup(void *data);

/* Register / remove / reprioritize a stream row. */
void ngx_http_v2_pq_attach(ngx_http_v2_connection_t *h2c,
    ngx_http_v2_stream_t *stream);
void ngx_http_v2_pq_detach(ngx_http_v2_connection_t *h2c,
    ngx_http_v2_stream_t *stream);
void ngx_http_v2_pq_priority(ngx_http_v2_connection_t *h2c,
    ngx_http_v2_stream_t *stream);

/* Feed queued / sent DATA bytes into the row demand meter. */
void ngx_http_v2_pq_data_queued(ngx_http_v2_connection_t *h2c,
    ngx_http_v2_stream_t *stream, size_t bytes);
void ngx_http_v2_pq_data_sent(ngx_http_v2_connection_t *h2c,
    ngx_http_v2_stream_t *stream, size_t bytes);

/* Run a scheduling pass.  Non-forced calls are coalesced to ~1 ms. */
void ngx_http_v2_pq_schedule(ngx_http_v2_connection_t *h2c,
    ngx_uint_t force);

/* Gate used by the output path: 0 means the stream is parked by the quota
 * scheduler and must not be woken to produce more frames.  Always returns
 * 1 when the feature is absent or in observe-only mode. */
ngx_flag_t ngx_http_v2_pq_runnable(ngx_http_v2_connection_t *h2c,
    ngx_http_v2_stream_t *stream);


#endif /* _NGX_HTTP_V2_PQ_H_INCLUDED_ */
