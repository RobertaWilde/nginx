/*
 * Copyright (C) Nginx, Inc.
 *
 * HTTP/2 priority quota glue.  Drives the connection-stream-priority-quota
 * table from stream creation, priority changes, DATA queue/send and stream
 * teardown, and turns scheduler decisions into log observability and
 * write-event wakeups.
 */


#include <ngx_config.h>
#include <ngx_core.h>
#include <ngx_http.h>

#include "ngx_http_v2_pq.h"


#define NGX_HTTP_V2_PQ_CAPACITY_MAX     65536
#define NGX_HTTP_V2_PQ_PASS_INTERVAL_MS 1


static ngx_http_v2_stream_t *
ngx_http_v2_pq_find_stream(ngx_http_v2_connection_t *h2c, uint32_t sid)
{
    ngx_http_v2_srv_conf_t  *h2scf;
    ngx_http_v2_node_t      *node;
    ngx_uint_t                index;

    h2scf = ngx_http_get_module_srv_conf(h2c->http_connection->conf_ctx,
                                         ngx_http_v2_module);

    index = ((ngx_uint_t) sid >> 1) & h2scf->streams_index_mask;

    for (node = h2c->streams_index[index]; node; node = node->index) {
        if (node->id == sid) {
            return node->stream;
        }
    }

    return NULL;
}


/*
 * Resume a stream's fake connection write event using the same mechanism as
 * ngx_http_v2_handle_stream() in the v2 filter.
 */
static void
ngx_http_v2_pq_wake(ngx_http_v2_stream_t *stream)
{
    ngx_connection_t  *fc;
    ngx_event_t       *wev;

    if (stream->waiting || stream->blocked) {
        return;
    }

    fc = stream->request->connection;
    wev = fc->write;

    if (!fc->error && stream->exhausted) {
        return;
    }

    wev->active = 0;
    wev->ready = 1;

    if (!fc->error && wev->delayed) {
        return;
    }

    ngx_post_event(wev, &ngx_posted_events);
}


ngx_int_t
ngx_http_v2_pq_init(ngx_http_v2_connection_t *h2c)
{
    ngx_pool_cleanup_t       *cln;
    ngx_http_v2_pq_ctx_t    *pq;
    ngx_http_v2_srv_conf_t   *h2scf;
    uint32_t                  capacity;

    h2scf = ngx_http_get_module_srv_conf(h2c->http_connection->conf_ctx,
                                         ngx_http_v2_module);

    h2c->pq = NULL;

    /* quota == 0 explicitly disables the whole subsystem. */
    if (h2scf->pq_quota == 0) {
        return NGX_OK;
    }

    capacity = h2scf->concurrent_streams + 64;

    if (capacity < 64) {
        capacity = 64;
    }

    if (capacity > NGX_HTTP_V2_PQ_CAPACITY_MAX) {
        capacity = NGX_HTTP_V2_PQ_CAPACITY_MAX;
    }

    pq = ngx_pcalloc(h2c->connection->pool, sizeof(ngx_http_v2_pq_ctx_t));
    if (pq == NULL) {
        return NGX_ERROR;
    }

    pq->events = ngx_palloc(h2c->connection->pool,
                           capacity * sizeof(ngx_http_v2_pq_event_t));
    if (pq->events == NULL) {
        return NGX_ERROR;
    }

    pq->event_cap = capacity;
    pq->enforce = h2scf->pq_preempt ? 1 : 0;

    pq->table = ngx_http_v2_pq_table_create(
                    (uint32_t) (uintptr_t) h2c, capacity,
                    (uint64_t) h2scf->pq_quota);
    if (pq->table == NULL) {
        ngx_log_error(NGX_LOG_EMERG, h2c->connection->log, 0,
                      "http2 priority quota table allocation failed");
        return NGX_ERROR;
    }

    cln = ngx_pool_cleanup_add(h2c->connection->pool, 0);
    if (cln == NULL) {
        ngx_http_v2_pq_table_destroy(pq->table);
        return NGX_ERROR;
    }

    cln->handler = ngx_http_v2_pq_pool_cleanup;
    cln->data = h2c;

    h2c->pq = pq;

    ngx_log_error(NGX_LOG_INFO, h2c->connection->log, 0,
                  "http2 priority quota enabled: quota=%uz bytes, "
                  "table_capacity=%ui streams, preemption=%s",
                  h2scf->pq_quota, (ngx_uint_t) capacity,
                  pq->enforce ? "on" : "observe-only");

    return NGX_OK;
}


void
ngx_http_v2_pq_pool_cleanup(void *data)
{
    ngx_http_v2_connection_t  *h2c = data;
    ngx_http_v2_pq_ctx_t      *pq = h2c->pq;
    ngx_http_v2_pq_table_t    *table;

    if (pq == NULL || pq->table == NULL) {
        return;
    }

    table = pq->table;

    ngx_log_error(NGX_LOG_INFO, h2c->connection->log, 0,
                  "http2 priority quota summary: live_streams=%ui, "
                  "passes=%uL, preemptions=%uL, resumes=%uL, "
                  "quota_exhausted_passes=%uL",
                  (ngx_uint_t) table->live,
                  table->passes, table->preempt_events,
                  table->resume_events, table->exhausted_passes);

    ngx_http_v2_pq_table_destroy(table);
    pq->table = NULL;
    h2c->pq = NULL;
}


void
ngx_http_v2_pq_attach(ngx_http_v2_connection_t *h2c,
    ngx_http_v2_stream_t *stream)
{
    ngx_http_v2_pq_ctx_t    *pq = h2c->pq;
    ngx_http_v2_pq_row_t    *row;
    uint32_t                 sid;
    uint8_t                  urgency;

    if (pq == NULL || pq->table == NULL) {
        return;
    }

    sid = (uint32_t) stream->node->id;
    urgency = (uint8_t) stream->priority.effective.urgency;

    row = ngx_http_v2_pq_stream_add(pq->table, sid, urgency,
                                    (uint64_t) ngx_current_msec);
    if (row == NULL) {
        ngx_log_error(NGX_LOG_WARN, h2c->connection->log, 0,
                      "http2 priority quota: cannot track stream %ui "
                      "(table full), priority enforcement skipped",
                      stream->node->id);
        return;
    }

    stream->pq_preempts = 0;

    /*
     * A single baseline credit keeps the stream eligible for a grant and
     * wakeup before any response DATA is queued; the output filter adds
     * real byte demand on top.  This guarantees a parked stream is
     * reconsidered when connection quota is released.
     */
    ngx_http_v2_pq_stream_demand(pq->table, sid, 1);

    ngx_log_debug3(NGX_LOG_DEBUG_HTTP, h2c->connection->log, 0,
                   "http2 priority quota: attach stream %ui urgency %ui "
                   "seq %ui",
                   stream->node->id, (ngx_uint_t) urgency,
                   (ngx_uint_t) row->seq);

    /* A new stream can immediately contend for quota and preempt. */
    ngx_http_v2_pq_schedule(h2c, 1);
}


void
ngx_http_v2_pq_detach(ngx_http_v2_connection_t *h2c,
    ngx_http_v2_stream_t *stream)
{
    ngx_http_v2_pq_ctx_t  *pq = h2c->pq;
    uint32_t               sid;

    if (pq == NULL || pq->table == NULL) {
        return;
    }

    sid = (uint32_t) stream->node->id;

    if (!ngx_http_v2_pq_stream_remove(pq->table, sid)) {
        return;
    }

    ngx_log_debug2(NGX_LOG_DEBUG_HTTP, h2c->connection->log, 0,
                   "http2 priority quota: detach stream %ui, "
                   "connection quota used %uL",
                   stream->node->id, pq->table->quota_used);

    /* Release redistributes the freed connection quota to waiters. */
    ngx_http_v2_pq_schedule(h2c, 1);
}


void
ngx_http_v2_pq_priority(ngx_http_v2_connection_t *h2c,
    ngx_http_v2_stream_t *stream)
{
    ngx_http_v2_pq_ctx_t  *pq = h2c->pq;
    uint32_t               sid;
    uint8_t                urgency;

    if (pq == NULL || pq->table == NULL) {
        return;
    }

    sid = (uint32_t) stream->node->id;
    urgency = (uint8_t) stream->priority.effective.urgency;

    if (ngx_http_v2_pq_stream_priority(pq->table, sid, urgency) != 0) {
        return;
    }

    ngx_log_debug2(NGX_LOG_DEBUG_HTTP, h2c->connection->log, 0,
                   "http2 priority quota: stream %ui priority -> urgency %ui",
                   stream->node->id, (ngx_uint_t) urgency);

    ngx_http_v2_pq_schedule(h2c, 1);
}


void
ngx_http_v2_pq_data_queued(ngx_http_v2_connection_t *h2c,
    ngx_http_v2_stream_t *stream, size_t bytes)
{
    ngx_http_v2_pq_ctx_t  *pq = h2c->pq;

    if (pq == NULL || pq->table == NULL || bytes == 0) {
        return;
    }

    ngx_http_v2_pq_stream_adjust_demand(pq->table,
                                       (uint32_t) stream->node->id,
                                       (int64_t) bytes);
    pq->dirty = 1;
}


void
ngx_http_v2_pq_data_sent(ngx_http_v2_connection_t *h2c,
    ngx_http_v2_stream_t *stream, size_t bytes)
{
    ngx_http_v2_pq_ctx_t   *pq = h2c->pq;
    ngx_http_v2_pq_row_t   *row;
    uint32_t                sid;

    if (pq == NULL || pq->table == NULL || bytes == 0) {
        return;
    }

    sid = (uint32_t) stream->node->id;

    ngx_http_v2_pq_stream_adjust_demand(pq->table, sid, -(int64_t) bytes);

    row = ngx_http_v2_pq_stream_find(pq->table, sid);
    if (row != NULL && row->demand == 0) {
        ngx_http_v2_pq_stream_demand(pq->table, sid, 1);
    }

    pq->dirty = 1;
}


static void
ngx_http_v2_pq_log_events(ngx_http_v2_connection_t *h2c,
    ngx_http_v2_pq_ctx_t *pq, const ngx_http_v2_pq_result_t *result)
{
    uint32_t                        i;
    const ngx_http_v2_pq_event_t   *event;
    ngx_http_v2_stream_t           *stream;

    for (i = 0; i < result->events; i++) {
        event = &pq->events[i];

        if (event->kind == NGX_HTTP_V2_PQ_EVENT_PREEMPT) {

            ngx_log_error(NGX_LOG_WARN, h2c->connection->log, 0,
                          "http2 priority quota: preempted stream %ui "
                          "(urgency %ui) by stream %ui (urgency %ui); "
                          "reclaimed %uz quota bytes; victim preemptions "
                          "now %ui",
                          (ngx_uint_t) event->victim_sid,
                          (ngx_uint_t) event->victim_urgency,
                          (ngx_uint_t) event->winner_sid,
                          (ngx_uint_t) event->winner_urgency,
                          (size_t) event->amount,
                          (ngx_uint_t) event->victim_preempts);

            stream = ngx_http_v2_pq_find_stream(h2c, event->victim_sid);
            if (stream != NULL) {
                stream->pq_preempts++;
            }

        } else {

            ngx_log_error(NGX_LOG_INFO, h2c->connection->log, 0,
                          "http2 priority quota: resumed stream %ui "
                          "(urgency %ui) after preemption; granted %uz "
                          "quota bytes",
                          (ngx_uint_t) event->winner_sid,
                          (ngx_uint_t) event->winner_urgency,
                          (size_t) event->amount);

            stream = ngx_http_v2_pq_find_stream(h2c, event->winner_sid);
            if (stream != NULL) {
                ngx_http_v2_pq_wake(stream);
            }
        }
    }

    if (result->event_total > result->events) {
        ngx_log_error(NGX_LOG_WARN, h2c->connection->log, 0,
                      "http2 priority quota: %uL scheduling events exceeded "
                      "the %ui event buffer; counters remain accurate",
                      (uint64_t) result->event_total,
                      (ngx_uint_t) pq->event_cap);
    }
}


void
ngx_http_v2_pq_schedule(ngx_http_v2_connection_t *h2c, ngx_uint_t force)
{
    ngx_http_v2_pq_ctx_t       *pq = h2c->pq;
    ngx_http_v2_pq_result_t     result;
    ngx_msec_t                  now;
    int                         rc;

    if (pq == NULL || pq->table == NULL) {
        return;
    }

    now = ngx_current_msec;

    if (!force && !pq->dirty
        && (ngx_msec_t) (now - pq->last_pass)
           < NGX_HTTP_V2_PQ_PASS_INTERVAL_MS)
    {
        return;
    }

    pq->last_pass = now;
    pq->dirty = 0;

    (void) ngx_http_v2_pq_table_schedule(pq->table, (uint64_t) now,
                                         &result, pq->events, pq->event_cap);

    rc = ngx_http_v2_pq_table_check(pq->table);
    if (rc != 0) {
        /*
         * Never let a bookkeeping inconsistency take down the connection:
         * log it and continue with enforcement fail-open at the gate.
         */
        ngx_log_error(NGX_LOG_ALERT, h2c->connection->log, 0,
                      "http2 priority quota ledger invariant failed: %d",
                      rc);
    }

    ngx_http_v2_pq_log_events(h2c, pq, &result);

    ngx_log_debug6(NGX_LOG_DEBUG_HTTP, h2c->connection->log, 0,
                   "http2 priority quota pass: candidates %ui granted %ui "
                   "waiting %ui preempted %ui used %uL/%uL",
                   (ngx_uint_t) result.candidates,
                   (ngx_uint_t) result.granted_rows,
                   (ngx_uint_t) result.waiting_rows,
                   (ngx_uint_t) result.preempted_rows,
                   result.quota_used, pq->table->quota_total);
}


ngx_flag_t
ngx_http_v2_pq_runnable(ngx_http_v2_connection_t *h2c,
    ngx_http_v2_stream_t *stream)
{
    ngx_http_v2_pq_ctx_t  *pq = h2c->pq;
    ngx_http_v2_pq_row_t  *row;

    if (pq == NULL || pq->table == NULL || !pq->enforce) {
        return 1;
    }

    row = ngx_http_v2_pq_stream_find(pq->table,
                                     (uint32_t) stream->node->id);
    if (row == NULL) {
        /* Row tracking unavailable (e.g. table full): fail open. */
        return 1;
    }

    if (row->grant == 0
        && (row->state == NGX_HTTP_V2_PQ_ROW_WAITING
            || row->state == NGX_HTTP_V2_PQ_ROW_PREEMPTED))
    {
        return 0;
    }

    return 1;
}
