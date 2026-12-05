# HTTP/2 HPACK Dynamic Table Isolation and Bounds

## Problem

HPACK's dynamic table is connection state.  A decoder must never expose an
entry inserted on one HTTP/2 connection to another connection, and every
dynamic index must be validated against the connection's own insertion and
eviction history before any stored bytes are used.  The previous table
representation stored only entry pointers plus aggregate counters, with no
explicit per-entry sequence/size row and an unsafe size-update path before
the first insertion.

This change replaces that representation with a dedicated, testable
per-connection table core while preserving the existing HTTP/2 decoder API.

## Structure

The dependency-free core is:

- `src/http/v2/ngx_http_v2_hpack_core.h`
- `src/http/v2/ngx_http_v2_hpack_core.c`

The nginx glue is `src/http/v2/ngx_http_v2_table.c`, driven by the
per-connection `h2c->hpack.table`.

Each connection owns exactly one `ngx_http_v2_hpack_table_t`.  The explicit
`entry - sequence - size` index is:

| Part | Field | Role |
| --- | --- | --- |
| Entry | `ngx_http_v2_hpack_row_t` | One row per live dynamic entry |
| Sequence | `row->seq`, `table->insert_count`, `table->evicted` | Monotonic insertion sequence, newest watermark and eviction watermark |
| Size | `row->size`, `table->size`, `table->capacity` | Per-entry HPACK size (`name + value + 32`) and the connection's bounded byte usage |

Stored strings live in a bounded ring buffer.  A row records offsets and
lengths; a view may split a name or value into two contiguous segments when
it crosses the ring boundary.  Rows are addressed by `seq % row_cap`, where
`row_cap` is large enough for the maximum number of entries the capacity can
hold.

## Decode Validation

For a dynamic HPACK index `i` (0 is the newest entry):

1. nginx computes the table-relative index only after subtracting the 61
   static entries.
2. The complete wire index is checked against the live count before it is
   narrowed to `uint32_t`, so a huge index cannot alias a small live index.
3. The core derives `seq = insert_count - i`.
4. `ngx_http_v2_hpack_table_validate_seq()` requires
   `seq > evicted && seq <= insert_count` and verifies that the hashed row
   currently owns that exact sequence.
5. Only after validation does the decoder build a view and copy the bytes
   into the request's temporary pool.

An empty table therefore rejects every dynamic index; an entry that has been
evicted is older than `evicted` and is rejected even if its row slot has not
yet been reused.

## Capacity and Eviction

The protocol limit is 4096 bytes per connection
(`NGX_HTTP_V2_HPACK_MAX_TABLE_SIZE`).  A client dynamic table size update
must be in `[0, 4096]`; larger updates are rejected as compression errors.
Shrinking evicts oldest entries until the used size fits.

Insertion first evicts from the oldest entry until the new entry fits.  If a
single entry is larger than the current capacity, the table is emptied and
the entry is not inserted, matching HPACK's required behavior.  Every table
has its own rows, storage ring, sequence namespace and capacity; two
connections cannot observe each other's entries.

## Verification

`hpack-tests/` covers the required boundaries one by one:

- `[B1]` sequence/index out of range, including `UINT32_MAX`;
- `[B2]` reference after the entry was evicted;
- `[B3]` FIFO eviction after the table is full and oversized-entry clearing;
- `[B4]` empty-table decode and size updates;
- `[ISO]` two independent per-connection tables;
- `[CAP]` hard capacity limit and ring-buffer wrapping;
- `[PERF]` 10000 decodes on one connection within 20 ms.

The measured 10000-decode pass is well below the 20 ms gate in `-O2`, `-O0`
and ASan/UBSan builds.  `hpack-tests/e2e/smoke.sh` additionally uses a raw
HTTP/2 client to insert a dynamic header on connection A, reuse it on a
second stream of A, reject the same index on connection B with
`COMPRESSION_ERROR`, and reject an out-of-range index on A.
