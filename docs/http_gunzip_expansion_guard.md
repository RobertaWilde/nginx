
# Gunzip Expansion Budget

## Problem

A small gzip-compressed upstream response can expand to gigabytes when
`gunzip` is enabled.  The stock filter bounds the number of temporary output
buffers, but not the total expansion of the response.  An upstream or a
compressed payload can therefore consume excessive CPU and bandwidth, and
can keep a client connection busy for an unbounded amount of work.

This change adds a per-request expansion record, an incremental compressed-to-
decompressed budget, strict enforcement after every inflate output block, and
request-level observability for limit events.

## Structure: request, decompressed bytes, budget

The dependency-free budget core is:

- `src/http/modules/ngx_http_gunzip_budget_core.h`
- `src/http/modules/ngx_http_gunzip_budget_core.c`

Each request owns exactly one `ngx_http_gunzip_budget_t` record:

| Field | Meaning |
| --- | --- |
| `request` | Opaque owner pointer, set to the `ngx_http_request_t *` by the HTTP glue |
| `compressed` | Compressed bytes admitted to the inflater so far |
| `decompressed` | Cumulative decompressed bytes |
| `budget` | Current incremental allowance |
| `max_ratio` | Configured expansion ratio ceiling, `0` disables the ratio ceiling |
| `max_size` | Optional absolute decompressed size ceiling, `0` disables it |
| `limit_events` | Number of limit decisions recorded for this request |
| `exceeded` | Whether the request was cut off |

The budget is recomputed after each accounting call:

```text
ratio_budget = compressed * max_ratio
budget       = min(ratio_budget, max_size)   # when max_size is non-zero
```

Compressed input is counted when nginx hands a chain buffer to zlib, not
after zlib happened to consume it.  Thus a valid stream is not rejected
merely because zlib produced output before consuming the rest of the same
compressed block.  Output is counted after every `inflate()` call.  The
comparison is strict:

```text
decompressed > budget   -> limit exceeded
decompressed == budget  -> allowed
```

Arithmetic saturates at `UINT64_MAX`, so very large ratios or byte counters
cannot wrap into an incorrect pass.

## Enforcement and events

The HTTP glue in `src/http/modules/ngx_http_gunzip_filter_module.c`:

- initializes one record when the gunzip request context is created;
- adds compressed bytes to the record when input is admitted;
- accounts decompressed bytes after every `inflate()` output block;
- returns `NGX_ERROR` immediately when a block pushes the response over
  the budget, before that block is queued to the client;
- emits one stable error-log event:

```text
gunzip limit exceeded: request:<ptr> decompressed:<n> compressed:<n>
budget:<n> max_ratio:<n> max_size:<n>
```

The event is per request.  Already-generated output from earlier blocks may
have reached the client, but no data from the over-budget block is forwarded.

Access-log variables expose the record without requiring debug logging:

- `$gunzip_compressed_bytes`
- `$gunzip_decompressed_bytes`
- `$gunzip_budget_bytes`
- `$gunzip_limit_exceeded` (`1` after a limit event, otherwise `0`)

Example:

```nginx
log_format guard '$request status=$status '
                 'gunzip=$gunzip_compressed_bytes/'
                 '$gunzip_decompressed_bytes '
                 'budget=$gunzip_budget_bytes '
                 'over=$gunzip_limit_exceeded';
```

## Configuration

The directives are valid in `http`, `server`, and `location` contexts:

```nginx
location /storage/ {
    gunzip on;
    gunzip_buffers 4 16k;

    # Decompressed/compressed ratio ceiling.  Default: 1000.
    # 0 disables the ratio ceiling.
    gunzip_max_ratio 1000;

    # Absolute decompressed byte ceiling, including suffix support.
    # Default: 0 (no absolute ceiling).
    gunzip_max_size 256m;
}
```

Both limits may be disabled to restore stock behavior.  When `gunzip` is
off or the response is not gzip-encoded, the record is not created and the
variables read as zero.

## Testing and performance

Run the standalone boundary and performance harness:

```sh
./gunzip-tests/run_tests.sh
```

It builds with `-Wall -Wextra -Wpedantic -Werror` at `-O2`, `-O0`, and
AddressSanitizer/UndefinedBehaviorSanitizer, and covers:

- ratio exactly at the ceiling (passes) and one byte over (fails);
- decisions at chunk boundaries, including input banked in an earlier block;
- empty compressed and decompressed bodies;
- an exact absolute size budget;
- invalid compressed input rejected by zlib, without a false limit event;
- 100 MiB of decompressed output through 16 KiB accounting blocks within
the 50 ms budget-check gate.

Run the real nginx smoke test after building:

```sh
make
./gunzip-tests/e2e/smoke.sh
```

It proxies gzip responses through `gunzip`, verifies an empty body, an exact
4096-byte body across 256-byte output chunks, early cutoff for both ratio and
absolute-size overruns, one limit event per overrun, access-log markers, and
rejection of an invalid gzip stream.
