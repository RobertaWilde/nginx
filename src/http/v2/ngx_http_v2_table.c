
/*
 * Copyright (C) Nginx, Inc.
 * Copyright (C) Valentin V. Bartenev
 */


#include <ngx_config.h>
#include <ngx_core.h>
#include <ngx_http.h>


static ngx_int_t ngx_http_v2_table_init(ngx_http_v2_connection_t *h2c);
static u_char *ngx_http_v2_table_copy(ngx_pool_t *pool,
    ngx_http_v2_hpack_segment_t segments[2], size_t len);


static ngx_http_v2_header_t  ngx_http_v2_static_table[] = {
    { ngx_string(":authority"), ngx_string("") },
    { ngx_string(":method"), ngx_string("GET") },
    { ngx_string(":method"), ngx_string("POST") },
    { ngx_string(":path"), ngx_string("/") },
    { ngx_string(":path"), ngx_string("/index.html") },
    { ngx_string(":scheme"), ngx_string("http") },
    { ngx_string(":scheme"), ngx_string("https") },
    { ngx_string(":status"), ngx_string("200") },
    { ngx_string(":status"), ngx_string("204") },
    { ngx_string(":status"), ngx_string("206") },
    { ngx_string(":status"), ngx_string("304") },
    { ngx_string(":status"), ngx_string("400") },
    { ngx_string(":status"), ngx_string("404") },
    { ngx_string(":status"), ngx_string("500") },
    { ngx_string("accept-charset"), ngx_string("") },
    { ngx_string("accept-encoding"), ngx_string("gzip, deflate") },
    { ngx_string("accept-language"), ngx_string("") },
    { ngx_string("accept-ranges"), ngx_string("") },
    { ngx_string("accept"), ngx_string("") },
    { ngx_string("access-control-allow-origin"), ngx_string("") },
    { ngx_string("age"), ngx_string("") },
    { ngx_string("allow"), ngx_string("") },
    { ngx_string("authorization"), ngx_string("") },
    { ngx_string("cache-control"), ngx_string("") },
    { ngx_string("content-disposition"), ngx_string("") },
    { ngx_string("content-encoding"), ngx_string("") },
    { ngx_string("content-language"), ngx_string("") },
    { ngx_string("content-length"), ngx_string("") },
    { ngx_string("content-location"), ngx_string("") },
    { ngx_string("content-range"), ngx_string("") },
    { ngx_string("content-type"), ngx_string("") },
    { ngx_string("cookie"), ngx_string("") },
    { ngx_string("date"), ngx_string("") },
    { ngx_string("etag"), ngx_string("") },
    { ngx_string("expect"), ngx_string("") },
    { ngx_string("expires"), ngx_string("") },
    { ngx_string("from"), ngx_string("") },
    { ngx_string("host"), ngx_string("") },
    { ngx_string("if-match"), ngx_string("") },
    { ngx_string("if-modified-since"), ngx_string("") },
    { ngx_string("if-none-match"), ngx_string("") },
    { ngx_string("if-range"), ngx_string("") },
    { ngx_string("if-unmodified-since"), ngx_string("") },
    { ngx_string("last-modified"), ngx_string("") },
    { ngx_string("link"), ngx_string("") },
    { ngx_string("location"), ngx_string("") },
    { ngx_string("max-forwards"), ngx_string("") },
    { ngx_string("proxy-authenticate"), ngx_string("") },
    { ngx_string("proxy-authorization"), ngx_string("") },
    { ngx_string("range"), ngx_string("") },
    { ngx_string("referer"), ngx_string("") },
    { ngx_string("refresh"), ngx_string("") },
    { ngx_string("retry-after"), ngx_string("") },
    { ngx_string("server"), ngx_string("") },
    { ngx_string("set-cookie"), ngx_string("") },
    { ngx_string("strict-transport-security"), ngx_string("") },
    { ngx_string("transfer-encoding"), ngx_string("") },
    { ngx_string("user-agent"), ngx_string("") },
    { ngx_string("vary"), ngx_string("") },
    { ngx_string("via"), ngx_string("") },
    { ngx_string("www-authenticate"), ngx_string("") },
};

#define NGX_HTTP_V2_STATIC_TABLE_ENTRIES                                      \
    (sizeof(ngx_http_v2_static_table)                                         \
     / sizeof(ngx_http_v2_header_t))


ngx_str_t *
ngx_http_v2_get_static_name(ngx_uint_t index)
{
    return &ngx_http_v2_static_table[index - 1].name;
}


ngx_str_t *
ngx_http_v2_get_static_value(ngx_uint_t index)
{
    return &ngx_http_v2_static_table[index - 1].value;
}


static ngx_int_t
ngx_http_v2_table_init(ngx_http_v2_connection_t *h2c)
{
    uint8_t                  *storage;
    ngx_http_v2_hpack_t      *hpack;
    ngx_http_v2_hpack_row_t  *rows;

    hpack = &h2c->hpack;

    if (hpack->table.rows != NULL && hpack->table.storage != NULL) {
        return NGX_OK;
    }

    rows = ngx_pcalloc(h2c->connection->pool,
                       NGX_HTTP_V2_HPACK_MAX_ENTRIES
                       * sizeof(ngx_http_v2_hpack_row_t));
    if (rows == NULL) {
        return NGX_ERROR;
    }

    storage = ngx_palloc(h2c->connection->pool,
                         NGX_HTTP_V2_HPACK_MAX_TABLE_SIZE);
    if (storage == NULL) {
        return NGX_ERROR;
    }

    if (ngx_http_v2_hpack_table_init(&hpack->table, rows,
                                     NGX_HTTP_V2_HPACK_MAX_ENTRIES,
                                     storage,
                                     NGX_HTTP_V2_HPACK_MAX_TABLE_SIZE,
                                     NGX_HTTP_V2_HPACK_MAX_TABLE_SIZE,
                                     NGX_HTTP_V2_HPACK_MAX_TABLE_SIZE)
        != NGX_HTTP_V2_HPACK_OK)
    {
        return NGX_ERROR;
    }

    return NGX_OK;
}


static u_char *
ngx_http_v2_table_copy(ngx_pool_t *pool,
    ngx_http_v2_hpack_segment_t segments[2], size_t len)
{
    u_char  *p;

    p = ngx_pnalloc(pool, len + 1);
    if (p == NULL) {
        return NULL;
    }

    if (segments[0].len > 0) {
        ngx_memcpy(p, segments[0].data, segments[0].len);
    }

    if (segments[1].len > 0) {
        ngx_memcpy(p + segments[0].len, segments[1].data, segments[1].len);
    }

    p[len] = '\0';

    return p;
}


ngx_int_t
ngx_http_v2_get_indexed_header(ngx_http_v2_connection_t *h2c, ngx_uint_t index,
    ngx_uint_t name_only)
{
    u_char                       *p;
    ngx_uint_t                    live;
    ngx_http_v2_hpack_view_t      view;
    ngx_http_v2_hpack_table_t    *table;

    if (index == 0) {
        ngx_log_error(NGX_LOG_INFO, h2c->connection->log, 0,
                      "client sent invalid hpack table index 0");
        return NGX_ERROR;
    }

    ngx_log_debug2(NGX_LOG_DEBUG_HTTP, h2c->connection->log, 0,
                   "http2 get indexed %s: %ui",
                   name_only ? "name" : "header", index);

    index--;

    if (index < NGX_HTTP_V2_STATIC_TABLE_ENTRIES) {
        h2c->state.header = ngx_http_v2_static_table[index];
        return NGX_OK;
    }

    index -= NGX_HTTP_V2_STATIC_TABLE_ENTRIES;

    if (ngx_http_v2_table_init(h2c) != NGX_OK) {
        return NGX_ERROR;
    }

    table = &h2c->hpack.table;
    live = table->insert_count - table->evicted;

    /*
     * Validate the complete (possibly 64-bit) index before narrowing it.
     * This prevents a huge wire index from aliasing a small live index
     * after the uint32_t conversion.
     */
    if (index >= live) {
        ngx_log_error(NGX_LOG_INFO, h2c->connection->log, 0,
                      "client sent out of bound hpack table index: %ui "
                      "(live:%ui, evicted:%ui)",
                      index, live, table->evicted);
        return NGX_ERROR;
    }

    if (ngx_http_v2_hpack_table_get(table, (uint32_t) index, &view)
        != NGX_HTTP_V2_HPACK_OK)
    {
        return NGX_ERROR;
    }

    /*
     * The core validated the entry's sequence against the eviction
     * watermark; only live entries reach here.
     */

    p = ngx_http_v2_table_copy(h2c->state.pool, view.name, view.name_len);
    if (p == NULL) {
        return NGX_ERROR;
    }

    h2c->state.header.name.len = view.name_len;
    h2c->state.header.name.data = p;

    if (name_only) {
        return NGX_OK;
    }

    p = ngx_http_v2_table_copy(h2c->state.pool, view.value, view.value_len);
    if (p == NULL) {
        return NGX_ERROR;
    }

    h2c->state.header.value.len = view.value_len;
    h2c->state.header.value.data = p;

    return NGX_OK;
}


ngx_int_t
ngx_http_v2_add_header(ngx_http_v2_connection_t *h2c,
    ngx_http_v2_header_t *header)
{
    int  rc;

    ngx_log_debug2(NGX_LOG_DEBUG_HTTP, h2c->connection->log, 0,
                   "http2 table add: \"%V: %V\"",
                   &header->name, &header->value);

    if (ngx_http_v2_table_init(h2c) != NGX_OK) {
        return NGX_ERROR;
    }

    rc = ngx_http_v2_hpack_table_add(&h2c->hpack.table,
                                     header->name.data, header->name.len,
                                     header->value.data, header->value.len);

    if (rc == NGX_HTTP_V2_HPACK_OK || rc == NGX_HTTP_V2_HPACK_DECLINED) {
        return NGX_OK;
    }

    return NGX_ERROR;
}


ngx_int_t
ngx_http_v2_table_size(ngx_http_v2_connection_t *h2c, size_t size)
{
    int  rc;

    if (size > NGX_HTTP_V2_HPACK_MAX_TABLE_SIZE) {
        ngx_log_error(NGX_LOG_INFO, h2c->connection->log, 0,
                      "client sent invalid table size update: %uz", size);

        return NGX_ERROR;
    }

    if (ngx_http_v2_table_init(h2c) != NGX_OK) {
        return NGX_ERROR;
    }

    ngx_log_debug2(NGX_LOG_DEBUG_HTTP, h2c->connection->log, 0,
                   "http2 new hpack table size: %uz was:%ui",
                   size, h2c->hpack.table.capacity);

    rc = ngx_http_v2_hpack_table_set_capacity(&h2c->hpack.table,
                                              (uint32_t) size);
    if (rc != NGX_HTTP_V2_HPACK_OK) {
        return NGX_ERROR;
    }

    return NGX_OK;
}
