/*
 * Copyright (C) Nginx, Inc.
 *
 * HTTP/2 priority quota table and scheduler core.  See
 * ngx_http_v2_pq_core.h for the structural model and invariants.
 */


#include "ngx_http_v2_pq_core.h"

#include <stdlib.h>
#include <string.h>


static uint32_t
ngx_http_v2_pq_hash(const ngx_http_v2_pq_table_t *table, uint32_t sid)
{
    uint32_t h = sid;

    h ^= h >> 16;
    h *= 0x85ebca6bu;
    h ^= h >> 13;
    h *= 0xc2b2ae35u;
    h ^= h >> 16;

    return h & table->hash_mask;
}


static void
ngx_http_v2_pq_bucket_append(ngx_http_v2_pq_table_t *table, uint32_t idx,
    uint8_t urgency)
{
    ngx_http_v2_pq_row_t *row = &table->rows[idx];

    row->bucket_next = NGX_HTTP_V2_PQ_SLOT_INVALID;

    if (table->bucket_tail[urgency]
        == NGX_HTTP_V2_PQ_SLOT_INVALID)
    {
        table->bucket_head[urgency] = idx;
        table->bucket_tail[urgency] = idx;

    } else {
        table->rows[table->bucket_tail[urgency]].bucket_next = idx;
        table->bucket_tail[urgency] = idx;
    }
}


static void
ngx_http_v2_pq_bucket_unlink(ngx_http_v2_pq_table_t *table, uint32_t idx,
    uint8_t urgency)
{
    uint32_t cur, prev;

    cur = table->bucket_head[urgency];
    prev = NGX_HTTP_V2_PQ_SLOT_INVALID;

    while (cur != NGX_HTTP_V2_PQ_SLOT_INVALID) {
        if (cur == idx) {
            uint32_t next = table->rows[cur].bucket_next;

            if (prev == NGX_HTTP_V2_PQ_SLOT_INVALID) {
                table->bucket_head[urgency] = next;
            } else {
                table->rows[prev].bucket_next = next;
            }

            if (table->bucket_tail[urgency] == idx) {
                table->bucket_tail[urgency] = prev;
            }

            return;
        }

        prev = cur;
        cur = table->rows[cur].bucket_next;
    }
}


static void
ngx_http_v2_pq_hash_unlink(ngx_http_v2_pq_table_t *table, uint32_t idx)
{
    ngx_http_v2_pq_row_t *row = &table->rows[idx];
    uint32_t h = ngx_http_v2_pq_hash(table, row->sid);
    uint32_t cur, prev;

    cur = table->hash[h];
    prev = NGX_HTTP_V2_PQ_SLOT_INVALID;

    while (cur != NGX_HTTP_V2_PQ_SLOT_INVALID) {
        if (cur == idx) {
            if (prev == NGX_HTTP_V2_PQ_SLOT_INVALID) {
                table->hash[h] = row->hash_next;
            } else {
                table->rows[prev].hash_next = row->hash_next;
            }
            return;
        }

        prev = cur;
        cur = table->rows[cur].hash_next;
    }
}


ngx_http_v2_pq_table_t *
ngx_http_v2_pq_table_create(uint32_t conn_id, uint32_t capacity,
    uint64_t quota_total)
{
    ngx_http_v2_pq_table_t *table;
    uint32_t               hash_size, i;

    if (capacity == 0) {
        capacity = 1;
    }

    hash_size = 16;
    while (hash_size < capacity && hash_size < (1u << 31)) {
        hash_size <<= 1;
    }

    table = calloc(1, sizeof(ngx_http_v2_pq_table_t));
    if (table == NULL) {
        return NULL;
    }

    table->rows = calloc(capacity, sizeof(ngx_http_v2_pq_row_t));
    table->hash = malloc(hash_size * sizeof(uint32_t));

    if (table->rows == NULL || table->hash == NULL) {
        free(table->rows);
        free(table->hash);
        free(table);
        return NULL;
    }

    for (i = 0; i < hash_size; i++) {
        table->hash[i] = NGX_HTTP_V2_PQ_SLOT_INVALID;
    }

    for (i = 0; i < NGX_HTTP_V2_PQ_URGENCY_NUM; i++) {
        table->bucket_head[i] = NGX_HTTP_V2_PQ_SLOT_INVALID;
        table->bucket_tail[i] = NGX_HTTP_V2_PQ_SLOT_INVALID;
    }

    table->conn_id = conn_id;
    table->capacity = capacity;
    table->hash_size = hash_size;
    table->hash_mask = hash_size - 1;
    table->free_head = NGX_HTTP_V2_PQ_SLOT_INVALID;
    table->quota_total = quota_total;

    return table;
}


void
ngx_http_v2_pq_table_destroy(ngx_http_v2_pq_table_t *table)
{
    if (table == NULL) {
        return;
    }

    free(table->rows);
    free(table->hash);
    free(table);
}


ngx_http_v2_pq_row_t *
ngx_http_v2_pq_stream_find(const ngx_http_v2_pq_table_t *table, uint32_t sid)
{
    uint32_t                     h, idx;
    const ngx_http_v2_pq_row_t  *row;

    if (table == NULL || sid == 0) {
        return NULL;
    }

    h = ngx_http_v2_pq_hash(table, sid);
    idx = table->hash[h];

    while (idx != NGX_HTTP_V2_PQ_SLOT_INVALID) {
        row = &table->rows[idx];

        if (row->state != NGX_HTTP_V2_PQ_ROW_FREE && row->sid == sid) {
            return (ngx_http_v2_pq_row_t *) row;
        }

        idx = row->hash_next;
    }

    return NULL;
}


ngx_http_v2_pq_row_t *
ngx_http_v2_pq_stream_add(ngx_http_v2_pq_table_t *table, uint32_t sid,
    uint8_t urgency, uint64_t now_ms)
{
    ngx_http_v2_pq_row_t  *row;
    uint32_t                idx, h;

    if (table == NULL || sid == 0
        || urgency > NGX_HTTP_V2_PQ_URGENCY_MAX)
    {
        return NULL;
    }

    if (ngx_http_v2_pq_stream_find(table, sid) != NULL) {
        return NULL;
    }

    if (table->free_head != NGX_HTTP_V2_PQ_SLOT_INVALID) {
        idx = table->free_head;
        table->free_head = table->rows[idx].free_next;

    } else {
        if (table->slot_high >= table->capacity) {
            return NULL;
        }

        idx = table->slot_high++;
    }

    row = &table->rows[idx];
    memset(row, 0, sizeof(*row));

    row->sid = sid;
    row->seq = table->next_seq++;
    row->urgency = urgency;
    row->state = NGX_HTTP_V2_PQ_ROW_ACTIVE;
    row->born_ms = now_ms;
    row->hash_next = NGX_HTTP_V2_PQ_SLOT_INVALID;
    row->bucket_next = NGX_HTTP_V2_PQ_SLOT_INVALID;
    row->free_next = NGX_HTTP_V2_PQ_SLOT_INVALID;

    h = ngx_http_v2_pq_hash(table, sid);
    row->hash_next = table->hash[h];
    table->hash[h] = idx;

    ngx_http_v2_pq_bucket_append(table, idx, urgency);

    table->live++;

    return row;
}


int
ngx_http_v2_pq_stream_remove(ngx_http_v2_pq_table_t *table, uint32_t sid)
{
    ngx_http_v2_pq_row_t  *row;
    uint32_t                idx;

    row = ngx_http_v2_pq_stream_find(table, sid);

    if (row == NULL) {
        return 0;
    }

    idx = (uint32_t) (row - table->rows);

    /*
     * The quota balance lives on the connection table; returning a row's
     * tagged grant is a connection-level refund, never a per-stream edit
     * of an independent balance.
     */
    if (row->grant != 0) {
        table->quota_used -= row->grant;
    }

    ngx_http_v2_pq_hash_unlink(table, idx);
    ngx_http_v2_pq_bucket_unlink(table, idx, row->urgency);

    memset(row, 0, sizeof(*row));
    row->state = NGX_HTTP_V2_PQ_ROW_FREE;
    row->free_next = table->free_head;
    table->free_head = idx;

    table->live--;

    return 1;
}


int
ngx_http_v2_pq_stream_priority(ngx_http_v2_pq_table_t *table, uint32_t sid,
    uint8_t urgency)
{
    ngx_http_v2_pq_row_t  *row;
    uint32_t                idx;

    if (table == NULL || urgency > NGX_HTTP_V2_PQ_URGENCY_MAX) {
        return -1;
    }

    row = ngx_http_v2_pq_stream_find(table, sid);

    if (row == NULL) {
        return -1;
    }

    if (row->urgency == urgency) {
        return 0;
    }

    idx = (uint32_t) (row - table->rows);

    ngx_http_v2_pq_bucket_unlink(table, idx, row->urgency);
    row->urgency = urgency;
    ngx_http_v2_pq_bucket_append(table, idx, urgency);

    return 0;
}


void
ngx_http_v2_pq_stream_demand(ngx_http_v2_pq_table_t *table, uint32_t sid,
    uint64_t demand)
{
    ngx_http_v2_pq_row_t  *row;

    row = ngx_http_v2_pq_stream_find(table, sid);

    if (row != NULL) {
        row->demand = demand;
    }
}


void
ngx_http_v2_pq_stream_adjust_demand(ngx_http_v2_pq_table_t *table,
    uint32_t sid, int64_t delta)
{
    ngx_http_v2_pq_row_t  *row;
    int64_t                 value;

    row = ngx_http_v2_pq_stream_find(table, sid);

    if (row == NULL) {
        return;
    }

    value = (int64_t) row->demand + delta;
    row->demand = (value > 0) ? (uint64_t) value : 0;
}


static ngx_http_v2_pq_row_t *
ngx_http_v2_pq_find_victim(const ngx_http_v2_pq_table_t *table,
    uint8_t winner_urgency)
{
    ngx_http_v2_pq_row_t       *best = NULL;
    const ngx_http_v2_pq_row_t *row;
    uint32_t                    idx;

    /*
     * Preempt only strictly lower-priority holders (higher urgency value).
     * Victim order: lowest priority first, then largest reclaimable grant,
     * then oldest registration, so decisions are deterministic.
     */
    for (idx = 0; idx < table->slot_high; idx++) {
        row = &table->rows[idx];

        if (row->state == NGX_HTTP_V2_PQ_ROW_FREE || row->grant == 0) {
            continue;
        }

        if (row->urgency <= winner_urgency) {
            continue;
        }

        if (best == NULL
            || row->urgency > best->urgency
            || (row->urgency == best->urgency
                && (row->grant > best->grant
                    || (row->grant == best->grant
                        && row->seq < best->seq))))
        {
            best = (ngx_http_v2_pq_row_t *) row;
        }
    }

    return best;
}


static void
ngx_http_v2_pq_emit(ngx_http_v2_pq_event_t *events, uint32_t event_cap,
    uint32_t *written, uint32_t *total, uint8_t kind,
    const ngx_http_v2_pq_row_t *winner, const ngx_http_v2_pq_row_t *other,
    uint64_t amount)
{
    ngx_http_v2_pq_event_t  *event;

    (*total)++;

    if (events == NULL || *written >= event_cap) {
        return;
    }

    event = &events[(*written)++];
    memset(event, 0, sizeof(*event));

    event->kind = kind;
    event->amount = amount;

    if (kind == NGX_HTTP_V2_PQ_EVENT_PREEMPT) {
        event->winner_sid = winner->sid;
        event->winner_urgency = winner->urgency;
        event->victim_sid = other->sid;
        event->victim_urgency = other->urgency;
        event->victim_preempts = other->preempts;

    } else {
        event->winner_sid = winner->sid;
        event->winner_urgency = winner->urgency;
        event->victim_sid = winner->sid;
        event->victim_urgency = winner->urgency;
        event->victim_preempts = winner->preempts;
    }
}


uint32_t
ngx_http_v2_pq_table_schedule(ngx_http_v2_pq_table_t *table, uint64_t now_ms,
    ngx_http_v2_pq_result_t *result, ngx_http_v2_pq_event_t *events,
    uint32_t event_cap)
{
    ngx_http_v2_pq_row_t   *row, *victim;
    uint64_t                available, want, give;
    uint32_t                written = 0, total = 0;
    uint32_t                candidates = 0, granted_rows = 0;
    uint32_t                waiting_rows = 0, preempted_rows = 0;
    uint32_t                urgency, idx;

    if (table == NULL) {
        return 0;
    }

    (void) now_ms;

    table->passes++;

    if (result != NULL) {
        memset(result, 0, sizeof(*result));
    }

    /* Clear per-pass transient markers over the fixed slot array. */
    for (idx = 0; idx < table->slot_high; idx++) {
        if (table->rows[idx].state != NGX_HTTP_V2_PQ_ROW_FREE) {
            table->rows[idx].resumed = 0;
            table->rows[idx].churned = 0;
        }
    }

    /* Ledger invariant: quota_used is the sum of tagged row grants. */
    available = table->quota_total - table->quota_used;

    for (urgency = 0; urgency < NGX_HTTP_V2_PQ_URGENCY_NUM; urgency++) {
        idx = table->bucket_head[urgency];

        while (idx != NGX_HTTP_V2_PQ_SLOT_INVALID) {
            row = &table->rows[idx];

            /* Cache the link: event handling never mutates the table, but
             * keep the traversal robust if a row is removed concurrently. */
            idx = row->bucket_next;

            if (row->state == NGX_HTTP_V2_PQ_ROW_FREE) {
                continue;
            }

            /* Demand shrank (queued data was sent): return the excess tag. */
            if (row->grant > row->demand) {
                uint64_t excess = row->grant - row->demand;

                table->quota_used -= excess;
                row->grant = row->demand;
                available += excess;
            }

            if (row->demand == 0) {
                /* Grant was reconciled down to zero above; row is idle. */
                row->state = NGX_HTTP_V2_PQ_ROW_ACTIVE;
                continue;
            }

            candidates++;

            if (row->grant >= row->demand) {
                row->state = NGX_HTTP_V2_PQ_ROW_GRANTED;
                granted_rows++;
                continue;
            }

            want = row->demand - row->grant;

            /*
             * The connection bucket cannot cover the request.  Reclaim
             * quota from strictly lower-priority holders, preempting each
             * victim's whole reservation.  Equal-priority holders are never
             * touched (the all-equal case is strict FIFO sharing).
             */
            while (want > available) {
                victim = ngx_http_v2_pq_find_victim(table, row->urgency);

                if (victim == NULL) {
                    break;
                }

                uint64_t reclaim = victim->grant;

                table->quota_used -= reclaim;
                available += reclaim;

                victim->grant = 0;
                victim->state = NGX_HTTP_V2_PQ_ROW_PREEMPTED;
                victim->churned = 1;
                victim->preempts++;
                table->preempt_events++;

                ngx_http_v2_pq_emit(events, event_cap, &written, &total,
                                    NGX_HTTP_V2_PQ_EVENT_PREEMPT,
                                    row, victim, reclaim);
            }

            give = (want < available) ? want : available;

            if (give > 0) {
                /* The authoritative connection-level quota deduction. */
                table->quota_used += give;
                row->grant += give;
                available -= give;
                table->granted_credits += give;
                row->charged += give;

                /*
                 * Recovery from a park imposed by an earlier pass.  A row
                 * churned inside this pass started the pass as granted and
                 * needs no cross-pass wakeup.
                 */
                if (!row->churned
                    && (row->state == NGX_HTTP_V2_PQ_ROW_WAITING
                        || row->state == NGX_HTTP_V2_PQ_ROW_PREEMPTED))
                {
                    /* Recovered after a preemption in an earlier pass. */
                    row->resumed = 1;
                    row->resumes++;
                    table->resume_events++;

                    ngx_http_v2_pq_emit(events, event_cap, &written, &total,
                                        NGX_HTTP_V2_PQ_EVENT_RESUME,
                                        row, row, give);
                }

                row->state = NGX_HTTP_V2_PQ_ROW_GRANTED;
                granted_rows++;

            } else {
                if (row->grant > 0) {
                    /* Already holds a partial reservation: stay runnable
                     * even though the extra demand could not be granted. */
                    row->state = NGX_HTTP_V2_PQ_ROW_GRANTED;
                    granted_rows++;

                } else {
                    row->state = NGX_HTTP_V2_PQ_ROW_WAITING;
                    waiting_rows++;
                    table->exhausted_passes++;
                }
            }
        }
    }

    for (idx = 0; idx < table->slot_high; idx++) {
        if (table->rows[idx].churned) {
            preempted_rows++;
        }
    }

    if (result != NULL) {
        result->candidates = candidates;
        result->granted_rows = granted_rows;
        result->waiting_rows = waiting_rows;
        result->preempted_rows = preempted_rows;
        result->events = written;
        result->event_total = total;
        result->quota_used = table->quota_used;
        result->quota_remaining = table->quota_total - table->quota_used;
    }

    return written;
}


int
ngx_http_v2_pq_table_check(const ngx_http_v2_pq_table_t *table)
{
    const ngx_http_v2_pq_row_t  *row;
    uint64_t                     grant_sum = 0;
    uint32_t                     live = 0;
    uint32_t                     i, h, u, cur, count;

    if (table == NULL) {
        return -1;
    }

    /* Hash chains must be consistent and hash to their bucket. */
    for (h = 0; h < table->hash_size; h++) {
        cur = table->hash[h];
        count = 0;

        while (cur != NGX_HTTP_V2_PQ_SLOT_INVALID) {
            if (cur >= table->capacity || ++count > table->capacity) {
                return 1;
            }

            row = &table->rows[cur];

            if (row->state == NGX_HTTP_V2_PQ_ROW_FREE
                || ngx_http_v2_pq_hash(table, row->sid) != h)
            {
                return 2;
            }

            cur = row->hash_next;
        }
    }

    /* Urgency FIFO buckets must chain every live row exactly once. */
    for (u = 0; u < NGX_HTTP_V2_PQ_URGENCY_NUM; u++) {
        cur = table->bucket_head[u];
        count = 0;

        while (cur != NGX_HTTP_V2_PQ_SLOT_INVALID) {
            if (cur >= table->capacity || ++count > table->capacity) {
                return 3;
            }

            row = &table->rows[cur];

            if (row->state == NGX_HTTP_V2_PQ_ROW_FREE
                || row->urgency != u)
            {
                return 4;
            }

            cur = row->bucket_next;
        }
    }

    for (i = 0; i < table->slot_high; i++) {
        row = &table->rows[i];

        if (row->state == NGX_HTTP_V2_PQ_ROW_FREE) {
            continue;
        }

        live++;
        grant_sum += row->grant;

        if (row->sid == 0 || row->urgency > NGX_HTTP_V2_PQ_URGENCY_MAX) {
            return 5;
        }

        if (row->grant > row->demand) {
            return 6;
        }

        if (row->state == NGX_HTTP_V2_PQ_ROW_GRANTED && row->grant == 0) {
            return 7;
        }

        if ((row->state == NGX_HTTP_V2_PQ_ROW_PREEMPTED
             || row->state == NGX_HTTP_V2_PQ_ROW_WAITING)
            && row->grant != 0)
        {
            return 8;
        }
    }

    if (live != table->live) {
        return 9;
    }

    if (grant_sum != table->quota_used) {
        return 10;
    }

    if (table->quota_used > table->quota_total) {
        return 11;
    }

    return 0;
}


const char *
ngx_http_v2_pq_state_name(uint8_t state)
{
    switch (state) {
    case NGX_HTTP_V2_PQ_ROW_FREE:
        return "free";
    case NGX_HTTP_V2_PQ_ROW_ACTIVE:
        return "active";
    case NGX_HTTP_V2_PQ_ROW_GRANTED:
        return "granted";
    case NGX_HTTP_V2_PQ_ROW_PREEMPTED:
        return "preempted";
    case NGX_HTTP_V2_PQ_ROW_WAITING:
        return "waiting";
    default:
        return "unknown";
    }
}
