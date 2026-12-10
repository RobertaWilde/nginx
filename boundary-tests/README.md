# Request Boundary Tests

## Standalone

```sh
./boundary-tests/run_tests.sh
```

The script builds and runs the core tests at `-O2`, `-O0`,
AddressSanitizer/UndefinedBehaviorSanitizer, and ThreadSanitizer.  It fails on
any assertion, sanitizer report, build warning, or a `-O2` overhead ratio
above `1.05` against the stock-parser baseline.

The scenarios cover:

- single requests: no body, `Content-Length`, `Content-Length: 0`, chunked
  bodies with extensions and trailers, and HTTP/1.0;
- pipelining: three requests in one buffer, exact boundary offsets, and a
  clean subsequent `AGAIN`;
- half packets: every two-way byte split of each sample request;
- oversized headers: per-line and total header limits;
- forged framing: invalid, duplicate, conflicting, overflowing, and
  malformed length/chunk headers;
- early close: idle EOF vs EOF in the middle of a request;
- concurrency: four threads scanning the same connection state;
- performance: best-of-five interleaved comparison with a stock-style
  request-line/header/body parser.

## nginx smoke test

Build nginx first:

```sh
./auto/configure
make
./boundary-tests/e2e/smoke.sh
```

The smoke test starts a temporary nginx, serves two static responses, and
asserts:

- pipelined responses arrive in request order;
- a request split across two writes completes;
- a chunked body followed by another request preserves both boundaries;
- duplicate `Content-Length` is rejected and the following pipelined request
  does not leak into the response;
- an oversized header is rejected;
- early close does not take the worker down;
- `$request_boundary_rejected` and `$request_boundary_reason` appear in the
  access log;
- nginx is still able to serve a later pipelined request.
