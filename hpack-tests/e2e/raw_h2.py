#!/usr/bin/env python3
"""
Raw HTTP/2 client for the HPACK per-connection dynamic-table smoke test.

It deliberately hand-encodes the HPACK blocks so the dynamic-table behavior
is deterministic:

  * connection A inserts "x-secret: alice" with incremental indexing, then
    references the newest dynamic entry (index 62) from a second stream;
  * connection B references index 62 without inserting anything, and must
    be rejected instead of seeing A's header;
  * connection A references dynamic index 63 after only one insertion, and
    must be rejected as out of range.
"""


import argparse
import socket
import struct
import sys
import time


FRAME_DATA = 0x0
FRAME_HEADERS = 0x1
FRAME_SETTINGS = 0x4
FRAME_GOAWAY = 0x7

FLAG_END_STREAM = 0x1
FLAG_END_HEADERS = 0x4

COMPRESSION_ERROR = 0x9


def prefix_int(value, prefix_bits, first_byte):
    max_value = (1 << prefix_bits) - 1

    if value < max_value:
        return bytes([first_byte | value])

    out = [first_byte | max_value]
    value -= max_value

    while value >= 128:
        out.append(0x80 | (value & 0x7f))
        value >>= 7

    out.append(value)
    return bytes(out)


def hpack_string(value):
    if isinstance(value, str):
        value = value.encode("ascii")

    return prefix_int(len(value), 7, 0x00) + value


def pseudo_headers():
    # :method GET, :scheme http, :path /, then literal :authority.
    return bytes([0x82, 0x86, 0x84])


def authority_header(authority):
    # Literal header without indexing, indexed name 1 (:authority).
    return prefix_int(1, 4, 0x00) + hpack_string(authority)


def insert_secret_header(name, value):
    # Literal header with incremental indexing and a new name.
    return bytes([0x40]) + hpack_string(name) + hpack_string(value)


def indexed_header(index):
    return prefix_int(index, 7, 0x80)


def dynamic_table_size_update(size):
    return prefix_int(size, 5, 0x20)


def frame(frame_type, flags, stream_id, payload=b""):
    return (struct.pack(">I", len(payload))[1:]
            + bytes([frame_type, flags])
            + struct.pack(">I", stream_id)
            + payload)


class H2Connection:
    def __init__(self, host, port):
        self.sock = socket.create_connection((host, port), timeout=5)
        self.sock.settimeout(5)
        self.buf = b""
        self.next_sid = 1

        self.sock.sendall(
            b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"
            + frame(FRAME_SETTINGS, 0, 0)
        )

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

    def send_headers(self, block, end_stream=True):
        sid = self.next_sid
        self.next_sid += 2

        flags = FLAG_END_HEADERS
        if end_stream:
            flags |= FLAG_END_STREAM

        self.sock.sendall(frame(FRAME_HEADERS, flags, sid, block))
        return sid

    def _read_exact(self, n):
        while len(self.buf) < n:
            data = self.sock.recv(65536)
            if not data:
                raise EOFError("connection closed")
            self.buf += data

        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def read_frame(self):
        head = self._read_exact(9)
        length = int.from_bytes(head[:3], "big")
        frame_type = head[3]
        flags = head[4]
        sid = int.from_bytes(head[5:9], "big") & 0x7fffffff
        payload = self._read_exact(length)
        return frame_type, flags, sid, payload

    def wait_complete(self, sid):
        """Return None on success, or the echoed GOAWAY error code."""
        deadline = time.time() + 5

        while time.time() < deadline:
            try:
                ftype, flags, fsid, payload = self.read_frame()
            except EOFError:
                return "eof"

            if ftype == FRAME_GOAWAY:
                if len(payload) >= 8:
                    return int.from_bytes(payload[4:8], "big")
                return "goaway"

            if fsid != sid:
                continue

            if ftype in (FRAME_HEADERS, FRAME_DATA) \
                    and flags & FLAG_END_STREAM:
                return None

        return "timeout"

    def wait_rejected(self):
        """Return the GOAWAY error code, "eof", or "timeout"."""
        deadline = time.time() + 5

        while time.time() < deadline:
            try:
                ftype, flags, sid, payload = self.read_frame()
            except EOFError:
                return "eof"

            if ftype != FRAME_GOAWAY:
                continue

            if len(payload) >= 8:
                return int.from_bytes(payload[4:8], "big")

            return "goaway"

        return "timeout"


def connect(host, port):
    conn = H2Connection(host, port)

    # Consume the server SETTINGS before sending requests.
    while True:
        ftype, flags, sid, payload = conn.read_frame()
        if ftype == FRAME_SETTINGS and not flags & 0x1:
            conn.sock.sendall(frame(FRAME_SETTINGS, 0x1, 0))
            break

    return conn


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=18080)
    args = parser.parse_args()

    base = pseudo_headers() + authority_header(
        "%s:%d" % (args.host, args.port)
    )

    # Connection A: insert one dynamic entry and reuse it on stream 3.
    a = connect(args.host, args.port)
    sid = a.send_headers(base + insert_secret_header("x-secret", "alice"))
    result = a.wait_complete(sid)
    if result is not None:
        print("FAIL: insert request failed: %r" % (result,))
        return 1

    sid = a.send_headers(base + indexed_header(62))
    result = a.wait_complete(sid)
    if result is not None:
        print("FAIL: same-connection dynamic reuse failed: %r" % (result,))
        return 1
    print("ok: same-connection dynamic reuse")

    # Connection B: index 62 would name A's entry if tables were shared.
    b = connect(args.host, args.port)
    sid = b.send_headers(base + indexed_header(62))
    result = b.wait_rejected()
    if result != COMPRESSION_ERROR:
        print("FAIL: cross-connection reference not rejected: %r" % (result,))
        return 1
    print("ok: cross-connection reference rejected")

    # Connection A: only one entry exists, so dynamic index 63 is out of
    # range and must fail the connection.
    sid = a.send_headers(base + indexed_header(63))
    result = a.wait_rejected()
    if result != COMPRESSION_ERROR:
        print("FAIL: out-of-range dynamic index not rejected: %r" % (result,))
        return 1
    print("ok: out-of-range dynamic index rejected")

    # Connection C: a size update to zero on an empty table followed by a
    # dynamic reference must not crash and must be rejected.
    c = connect(args.host, args.port)
    sid = c.send_headers(dynamic_table_size_update(0) + base
                         + indexed_header(62))
    result = c.wait_rejected()
    if result != COMPRESSION_ERROR:
        print("FAIL: empty-table decode not rejected: %r" % (result,))
        return 1
    print("ok: empty-table size update and decode rejected")

    # Connection D: shrink the table to zero after an insertion; the old
    # dynamic entry must become unreachable.
    d = connect(args.host, args.port)
    sid = d.send_headers(base + insert_secret_header("x-secret", "alice"))
    result = d.wait_complete(sid)
    if result is not None:
        print("FAIL: eviction setup request failed: %r" % (result,))
        return 1

    sid = d.send_headers(dynamic_table_size_update(0) + base
                         + indexed_header(62))
    result = d.wait_rejected()
    if result != COMPRESSION_ERROR:
        print("FAIL: evicted dynamic entry not rejected: %r" % (result,))
        return 1
    print("ok: evicted dynamic entry rejected")

    a.close()
    b.close()
    c.close()
    d.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
