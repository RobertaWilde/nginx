/*
 * Copyright (C) Nginx, Inc.
 */


#include "ngx_http_req_boundary_core.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>


#define CHECK(cond)                                                           \
    do {                                                                      \
        if (!(cond)) {                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            failures++;                                                       \
        }                                                                     \
    } while (0)


#define ARRAY_SIZE(a)  (sizeof(a) / sizeof((a)[0]))


static int  failures;


static const char  req_get[] =
    "GET /a HTTP/1.1\r\nHost: example\r\n\r\n";

static const char  req_length[] =
    "POST /b HTTP/1.1\r\nHost: example\r\nContent-Length: 5\r\n\r\nhello";

static const char  req_length_zero[] =
    "POST /zero HTTP/1.1\r\nHost: example\r\nContent-Length: 0\r\n\r\n";

static const char  req_chunked[] =
    "POST /c HTTP/1.1\r\nHost: example\r\nTransfer-Encoding: chunked\r\n\r\n"
    "5;ext=1\r\nhello\r\n"
    "0\r\n"
    "X-Trailer: yes\r\n"
    "\r\n";

static const char  req_http10[] =
    "GET /old HTTP/1.0\r\nHost: example\r\n\r\n";


typedef struct {
    const char  *data;
    size_t       len;
} request_t;


static ngx_http_req_boundary_status_t
feed_byte_by_byte(ngx_http_req_boundary_t *boundary, const char *data,
    size_t len, size_t *boundary_at)
{
    size_t                           i, used;
    ngx_http_req_boundary_status_t  status;
    ngx_http_req_boundary_reason_t  reason;

    for (i = 0; i < len; i++) {
        status = ngx_http_req_boundary_scan(boundary,
                     (const unsigned char *) data + i, 1, &used, &reason);

        if (status == NGX_HTTP_REQ_BOUNDARY_REJECTED) {
            fprintf(stderr, "byte %zu rejected: %s\n", i,
                    ngx_http_req_boundary_reason_string(reason));
            return status;
        }

        if (status == NGX_HTTP_REQ_BOUNDARY_DONE) {
            CHECK(used == 1);

            if (boundary_at != NULL) {
                *boundary_at = i + 1;
            }

            return status;
        }
    }

    return NGX_HTTP_REQ_BOUNDARY_AGAIN;
}


static void
test_configuration_and_state_size(void)
{
    ngx_http_req_boundary_config_t  config;
    ngx_http_req_boundary_t         boundary;

    ngx_http_req_boundary_config_default(&config);

    CHECK(config.max_header_bytes >= config.max_header_line);
    CHECK(config.max_headers > 0);
    CHECK(ngx_http_req_boundary_state_size()
          <= NGX_HTTP_REQ_BOUNDARY_STATE_BYTES);

    CHECK(ngx_http_req_boundary_init(&boundary, &config) == 0);
    CHECK(ngx_http_req_boundary_is_idle(&boundary));
    CHECK(ngx_http_req_boundary_state_size() == sizeof(boundary));

    config.max_header_line = NGX_HTTP_REQ_BOUNDARY_MAX_HEADER_LINE + 1;
    CHECK(ngx_http_req_boundary_init(&boundary, &config) == -1);
}


static void
test_single_requests(void)
{
    request_t  requests[] = {
        { req_get, sizeof(req_get) - 1 },
        { req_length, sizeof(req_length) - 1 },
        { req_length_zero, sizeof(req_length_zero) - 1 },
        { req_chunked, sizeof(req_chunked) - 1 },
        { req_http10, sizeof(req_http10) - 1 }
    };

    size_t                           i, used, boundary_at = 0;
    ngx_http_req_boundary_t          boundary;
    ngx_http_req_boundary_stats_t    stats;
    ngx_http_req_boundary_status_t   status;
    ngx_http_req_boundary_reason_t   reason;

    for (i = 0; i < ARRAY_SIZE(requests); i++) {
        CHECK(ngx_http_req_boundary_init(&boundary, NULL) == 0);

        status = ngx_http_req_boundary_scan(&boundary,
                     (const unsigned char *) requests[i].data,
                     requests[i].len, &used, &reason);

        CHECK(status == NGX_HTTP_REQ_BOUNDARY_DONE);
        CHECK(used == requests[i].len);
        CHECK(reason == NGX_HTTP_REQ_BOUNDARY_NO_REASON);

        ngx_http_req_boundary_get_stats(&boundary, &stats);
        CHECK(stats.completed_requests == 1);
        CHECK(stats.rejected_requests == 0);
        CHECK(stats.last_request_bytes == requests[i].len);
        CHECK(stats.active == 0);

        CHECK(ngx_http_req_boundary_eof(&boundary, &reason)
              == NGX_HTTP_REQ_BOUNDARY_EOF);

        CHECK(ngx_http_req_boundary_init(&boundary, NULL) == 0);
        status = feed_byte_by_byte(&boundary, requests[i].data,
                                   requests[i].len, &boundary_at);
        CHECK(status == NGX_HTTP_REQ_BOUNDARY_DONE);
        CHECK(boundary_at == requests[i].len);
    }
}


static void
test_every_split(void)
{
    request_t  requests[] = {
        { req_get, sizeof(req_get) - 1 },
        { req_length, sizeof(req_length) - 1 },
        { req_chunked, sizeof(req_chunked) - 1 }
    };

    size_t                           i, split, used;
    ngx_http_req_boundary_t          boundary;
    ngx_http_req_boundary_status_t   status;
    ngx_http_req_boundary_reason_t   reason;

    for (i = 0; i < ARRAY_SIZE(requests); i++) {
        for (split = 1; split < requests[i].len; split++) {
            CHECK(ngx_http_req_boundary_init(&boundary, NULL) == 0);

            status = ngx_http_req_boundary_scan(&boundary,
                         (const unsigned char *) requests[i].data,
                         split, &used, &reason);
            CHECK(status == NGX_HTTP_REQ_BOUNDARY_AGAIN);
            CHECK(used == split);

            status = ngx_http_req_boundary_scan(&boundary,
                         (const unsigned char *) requests[i].data + split,
                         requests[i].len - split, &used, &reason);
            CHECK(status == NGX_HTTP_REQ_BOUNDARY_DONE);
            CHECK(used == requests[i].len - split);
        }
    }
}


static void
test_pipelining(void)
{
    size_t                           off, used, expected, total, index;
    ngx_http_req_boundary_t          boundary;
    ngx_http_req_boundary_config_t   config;
    ngx_http_req_boundary_stats_t    stats;
    ngx_http_req_boundary_status_t   status;
    ngx_http_req_boundary_reason_t   reason;
    char                            *buffer;
    size_t                           lens[3];
    const char                      *parts[3];

    parts[0] = req_get;
    parts[1] = req_length;
    parts[2] = req_chunked;

    lens[0] = sizeof(req_get) - 1;
    lens[1] = sizeof(req_length) - 1;
    lens[2] = sizeof(req_chunked) - 1;

    total = lens[0] + lens[1] + lens[2];
    buffer = malloc(total);
    CHECK(buffer != NULL);
    if (buffer == NULL) {
        return;
    }

    memcpy(buffer, parts[0], lens[0]);
    memcpy(buffer + lens[0], parts[1], lens[1]);
    memcpy(buffer + lens[0] + lens[1], parts[2], lens[2]);

    ngx_http_req_boundary_config_default(&config);
    config.flags |= NGX_HTTP_REQ_BOUNDARY_SINGLE_THREAD;

    CHECK(ngx_http_req_boundary_init(&boundary, &config) == 0);

    off = 0;
    expected = 0;

    for (index = 0; index < 3; index++) {
        expected += lens[index];

        status = ngx_http_req_boundary_scan(&boundary,
                     (const unsigned char *) buffer + off,
                     total - off, &used, &reason);

        CHECK(status == NGX_HTTP_REQ_BOUNDARY_DONE);
        CHECK(off + used == expected);

        off += used;
    }

    status = ngx_http_req_boundary_scan(&boundary,
                 (const unsigned char *) buffer + off, total - off,
                 &used, &reason);
    CHECK(status == NGX_HTTP_REQ_BOUNDARY_AGAIN);
    CHECK(used == 0);
    CHECK(ngx_http_req_boundary_is_idle(&boundary));

    ngx_http_req_boundary_get_stats(&boundary, &stats);
    CHECK(stats.completed_requests == 3);
    CHECK(stats.rejected_requests == 0);
    CHECK(stats.active == 0);

    free(buffer);
}


static void
test_pipelined_chunks(void)
{
    const char  *parts[] = { req_get, req_length, req_chunked };
    size_t       lens[3];
    size_t       total, i, off, fed, used, boundaries;
    unsigned char *buffer;
    ngx_http_req_boundary_t         boundary;
    ngx_http_req_boundary_status_t  status;
    ngx_http_req_boundary_reason_t  reason;

    for (i = 0; i < 3; i++) {
        lens[i] = strlen(parts[i]);
    }

    total = lens[0] + lens[1] + lens[2];
    buffer = malloc(total);
    CHECK(buffer != NULL);
    if (buffer == NULL) {
        return;
    }

    memcpy(buffer, parts[0], lens[0]);
    memcpy(buffer + lens[0], parts[1], lens[1]);
    memcpy(buffer + lens[0] + lens[1], parts[2], lens[2]);

    CHECK(ngx_http_req_boundary_init(&boundary, NULL) == 0);

    fed = 0;
    boundaries = 0;

    while (fed < total) {
        size_t  chunk = total - fed < 7 ? total - fed : 7;

        off = 0;

        while (off < chunk) {
            status = ngx_http_req_boundary_scan(&boundary,
                         buffer + fed + off, chunk - off, &used, &reason);

            if (status == NGX_HTTP_REQ_BOUNDARY_REJECTED) {
                fprintf(stderr, "chunked pipeline rejected: %s\n",
                        ngx_http_req_boundary_reason_string(reason));
                CHECK(status != NGX_HTTP_REQ_BOUNDARY_REJECTED);
                free(buffer);
                return;
            }

            if (status == NGX_HTTP_REQ_BOUNDARY_DONE) {
                boundaries++;
            }

            off += used;
        }

        fed += chunk;
    }

    CHECK(boundaries == 3);
    CHECK(ngx_http_req_boundary_is_idle(&boundary));

    free(buffer);
}


static void
test_oversized_headers(void)
{
    char                            request[1024];
    size_t                          len, used;
    ngx_http_req_boundary_t         boundary;
    ngx_http_req_boundary_config_t  config;
    ngx_http_req_boundary_status_t  status;
    ngx_http_req_boundary_reason_t  reason;

    ngx_http_req_boundary_config_default(&config);
    config.max_header_line = 64;
    config.max_header_bytes = 256;

    len = (size_t) snprintf(request, sizeof(request),
                            "GET / HTTP/1.1\r\nX-Long: ");
    memset(request + len, 'a', 128);
    len += 128;
    memcpy(request + len, "\r\n\r\n", 4);
    len += 4;

    CHECK(ngx_http_req_boundary_init(&boundary, &config) == 0);
    status = ngx_http_req_boundary_scan(&boundary,
                 (const unsigned char *) request, len, &used, &reason);

    CHECK(status == NGX_HTTP_REQ_BOUNDARY_REJECTED);
    CHECK(reason == NGX_HTTP_REQ_BOUNDARY_HEADER_TOO_LARGE);
    CHECK(used <= len);

    CHECK(ngx_http_req_boundary_scan(&boundary,
              (const unsigned char *) request, len, &used, &reason)
          == NGX_HTTP_REQ_BOUNDARY_REJECTED);
    CHECK(used == 0);
    CHECK(reason == NGX_HTTP_REQ_BOUNDARY_HEADER_TOO_LARGE);
}


typedef struct {
    const char                     *request;
    ngx_http_req_boundary_reason_t  reason;
} bad_request_t;


static void
test_forged_framing(void)
{
    bad_request_t  requests[] = {
        { "POST / HTTP/1.1\r\nContent-Length: -1\r\n\r\n",
          NGX_HTTP_REQ_BOUNDARY_BAD_CONTENT_LENGTH },
        { "POST / HTTP/1.1\r\nContent-Length: +1\r\n\r\n",
          NGX_HTTP_REQ_BOUNDARY_BAD_CONTENT_LENGTH },
        { "POST / HTTP/1.1\r\nContent-Length: 1 2\r\n\r\n",
          NGX_HTTP_REQ_BOUNDARY_BAD_CONTENT_LENGTH },
        { "POST / HTTP/1.1\r\nContent-Length: 99999999999999999999\r\n\r\n",
          NGX_HTTP_REQ_BOUNDARY_BAD_CONTENT_LENGTH },
        { "POST / HTTP/1.1\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\nX",
          NGX_HTTP_REQ_BOUNDARY_DUPLICATE_CONTENT_LENGTH },
        { "POST / HTTP/1.1\r\nContent-Length: 1\r\n"
          "Transfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
          NGX_HTTP_REQ_BOUNDARY_CONFLICTING_FRAMING },
        { "POST / HTTP/1.1\r\nTransfer-Encoding: gzip\r\n\r\n",
          NGX_HTTP_REQ_BOUNDARY_BAD_TRANSFER_ENCODING },
        { "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n"
          "Transfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
          NGX_HTTP_REQ_BOUNDARY_DUPLICATE_TRANSFER_ENCODING },
        { "POST / HTTP/1.0\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
          NGX_HTTP_REQ_BOUNDARY_BAD_TRANSFER_ENCODING },
        { "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
          "FFFFFFFFFFFFFFFFF\r\n",
          NGX_HTTP_REQ_BOUNDARY_BAD_CHUNK },
        { "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
          "1\r\nxX\r\n0\r\n\r\n",
          NGX_HTTP_REQ_BOUNDARY_BAD_CHUNK },
        { "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"
          "0\r\nContent-Length: 1\r\n\r\n",
          NGX_HTTP_REQ_BOUNDARY_BAD_TRAILER },
        { "POST / HTTP/1.1\r\nContent-Length: 9\r\n\r\nshort",
          NGX_HTTP_REQ_BOUNDARY_EARLY_EOF }
    };

    size_t                          i, used;
    ngx_http_req_boundary_t         boundary;
    ngx_http_req_boundary_status_t  status;
    ngx_http_req_boundary_reason_t  reason;

    for (i = 0; i < ARRAY_SIZE(requests); i++) {
        CHECK(ngx_http_req_boundary_init(&boundary, NULL) == 0);

        status = ngx_http_req_boundary_scan(&boundary,
                     (const unsigned char *) requests[i].request,
                     strlen(requests[i].request), &used, &reason);

        if (requests[i].reason == NGX_HTTP_REQ_BOUNDARY_EARLY_EOF) {
            CHECK(status == NGX_HTTP_REQ_BOUNDARY_AGAIN);
            CHECK(ngx_http_req_boundary_eof(&boundary, &reason)
                  == NGX_HTTP_REQ_BOUNDARY_REJECTED);
        }

        if (reason != requests[i].reason) {
            fprintf(stderr, "forged case %zu: expected %s, got %s\n", i,
                    ngx_http_req_boundary_reason_string(requests[i].reason),
                    ngx_http_req_boundary_reason_string(reason));
        }

        CHECK(reason == requests[i].reason);

        CHECK(ngx_http_req_boundary_scan(&boundary,
                  (const unsigned char *) requests[i].request,
                  strlen(requests[i].request), &used, &reason)
              == NGX_HTTP_REQ_BOUNDARY_REJECTED);
        CHECK(used == 0);
        CHECK(reason == requests[i].reason);
    }
}


static void
test_early_close(void)
{
    size_t                           used;
    ngx_http_req_boundary_t          boundary;
    ngx_http_req_boundary_reason_t   reason;
    ngx_http_req_boundary_status_t   status;

    CHECK(ngx_http_req_boundary_init(&boundary, NULL) == 0);
    CHECK(ngx_http_req_boundary_eof(&boundary, &reason)
          == NGX_HTTP_REQ_BOUNDARY_EOF);

    status = ngx_http_req_boundary_scan(&boundary,
                 (const unsigned char *) "GET / HTTP/1.1\r\nHost: ",
                 sizeof("GET / HTTP/1.1\r\nHost: ") - 1, &used, &reason);
    CHECK(status == NGX_HTTP_REQ_BOUNDARY_AGAIN);
    CHECK(ngx_http_req_boundary_eof(&boundary, &reason)
          == NGX_HTTP_REQ_BOUNDARY_REJECTED);
    CHECK(reason == NGX_HTTP_REQ_BOUNDARY_EARLY_EOF);

    CHECK(ngx_http_req_boundary_init(&boundary, NULL) == 0);
    status = ngx_http_req_boundary_scan(&boundary,
                 (const unsigned char *) req_get, sizeof(req_get) - 1,
                 &used, &reason);
    CHECK(status == NGX_HTTP_REQ_BOUNDARY_DONE);
    CHECK(ngx_http_req_boundary_eof(&boundary, &reason)
          == NGX_HTTP_REQ_BOUNDARY_EOF);
}


static void
test_validate_fields(void)
{
    ngx_http_req_boundary_framing_t  framing;
    ngx_http_req_boundary_reason_t   reason;

    ngx_http_req_boundary_field_t  length[] = {
        { (const unsigned char *) "Host", 4,
          (const unsigned char *) "example", 7 },
        { (const unsigned char *) "Content-Length", 14,
          (const unsigned char *) " 42 ", 4 }
    };

    ngx_http_req_boundary_field_t  conflict[] = {
        { (const unsigned char *) "Content-Length", 14,
          (const unsigned char *) "1", 1 },
        { (const unsigned char *) "Transfer-Encoding", 17,
          (const unsigned char *) "chunked", 7 }
    };

    ngx_http_req_boundary_field_t  duplicate[] = {
        { (const unsigned char *) "content-length", 14,
          (const unsigned char *) "1", 1 },
        { (const unsigned char *) "CONTENT-LENGTH", 14,
          (const unsigned char *) "1", 1 }
    };

    ngx_http_req_boundary_field_t  chunked[] = {
        { (const unsigned char *) "Transfer-Encoding", 17,
          (const unsigned char *) " chunked\t", 9 }
    };

    ngx_http_req_boundary_field_t  duplicate_te[] = {
        { (const unsigned char *) "Transfer-Encoding", 17,
          (const unsigned char *) "chunked", 7 },
        { (const unsigned char *) "transfer-encoding", 17,
          (const unsigned char *) "chunked", 7 }
    };

    ngx_http_req_boundary_field_t  bad_te[] = {
        { (const unsigned char *) "Transfer-Encoding", 17,
          (const unsigned char *) "gzip", 4 }
    };

    CHECK(ngx_http_req_boundary_validate_fields(length,
              ARRAY_SIZE(length), 1, &framing, &reason) == 0);
    CHECK(framing.body == NGX_HTTP_REQ_BOUNDARY_BODY_LENGTH);
    CHECK(framing.content_length == 42);

    CHECK(ngx_http_req_boundary_validate_fields(conflict,
              ARRAY_SIZE(conflict), 1, &framing, &reason) == -1);
    CHECK(reason == NGX_HTTP_REQ_BOUNDARY_CONFLICTING_FRAMING);

    CHECK(ngx_http_req_boundary_validate_fields(duplicate,
              ARRAY_SIZE(duplicate), 1, &framing, &reason) == -1);
    CHECK(reason == NGX_HTTP_REQ_BOUNDARY_DUPLICATE_CONTENT_LENGTH);

    CHECK(ngx_http_req_boundary_validate_fields(chunked,
              ARRAY_SIZE(chunked), 1, &framing, &reason) == 0);
    CHECK(framing.body == NGX_HTTP_REQ_BOUNDARY_BODY_CHUNKED);

    CHECK(ngx_http_req_boundary_validate_fields(chunked,
              ARRAY_SIZE(chunked), 0, &framing, &reason) == -1);
    CHECK(reason == NGX_HTTP_REQ_BOUNDARY_BAD_TRANSFER_ENCODING);

    CHECK(ngx_http_req_boundary_validate_fields(duplicate_te,
              ARRAY_SIZE(duplicate_te), 1, &framing, &reason) == -1);
    CHECK(reason == NGX_HTTP_REQ_BOUNDARY_DUPLICATE_TRANSFER_ENCODING);

    CHECK(ngx_http_req_boundary_validate_fields(bad_te,
              ARRAY_SIZE(bad_te), 1, &framing, &reason) == -1);
    CHECK(reason == NGX_HTTP_REQ_BOUNDARY_BAD_TRANSFER_ENCODING);
}


typedef struct {
    ngx_http_req_boundary_t  *boundary;
    unsigned                  iterations;
} thread_arg_t;


static void *
thread_worker(void *data)
{
    thread_arg_t                    *arg = data;
    unsigned                         i;
    size_t                           used;
    ngx_http_req_boundary_stats_t    stats;
    ngx_http_req_boundary_reason_t   reason;
    ngx_http_req_boundary_status_t   status;

    for (i = 0; i < arg->iterations; i++) {
        status = ngx_http_req_boundary_scan(arg->boundary,
                     (const unsigned char *) req_get, sizeof(req_get) - 1,
                     &used, &reason);

        if (status != NGX_HTTP_REQ_BOUNDARY_DONE) {
            return (void *) 1;
        }

        (void) ngx_http_req_boundary_is_idle(arg->boundary);
        ngx_http_req_boundary_get_stats(arg->boundary, &stats);
    }

    return NULL;
}


static void
test_threads(void)
{
    pthread_t                threads[4];
    thread_arg_t             args[4];
    unsigned                 i;
    void                    *result;
    ngx_http_req_boundary_t  boundary;
    ngx_http_req_boundary_stats_t  stats;

    CHECK(ngx_http_req_boundary_init(&boundary, NULL) == 0);

    for (i = 0; i < 4; i++) {
        args[i].boundary = &boundary;
        args[i].iterations = 2000;

        CHECK(pthread_create(&threads[i], NULL, thread_worker, &args[i]) == 0);
    }

    for (i = 0; i < 4; i++) {
        CHECK(pthread_join(threads[i], &result) == 0);
        CHECK(result == NULL);
    }

    ngx_http_req_boundary_get_stats(&boundary, &stats);
    CHECK(stats.completed_requests == 4 * 2000);
    CHECK(stats.rejected_requests == 0);
}


static int
reference_tchar(unsigned char ch)
{
    return (ch >= '0' && ch <= '9')
           || (ch >= 'a' && ch <= 'z')
           || (ch >= 'A' && ch <= 'Z')
           || ch == '!' || ch == '#' || ch == '$' || ch == '%'
           || ch == '&' || ch == '\'' || ch == '*' || ch == '+'
           || ch == '-' || ch == '.' || ch == '^' || ch == '_'
           || ch == '`' || ch == '|' || ch == '~';
}


static unsigned char
reference_lower(unsigned char ch)
{
    return (ch >= 'A' && ch <= 'Z') ? (unsigned char) (ch + 32) : ch;
}


/*
 * A stock-style parser with the same request-line, header-name/value and
 * Content-Length walk as nginx's ngx_http_parse_request_line() and
 * ngx_http_parse_header_line().  It deliberately omits the duplicate and
 * conflicting-framing checks added by the validator.
 */
static size_t
reference_scan(const unsigned char *data, size_t len)
{
    enum {
        ref_method = 0,
        ref_target,
        ref_version,
        ref_version_cr,
        ref_header_name,
        ref_header_value,
        ref_header_value_cr,
        ref_header_empty_cr,
        ref_body
    } state;

    size_t          i, name_len;
    uint64_t        content_length;
    uint32_t        hash, version_index;
    unsigned char   ch;
    int             is_length;

    state = ref_method;
    i = 0;
    name_len = 0;
    content_length = 0;
    hash = 0;
    version_index = 0;
    is_length = 0;

    while (i < len) {
        ch = data[i];

        switch (state) {

        case ref_method:
            if (ch == ' ') {
                state = ref_target;
                break;
            }

            if (!reference_tchar(ch)) {
                return 0;
            }

            break;

        case ref_target:
            if (ch == ' ') {
                state = ref_version;
                break;
            }

            if (ch < 0x21 || ch == 0x7f) {
                return 0;
            }

            break;

        case ref_version:
            if (version_index < 7) {
                if (ch != (unsigned char) "HTTP/1."[version_index]) {
                    return 0;
                }
                version_index++;
                break;
            }

            if (version_index == 7) {
                if (ch != '0' && ch != '1') {
                    return 0;
                }
                version_index++;
                break;
            }

            if (ch == '\r') {
                state = ref_version_cr;
                break;
            }

            return 0;

        case ref_version_cr:
            if (ch != '\n') {
                return 0;
            }

            state = ref_header_name;
            name_len = 0;
            hash = 0;
            break;

        case ref_header_name:
            if (ch == '\r' && name_len == 0) {
                state = ref_header_empty_cr;
                break;
            }

            if (ch == ':') {
                is_length = name_len == 14 && hash == 0xbc7b26baU;
                content_length = 0;
                state = ref_header_value;
                break;
            }

            if (!reference_tchar(ch)) {
                return 0;
            }

            hash = (hash << 5) - hash + reference_lower(ch);
            name_len++;
            break;

        case ref_header_value:
            if (ch == '\r') {
                state = ref_header_value_cr;
                break;
            }

            if (ch == '\n') {
                state = ref_header_name;
                name_len = 0;
                hash = 0;
                break;
            }

            if (is_length && ch >= '0' && ch <= '9') {
                content_length = content_length * 10
                                 + (uint64_t) (ch - '0');
            }

            break;

        case ref_header_value_cr:
            if (ch != '\n') {
                return 0;
            }

            state = ref_header_name;
            name_len = 0;
            hash = 0;
            break;

        case ref_header_empty_cr:
            if (ch != '\n') {
                return 0;
            }

            state = ref_body;
            break;

        case ref_body:
            if (content_length > len - i) {
                return 0;
            }

            return i + (size_t) content_length;
        }

        i++;
    }

    return 0;
}


static uint64_t
now_ns(void)
{
    struct timespec  ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);

    return (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
}


static void
test_performance(void)
{
    size_t                           i, used;
    unsigned                         round;
    uint64_t                         start, elapsed;
    double                           reference_ns, boundary_ns, ratio;
    double                           reference_best, boundary_best;
    double                           ratios[7];
    ngx_http_req_boundary_t          boundary;
    ngx_http_req_boundary_config_t   config;
    ngx_http_req_boundary_status_t   status;
    ngx_http_req_boundary_reason_t   reason;

    const unsigned          iterations = 200000;
    size_t                  total = 0;
    unsigned char          *stream;
    char                    perf_request[512];
    size_t                  one;

    snprintf(perf_request, sizeof(perf_request),
             "POST /b HTTP/1.1\r\n"
             "Host: example.test\r\n"
             "User-Agent: boundary-bench/1.0\r\n"
             "Accept: */*\r\n"
             "Accept-Encoding: identity\r\n"
             "Connection: keep-alive\r\n"
             "X-Request-Id: 0123456789abcdef\r\n"
             "X-Trace: 0123456789abcdef0123456789abcdef\r\n"
             "Content-Length: 5\r\n"
             "\r\n"
             "hello");
    one = strlen(perf_request);

    stream = malloc(one * iterations);
    CHECK(stream != NULL);
    if (stream == NULL) {
        return;
    }

    for (i = 0; i < iterations; i++) {
        memcpy(stream + i * one, perf_request, one);
    }

    total = one * iterations;

    ngx_http_req_boundary_config_default(&config);
    config.flags |= NGX_HTTP_REQ_BOUNDARY_SINGLE_THREAD;

    CHECK(ngx_http_req_boundary_init(&boundary, &config) == 0);

    reference_best = 1e30;
    boundary_best = 1e30;

    for (round = 0; round < 7; round++) {
        size_t  off = 0;

        if ((round & 1) == 0) {
            start = now_ns();

            while (off < total) {
                size_t  consumed = reference_scan(stream + off,
                                                  total - off);

                if (consumed == 0) {
                    break;
                }
                off += consumed;
            }

            elapsed = now_ns() - start;
            reference_ns = (double) elapsed / (double) iterations;

            off = 0;
            start = now_ns();

            for (i = 0; i < iterations; i++) {
                status = ngx_http_req_boundary_scan(&boundary, stream + off,
                             total - off, &used, &reason);
                if (status != NGX_HTTP_REQ_BOUNDARY_DONE) {
                    CHECK(status == NGX_HTTP_REQ_BOUNDARY_DONE);
                    break;
                }
                off += used;
            }

            elapsed = now_ns() - start;
            boundary_ns = (double) elapsed / (double) iterations;

        } else {
            start = now_ns();

            for (i = 0; i < iterations; i++) {
                status = ngx_http_req_boundary_scan(&boundary, stream + off,
                             total - off, &used, &reason);
                if (status != NGX_HTTP_REQ_BOUNDARY_DONE) {
                    CHECK(status == NGX_HTTP_REQ_BOUNDARY_DONE);
                    break;
                }
                off += used;
            }

            elapsed = now_ns() - start;
            boundary_ns = (double) elapsed / (double) iterations;

            off = 0;
            start = now_ns();

            while (off < total) {
                size_t  consumed = reference_scan(stream + off,
                                                  total - off);

                if (consumed == 0) {
                    break;
                }
                off += consumed;
            }

            elapsed = now_ns() - start;
            reference_ns = (double) elapsed / (double) iterations;
        }

        if (reference_ns < reference_best) {
            reference_best = reference_ns;
        }

        if (boundary_ns < boundary_best) {
            boundary_best = boundary_ns;
        }

        ratios[round] = reference_ns > 0
                        ? boundary_ns / reference_ns : 1e30;
    }

    for (round = 1; round < 7; round++) {
        double  value = ratios[round];
        unsigned  j = round;

        while (j > 0 && ratios[j - 1] > value) {
            ratios[j] = ratios[j - 1];
            j--;
        }

        ratios[j] = value;
    }

    reference_ns = reference_best;
    boundary_ns = boundary_best;
    ratio = ratios[3];

    printf("performance: reference %.1f ns/request, boundary %.1f ns/request, "
           "ratio %.3f\n", reference_ns, boundary_ns, ratio);

#ifndef BOUNDARY_SKIP_PERF_GATE
    CHECK(ratio <= 1.05);
#else
    (void) ratio;
#endif

    free(stream);
}


int
main(void)
{
    test_configuration_and_state_size();
    test_single_requests();
    test_every_split();
    test_pipelining();
    test_pipelined_chunks();
    test_oversized_headers();
    test_forged_framing();
    test_early_close();
    test_validate_fields();
    test_threads();
    test_performance();

    if (failures != 0) {
        fprintf(stderr, "%d boundary checks failed\n", failures);
        return 1;
    }

    printf("all boundary checks passed\n");
    return 0;
}
