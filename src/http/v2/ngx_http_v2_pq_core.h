/*
 * Copyright (C) Nginx, Inc.
 *
 * HTTP/2 stream priority quota and preemption engine.
 *
 * This file is intentionally free of nginx core dependencies so that the
 * connection/stream/priority/quota table and its scheduler can be compiled
 * and exercised by a standalone unit/benchmark harness.  The nginx glue in
 * ngx_http_v2_pq.c drives it from the HTTP/2 connection lifecycle.
 *
 * Structural model (the "connection - stream - priority - quota" table):
 *
 *   ngx_http_v2_pq_table_t   one row per HTTP/2 connection; owns the single
 *                            connection-wide quota bucket (quota_total /
 *                            quota_used).  Quota is deducted ONLY here, at
 *                            connection granularity.
 *   ngx_http_v2_pq_row_t     one row per stream on that connection; carries
 *                            the stream id, its RFC 9218 urgency priority and
 *                            the quota grant tagged to the stream.  The row
 *                            has no independent quota balance: its "grant" is
 *                            merely a reservation tag against the connection
 *                            bucket and its "charged" counter is metering
 *                            only.
 *
 * Urgency follows ngx_http_priority_t / RFC 9218: 0 is the highest
 * priority, 7 the lowest.
 */


#ifndef _NGX_HTTP_V2_PQ_CORE_H_INCLUDED_
#define _NGX_HTTP_V2_PQ_CORE_H_INCLUDED_


#include <stddef.h>
#include <stdint.h>


#define NGX_HTTP_V2_PQ_URGENCY_MIN          0
#define NGX_HTTP_V2_PQ_URGENCY_MAX          7
#define NGX_HTTP_V2_PQ_URGENCY_NUM          8

#define NGX_HTTP_V2_PQ_SLOT_INVALID         0xffffffffu


/* Row lifecycle.  Only FREE rows are absent from the table. */
typedef enum {
    NGX_HTTP_V2_PQ_ROW_FREE = 0,   /* slot recycled / never used */
    NGX_HTTP_V2_PQ_ROW_ACTIVE = 1,  /* registered, holds no grant */
    NGX_HTTP_V2_PQ_ROW_GRANTED = 2, /* holds a connection quota grant */
    NGX_HTTP_V2_PQ_ROW_PREEMPTED = 3, /* grant revoked by a higher priority */
    NGX_HTTP_V2_PQ_ROW_WAITING = 4  /* wants quota, got nothing this pass */
} ngx_http_v2_pq_row_state_e;


typedef enum {
    NGX_HTTP_V2_PQ_EVENT_PREEMPT = 1,
    NGX_HTTP_V2_PQ_EVENT_RESUME = 2
} ngx_http_v2_pq_event_kind_e;


typedef struct ngx_http_v2_pq_table_s  ngx_http_v2_pq_table_t;
typedef struct ngx_http_v2_pq_row_s     ngx_http_v2_pq_row_t;
typedef struct ngx_http_v2_pq_event_s  ngx_http_v2_pq_event_t;
typedef struct ngx_http_v2_pq_result_s ngx_http_v2_pq_result_t;


struct ngx_http_v2_pq_row_s {
    uint32_t    sid;            /* HTTP/2 stream identifier (table key) */
    uint32_t    seq;            /* monotonic registration order, FIFO tie-break */
    uint32_t    hash_next;      /* next row in the sid hash chain (slot index) */
    uint32_t    bucket_next;    /* next row in the urgency FIFO bucket (slot) */
    uint32_t    free_next;      /* next free slot (slot index) */

    uint8_t     urgency;        /* 0..7, lower means higher priority */
    uint8_t     state;          /* ngx_http_v2_pq_row_state_e */
    uint8_t     resumed;        /* transient: recovered from a prior preemption */
    uint8_t     churned;        /* transient: preempted inside the current pass */

    uint64_t    born_ms;        /* caller clock at registration (observability) */
    uint64_t    demand;         /* credits (bytes) the stream currently wants */
    uint64_t    grant;          /* reservation tagged on the connection bucket */
    uint64_t    charged;        /* cumulative metered credits (not a balance) */

    uint32_t    preempts;       /* times this row was preempted */
    uint32_t    resumes;        /* times it recovered after preemption */
};


struct ngx_http_v2_pq_event_s {
    uint8_t      kind;          /* ngx_http_v2_pq_event_kind_e */
    uint8_t      winner_urgency;
    uint8_t      victim_urgency;
    uint8_t      reserved;

    uint32_t     winner_sid;    /* stream that gained quota */
    uint32_t     victim_sid;    /* stream preempted (PREEMPT) or resumed (RESUME) */
    uint32_t     victim_preempts;

    uint64_t     amount;        /* reclaimed credits (PREEMPT) / granted (RESUME) */
};


struct ngx_http_v2_pq_result_s {
    uint32_t     candidates;    /* live rows with outstanding demand */
    uint32_t     granted_rows;  /* rows holding grant > 0 after the pass */
    uint32_t     waiting_rows;  /* rows parked with grant == 0 */
    uint32_t     preempted_rows;/* rows in PREEMPTED state after the pass */
    uint32_t     events;        /* events written to the caller array */
    uint32_t     event_total;   /* total events generated (may exceed cap) */
    uint64_t     quota_used;
    uint64_t     quota_remaining;
};


/*
 * The connection side of the "connection - stream - priority - quota"
 * table.  There is exactly one of these per HTTP/2 connection.  The quota
 * ledger (quota_total / quota_used) lives here and every deduction or
 * refund goes through the helpers in ngx_http_v2_pq_core.c; stream rows
 * never carry their own spendable balance.
 */
struct ngx_http_v2_pq_table_s {
    uint32_t      conn_id;      /* owning connection identifier (logging) */
    uint32_t      capacity;     /* max row slots */
    uint32_t      hash_size;    /* hash bucket count (power of two) */
    uint32_t      hash_mask;

    uint32_t      live;         /* currently registered rows */
    uint32_t      slot_high;    /* highest slot index ever handed out + 1 */
    uint32_t      free_head;    /* recycled free slot, INVALID if none */
    uint32_t      next_seq;     /* monotonic registration sequence */

    uint32_t      bucket_head[NGX_HTTP_V2_PQ_URGENCY_NUM];
    uint32_t      bucket_tail[NGX_HTTP_V2_PQ_URGENCY_NUM];

    /* Connection-level quota bucket: the only quota balance. */
    uint64_t      quota_total;  /* budget per scheduling round */
    uint64_t      quota_used;   /* sum of grants currently tagged to rows */

    /* Cumulative observability counters. */
    uint64_t      passes;
    uint64_t      preempt_events;
    uint64_t      resume_events;
    uint64_t      exhausted_passes;
    uint64_t      granted_credits;

    ngx_http_v2_pq_row_t  *rows;   /* capacity fixed slots */
    uint32_t              *hash;   /* hash_size slot heads */
};


/*
 * Create the per-connection table.  capacity is the maximum number of
 * concurrent stream rows (slots are recycled on removal).  quota_total is
 * the connection-wide quota budget in abstract credits (bytes in nginx).
 * Returns NULL on allocation failure.
 */
ngx_http_v2_pq_table_t *ngx_http_v2_pq_table_create(uint32_t conn_id,
    uint32_t capacity, uint64_t quota_total);

/* Release the table and all of its storage.  NULL is accepted. */
void ngx_http_v2_pq_table_destroy(ngx_http_v2_pq_table_t *table);

/* Register a stream row.  Returns NULL if the table is full or urgency bad. */
ngx_http_v2_pq_row_t *ngx_http_v2_pq_stream_add(
    ngx_http_v2_pq_table_t *table, uint32_t sid, uint8_t urgency,
    uint64_t now_ms);

/* Remove a stream (RST_STREAM / close).  Releases its connection quota tag.
 * Idempotent: returns 1 when a row was removed, 0 when sid was unknown. */
int ngx_http_v2_pq_stream_remove(ngx_http_v2_pq_table_t *table, uint32_t sid);

/* O(1) expected lookup by stream id.  Returns NULL when absent. */
ngx_http_v2_pq_row_t *ngx_http_v2_pq_stream_find(
    const ngx_http_v2_pq_table_t *table, uint32_t sid);

/* Change a stream priority (PRIORITY_UPDATE / Priority header).  Re-buckets
 * the row for the next scheduling pass.  Returns 0 on success, -1 if unknown. */
int ngx_http_v2_pq_stream_priority(ngx_http_v2_pq_table_t *table,
    uint32_t sid, uint8_t urgency);

/* Set the exact outstanding demand (credits). */
void ngx_http_v2_pq_stream_demand(ngx_http_v2_pq_table_t *table,
    uint32_t sid, uint64_t demand);

/* Add/subtract demand; the result is clamped at zero.  Negative deltas are
 * used when queued data has been fully sent. */
void ngx_http_v2_pq_stream_adjust_demand(ngx_http_v2_pq_table_t *table,
    uint32_t sid, int64_t delta);

/*
 * Run one priority-aware scheduling / preemption pass.
 *
 * Rows are visited from urgency 0 (highest) to 7 (lowest), FIFO within an
 * urgency.  Each candidate is reconciled to its demand and draws from the
 * single connection quota bucket.  When the bucket is exhausted and a
 * candidate has strictly higher priority than quota holders, the lowest
 * priority holders are preempted (their whole grant is returned to the
 * connection bucket) until enough quota is reclaimed.  Equal-priority
 * streams never preempt each other: they share FIFO and wait.
 *
 * Generated events are written into events[0..event_cap); the total number
 * generated is returned in result->event_total.  The pass never allocates.
 */
uint32_t ngx_http_v2_pq_table_schedule(ngx_http_v2_pq_table_t *table,
    uint64_t now_ms, ngx_http_v2_pq_result_t *result,
    ngx_http_v2_pq_event_t *events, uint32_t event_cap);

/*
 * Validate the ledger invariants (connection-only deduction):
 *   quota_used == sum(row.grant),  quota_used <= quota_total,
 *   live row count matches the table counter, bucket/hash links consistent.
 * Returns 0 when consistent, non-zero otherwise.  Used by the test harness.
 */
int ngx_http_v2_pq_table_check(const ngx_http_v2_pq_table_t *table);

const char *ngx_http_v2_pq_state_name(uint8_t state);


#endif /* _NGX_HTTP_V2_PQ_CORE_H_INCLUDED_ */
