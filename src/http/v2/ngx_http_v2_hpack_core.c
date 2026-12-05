/*
 * Per-connection HPACK dynamic table core.  See
 * ngx_http_v2_hpack_core.h for the structural contract.
 */


#include "ngx_http_v2_hpack_core.h"

#include <string.h>


static uint32_t
ngx_http_v2_hpack_min(uint32_t a, uint32_t b)
{
    return a < b ? a : b;
}


static void
ngx_http_v2_hpack_segments(const ngx_http_v2_hpack_table_t *table,
    uint32_t off, uint32_t len, ngx_http_v2_hpack_segment_t segments[2])
{
    uint32_t  first;

    if (len == 0) {
        segments[0].data = table->storage + off;
        segments[0].len = 0;
        segments[1].data = table->storage;
        segments[1].len = 0;
        return;
    }

    first = table->storage_size - off;
    if (first > len) {
        first = len;
    }

    segments[0].data = table->storage + off;
    segments[0].len = first;

    if (len > first) {
        segments[1].data = table->storage;
        segments[1].len = len - first;

    } else {
        segments[1].data = table->storage;
        segments[1].len = 0;
    }
}


static void
ngx_http_v2_hpack_clear_entries(ngx_http_v2_hpack_table_t *table)
{
    uint32_t                  i;
    ngx_http_v2_hpack_row_t  *row;

    table->evicted = table->insert_count;
    table->size = 0;
    table->pos = 0;

    if (table->rows == NULL) {
        return;
    }

    for (i = 0; i < table->row_cap; i++) {
        row = &table->rows[i];
        row->seq = 0;
        row->size = 0;
    }
}


static int
ngx_http_v2_hpack_evict_one(ngx_http_v2_hpack_table_t *table)
{
    uint32_t                  seq, slot;
    ngx_http_v2_hpack_row_t  *row;

    if (table->evicted >= table->insert_count) {
        return NGX_HTTP_V2_HPACK_OUT_OF_RANGE;
    }

    seq = table->evicted + 1;
    slot = seq % table->row_cap;
    row = &table->rows[slot];

    if (row->seq != seq) {
        /*
         * A missing row means the index is corrupt.  Do not continue
         * accounting against a live entry.
         */
        return NGX_HTTP_V2_HPACK_ERROR;
    }

    if (table->size < row->size) {
        return NGX_HTTP_V2_HPACK_ERROR;
    }

    table->size -= row->size;
    table->evicted = seq;

    row->seq = 0;
    row->size = 0;

    if (table->size == 0) {
        table->pos = 0;
    }

    return NGX_HTTP_V2_HPACK_OK;
}


static void
ngx_http_v2_hpack_store(ngx_http_v2_hpack_table_t *table, const uint8_t *src,
    uint32_t len, uint32_t *off)
{
    uint32_t  avail;

    *off = table->pos;

    if (len == 0) {
        return;
    }

    avail = table->storage_size - table->pos;

    if (len <= avail) {
        memcpy(table->storage + table->pos, src, len);
        table->pos += len;

        if (table->pos == table->storage_size) {
            table->pos = 0;
        }

        return;
    }

    memcpy(table->storage + table->pos, src, avail);
    memcpy(table->storage, src + avail, len - avail);
    table->pos = len - avail;
}


int
ngx_http_v2_hpack_table_init(ngx_http_v2_hpack_table_t *table,
    ngx_http_v2_hpack_row_t *rows, uint32_t row_cap,
    uint8_t *storage, uint32_t storage_size,
    uint32_t capacity, uint32_t max_capacity)
{
    uint32_t  hard_max;

    if (table == NULL || rows == NULL || storage == NULL || row_cap == 0
        || storage_size == 0)
    {
        return NGX_HTTP_V2_HPACK_ERROR;
    }

    if (row_cap > UINT32_MAX / NGX_HTTP_V2_HPACK_ENTRY_OVERHEAD) {
        hard_max = storage_size;

    } else {
        hard_max = ngx_http_v2_hpack_min(
                       storage_size,
                       row_cap * NGX_HTTP_V2_HPACK_ENTRY_OVERHEAD);
    }

    if (max_capacity > hard_max) {
        max_capacity = hard_max;
    }

    if (capacity > max_capacity) {
        capacity = max_capacity;
    }

    memset(table, 0, sizeof(ngx_http_v2_hpack_table_t));
    memset(rows, 0, row_cap * sizeof(ngx_http_v2_hpack_row_t));

    table->capacity = capacity;
    table->max_capacity = max_capacity;
    table->row_cap = row_cap;
    table->rows = rows;
    table->storage_size = storage_size;
    table->storage = storage;

    return NGX_HTTP_V2_HPACK_OK;
}


int
ngx_http_v2_hpack_table_set_capacity(ngx_http_v2_hpack_table_t *table,
    uint32_t capacity)
{
    int  rc;

    if (table == NULL || table->rows == NULL || table->storage == NULL) {
        return NGX_HTTP_V2_HPACK_ERROR;
    }

    if (capacity > table->max_capacity) {
        return NGX_HTTP_V2_HPACK_ERROR;
    }

    if (capacity == 0) {
        ngx_http_v2_hpack_clear_entries(table);
        table->capacity = 0;
        return NGX_HTTP_V2_HPACK_OK;
    }

    while (table->size > capacity) {
        rc = ngx_http_v2_hpack_evict_one(table);
        if (rc != NGX_HTTP_V2_HPACK_OK) {
            return rc;
        }
    }

    table->capacity = capacity;

    return NGX_HTTP_V2_HPACK_OK;
}


int
ngx_http_v2_hpack_table_add(ngx_http_v2_hpack_table_t *table,
    const uint8_t *name, size_t name_len,
    const uint8_t *value, size_t value_len)
{
    size_t                    entry_size;
    uint32_t                  seq, slot, value_off;
    ngx_http_v2_hpack_row_t  *row;

    if (table == NULL || table->rows == NULL || table->storage == NULL
        || (name_len != 0 && name == NULL)
        || (value_len != 0 && value == NULL))
    {
        return NGX_HTTP_V2_HPACK_ERROR;
    }

    entry_size = name_len + value_len + NGX_HTTP_V2_HPACK_ENTRY_OVERHEAD;

    if (name_len > UINT32_MAX || value_len > UINT32_MAX
        || entry_size > UINT32_MAX)
    {
        return NGX_HTTP_V2_HPACK_ERROR;
    }

    if (entry_size > table->capacity) {
        ngx_http_v2_hpack_clear_entries(table);
        return NGX_HTTP_V2_HPACK_DECLINED;
    }

    while (table->size + entry_size > table->capacity) {
        if (ngx_http_v2_hpack_evict_one(table) != NGX_HTTP_V2_HPACK_OK) {
            return NGX_HTTP_V2_HPACK_ERROR;
        }
    }

    if (table->insert_count == UINT32_MAX) {
        return NGX_HTTP_V2_HPACK_ERROR;
    }

    seq = table->insert_count + 1;
    slot = seq % table->row_cap;
    row = &table->rows[slot];

    if (row->seq != 0) {
        return NGX_HTTP_V2_HPACK_ERROR;
    }

    ngx_http_v2_hpack_store(table, name, (uint32_t) name_len, &row->name_off);
    ngx_http_v2_hpack_store(table, value, (uint32_t) value_len,
                            &value_off);

    row->seq = seq;
    row->size = (uint32_t) entry_size;
    row->name_len = (uint32_t) name_len;
    row->value_off = value_off;
    row->value_len = (uint32_t) value_len;

    table->size += (uint32_t) entry_size;
    table->insert_count = seq;

    return NGX_HTTP_V2_HPACK_OK;
}


int
ngx_http_v2_hpack_table_validate_seq(ngx_http_v2_hpack_table_t *table,
    uint32_t seq)
{
    if (table == NULL || table->rows == NULL) {
        return 0;
    }

    return seq > table->evicted && seq <= table->insert_count
        && table->rows[seq % table->row_cap].seq == seq;
}


int
ngx_http_v2_hpack_table_get_seq(ngx_http_v2_hpack_table_t *table,
    uint32_t seq, ngx_http_v2_hpack_view_t *view)
{
    ngx_http_v2_hpack_row_t  *row;

    if (table == NULL || table->rows == NULL || view == NULL) {
        return NGX_HTTP_V2_HPACK_ERROR;
    }

    if (!ngx_http_v2_hpack_table_validate_seq(table, seq)) {
        return NGX_HTTP_V2_HPACK_OUT_OF_RANGE;
    }

    row = &table->rows[seq % table->row_cap];

    memset(view, 0, sizeof(ngx_http_v2_hpack_view_t));

    view->seq = seq;
    view->size = row->size;
    view->name_len = row->name_len;
    view->value_len = row->value_len;

    ngx_http_v2_hpack_segments(table, row->name_off, row->name_len,
                               view->name);
    ngx_http_v2_hpack_segments(table, row->value_off, row->value_len,
                               view->value);

    return NGX_HTTP_V2_HPACK_OK;
}


int
ngx_http_v2_hpack_table_get(ngx_http_v2_hpack_table_t *table,
    uint32_t index, ngx_http_v2_hpack_view_t *view)
{
    uint32_t  live, seq;

    if (table == NULL || table->rows == NULL || view == NULL) {
        return NGX_HTTP_V2_HPACK_ERROR;
    }

    live = table->insert_count - table->evicted;

    if (index >= live) {
        return NGX_HTTP_V2_HPACK_OUT_OF_RANGE;
    }

    seq = table->insert_count - index;

    return ngx_http_v2_hpack_table_get_seq(table, seq, view);
}


static size_t
ngx_http_v2_hpack_copy_segments(const ngx_http_v2_hpack_segment_t segments[2],
    size_t len, uint8_t *dst, size_t cap)
{
    size_t  n;

    if (dst == NULL || cap < len) {
        return (size_t) -1;
    }

    n = len;

    if (segments[0].len > 0) {
        memcpy(dst, segments[0].data, segments[0].len);
        dst += segments[0].len;
        n -= segments[0].len;
    }

    if (n > 0) {
        memcpy(dst, segments[1].data, n);
    }

    return len;
}


size_t
ngx_http_v2_hpack_view_copy_name(const ngx_http_v2_hpack_view_t *view,
    uint8_t *dst, size_t cap)
{
    if (view == NULL) {
        return (size_t) -1;
    }

    return ngx_http_v2_hpack_copy_segments(view->name, view->name_len, dst,
                                           cap);
}


size_t
ngx_http_v2_hpack_view_copy_value(const ngx_http_v2_hpack_view_t *view,
    uint8_t *dst, size_t cap)
{
    if (view == NULL) {
        return (size_t) -1;
    }

    return ngx_http_v2_hpack_copy_segments(view->value, view->value_len, dst,
                                           cap);
}
