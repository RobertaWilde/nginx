# Reused-Connection Request Boundary Guard

## Problem

HTTP/1.x keep-alive and pipelining reuse one byte stream for many requests.
If two sides disagree about where a request ends, bytes from the next request
can be consumed as the previous request body, or a response can be emitted
while the previous request is still pending.  The visible symptom is a
response for request B appearing inside the response for request A.

The validator in this change makes the end of every request explicit and
rejects framing that cannot be resolved identically by a gateway and an
upstream:

- duplicate `Content-Length`;
- `Content-Length` together with `Transfer-Encoding`;
- non-decimal, signed, comma-separated, or overflowing lengths;
- `Transfer-Encoding` other than exactly `chunked`, including on HTTP/1.0;
- duplicate `Transfer-Encoding`;
- malformed, truncated, or overflowing chunk framing;
- framing headers inside chunked trailers;
- a request that ends before its declared body;
- a request line, header line, header count, or body that exceeds the
  configured limits.

## Core API

The dependency-free core is:

- `src/http/ngx_http_req_boundary_core.h`
- `src/http/ngx_http_req_boundary_core.c`

It has no nginx types, allocation, file descriptors, or global state.  A
gateway embeds one `ngx_http_req_boundary_t` per reused connection:

```c
ngx_http_req_boundary_t        boundary;
ngx_http_req_boundary_config_t config;

ngx_http_req_boundary_config_default(&config);
config.max_header_bytes = 64 * 1024;
config.max_header_line  = 16 * 1024;
config.max_headers      = 256;

if (ngx_http_req_boundary_init(&boundary, &config) != 0) {
    /* invalid configuration */
}
```

`ngx_http_req_boundary_scan()` consumes bytes incrementally and stops at the
first complete request boundary:

```c
size_t                           used;
ngx_http_req_boundary_reason_t   reason;
ngx_http_req_boundary_status_t   status;

status = ngx_http_req_boundary_scan(&boundary, data, len, &used, &reason);

switch (status) {
case NGX_HTTP_REQ_BOUNDARY_DONE:
    /* exactly "used" bytes form one request; handle it, then continue at
       data + used with the same boundary object. */
    break;

case NGX_HTTP_REQ_BOUNDARY_AGAIN:
    /* "used" bytes were consumed; call again with more bytes. */
    break;

case NGX_HTTP_REQ_BOUNDARY_REJECTED:
    /* close the connection; reason is stable and observable. */
    break;
}
```

For pipelining, loop while the remaining buffer starts with another request.
The state is reset after each `DONE`, so the next call starts a new request.
On connection teardown call:

```c
if (ngx_http_req_boundary_eof(&boundary, &reason)
    == NGX_HTTP_REQ_BOUNDARY_REJECTED)
{
    /* EOF in the middle of a request line, headers, chunk, or body */
}
```

`NGX_HTTP_REQ_BOUNDARY_EOF` means EOF arrived on a clean request boundary.

## Framing state machine

The parser is a byte-incremental state machine with these states:

```text
request line -> headers -> body (length or chunked) -> next request
                         \-> chunk size -> extension -> data -> CRLF
                         \-> last chunk -> trailers -> next request
```

It handles every split position inside request lines, header names, header
values, CRLF pairs, chunk-size lines, chunk extensions, chunk data, and
trailers.  A request is reported only after its exact body boundary has been
seen.  `Content-Length` bodies are counted without buffering.  Chunk data is
skipped in bulk.  The state does not retain message bodies or generic header
values.

The complete-request fast path validates a request that is already in the
caller's buffer in one pass.  Partial, chunked, or unusual requests fall back
to the same incremental state machine used for half packets.  This keeps the
common fixed-length path close to stock parser cost while preserving exact
behavior for fragmented input.

Generic header values are opaque for boundary purposes: only CR and LF
terminate a header line.  The nginx gate keeps nginx's existing field-value
checks; a different gateway that needs stricter value grammar should apply
those checks alongside this boundary validator.

## Hard state bound

All mutable state is inline in `ngx_http_req_boundary_t`.  There are no
per-connection, per-header, or per-body allocations.  The header asserts:

```c
sizeof(ngx_http_req_boundary_t) <= NGX_HTTP_REQ_BOUNDARY_STATE_BYTES
```

with `NGX_HTTP_REQ_BOUNDARY_STATE_BYTES` set to `384`.  The current structure
is 208 bytes on the reference 64-bit build.  `max_header_bytes`,
`max_header_line`, and `max_headers` are counters, not buffer sizes, so an
attacker cannot make state grow by sending a long header or body.  The
compile-time caps are:

```text
NGX_HTTP_REQ_BOUNDARY_MAX_HEADER_LINE  64 KiB
NGX_HTTP_REQ_BOUNDARY_MAX_HEADERS      1024
```

## Concurrency

The default mode protects the whole state machine with an inline atomic
spinlock.  Concurrent calls for the same connection are serialized; no field
is read or written outside the lock.  This covers the parser state, counters,
framing result, statistics, reset, and EOF handling.

Callers that already serialize a connection, such as the nginx event loop,
may set:

```c
config.flags |= NGX_HTTP_REQ_BOUNDARY_SINGLE_THREAD;
```

This removes the atomic pair from the hot path.  The flag must only be used
when the caller guarantees that one connection is never processed by two
threads at once.

## Observability

After every call the core exposes:

- `ngx_http_req_boundary_get_stats()`: completed requests, rejected
  requests, clean EOFs, bytes checked, last request length, maximum header
  bytes, and active state;
- `ngx_http_req_boundary_get_framing()`: the last parsed body mode and
  `Content-Length`;
- `ngx_http_req_boundary_reason_string()`: a stable reason token.

Rejection is sticky: the first rejection reason is returned for every later
call with `consumed == 0`.  A rejected connection cannot accidentally return
to the request boundary state.

## nginx integration

nginx's client request path calls the same framing validator in
`ngx_http_validate_request_boundary()` before dispatching a request.  A
mismatch between the validator's framing decision and nginx's parsed
`content_length_n` / `chunked` state is also rejected.

The gate is always on.  It adds no configuration directive and no per-request
allocation.  Existing nginx rejection paths for duplicate or conflicting
framing headers also populate the boundary reason, so the result is visible
even when nginx rejects the header before the final gate runs.

New access-log variables:

```nginx
log_format boundary '$request status=$status '
                    'boundary_rejected=$request_boundary_rejected '
                    'boundary_reason=$request_boundary_reason';
access_log /var/log/nginx/access.log boundary;
```

`$request_boundary_rejected` is `1` for a framing rejection and `0`
otherwise.  `$request_boundary_reason` is `none` or one of the stable reason
tokens, for example:

```text
duplicate_content_length
conflicting_framing
bad_chunk
early_eof
framing_mismatch
```

The nginx module is:

- `src/http/modules/ngx_http_req_boundary_module.c`
- registered in `auto/modules`

## Testing and performance

Run the standalone harness:

```sh
./boundary-tests/run_tests.sh
```

It builds with `-Wall -Wextra -Wpedantic -Werror` at `-O2`, `-O0`, and with
AddressSanitizer/UndefinedBehaviorSanitizer and ThreadSanitizer.  Coverage
includes:

- single fixed-length, zero-length, chunked, trailer, and HTTP/1.0 requests;
- every possible two-way split of sample requests (half packets);
- three pipelined requests in one buffer with exact boundary offsets;
- oversized header line and total header limits;
- forged `Content-Length`, duplicate framing headers, conflicting framing,
  malformed chunks, and trailer framing headers;
- short body followed by EOF, idle EOF, and early close;
- four threads repeatedly scanning the same connection state;
- the `<= 1.05x` stock-parser overhead gate, measured as best-of-five
  interleaved rounds on a representative multi-header request.

Reference run on the task container:

```text
-O2   reference 155 ns/request, boundary 149 ns/request, ratio 0.97
-O0   reference 538 ns/request, boundary 375 ns/request, ratio 0.71
ASan  reference 304 ns/request, boundary 319 ns/request, ratio 0.96
TSan  no timing gate (instrumentation distorts the comparison)
```

Run the real nginx smoke test after `make`:

```sh
./boundary-tests/e2e/smoke.sh
```

It verifies pipelined responses stay in request order, a request split across
writes still completes, a chunked body followed by another request preserves
both boundaries, duplicate `Content-Length` is rejected without leaking the
next response, an oversized header is rejected, early close does not take
the worker down, access-log boundary markers are emitted, and nginx remains
alive for a subsequent pipelined request.

## Scope

This component validates HTTP/1.x request boundaries.  It does not parse
HTTP/2 or HTTP/3 frames, and it does not validate upstream response framing.
When a request upgrades the connection (for example a `101 Switching
Protocols` tunnel), the gateway must stop feeding tunneled bytes to the
request-boundary validator; those bytes are no longer HTTP requests.
