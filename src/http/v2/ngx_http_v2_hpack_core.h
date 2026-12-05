/*
 * Per-connection HPACK dynamic table core.
 *
 * The table owns an explicit "entry - sequence - size" index.  Every
 * successful insertion receives a monotonically increasing sequence number,
 * and a lookup validates the requested sequence against both the
 * most-recent insertion and the eviction watermark before exposing the
 * entry.  The core is deliberately free of nginx dependencies so that
 * isolation, boundary and performance tests can compile it directly.
 */


#ifndef _NGX_HTTP_V2_HPACK_CORE_H_INCLUDED_
#define _NGX_HTTP_V2_HPACK_CORE_H_INCLUDED_


#include <stddef.h>
#include <stdint.h>


#define NGX_HTTP_V2_HPACK_STATIC_ENTRIES       61
#define NGX_HTTP_V2_HPACK_ENTRY_OVERHEAD       32
#define NGX_HTTP_V2_HPACK_MAX_TABLE_SIZE       4096
#define NGX_HTTP_V2_HPACK_MAX_ENTRIES                                        \
    (NGX_HTTP_V2_HPACK_MAX_TABLE_SIZE / NGX_HTTP_V2_HPACK_ENTRY_OVERHEAD)

#define NGX_HTTP_V2_HPACK_OK                   0
#define NGX_HTTP_V2_HPACK_DECLINED             1
#define NGX_HTTP_V2_HPACK_ERROR               -1
#define NGX_HTTP_V2_HPACK_OUT_OF_RANGE        -2


typedef struct {
    const uint8_t  *data;
    size_t          len;
} ngx_http_v2_hpack_segment_t;


typedef struct {
    uint32_t        seq;
    uint32_t        size;

    size_t          name_len;
    size_t          value_len;

    /*
     * Storage is a bounded ring.  A string can wrap once, so up to two
     * contiguous segments describe it.
     */
    ngx_http_v2_hpack_segment_t  name[2];
    ngx_http_v2_hpack_segment_t  value[2];
} ngx_http_v2_hpack_view_t;


typedef struct {
    uint32_t        seq;        /* 0 means the row is not live */
    uint32_t        size;       /* HPACK size: name + value + 32 */
    uint32_t        name_off;
    uint32_t        name_len;
    uint32_t        value_off;
    uint32_t        value_len;
} ngx_http_v2_hpack_row_t;


typedef struct {
    uint32_t                      capacity;
    uint32_t                      max_capacity;
    uint32_t                      size;
    uint32_t                      insert_count;
    uint32_t                      evicted;
    uint32_t                      pos;

    uint32_t                      row_cap;
    ngx_http_v2_hpack_row_t      *rows;

    uint32_t                      storage_size;
    uint8_t                      *storage;
} ngx_http_v2_hpack_table_t;


/*
 * Initialise an empty table.  capacity is the initial decoder capacity and
 * max_capacity is the hard upper bound this connection may ever advertise.
 * rows and storage are caller-owned and must remain alive for the table's
 * lifetime.  row_cap must be large enough to hold max_capacity / 32
 * entries and storage_size must be at least max_capacity bytes.
 */
int ngx_http_v2_hpack_table_init(ngx_http_v2_hpack_table_t *table,
    ngx_http_v2_hpack_row_t *rows, uint32_t row_cap,
    uint8_t *storage, uint32_t storage_size,
    uint32_t capacity, uint32_t max_capacity);

/* Change the current dynamic-table capacity, evicting oldest entries. */
int ngx_http_v2_hpack_table_set_capacity(ngx_http_v2_hpack_table_t *table,
    uint32_t capacity);

/*
 * Insert an entry.  Returns NGX_HTTP_V2_HPACK_OK when inserted,
 * NGX_HTTP_V2_HPACK_DECLINED when the entry is larger than the current
 * capacity (the table is emptied, as required by HPACK), or an error code.
 */
int ngx_http_v2_hpack_table_add(ngx_http_v2_hpack_table_t *table,
    const uint8_t *name, size_t name_len,
    const uint8_t *value, size_t value_len);

/*
 * Look up a dynamic entry by HPACK index: 0 is the most recently inserted
 * entry, 1 the next older one, and so on.  Returns
 * NGX_HTTP_V2_HPACK_OUT_OF_RANGE for indexes that do not name a live entry.
 */
int ngx_http_v2_hpack_table_get(ngx_http_v2_hpack_table_t *table,
    uint32_t index, ngx_http_v2_hpack_view_t *view);

/*
 * Look up a dynamic entry by its absolute insertion sequence.  This is the
 * validation primitive used by the nginx decoder before exposing an entry.
 */
int ngx_http_v2_hpack_table_get_seq(ngx_http_v2_hpack_table_t *table,
    uint32_t seq, ngx_http_v2_hpack_view_t *view);

/* True when seq names a live dynamic-table entry. */
int ngx_http_v2_hpack_table_validate_seq(ngx_http_v2_hpack_table_t *table,
    uint32_t seq);

/* Copy a wrapped view's name or value into a contiguous buffer. */
size_t ngx_http_v2_hpack_view_copy_name(const ngx_http_v2_hpack_view_t *view,
    uint8_t *dst, size_t cap);
size_t ngx_http_v2_hpack_view_copy_value(const ngx_http_v2_hpack_view_t *view,
    uint8_t *dst, size_t cap);


#endif /* _NGX_HTTP_V2_HPACK_CORE_H_INCLUDED_ */
