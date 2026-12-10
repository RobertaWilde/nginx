/*
 * Copyright (C) Nginx, Inc.
 */


#ifndef _NGX_HTTP_REQ_BOUNDARY_CORE_H_INCLUDED_
#define _NGX_HTTP_REQ_BOUNDARY_CORE_H_INCLUDED_


#include <stddef.h>
#include <stdint.h>


#define NGX_HTTP_REQ_BOUNDARY_MAX_HEADERS       1024
#define NGX_HTTP_REQ_BOUNDARY_MAX_HEADER_LINE   (64 * 1024)
#define NGX_HTTP_REQ_BOUNDARY_STATE_BYTES       384

#define NGX_HTTP_REQ_BOUNDARY_ALLOW_BARE_LF     0x0001u
#define NGX_HTTP_REQ_BOUNDARY_SINGLE_THREAD     0x0002u

#if defined(_MSC_VER)
#define NGX_HTTP_REQ_BOUNDARY_RESTRICT          __restrict
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 199901L
#define NGX_HTTP_REQ_BOUNDARY_RESTRICT          restrict
#else
#define NGX_HTTP_REQ_BOUNDARY_RESTRICT
#endif


typedef enum {
    /* Input exhausted before a boundary; keep the state and read more. */
    NGX_HTTP_REQ_BOUNDARY_AGAIN = 0,

    /* One complete request ended at "consumed"; state is reset for the next. */
    NGX_HTTP_REQ_BOUNDARY_DONE,

    /* Framing is ambiguous or invalid; the rejection is sticky. */
    NGX_HTTP_REQ_BOUNDARY_REJECTED,

    /* Returned by eof(): the connection closed exactly on a boundary. */
    NGX_HTTP_REQ_BOUNDARY_EOF
} ngx_http_req_boundary_status_t;


typedef enum {
    NGX_HTTP_REQ_BOUNDARY_NO_REASON = 0,
    NGX_HTTP_REQ_BOUNDARY_BAD_REQUEST_LINE,
    NGX_HTTP_REQ_BOUNDARY_BAD_HEADER,
    NGX_HTTP_REQ_BOUNDARY_HEADER_TOO_LARGE,
    NGX_HTTP_REQ_BOUNDARY_TOO_MANY_HEADERS,
    NGX_HTTP_REQ_BOUNDARY_BAD_CONTENT_LENGTH,
    NGX_HTTP_REQ_BOUNDARY_DUPLICATE_CONTENT_LENGTH,
    NGX_HTTP_REQ_BOUNDARY_BAD_TRANSFER_ENCODING,
    NGX_HTTP_REQ_BOUNDARY_DUPLICATE_TRANSFER_ENCODING,
    NGX_HTTP_REQ_BOUNDARY_CONFLICTING_FRAMING,
    NGX_HTTP_REQ_BOUNDARY_BAD_CHUNK,
    NGX_HTTP_REQ_BOUNDARY_BAD_TRAILER,
    NGX_HTTP_REQ_BOUNDARY_BODY_TOO_LARGE,
    NGX_HTTP_REQ_BOUNDARY_EARLY_EOF,
    NGX_HTTP_REQ_BOUNDARY_FRAMING_MISMATCH,
    NGX_HTTP_REQ_BOUNDARY_INTERNAL_ERROR
} ngx_http_req_boundary_reason_t;


typedef enum {
    NGX_HTTP_REQ_BOUNDARY_BODY_NONE = 0,
    NGX_HTTP_REQ_BOUNDARY_BODY_LENGTH,
    NGX_HTTP_REQ_BOUNDARY_BODY_CHUNKED
} ngx_http_req_boundary_body_t;


typedef struct {
    /* Total request line + header (and trailer) bytes. */
    uint64_t    max_header_bytes;

    /* Optional body ceiling; 0 means no body-size limit. */
    uint64_t    max_body_bytes;

    /* Per-line ceiling.  At most NGX_HTTP_REQ_BOUNDARY_MAX_HEADER_LINE. */
    uint32_t    max_header_line;

    /* Per-request header line count, including trailer lines. */
    uint32_t    max_headers;

    /*
     * NGX_HTTP_REQ_BOUNDARY_ALLOW_BARE_LF to accept LF-only line endings.
     * NGX_HTTP_REQ_BOUNDARY_SINGLE_THREAD when the caller already serializes
     * the connection and wants to skip the internal atomic lock.
     */
    uint32_t    flags;
} ngx_http_req_boundary_config_t;


typedef struct {
    uint64_t    completed_requests;
    uint64_t    rejected_requests;
    uint64_t    clean_eofs;
    uint64_t    bytes_checked;
    uint64_t    last_request_bytes;
    uint64_t    max_header_bytes;
    uint64_t    body_bytes;

    uint32_t    last_reason;
    uint32_t    active;
} ngx_http_req_boundary_stats_t;


typedef struct {
    ngx_http_req_boundary_body_t   body;
    uint64_t                       content_length;
    unsigned                       http11:1;
    unsigned                       upgrade:1;
} ngx_http_req_boundary_framing_t;


typedef struct {
    const unsigned char   *name;
    size_t                 name_len;
    const unsigned char   *value;
    size_t                 value_len;
} ngx_http_req_boundary_field_t;


/*
 * The structure has no heap-owned state.  All buffers and counters are inline,
 * and the scan loop keeps at most one message position, not message contents.
 */
typedef struct {
    volatile long                  lock;

    ngx_http_req_boundary_config_t config;

    uint64_t                       completed_requests;
    uint64_t                       rejected_requests;
    uint64_t                       clean_eofs;
    uint64_t                       bytes_checked;
    uint64_t                       request_bytes;
    uint64_t                       last_request_bytes;
    uint64_t                       max_header_bytes_seen;

    uint64_t                       header_bytes;
    uint64_t                       body_bytes;

    uint64_t                       content_length;
    uint64_t                       body_remaining;
    uint64_t                       chunk_size;
    uint64_t                       chunk_remaining;

    uint32_t                       header_lines;
    uint32_t                       header_line_len;
    uint32_t                       header_name_len;
    uint32_t                       request_line_len;
    uint32_t                       version_index;
    uint32_t                       chunk_digits;
    uint32_t                       transfer_index;

    uint32_t                       state;
    uint32_t                       request_line_state;
    uint32_t                       header_kind;
    uint32_t                       content_length_state;
    uint32_t                       transfer_state;
    uint32_t                       reason;
    uint32_t                       version_minor;

    unsigned                       rejected:1;
    unsigned                       in_trailers:1;
    unsigned                       header_is_content_length:1;
    unsigned                       header_is_transfer_encoding:1;
    unsigned                       has_content_length:1;
    unsigned                       has_transfer_encoding:1;
    unsigned                       upgrade:1;
    unsigned                       request_line_started:1;
} ngx_http_req_boundary_t;


void ngx_http_req_boundary_config_default(
    ngx_http_req_boundary_config_t *config);

int ngx_http_req_boundary_init(ngx_http_req_boundary_t *boundary,
    const ngx_http_req_boundary_config_t *config);

void ngx_http_req_boundary_reset(ngx_http_req_boundary_t *boundary);

size_t ngx_http_req_boundary_state_size(void);

int ngx_http_req_boundary_is_idle(ngx_http_req_boundary_t *boundary);

ngx_http_req_boundary_status_t ngx_http_req_boundary_scan(
    ngx_http_req_boundary_t *boundary,
    const unsigned char *NGX_HTTP_REQ_BOUNDARY_RESTRICT data, size_t len,
    size_t *consumed,
    ngx_http_req_boundary_reason_t *reason);

ngx_http_req_boundary_status_t ngx_http_req_boundary_eof(
    ngx_http_req_boundary_t *boundary, ngx_http_req_boundary_reason_t *reason);

void ngx_http_req_boundary_get_framing(ngx_http_req_boundary_t *boundary,
    ngx_http_req_boundary_framing_t *framing);

void ngx_http_req_boundary_get_stats(ngx_http_req_boundary_t *boundary,
    ngx_http_req_boundary_stats_t *stats);

int ngx_http_req_boundary_validate_fields(
    const ngx_http_req_boundary_field_t *fields, size_t count,
    unsigned http11, ngx_http_req_boundary_framing_t *framing,
    ngx_http_req_boundary_reason_t *reason);

const char *ngx_http_req_boundary_reason_string(
    ngx_http_req_boundary_reason_t reason);


#endif /* _NGX_HTTP_REQ_BOUNDARY_CORE_H_INCLUDED_ */
