/*
 * Copyright (C) Nginx, Inc.
 */


#include "ngx_http_req_boundary_core.h"

#include <string.h>


#if defined(_MSC_VER)

#include <intrin.h>

#define ngx_http_req_boundary_lock_value(lock)                                \
    _InterlockedExchange((volatile long *) (lock), 1)

#define ngx_http_req_boundary_unlock_value(lock)                              \
    _InterlockedExchange((volatile long *) (lock), 0)

#else

#define ngx_http_req_boundary_lock_value(lock)                                \
    __atomic_exchange_n((volatile long *) (lock), 1, __ATOMIC_ACQUIRE)

#define ngx_http_req_boundary_unlock_value(lock)                              \
    __atomic_store_n((volatile long *) (lock), 0, __ATOMIC_RELEASE)

#endif


enum {
    NGX_HTTP_REQ_BOUNDARY_ST_REQUEST_LINE = 0,
    NGX_HTTP_REQ_BOUNDARY_ST_HEADER_NAME,
    NGX_HTTP_REQ_BOUNDARY_ST_HEADER_VALUE,
    NGX_HTTP_REQ_BOUNDARY_ST_HEADER_VALUE_CR,
    NGX_HTTP_REQ_BOUNDARY_ST_HEADER_EMPTY_LF,
    NGX_HTTP_REQ_BOUNDARY_ST_BODY_LENGTH,
    NGX_HTTP_REQ_BOUNDARY_ST_CHUNK_SIZE,
    NGX_HTTP_REQ_BOUNDARY_ST_CHUNK_EXTENSION,
    NGX_HTTP_REQ_BOUNDARY_ST_CHUNK_SIZE_LF,
    NGX_HTTP_REQ_BOUNDARY_ST_CHUNK_DATA,
    NGX_HTTP_REQ_BOUNDARY_ST_CHUNK_DATA_CR,
    NGX_HTTP_REQ_BOUNDARY_ST_CHUNK_DATA_LF
};


enum {
    NGX_HTTP_REQ_BOUNDARY_RL_START = 0,
    NGX_HTTP_REQ_BOUNDARY_RL_LEAD_CR,
    NGX_HTTP_REQ_BOUNDARY_RL_METHOD,
    NGX_HTTP_REQ_BOUNDARY_RL_TARGET,
    NGX_HTTP_REQ_BOUNDARY_RL_VERSION,
    NGX_HTTP_REQ_BOUNDARY_RL_VERSION_CR
};


enum {
    NGX_HTTP_REQ_BOUNDARY_HK_GENERIC = 0,
    NGX_HTTP_REQ_BOUNDARY_HK_CONTENT_LENGTH,
    NGX_HTTP_REQ_BOUNDARY_HK_TRANSFER_ENCODING
};


enum {
    NGX_HTTP_REQ_BOUNDARY_CL_LEADING = 0,
    NGX_HTTP_REQ_BOUNDARY_CL_DIGITS,
    NGX_HTTP_REQ_BOUNDARY_CL_TRAILING
};


enum {
    NGX_HTTP_REQ_BOUNDARY_TE_LEADING = 0,
    NGX_HTTP_REQ_BOUNDARY_TE_TOKEN,
    NGX_HTTP_REQ_BOUNDARY_TE_TRAILING,
    NGX_HTTP_REQ_BOUNDARY_TE_INVALID
};


static const unsigned char  ngx_http_req_boundary_http11[] = "HTTP/1.";
static const unsigned char  ngx_http_req_boundary_cl_name[] = "content-length";
static const unsigned char  ngx_http_req_boundary_te_name[] =
    "transfer-encoding";
static const unsigned char  ngx_http_req_boundary_chunked[] = "chunked";

static int ngx_http_req_boundary_name_is(const unsigned char *name,
    size_t len, const unsigned char *expected, size_t expected_len);
static int ngx_http_req_boundary_parse_content_length(
    const unsigned char *data, size_t len, uint64_t *value);
static int ngx_http_req_boundary_value_is_chunked(
    const unsigned char *data, size_t len);

typedef char ngx_http_req_boundary_state_size_check[
    sizeof(ngx_http_req_boundary_t) <= NGX_HTTP_REQ_BOUNDARY_STATE_BYTES
    ? 1 : -1];


static void
ngx_http_req_boundary_lock(ngx_http_req_boundary_t *boundary)
{
    if (boundary->config.flags & NGX_HTTP_REQ_BOUNDARY_SINGLE_THREAD) {
        return;
    }

    while (ngx_http_req_boundary_lock_value(&boundary->lock)) {
        /* void */
    }
}


static void
ngx_http_req_boundary_unlock(ngx_http_req_boundary_t *boundary)
{
    if (boundary->config.flags & NGX_HTTP_REQ_BOUNDARY_SINGLE_THREAD) {
        return;
    }

    ngx_http_req_boundary_unlock_value(&boundary->lock);
}


static uint64_t
ngx_http_req_boundary_sat_add(uint64_t a, uint64_t b)
{
    if (UINT64_MAX - a < b) {
        return UINT64_MAX;
    }

    return a + b;
}


static int
ngx_http_req_boundary_is_tchar(unsigned char ch)
{
    if ((ch >= '0' && ch <= '9')
        || (ch >= 'a' && ch <= 'z')
        || (ch >= 'A' && ch <= 'Z'))
    {
        return 1;
    }

    switch (ch) {
    case '!':
    case '#':
    case '$':
    case '%':
    case '&':
    case '\'':
    case '*':
    case '+':
    case '-':
    case '.':
    case '^':
    case '_':
    case '`':
    case '|':
    case '~':
        return 1;
    default:
        return 0;
    }
}


static int
ngx_http_req_boundary_is_ows(unsigned char ch)
{
    return ch == ' ' || ch == '\t';
}


static int
ngx_http_req_boundary_is_value_char(unsigned char ch)
{
    return ch == '\t'
           || (unsigned) (ch - 0x20) <= 0x5e
           || ch >= 0x80;
}


static unsigned char
ngx_http_req_boundary_lower(unsigned char ch)
{
    if (ch >= 'A' && ch <= 'Z') {
        return (unsigned char) (ch + ('a' - 'A'));
    }

    return ch;
}


static void
ngx_http_req_boundary_set_reason(ngx_http_req_boundary_t *boundary,
    ngx_http_req_boundary_reason_t reason)
{
    if (!boundary->rejected) {
        boundary->rejected = 1;
        boundary->reason = (uint32_t) reason;
        boundary->rejected_requests =
            ngx_http_req_boundary_sat_add(boundary->rejected_requests, 1);
    }
}


static void
ngx_http_req_boundary_account(ngx_http_req_boundary_t *boundary, size_t n)
{
    boundary->request_bytes =
        ngx_http_req_boundary_sat_add(boundary->request_bytes, n);
    boundary->bytes_checked =
        ngx_http_req_boundary_sat_add(boundary->bytes_checked, n);
}


static int
ngx_http_req_boundary_header_byte(ngx_http_req_boundary_t *boundary)
{
    boundary->header_bytes =
        ngx_http_req_boundary_sat_add(boundary->header_bytes, 1);

    return boundary->header_bytes <= boundary->config.max_header_bytes;
}


static void
ngx_http_req_boundary_reset_line(ngx_http_req_boundary_t *boundary)
{
    boundary->header_line_len = 0;
    boundary->header_name_len = 0;
    boundary->header_is_content_length = 1;
    boundary->header_is_transfer_encoding = 1;
    boundary->header_kind = NGX_HTTP_REQ_BOUNDARY_HK_GENERIC;
    boundary->content_length_state = NGX_HTTP_REQ_BOUNDARY_CL_LEADING;
    boundary->transfer_state = NGX_HTTP_REQ_BOUNDARY_TE_LEADING;
    boundary->transfer_index = 0;
}


static void
ngx_http_req_boundary_reset_request(ngx_http_req_boundary_t *boundary)
{
    boundary->request_bytes = 0;
    boundary->header_bytes = 0;
    boundary->body_bytes = 0;
    boundary->content_length = 0;
    boundary->body_remaining = 0;
    boundary->chunk_size = 0;
    boundary->chunk_remaining = 0;
    boundary->header_lines = 0;
    boundary->request_line_len = 0;
    boundary->version_index = 0;
    boundary->chunk_digits = 0;
    boundary->version_minor = 0;
    boundary->state = NGX_HTTP_REQ_BOUNDARY_ST_REQUEST_LINE;
    boundary->request_line_state = NGX_HTTP_REQ_BOUNDARY_RL_START;
    boundary->in_trailers = 0;
    boundary->has_content_length = 0;
    boundary->has_transfer_encoding = 0;
    boundary->upgrade = 0;
    boundary->request_line_started = 0;
    boundary->reason = NGX_HTTP_REQ_BOUNDARY_NO_REASON;
    ngx_http_req_boundary_reset_line(boundary);
}


static void
ngx_http_req_boundary_finish_request(ngx_http_req_boundary_t *boundary,
    size_t consumed)
{
    ngx_http_req_boundary_account(boundary, consumed);

    boundary->completed_requests =
        ngx_http_req_boundary_sat_add(boundary->completed_requests, 1);
    boundary->last_request_bytes = boundary->request_bytes;

    ngx_http_req_boundary_reset_request(boundary);
}


static int
ngx_http_req_boundary_header_name_char(ngx_http_req_boundary_t *boundary,
    unsigned char ch)
{
    unsigned char  lower;

    if (!ngx_http_req_boundary_is_tchar(ch)) {
        return 0;
    }

    lower = ngx_http_req_boundary_lower(ch);

    if (boundary->header_is_content_length) {
        if (boundary->header_name_len
            >= sizeof(ngx_http_req_boundary_cl_name) - 1
            || lower != ngx_http_req_boundary_cl_name[
                            boundary->header_name_len])
        {
            boundary->header_is_content_length = 0;
        }
    }

    if (boundary->header_is_transfer_encoding) {
        if (boundary->header_name_len
            >= sizeof(ngx_http_req_boundary_te_name) - 1
            || lower != ngx_http_req_boundary_te_name[
                            boundary->header_name_len])
        {
            boundary->header_is_transfer_encoding = 0;
        }
    }

    boundary->header_name_len++;

    return 1;
}


static int
ngx_http_req_boundary_content_length_char(
    ngx_http_req_boundary_t *boundary, unsigned char ch)
{
    uint64_t  digit;

    switch (boundary->content_length_state) {

    case NGX_HTTP_REQ_BOUNDARY_CL_LEADING:
        if (ngx_http_req_boundary_is_ows(ch)) {
            return 1;
        }

        if (ch < '0' || ch > '9') {
            return 0;
        }

        boundary->content_length_state = NGX_HTTP_REQ_BOUNDARY_CL_DIGITS;
        boundary->content_length = (uint64_t) (ch - '0');
        return 1;

    case NGX_HTTP_REQ_BOUNDARY_CL_DIGITS:
        if (ch >= '0' && ch <= '9') {
            digit = (uint64_t) (ch - '0');

            if (boundary->content_length > (UINT64_MAX - digit) / 10) {
                return 0;
            }

            boundary->content_length =
                boundary->content_length * 10 + digit;
            return 1;
        }

        if (ngx_http_req_boundary_is_ows(ch)) {
            boundary->content_length_state =
                NGX_HTTP_REQ_BOUNDARY_CL_TRAILING;
            return 1;
        }

        return 0;

    case NGX_HTTP_REQ_BOUNDARY_CL_TRAILING:
        return ngx_http_req_boundary_is_ows(ch);
    }

    return 0;
}


static int
ngx_http_req_boundary_transfer_encoding_char(
    ngx_http_req_boundary_t *boundary, unsigned char ch)
{
    unsigned char  lower;

    switch (boundary->transfer_state) {

    case NGX_HTTP_REQ_BOUNDARY_TE_LEADING:
        if (ngx_http_req_boundary_is_ows(ch)) {
            return 1;
        }

        lower = ngx_http_req_boundary_lower(ch);

        if (lower != ngx_http_req_boundary_chunked[0]) {
            return 0;
        }

        boundary->transfer_index = 1;
        boundary->transfer_state = NGX_HTTP_REQ_BOUNDARY_TE_TOKEN;
        return 1;

    case NGX_HTTP_REQ_BOUNDARY_TE_TOKEN:
        lower = ngx_http_req_boundary_lower(ch);

        if (boundary->transfer_index
            < sizeof(ngx_http_req_boundary_chunked) - 1)
        {
            if (lower != ngx_http_req_boundary_chunked[
                            boundary->transfer_index])
            {
                return 0;
            }

            boundary->transfer_index++;
            return 1;
        }

        if (ngx_http_req_boundary_is_ows(ch)) {
            boundary->transfer_state = NGX_HTTP_REQ_BOUNDARY_TE_TRAILING;
            return 1;
        }

        return 0;

    case NGX_HTTP_REQ_BOUNDARY_TE_TRAILING:
        return ngx_http_req_boundary_is_ows(ch);
    }

    return 0;
}


static int
ngx_http_req_boundary_content_length_valid(
    ngx_http_req_boundary_t *boundary)
{
    return boundary->content_length_state == NGX_HTTP_REQ_BOUNDARY_CL_DIGITS
           || boundary->content_length_state
              == NGX_HTTP_REQ_BOUNDARY_CL_TRAILING;
}


static int
ngx_http_req_boundary_transfer_encoding_valid(
    ngx_http_req_boundary_t *boundary)
{
    return boundary->transfer_index
           == sizeof(ngx_http_req_boundary_chunked) - 1;
}


static void
ngx_http_req_boundary_complete_headers(ngx_http_req_boundary_t *boundary,
    size_t consumed, ngx_http_req_boundary_status_t *status)
{
    if (boundary->header_bytes > boundary->max_header_bytes_seen) {
        boundary->max_header_bytes_seen = boundary->header_bytes;
    }

    if (boundary->has_content_length && boundary->has_transfer_encoding) {
        ngx_http_req_boundary_set_reason(boundary,
            NGX_HTTP_REQ_BOUNDARY_CONFLICTING_FRAMING);
        *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
        return;
    }

    if (boundary->has_transfer_encoding) {
        if (boundary->version_minor == 0) {
            ngx_http_req_boundary_set_reason(boundary,
                NGX_HTTP_REQ_BOUNDARY_BAD_TRANSFER_ENCODING);
            *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
            return;
        }

        boundary->header_bytes = 0;
        boundary->chunk_size = 0;
        boundary->chunk_digits = 0;
        boundary->header_line_len = 0;
        boundary->state = NGX_HTTP_REQ_BOUNDARY_ST_CHUNK_SIZE;
        return;
    }

    if (boundary->has_content_length) {
        if (boundary->config.max_body_bytes != 0
            && boundary->content_length > boundary->config.max_body_bytes)
        {
            ngx_http_req_boundary_set_reason(boundary,
                NGX_HTTP_REQ_BOUNDARY_BODY_TOO_LARGE);
            *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
            return;
        }

        boundary->body_remaining = boundary->content_length;

        if (boundary->body_remaining == 0) {
            ngx_http_req_boundary_finish_request(boundary, consumed);
            *status = NGX_HTTP_REQ_BOUNDARY_DONE;
            return;
        }

        boundary->state = NGX_HTTP_REQ_BOUNDARY_ST_BODY_LENGTH;
        return;
    }

    ngx_http_req_boundary_finish_request(boundary, consumed);
    *status = NGX_HTTP_REQ_BOUNDARY_DONE;
}


static void
ngx_http_req_boundary_complete_header_line(
    ngx_http_req_boundary_t *boundary, ngx_http_req_boundary_status_t *status)
{
    switch (boundary->header_kind) {

    case NGX_HTTP_REQ_BOUNDARY_HK_CONTENT_LENGTH:
        if (!ngx_http_req_boundary_content_length_valid(boundary)) {
            ngx_http_req_boundary_set_reason(boundary,
                NGX_HTTP_REQ_BOUNDARY_BAD_CONTENT_LENGTH);
            *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
            return;
        }

        if (boundary->in_trailers) {
            ngx_http_req_boundary_set_reason(boundary,
                NGX_HTTP_REQ_BOUNDARY_BAD_TRAILER);
            *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
            return;
        }

        if (boundary->has_content_length) {
            ngx_http_req_boundary_set_reason(boundary,
                NGX_HTTP_REQ_BOUNDARY_DUPLICATE_CONTENT_LENGTH);
            *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
            return;
        }

        boundary->has_content_length = 1;
        break;

    case NGX_HTTP_REQ_BOUNDARY_HK_TRANSFER_ENCODING:
        if (!ngx_http_req_boundary_transfer_encoding_valid(boundary)) {
            ngx_http_req_boundary_set_reason(boundary,
                NGX_HTTP_REQ_BOUNDARY_BAD_TRANSFER_ENCODING);
            *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
            return;
        }

        if (boundary->in_trailers) {
            ngx_http_req_boundary_set_reason(boundary,
                NGX_HTTP_REQ_BOUNDARY_BAD_TRAILER);
            *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
            return;
        }

        if (boundary->has_transfer_encoding) {
            ngx_http_req_boundary_set_reason(boundary,
                NGX_HTTP_REQ_BOUNDARY_DUPLICATE_TRANSFER_ENCODING);
            *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
            return;
        }

        boundary->has_transfer_encoding = 1;
        break;
    }

    if (++boundary->header_lines > boundary->config.max_headers) {
        ngx_http_req_boundary_set_reason(boundary,
            NGX_HTTP_REQ_BOUNDARY_TOO_MANY_HEADERS);
        *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
        return;
    }

    boundary->state = NGX_HTTP_REQ_BOUNDARY_ST_HEADER_NAME;
    ngx_http_req_boundary_reset_line(boundary);
}


static void
ngx_http_req_boundary_complete_empty_line(
    ngx_http_req_boundary_t *boundary, size_t consumed,
    ngx_http_req_boundary_status_t *status)
{
    if (boundary->in_trailers) {
        ngx_http_req_boundary_finish_request(boundary, consumed);
        *status = NGX_HTTP_REQ_BOUNDARY_DONE;
        return;
    }

    ngx_http_req_boundary_complete_headers(boundary, consumed, status);
}


static void
ngx_http_req_boundary_request_line_done(ngx_http_req_boundary_t *boundary)
{
    boundary->request_line_started = 0;
    boundary->state = NGX_HTTP_REQ_BOUNDARY_ST_HEADER_NAME;
    ngx_http_req_boundary_reset_line(boundary);
}


static int
ngx_http_req_boundary_scan_request_line_fast(
    ngx_http_req_boundary_t *boundary,
    const unsigned char *NGX_HTTP_REQ_BOUNDARY_RESTRICT data, size_t len,
    size_t *index,
    ngx_http_req_boundary_status_t *status)
{
    unsigned char  ch, lower;
    size_t         i, start, span;
    uint64_t       header_bytes;
    uint32_t       line_len, version_index;

    i = *index;
    header_bytes = boundary->header_bytes;
    line_len = boundary->request_line_len;
    version_index = boundary->version_index;

    while (i < len) {
        ch = data[i];

        switch (boundary->request_line_state) {

        case NGX_HTTP_REQ_BOUNDARY_RL_START:
            if (++header_bytes > boundary->config.max_header_bytes
                || ++line_len > boundary->config.max_header_line)
            {
                goto too_large;
            }

            if (ch == '\r') {
                boundary->request_line_state =
                    NGX_HTTP_REQ_BOUNDARY_RL_LEAD_CR;
                i++;
                continue;
            }

            if (ch == '\n') {
                if (!(boundary->config.flags
                      & NGX_HTTP_REQ_BOUNDARY_ALLOW_BARE_LF))
                {
                    goto bad_request_line;
                }

                line_len = 0;
                i++;
                continue;
            }

            if (!ngx_http_req_boundary_is_tchar(ch)) {
                goto bad_request_line;
            }

            boundary->request_line_started = 1;
            boundary->request_line_state = NGX_HTTP_REQ_BOUNDARY_RL_METHOD;
            continue;

        case NGX_HTTP_REQ_BOUNDARY_RL_LEAD_CR:
            if (ch != '\n') {
                goto bad_request_line;
            }

            if (++header_bytes > boundary->config.max_header_bytes) {
                goto too_large;
            }

            boundary->request_line_state = NGX_HTTP_REQ_BOUNDARY_RL_START;
            line_len = 0;
            i++;
            continue;

        case NGX_HTTP_REQ_BOUNDARY_RL_METHOD:
            start = i;

            while (i < len && ngx_http_req_boundary_is_tchar(data[i])) {
                i++;
            }

            span = i - start;

            if (i < len) {
                if (data[i] != ' ') {
                    goto bad_request_line;
                }
                span++;
            }

            header_bytes += span;
            line_len += (uint32_t) span;

            if (header_bytes > boundary->config.max_header_bytes
                || line_len > boundary->config.max_header_line)
            {
                goto too_large;
            }

            if (i < len) {
                boundary->request_line_state =
                    NGX_HTTP_REQ_BOUNDARY_RL_TARGET;
                i++;
                continue;
            }

            break;

        case NGX_HTTP_REQ_BOUNDARY_RL_TARGET:
            start = i;

            while (i < len && data[i] >= 0x21 && data[i] != 0x7f) {
                i++;
            }

            span = i - start;

            if (i < len) {
                if (data[i] != ' ') {
                    goto bad_request_line;
                }
                span++;
            }

            header_bytes += span;
            line_len += (uint32_t) span;

            if (header_bytes > boundary->config.max_header_bytes
                || line_len > boundary->config.max_header_line)
            {
                goto too_large;
            }

            if (i < len) {
                boundary->request_line_state =
                    NGX_HTTP_REQ_BOUNDARY_RL_VERSION;
                version_index = 0;
                i++;
                continue;
            }

            break;

        case NGX_HTTP_REQ_BOUNDARY_RL_VERSION:
            if (version_index < sizeof(ngx_http_req_boundary_http11) - 1) {
                if (ch != ngx_http_req_boundary_http11[version_index]) {
                    goto bad_request_line;
                }

                version_index++;

            } else if (version_index
                       == sizeof(ngx_http_req_boundary_http11) - 1)
            {
                lower = ngx_http_req_boundary_lower(ch);

                if (lower == '0') {
                    boundary->version_minor = 0;

                } else if (lower == '1') {
                    boundary->version_minor = 1;

                } else {
                    goto bad_request_line;
                }

                version_index++;

            } else if (ch == '\r') {
                boundary->request_line_state =
                    NGX_HTTP_REQ_BOUNDARY_RL_VERSION_CR;

            } else if (ch == '\n'
                       && (boundary->config.flags
                           & NGX_HTTP_REQ_BOUNDARY_ALLOW_BARE_LF))
            {
                header_bytes++;
                line_len++;

                if (header_bytes > boundary->config.max_header_bytes
                    || line_len > boundary->config.max_header_line)
                {
                    goto too_large;
                }

                i++;
                boundary->header_bytes = header_bytes;
                boundary->request_line_len = line_len;
                boundary->version_index = version_index;
                ngx_http_req_boundary_request_line_done(boundary);
                *index = i;
                return 0;

            } else {
                goto bad_request_line;
            }

            if (++header_bytes > boundary->config.max_header_bytes
                || ++line_len > boundary->config.max_header_line)
            {
                goto too_large;
            }

            i++;
            continue;

        case NGX_HTTP_REQ_BOUNDARY_RL_VERSION_CR:
            if (ch != '\n') {
                goto bad_request_line;
            }

            if (++header_bytes > boundary->config.max_header_bytes
                || ++line_len > boundary->config.max_header_line)
            {
                goto too_large;
            }

            i++;
            boundary->header_bytes = header_bytes;
            boundary->request_line_len = line_len;
            boundary->version_index = version_index;
            ngx_http_req_boundary_request_line_done(boundary);
            *index = i;
            return 0;
        }

        break;
    }

    boundary->header_bytes = header_bytes;
    boundary->request_line_len = line_len;
    boundary->version_index = version_index;
    *index = i;
    return 0;

too_large:

    boundary->header_bytes = header_bytes;
    boundary->request_line_len = line_len;
    boundary->version_index = version_index;
    ngx_http_req_boundary_set_reason(boundary,
        NGX_HTTP_REQ_BOUNDARY_HEADER_TOO_LARGE);
    *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
    *index = i < len ? i + 1 : i;
    return 1;

bad_request_line:

    boundary->header_bytes = header_bytes;
    boundary->request_line_len = line_len;
    boundary->version_index = version_index;
    ngx_http_req_boundary_set_reason(boundary,
        NGX_HTTP_REQ_BOUNDARY_BAD_REQUEST_LINE);
    *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
    *index = i + 1;
    return 1;
}


static int
ngx_http_req_boundary_scan_header(ngx_http_req_boundary_t *boundary,
    unsigned char ch, size_t current,
    ngx_http_req_boundary_status_t *status)
{
    if (!ngx_http_req_boundary_header_byte(boundary)) {
        ngx_http_req_boundary_set_reason(boundary,
            NGX_HTTP_REQ_BOUNDARY_HEADER_TOO_LARGE);
        *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
        return 1;
    }

    boundary->header_line_len++;

    if (boundary->header_line_len > boundary->config.max_header_line) {
        ngx_http_req_boundary_set_reason(boundary,
            NGX_HTTP_REQ_BOUNDARY_HEADER_TOO_LARGE);
        *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
        return 1;
    }

    switch (boundary->state) {

    case NGX_HTTP_REQ_BOUNDARY_ST_HEADER_NAME:
        if (boundary->header_line_len == 1) {
            if (ch == '\r') {
                boundary->state =
                    NGX_HTTP_REQ_BOUNDARY_ST_HEADER_EMPTY_LF;
                return 0;
            }

            if (ch == '\n') {
                if (boundary->config.flags
                    & NGX_HTTP_REQ_BOUNDARY_ALLOW_BARE_LF)
                {
                    ngx_http_req_boundary_complete_empty_line(boundary,
                                                              current,
                                                              status);
                    return 1;
                }

                goto bad_header;
            }

            if (ch == ' ' || ch == '\t') {
                goto bad_header;
            }
        }

        if (ch == ':') {
            if (boundary->header_name_len == 0) {
                goto bad_header;
            }

            if (boundary->header_is_content_length
                && boundary->header_name_len
                   == sizeof(ngx_http_req_boundary_cl_name) - 1)
            {
                boundary->header_kind =
                    NGX_HTTP_REQ_BOUNDARY_HK_CONTENT_LENGTH;

            } else if (boundary->header_is_transfer_encoding
                       && boundary->header_name_len
                          == sizeof(ngx_http_req_boundary_te_name) - 1)
            {
                boundary->header_kind =
                    NGX_HTTP_REQ_BOUNDARY_HK_TRANSFER_ENCODING;

            } else {
                boundary->header_kind = NGX_HTTP_REQ_BOUNDARY_HK_GENERIC;
            }

            boundary->state = NGX_HTTP_REQ_BOUNDARY_ST_HEADER_VALUE;
            return 0;
        }

        if (!ngx_http_req_boundary_header_name_char(boundary, ch)) {
            goto bad_header;
        }

        return 0;

    case NGX_HTTP_REQ_BOUNDARY_ST_HEADER_VALUE:
        if (ch == '\r') {
            if (boundary->header_kind
                == NGX_HTTP_REQ_BOUNDARY_HK_CONTENT_LENGTH
                && !ngx_http_req_boundary_content_length_valid(boundary))
            {
                ngx_http_req_boundary_set_reason(boundary,
                    NGX_HTTP_REQ_BOUNDARY_BAD_CONTENT_LENGTH);
                *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
                return 1;
            }

            if (boundary->header_kind
                == NGX_HTTP_REQ_BOUNDARY_HK_TRANSFER_ENCODING
                && !ngx_http_req_boundary_transfer_encoding_valid(boundary))
            {
                ngx_http_req_boundary_set_reason(boundary,
                    NGX_HTTP_REQ_BOUNDARY_BAD_TRANSFER_ENCODING);
                *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
                return 1;
            }

            boundary->state =
                NGX_HTTP_REQ_BOUNDARY_ST_HEADER_VALUE_CR;
            return 0;
        }

        if (ch == '\n') {
            if (!(boundary->config.flags
                  & NGX_HTTP_REQ_BOUNDARY_ALLOW_BARE_LF))
            {
                goto bad_header;
            }

            ngx_http_req_boundary_complete_header_line(boundary, status);
            return 1;
        }

        if (boundary->header_kind
            == NGX_HTTP_REQ_BOUNDARY_HK_CONTENT_LENGTH)
        {
            if (!ngx_http_req_boundary_content_length_char(boundary, ch)) {
                ngx_http_req_boundary_set_reason(boundary,
                    NGX_HTTP_REQ_BOUNDARY_BAD_CONTENT_LENGTH);
                *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
                return 1;
            }

            return 0;
        }

        if (boundary->header_kind
            == NGX_HTTP_REQ_BOUNDARY_HK_TRANSFER_ENCODING)
        {
            if (!ngx_http_req_boundary_transfer_encoding_char(boundary, ch)) {
                ngx_http_req_boundary_set_reason(boundary,
                    NGX_HTTP_REQ_BOUNDARY_BAD_TRANSFER_ENCODING);
                *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
                return 1;
            }

            return 0;
        }

        if (!ngx_http_req_boundary_is_value_char(ch)) {
            goto bad_header;
        }

        return 0;

    case NGX_HTTP_REQ_BOUNDARY_ST_HEADER_VALUE_CR:
        if (ch != '\n') {
            goto bad_header;
        }

        ngx_http_req_boundary_complete_header_line(boundary, status);
        return 1;

    case NGX_HTTP_REQ_BOUNDARY_ST_HEADER_EMPTY_LF:
        if (ch != '\n') {
            goto bad_header;
        }

        ngx_http_req_boundary_complete_empty_line(boundary, current, status);
        return 1;
    }

bad_header:

    ngx_http_req_boundary_set_reason(boundary,
        NGX_HTTP_REQ_BOUNDARY_BAD_HEADER);
    *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
    return 1;
}


static int
ngx_http_req_boundary_scan_header_name_fast(
    ngx_http_req_boundary_t *boundary,
    const unsigned char *NGX_HTTP_REQ_BOUNDARY_RESTRICT data, size_t len,
    size_t *index,
    ngx_http_req_boundary_status_t *status)
{
    unsigned char  ch;
    size_t         i, start, span;
    uint64_t       header_bytes;
    uint32_t       header_line, name_len;
    unsigned       is_cl, is_te;

    i = *index;
    header_bytes = boundary->header_bytes;
    header_line = boundary->header_line_len;
    name_len = boundary->header_name_len;
    is_cl = boundary->header_is_content_length;
    is_te = boundary->header_is_transfer_encoding;

    while (i < len) {

        if (header_line == 0) {
            ch = data[i];

            if (++header_bytes > boundary->config.max_header_bytes
                || ++header_line > boundary->config.max_header_line)
            {
                goto too_large;
            }

            if (ch == '\r') {
                boundary->header_bytes = header_bytes;
                boundary->header_line_len = header_line;
                boundary->header_name_len = name_len;
                boundary->header_is_content_length = is_cl;
                boundary->header_is_transfer_encoding = is_te;
                boundary->state =
                    NGX_HTTP_REQ_BOUNDARY_ST_HEADER_EMPTY_LF;
                *index = i + 1;
                return 0;
            }

            if (ch == '\n') {
                if (!(boundary->config.flags
                      & NGX_HTTP_REQ_BOUNDARY_ALLOW_BARE_LF))
                {
                    goto bad_header;
                }

                *index = i + 1;
                boundary->header_bytes = header_bytes;
                boundary->header_line_len = header_line;
                boundary->header_name_len = name_len;
                boundary->header_is_content_length = is_cl;
                boundary->header_is_transfer_encoding = is_te;
                ngx_http_req_boundary_complete_empty_line(boundary,
                                                          *index, status);
                return 1;
            }

            if (ch == ' ' || ch == '\t') {
                goto bad_header;
            }
        }

        start = i;

        while (i < len) {
            ch = data[i];

            if (!ngx_http_req_boundary_is_tchar(ch)) {
                break;
            }

            if (is_cl) {
                if (name_len >= sizeof(ngx_http_req_boundary_cl_name) - 1
                    || ngx_http_req_boundary_lower(ch)
                       != ngx_http_req_boundary_cl_name[name_len])
                {
                    is_cl = 0;
                }
            }

            if (is_te) {
                if (name_len >= sizeof(ngx_http_req_boundary_te_name) - 1
                    || ngx_http_req_boundary_lower(ch)
                       != ngx_http_req_boundary_te_name[name_len])
                {
                    is_te = 0;
                }
            }

            name_len++;
            i++;
        }

        span = i - start;
        header_bytes += span;
        header_line += (uint32_t) span;

        if (header_bytes > boundary->config.max_header_bytes
            || header_line > boundary->config.max_header_line)
        {
            goto too_large;
        }

        if (i == len) {
            break;
        }

        ch = data[i];

        if (ch == ':') {
            if (name_len == 0) {
                goto bad_header;
            }

            if (is_cl
                && name_len
                   == sizeof(ngx_http_req_boundary_cl_name) - 1)
            {
                boundary->header_kind =
                    NGX_HTTP_REQ_BOUNDARY_HK_CONTENT_LENGTH;

            } else if (is_te
                       && name_len
                          == sizeof(ngx_http_req_boundary_te_name) - 1)
            {
                boundary->header_kind =
                    NGX_HTTP_REQ_BOUNDARY_HK_TRANSFER_ENCODING;

            } else {
                boundary->header_kind = NGX_HTTP_REQ_BOUNDARY_HK_GENERIC;
            }

            boundary->header_bytes = header_bytes;
            boundary->header_line_len = header_line;
            boundary->header_name_len = name_len;
            boundary->header_is_content_length = is_cl;
            boundary->header_is_transfer_encoding = is_te;
            boundary->state = NGX_HTTP_REQ_BOUNDARY_ST_HEADER_VALUE;
            *index = i + 1;
            return 0;
        }

        goto bad_header;
    }

    boundary->header_bytes = header_bytes;
    boundary->header_line_len = header_line;
    boundary->header_name_len = name_len;
    boundary->header_is_content_length = is_cl;
    boundary->header_is_transfer_encoding = is_te;
    *index = i;
    return 0;

too_large:

    boundary->header_bytes = header_bytes;
    boundary->header_line_len = header_line;
    boundary->header_name_len = name_len;
    boundary->header_is_content_length = is_cl;
    boundary->header_is_transfer_encoding = is_te;
    ngx_http_req_boundary_set_reason(boundary,
        NGX_HTTP_REQ_BOUNDARY_HEADER_TOO_LARGE);
    *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
    *index = i < len ? i + 1 : i;
    return 1;

bad_header:

    boundary->header_bytes = header_bytes;
    boundary->header_line_len = header_line;
    boundary->header_name_len = name_len;
    boundary->header_is_content_length = is_cl;
    boundary->header_is_transfer_encoding = is_te;
    ngx_http_req_boundary_set_reason(boundary,
        NGX_HTTP_REQ_BOUNDARY_BAD_HEADER);
    *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
    *index = i + 1;
    return 1;
}


static int
ngx_http_req_boundary_scan_generic_value_fast(
    ngx_http_req_boundary_t *boundary,
    const unsigned char *NGX_HTTP_REQ_BOUNDARY_RESTRICT data, size_t len,
    size_t *index,
    ngx_http_req_boundary_status_t *status)
{
    unsigned char  ch;
    size_t         i, start, span;
    uint64_t       header_bytes;
    uint32_t       header_line;

    i = *index;
    header_bytes = boundary->header_bytes;
    header_line = boundary->header_line_len;

    while (i < len) {
        start = i;

        while (i < len) {
            ch = data[i];

            if (ch == '\r' || ch == '\n')
            {
                break;
            }

            i++;
        }

        span = i - start;
        header_bytes += span;
        header_line += (uint32_t) span;

        if (header_bytes > boundary->config.max_header_bytes
            || header_line > boundary->config.max_header_line)
        {
            goto too_large;
        }

        if (i == len) {
            break;
        }

        ch = data[i];

        if (ch == '\r') {
            if (++header_bytes > boundary->config.max_header_bytes
                || ++header_line > boundary->config.max_header_line)
            {
                goto too_large;
            }

            boundary->header_bytes = header_bytes;
            boundary->header_line_len = header_line;
            boundary->state = NGX_HTTP_REQ_BOUNDARY_ST_HEADER_VALUE_CR;
            *index = i + 1;
            return 0;
        }

        if (ch == '\n') {
            if (!(boundary->config.flags
                  & NGX_HTTP_REQ_BOUNDARY_ALLOW_BARE_LF))
            {
                goto bad_header;
            }

            if (++header_bytes > boundary->config.max_header_bytes
                || ++header_line > boundary->config.max_header_line)
            {
                goto too_large;
            }

            *index = i + 1;
            boundary->header_bytes = header_bytes;
            boundary->header_line_len = header_line;
            ngx_http_req_boundary_complete_header_line(boundary, status);
            return 1;
        }

    }

    boundary->header_bytes = header_bytes;
    boundary->header_line_len = header_line;
    *index = i;
    return 0;

too_large:

    boundary->header_bytes = header_bytes;
    boundary->header_line_len = header_line;
    ngx_http_req_boundary_set_reason(boundary,
        NGX_HTTP_REQ_BOUNDARY_HEADER_TOO_LARGE);
    *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
    *index = i < len ? i + 1 : i;
    return 1;

bad_header:

    boundary->header_bytes = header_bytes;
    boundary->header_line_len = header_line;
    ngx_http_req_boundary_set_reason(boundary,
        NGX_HTTP_REQ_BOUNDARY_BAD_HEADER);
    *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
    *index = i + 1;
    return 1;
}


static int
ngx_http_req_boundary_scan_chunked(ngx_http_req_boundary_t *boundary,
    const unsigned char *data, size_t *index,
    ngx_http_req_boundary_status_t *status)
{
    unsigned char  ch;
    uint64_t       digit;

    ch = data[*index];

    switch (boundary->state) {

    case NGX_HTTP_REQ_BOUNDARY_ST_CHUNK_SIZE:
        boundary->header_line_len++;

        if (boundary->header_line_len > boundary->config.max_header_line) {
            ngx_http_req_boundary_set_reason(boundary,
                NGX_HTTP_REQ_BOUNDARY_HEADER_TOO_LARGE);
            *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
            return 1;
        }

        if (ch >= '0' && ch <= '9') {
            digit = (uint64_t) (ch - '0');
            goto chunk_digit;
        }

        if (ch >= 'a' && ch <= 'f') {
            digit = (uint64_t) (ch - 'a' + 10);
            goto chunk_digit;
        }

        if (ch >= 'A' && ch <= 'F') {
            digit = (uint64_t) (ch - 'A' + 10);
            goto chunk_digit;
        }

        if (boundary->chunk_digits == 0) {
            goto bad_chunk;
        }

        if (ch == ';' || ch == ' ' || ch == '\t') {
            boundary->state =
                NGX_HTTP_REQ_BOUNDARY_ST_CHUNK_EXTENSION;
            return 0;
        }

        if (ch == '\r') {
            boundary->state = NGX_HTTP_REQ_BOUNDARY_ST_CHUNK_SIZE_LF;
            return 0;
        }

        goto bad_chunk;

chunk_digit:

        if (boundary->chunk_size > (UINT64_MAX - digit) / 16) {
            goto bad_chunk;
        }

        boundary->chunk_size = boundary->chunk_size * 16 + digit;
        boundary->chunk_digits++;
        return 0;

    case NGX_HTTP_REQ_BOUNDARY_ST_CHUNK_EXTENSION:
        boundary->header_line_len++;

        if (boundary->header_line_len > boundary->config.max_header_line) {
            ngx_http_req_boundary_set_reason(boundary,
                NGX_HTTP_REQ_BOUNDARY_HEADER_TOO_LARGE);
            *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
            return 1;
        }

        if (ch == '\r') {
            boundary->state = NGX_HTTP_REQ_BOUNDARY_ST_CHUNK_SIZE_LF;
            return 0;
        }

        if (ch == '\n') {
            goto bad_chunk;
        }

        return 0;

    case NGX_HTTP_REQ_BOUNDARY_ST_CHUNK_SIZE_LF:
        if (ch != '\n') {
            goto bad_chunk;
        }

        if (boundary->chunk_size == 0) {
            boundary->in_trailers = 1;
            boundary->header_bytes = 0;
            boundary->header_line_len = 0;
            boundary->state = NGX_HTTP_REQ_BOUNDARY_ST_HEADER_NAME;
            ngx_http_req_boundary_reset_line(boundary);
            return 0;
        }

        boundary->body_bytes =
            ngx_http_req_boundary_sat_add(boundary->body_bytes,
                                          boundary->chunk_size);

        if (boundary->config.max_body_bytes != 0
            && boundary->body_bytes > boundary->config.max_body_bytes)
        {
            ngx_http_req_boundary_set_reason(boundary,
                NGX_HTTP_REQ_BOUNDARY_BODY_TOO_LARGE);
            *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
            return 1;
        }

        boundary->chunk_remaining = boundary->chunk_size;
        boundary->state = NGX_HTTP_REQ_BOUNDARY_ST_CHUNK_DATA;
        return 0;

    case NGX_HTTP_REQ_BOUNDARY_ST_CHUNK_DATA_CR:
        if (ch != '\r') {
            goto bad_chunk;
        }

        boundary->state = NGX_HTTP_REQ_BOUNDARY_ST_CHUNK_DATA_LF;
        return 0;

    case NGX_HTTP_REQ_BOUNDARY_ST_CHUNK_DATA_LF:
        if (ch != '\n') {
            goto bad_chunk;
        }

        boundary->chunk_size = 0;
        boundary->chunk_digits = 0;
        boundary->header_line_len = 0;
        boundary->state = NGX_HTTP_REQ_BOUNDARY_ST_CHUNK_SIZE;
        return 0;
    }

    return 0;

bad_chunk:

    ngx_http_req_boundary_set_reason(boundary,
        NGX_HTTP_REQ_BOUNDARY_BAD_CHUNK);
    *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
    return 1;
}


static int
ngx_http_req_boundary_fast_complete(ngx_http_req_boundary_t *boundary,
    const unsigned char *data, size_t len, size_t *consumed,
    ngx_http_req_boundary_status_t *status,
    ngx_http_req_boundary_reason_t *reason)
{
    const unsigned char  *p, *end, *line_start, *name_start, *value_start;
    const unsigned char  *value_end;
    size_t                line_bytes, name_len, headers_end, total;
    size_t                content_length;
    uint32_t              header_lines, hash;
    unsigned              has_cl, has_te, http11;
    ngx_http_req_boundary_reason_t  reject;

    if (len == 0) {
        return 0;
    }

    p = data;
    end = data + len;
    line_start = p;

    while (p < end && ngx_http_req_boundary_is_tchar(*p)) {
        p++;
    }

    if (p == end || p == line_start || *p != ' ') {
        return 0;
    }

    p++;
    name_start = p;

    while (p < end && *p >= 0x21 && *p != 0x7f) {
        p++;
    }

    if (p == end || p == name_start || *p != ' ') {
        return 0;
    }

    p++;

    if ((size_t) (end - p) < 10
        || memcmp(p, "HTTP/1.", 7) != 0
        || (p[7] != '0' && p[7] != '1')
        || p[8] != '\r' || p[9] != '\n')
    {
        return 0;
    }

    http11 = p[7] == '1';
    p += 10;
    line_bytes = (size_t) (p - line_start);

    if (line_bytes > boundary->config.max_header_line
        || (size_t) (p - data) > boundary->config.max_header_bytes)
    {
        *consumed = line_bytes;
        reject = NGX_HTTP_REQ_BOUNDARY_HEADER_TOO_LARGE;
        goto rejected;
    }

    header_lines = 0;
    has_cl = 0;
    has_te = 0;
    content_length = 0;

    for ( ;; ) {
        if (p >= end) {
            return 0;
        }

        line_start = p;

        if (*p == '\r') {
            if (p + 1 >= end || p[1] != '\n') {
                return 0;
            }

            p += 2;
            headers_end = (size_t) (p - data);

            if ((size_t) 2 > boundary->config.max_header_line
                || headers_end > boundary->config.max_header_bytes)
            {
                *consumed = headers_end;
                reject = NGX_HTTP_REQ_BOUNDARY_HEADER_TOO_LARGE;
                goto rejected;
            }

            break;
        }

        if (++header_lines > boundary->config.max_headers) {
            *consumed = (size_t) (p - data);
            reject = NGX_HTTP_REQ_BOUNDARY_TOO_MANY_HEADERS;
            goto rejected;
        }

        name_start = p;
        hash = 0;

        while (p < end && ngx_http_req_boundary_is_tchar(*p)) {
            hash = (hash << 5) - hash
                   + ngx_http_req_boundary_lower(*p);
            p++;
        }

        if (p == end || p == name_start || *p != ':') {
            return 0;
        }

        name_len = (size_t) (p - name_start);
        p++;

        while (p < end && ngx_http_req_boundary_is_ows(*p)) {
            p++;
        }

        value_start = p;

        while (p < end && *p != '\r' && *p != '\n') {
            p++;
        }

        if (p == end) {
            return 0;
        }

        value_end = p;

        if (*p == '\r') {
            p++;

            if (p >= end || *p != '\n') {
                return 0;
            }

        } else if (!(boundary->config.flags
                     & NGX_HTTP_REQ_BOUNDARY_ALLOW_BARE_LF))
        {
            return 0;
        }

        p++;
        line_bytes = (size_t) (p - line_start);

        if (line_bytes > boundary->config.max_header_line
            || (size_t) (p - data) > boundary->config.max_header_bytes)
        {
            *consumed = (size_t) (p - data);
            reject = NGX_HTTP_REQ_BOUNDARY_HEADER_TOO_LARGE;
            goto rejected;
        }

        while (value_end > value_start
               && ngx_http_req_boundary_is_ows(value_end[-1]))
        {
            value_end--;
        }

        if (name_len == sizeof(ngx_http_req_boundary_cl_name) - 1
            && hash == 0xbc7b26baU)
        {
            if (has_cl) {
                *consumed = (size_t) (p - data);
                reject = NGX_HTTP_REQ_BOUNDARY_DUPLICATE_CONTENT_LENGTH;
                goto rejected;
            }

            {
                uint64_t  value;

                if (ngx_http_req_boundary_parse_content_length(
                        value_start, (size_t) (value_end - value_start),
                        &value)
                    != 0)
                {
                    *consumed = (size_t) (p - data);
                    reject = NGX_HTTP_REQ_BOUNDARY_BAD_CONTENT_LENGTH;
                    goto rejected;
                }

                if (value > (uint64_t) (size_t) -1) {
                    *consumed = (size_t) (p - data);
                    reject = NGX_HTTP_REQ_BOUNDARY_BAD_CONTENT_LENGTH;
                    goto rejected;
                }

                content_length = (size_t) value;
            }

            has_cl = 1;

        } else if (name_len == sizeof(ngx_http_req_boundary_te_name) - 1
                   && hash == 0x4bf6b0f5U)
        {
            if (has_te) {
                *consumed = (size_t) (p - data);
                reject = NGX_HTTP_REQ_BOUNDARY_DUPLICATE_TRANSFER_ENCODING;
                goto rejected;
            }

            if (!ngx_http_req_boundary_value_is_chunked(
                    value_start, (size_t) (value_end - value_start)))
            {
                *consumed = (size_t) (p - data);
                reject = NGX_HTTP_REQ_BOUNDARY_BAD_TRANSFER_ENCODING;
                goto rejected;
            }

            has_te = 1;
        }
    }

    if (headers_end > boundary->config.max_header_bytes) {
        *consumed = headers_end;
        reject = NGX_HTTP_REQ_BOUNDARY_HEADER_TOO_LARGE;
        goto rejected;
    }

    if (has_cl && has_te) {
        *consumed = headers_end;
        reject = NGX_HTTP_REQ_BOUNDARY_CONFLICTING_FRAMING;
        goto rejected;
    }

    if (has_te) {
        if (!http11) {
            *consumed = headers_end;
            reject = NGX_HTTP_REQ_BOUNDARY_BAD_TRANSFER_ENCODING;
            goto rejected;
        }

        return 0;
    }

    if (has_cl) {
        if (boundary->config.max_body_bytes != 0
            && content_length > boundary->config.max_body_bytes)
        {
            *consumed = headers_end;
            reject = NGX_HTTP_REQ_BOUNDARY_BODY_TOO_LARGE;
            goto rejected;
        }

        total = headers_end + content_length;

        if (total < headers_end || total > len) {
            return 0;
        }

    } else {
        total = headers_end;
    }

    if (headers_end > boundary->max_header_bytes_seen) {
        boundary->max_header_bytes_seen = headers_end;
    }

    boundary->completed_requests =
        ngx_http_req_boundary_sat_add(boundary->completed_requests, 1);
    boundary->last_request_bytes = total;
    boundary->bytes_checked =
        ngx_http_req_boundary_sat_add(boundary->bytes_checked, total);

    *consumed = total;
    *status = NGX_HTTP_REQ_BOUNDARY_DONE;
    *reason = NGX_HTTP_REQ_BOUNDARY_NO_REASON;
    return 1;

rejected:

    boundary->bytes_checked =
        ngx_http_req_boundary_sat_add(boundary->bytes_checked, *consumed);
    boundary->request_bytes =
        ngx_http_req_boundary_sat_add(boundary->request_bytes, *consumed);
    ngx_http_req_boundary_set_reason(boundary, reject);

    *status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
    *reason = reject;
    return 1;
}


void
ngx_http_req_boundary_config_default(ngx_http_req_boundary_config_t *config)
{
    if (config == NULL) {
        return;
    }

    config->max_header_bytes = 64 * 1024;
    config->max_body_bytes = 0;
    config->max_header_line = 16 * 1024;
    config->max_headers = 256;
    config->flags = 0;
}


int
ngx_http_req_boundary_init(ngx_http_req_boundary_t *boundary,
    const ngx_http_req_boundary_config_t *config)
{
    ngx_http_req_boundary_config_t  defaults;

    if (boundary == NULL) {
        return -1;
    }

    if (config == NULL) {
        ngx_http_req_boundary_config_default(&defaults);
        config = &defaults;
    }

    if (config->max_header_bytes == 0
        || config->max_header_line == 0
        || config->max_header_line > NGX_HTTP_REQ_BOUNDARY_MAX_HEADER_LINE
        || config->max_headers == 0
        || config->max_headers > NGX_HTTP_REQ_BOUNDARY_MAX_HEADERS)
    {
        return -1;
    }

    memset(boundary, 0, sizeof(ngx_http_req_boundary_t));

    boundary->config = *config;
    boundary->lock = 0;
    boundary->reason = NGX_HTTP_REQ_BOUNDARY_NO_REASON;
    boundary->state = NGX_HTTP_REQ_BOUNDARY_ST_REQUEST_LINE;
    boundary->request_line_state = NGX_HTTP_REQ_BOUNDARY_RL_START;
    ngx_http_req_boundary_reset_line(boundary);

    return 0;
}


void
ngx_http_req_boundary_reset(ngx_http_req_boundary_t *boundary)
{
    ngx_http_req_boundary_config_t  config;

    if (boundary == NULL) {
        return;
    }

    ngx_http_req_boundary_lock(boundary);

    config = boundary->config;

    boundary->completed_requests = 0;
    boundary->rejected_requests = 0;
    boundary->clean_eofs = 0;
    boundary->bytes_checked = 0;
    boundary->last_request_bytes = 0;
    boundary->max_header_bytes_seen = 0;
    boundary->rejected = 0;
    boundary->config = config;
    ngx_http_req_boundary_reset_request(boundary);

    ngx_http_req_boundary_unlock(boundary);
}


size_t
ngx_http_req_boundary_state_size(void)
{
    return sizeof(ngx_http_req_boundary_t);
}


int
ngx_http_req_boundary_is_idle(ngx_http_req_boundary_t *boundary)
{
    int  idle;

    if (boundary == NULL) {
        return 1;
    }

    ngx_http_req_boundary_lock(boundary);

    idle = !boundary->rejected
           && boundary->state == NGX_HTTP_REQ_BOUNDARY_ST_REQUEST_LINE
           && !boundary->request_line_started
           && boundary->request_bytes == 0;

    ngx_http_req_boundary_unlock(boundary);

    return idle;
}


ngx_http_req_boundary_status_t
ngx_http_req_boundary_scan(ngx_http_req_boundary_t *boundary,
    const unsigned char *NGX_HTTP_REQ_BOUNDARY_RESTRICT data, size_t len,
    size_t *consumed,
    ngx_http_req_boundary_reason_t *reason)
{
    unsigned char                    ch;
    size_t                           i, take;
    ngx_http_req_boundary_status_t  status;

    if (consumed != NULL) {
        *consumed = 0;
    }

    if (reason != NULL) {
        *reason = NGX_HTTP_REQ_BOUNDARY_NO_REASON;
    }

    if (boundary == NULL || (data == NULL && len != 0)) {
        return NGX_HTTP_REQ_BOUNDARY_REJECTED;
    }

    ngx_http_req_boundary_lock(boundary);

    if (boundary->rejected) {
        if (reason != NULL) {
            *reason = (ngx_http_req_boundary_reason_t) boundary->reason;
        }

        ngx_http_req_boundary_unlock(boundary);
        return NGX_HTTP_REQ_BOUNDARY_REJECTED;
    }

    if (boundary->state == NGX_HTTP_REQ_BOUNDARY_ST_REQUEST_LINE
        && boundary->request_bytes == 0
        && !boundary->request_line_started
        && len != 0)
    {
        size_t                           fast_consumed;
        ngx_http_req_boundary_status_t  fast_status;
        ngx_http_req_boundary_reason_t  fast_reason;

        if (ngx_http_req_boundary_fast_complete(boundary, data, len,
                                                &fast_consumed, &fast_status,
                                                &fast_reason))
        {
            if (consumed != NULL) {
                *consumed = fast_consumed;
            }

            if (reason != NULL) {
                *reason = fast_reason;
            }

            ngx_http_req_boundary_unlock(boundary);
            return fast_status;
        }
    }

    status = NGX_HTTP_REQ_BOUNDARY_AGAIN;

    for (i = 0; i < len; ) {

        if (boundary->state == NGX_HTTP_REQ_BOUNDARY_ST_BODY_LENGTH) {
            take = len - i;

            if ((uint64_t) take > boundary->body_remaining) {
                take = (size_t) boundary->body_remaining;
            }

            i += take;
            boundary->body_remaining -= take;
            boundary->body_bytes =
                ngx_http_req_boundary_sat_add(boundary->body_bytes, take);

            if (boundary->body_remaining == 0) {
                ngx_http_req_boundary_finish_request(boundary, i);
                status = NGX_HTTP_REQ_BOUNDARY_DONE;
                break;
            }

            continue;
        }

        if (boundary->state == NGX_HTTP_REQ_BOUNDARY_ST_CHUNK_DATA) {
            take = len - i;

            if ((uint64_t) take > boundary->chunk_remaining) {
                take = (size_t) boundary->chunk_remaining;
            }

            i += take;
            boundary->chunk_remaining -= take;

            if (boundary->chunk_remaining == 0) {
                boundary->state =
                    NGX_HTTP_REQ_BOUNDARY_ST_CHUNK_DATA_CR;
            }

            continue;
        }

        ch = data[i];

        if (boundary->state == NGX_HTTP_REQ_BOUNDARY_ST_REQUEST_LINE) {
            if (ngx_http_req_boundary_scan_request_line_fast(boundary, data,
                                                             len, &i, &status))
            {
                if (status != NGX_HTTP_REQ_BOUNDARY_AGAIN) {
                    break;
                }
            }

            continue;
        }

        if (boundary->state <= NGX_HTTP_REQ_BOUNDARY_ST_HEADER_EMPTY_LF) {

            if (boundary->state == NGX_HTTP_REQ_BOUNDARY_ST_HEADER_NAME) {
                if (ngx_http_req_boundary_scan_header_name_fast(
                        boundary, data, len, &i, &status))
                {
                    if (status != NGX_HTTP_REQ_BOUNDARY_AGAIN) {
                        break;
                    }
                }

                continue;
            }

            if (boundary->state == NGX_HTTP_REQ_BOUNDARY_ST_HEADER_VALUE
                && boundary->header_kind
                   == NGX_HTTP_REQ_BOUNDARY_HK_GENERIC)
            {
                if (ngx_http_req_boundary_scan_generic_value_fast(
                        boundary, data, len, &i, &status))
                {
                    if (status != NGX_HTTP_REQ_BOUNDARY_AGAIN) {
                        break;
                    }
                }

                continue;
            }

            if (ngx_http_req_boundary_scan_header(boundary, ch, i + 1,
                                                  &status))
            {
                i++;

                if (status != NGX_HTTP_REQ_BOUNDARY_AGAIN) {
                    break;
                }

                continue;
            }

            i++;
            continue;
        }

        if (ngx_http_req_boundary_scan_chunked(boundary, data, &i, &status))
        {
            i++;
            break;
        }

        i++;
    }

    if (status == NGX_HTTP_REQ_BOUNDARY_DONE) {
        /* finish_request() accounted the bytes before the reset */

    } else {
        ngx_http_req_boundary_account(boundary, i);
    }

    if (boundary->rejected) {
        status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
    }

    if (consumed != NULL) {
        *consumed = i;
    }

    if (reason != NULL) {
        *reason = (ngx_http_req_boundary_reason_t) boundary->reason;
    }

    ngx_http_req_boundary_unlock(boundary);

    return status;
}


ngx_http_req_boundary_status_t
ngx_http_req_boundary_eof(ngx_http_req_boundary_t *boundary,
    ngx_http_req_boundary_reason_t *reason)
{
    ngx_http_req_boundary_status_t  status;

    if (reason != NULL) {
        *reason = NGX_HTTP_REQ_BOUNDARY_NO_REASON;
    }

    if (boundary == NULL) {
        return NGX_HTTP_REQ_BOUNDARY_REJECTED;
    }

    ngx_http_req_boundary_lock(boundary);

    if (boundary->rejected) {
        status = NGX_HTTP_REQ_BOUNDARY_REJECTED;

    } else if (boundary->state == NGX_HTTP_REQ_BOUNDARY_ST_REQUEST_LINE
               && !boundary->request_line_started
               && boundary->request_bytes == 0)
    {
        boundary->clean_eofs =
            ngx_http_req_boundary_sat_add(boundary->clean_eofs, 1);
        status = NGX_HTTP_REQ_BOUNDARY_EOF;

    } else {
        ngx_http_req_boundary_set_reason(boundary,
            NGX_HTTP_REQ_BOUNDARY_EARLY_EOF);
        status = NGX_HTTP_REQ_BOUNDARY_REJECTED;
    }

    if (reason != NULL) {
        *reason = (ngx_http_req_boundary_reason_t) boundary->reason;
    }

    ngx_http_req_boundary_unlock(boundary);

    return status;
}


void
ngx_http_req_boundary_get_framing(ngx_http_req_boundary_t *boundary,
    ngx_http_req_boundary_framing_t *framing)
{
    if (framing == NULL) {
        return;
    }

    memset(framing, 0, sizeof(ngx_http_req_boundary_framing_t));

    if (boundary == NULL) {
        return;
    }

    ngx_http_req_boundary_lock(boundary);

    framing->http11 = boundary->version_minor != 0;
    framing->upgrade = boundary->upgrade != 0;

    if (boundary->has_transfer_encoding) {
        framing->body = NGX_HTTP_REQ_BOUNDARY_BODY_CHUNKED;

    } else if (boundary->has_content_length) {
        framing->body = NGX_HTTP_REQ_BOUNDARY_BODY_LENGTH;
        framing->content_length = boundary->content_length;
    }

    ngx_http_req_boundary_unlock(boundary);
}


void
ngx_http_req_boundary_get_stats(ngx_http_req_boundary_t *boundary,
    ngx_http_req_boundary_stats_t *stats)
{
    if (stats == NULL) {
        return;
    }

    memset(stats, 0, sizeof(ngx_http_req_boundary_stats_t));

    if (boundary == NULL) {
        return;
    }

    ngx_http_req_boundary_lock(boundary);

    stats->completed_requests = boundary->completed_requests;
    stats->rejected_requests = boundary->rejected_requests;
    stats->clean_eofs = boundary->clean_eofs;
    stats->bytes_checked = boundary->bytes_checked;
    stats->last_request_bytes = boundary->last_request_bytes;
    stats->max_header_bytes = boundary->max_header_bytes_seen;
    stats->body_bytes = boundary->body_bytes;
    stats->last_reason = boundary->reason;
    stats->active = boundary->state != NGX_HTTP_REQ_BOUNDARY_ST_REQUEST_LINE
                    || boundary->request_line_started
                    || boundary->request_bytes != 0;

    ngx_http_req_boundary_unlock(boundary);

    return;
}


static int
ngx_http_req_boundary_name_is(const unsigned char *name, size_t len,
    const unsigned char *expected, size_t expected_len)
{
    size_t  i;

    if (len != expected_len) {
        return 0;
    }

    for (i = 0; i < len; i++) {
        if (ngx_http_req_boundary_lower(name[i]) != expected[i]) {
            return 0;
        }
    }

    return 1;
}


static int
ngx_http_req_boundary_parse_content_length(const unsigned char *data,
    size_t len, uint64_t *value)
{
    size_t    i;
    uint64_t  digit, result;

    i = 0;

    while (i < len && ngx_http_req_boundary_is_ows(data[i])) {
        i++;
    }

    if (i == len) {
        return -1;
    }

    result = 0;

    while (i < len && data[i] >= '0' && data[i] <= '9') {
        digit = (uint64_t) (data[i] - '0');

        if (result > (UINT64_MAX - digit) / 10) {
            return -1;
        }

        result = result * 10 + digit;
        i++;
    }

    while (i < len && ngx_http_req_boundary_is_ows(data[i])) {
        i++;
    }

    if (i != len) {
        return -1;
    }

    *value = result;
    return 0;
}


static int
ngx_http_req_boundary_value_is_chunked(const unsigned char *data, size_t len)
{
    size_t  start, end;

    if (data == NULL || len == 0) {
        return 0;
    }

    start = 0;

    while (start < len && ngx_http_req_boundary_is_ows(data[start])) {
        start++;
    }

    end = len;

    while (end > start && ngx_http_req_boundary_is_ows(data[end - 1])) {
        end--;
    }

    return ngx_http_req_boundary_name_is(data + start, end - start,
                                         ngx_http_req_boundary_chunked,
                                         sizeof(ngx_http_req_boundary_chunked)
                                         - 1);
}


int
ngx_http_req_boundary_validate_fields(
    const ngx_http_req_boundary_field_t *fields, size_t count,
    unsigned http11, ngx_http_req_boundary_framing_t *framing,
    ngx_http_req_boundary_reason_t *reason)
{
    size_t     i;
    uint64_t   value;
    unsigned   has_cl, has_te;

    if (reason != NULL) {
        *reason = NGX_HTTP_REQ_BOUNDARY_NO_REASON;
    }

    if (framing != NULL) {
        memset(framing, 0, sizeof(ngx_http_req_boundary_framing_t));
        framing->http11 = http11 != 0;
    }

    if ((fields == NULL && count != 0) || framing == NULL) {
        if (reason != NULL) {
            *reason = NGX_HTTP_REQ_BOUNDARY_INTERNAL_ERROR;
        }
        return -1;
    }

    has_cl = 0;
    has_te = 0;

    for (i = 0; i < count; i++) {

        if (fields[i].name == NULL
            || (fields[i].value == NULL && fields[i].value_len != 0))
        {
            if (reason != NULL) {
                *reason = NGX_HTTP_REQ_BOUNDARY_INTERNAL_ERROR;
            }
            return -1;
        }

        if (ngx_http_req_boundary_name_is(fields[i].name, fields[i].name_len,
                ngx_http_req_boundary_cl_name,
                sizeof(ngx_http_req_boundary_cl_name) - 1))
        {
            if (has_cl) {
                if (reason != NULL) {
                    *reason =
                        NGX_HTTP_REQ_BOUNDARY_DUPLICATE_CONTENT_LENGTH;
                }
                return -1;
            }

            if (ngx_http_req_boundary_parse_content_length(
                    fields[i].value, fields[i].value_len, &value)
                != 0)
            {
                if (reason != NULL) {
                    *reason = NGX_HTTP_REQ_BOUNDARY_BAD_CONTENT_LENGTH;
                }
                return -1;
            }

            has_cl = 1;
            framing->content_length = value;
            continue;
        }

        if (ngx_http_req_boundary_name_is(fields[i].name, fields[i].name_len,
                ngx_http_req_boundary_te_name,
                sizeof(ngx_http_req_boundary_te_name) - 1))
        {
            if (has_te) {
                if (reason != NULL) {
                    *reason =
                        NGX_HTTP_REQ_BOUNDARY_DUPLICATE_TRANSFER_ENCODING;
                }
                return -1;
            }

            if (!ngx_http_req_boundary_value_is_chunked(fields[i].value,
                                                        fields[i].value_len))
            {
                if (reason != NULL) {
                    *reason = NGX_HTTP_REQ_BOUNDARY_BAD_TRANSFER_ENCODING;
                }
                return -1;
            }

            has_te = 1;
            continue;
        }

        if (ngx_http_req_boundary_name_is(fields[i].name, fields[i].name_len,
                (const unsigned char *) "upgrade", 7))
        {
            framing->upgrade = 1;
        }
    }

    if (has_cl && has_te) {
        if (reason != NULL) {
            *reason = NGX_HTTP_REQ_BOUNDARY_CONFLICTING_FRAMING;
        }
        return -1;
    }

    if (has_te) {
        if (!http11) {
            if (reason != NULL) {
                *reason = NGX_HTTP_REQ_BOUNDARY_BAD_TRANSFER_ENCODING;
            }
            return -1;
        }

        framing->body = NGX_HTTP_REQ_BOUNDARY_BODY_CHUNKED;

    } else if (has_cl) {
        framing->body = NGX_HTTP_REQ_BOUNDARY_BODY_LENGTH;

    } else {
        framing->body = NGX_HTTP_REQ_BOUNDARY_BODY_NONE;
    }

    return 0;
}


const char *
ngx_http_req_boundary_reason_string(ngx_http_req_boundary_reason_t reason)
{
    switch (reason) {
    case NGX_HTTP_REQ_BOUNDARY_NO_REASON:
        return "none";
    case NGX_HTTP_REQ_BOUNDARY_BAD_REQUEST_LINE:
        return "bad_request_line";
    case NGX_HTTP_REQ_BOUNDARY_BAD_HEADER:
        return "bad_header";
    case NGX_HTTP_REQ_BOUNDARY_HEADER_TOO_LARGE:
        return "header_too_large";
    case NGX_HTTP_REQ_BOUNDARY_TOO_MANY_HEADERS:
        return "too_many_headers";
    case NGX_HTTP_REQ_BOUNDARY_BAD_CONTENT_LENGTH:
        return "bad_content_length";
    case NGX_HTTP_REQ_BOUNDARY_DUPLICATE_CONTENT_LENGTH:
        return "duplicate_content_length";
    case NGX_HTTP_REQ_BOUNDARY_BAD_TRANSFER_ENCODING:
        return "bad_transfer_encoding";
    case NGX_HTTP_REQ_BOUNDARY_DUPLICATE_TRANSFER_ENCODING:
        return "duplicate_transfer_encoding";
    case NGX_HTTP_REQ_BOUNDARY_CONFLICTING_FRAMING:
        return "conflicting_framing";
    case NGX_HTTP_REQ_BOUNDARY_BAD_CHUNK:
        return "bad_chunk";
    case NGX_HTTP_REQ_BOUNDARY_BAD_TRAILER:
        return "bad_trailer";
    case NGX_HTTP_REQ_BOUNDARY_BODY_TOO_LARGE:
        return "body_too_large";
    case NGX_HTTP_REQ_BOUNDARY_EARLY_EOF:
        return "early_eof";
    case NGX_HTTP_REQ_BOUNDARY_FRAMING_MISMATCH:
        return "framing_mismatch";
    case NGX_HTTP_REQ_BOUNDARY_INTERNAL_ERROR:
        return "internal_error";
    }

    return "unknown";
}
