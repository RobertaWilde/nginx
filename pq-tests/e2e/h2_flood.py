#!/usr/bin/env python3
"""
Deterministic HTTP/2 priority-quota flood client (standard library only).

It opens ONE h2c (prior-knowledge) connection, sends N low-priority
(Priority: u=7) streams with large responses, stops reading so TCP and
HTTP/2 flow control build sustained queued backlog on the server, then
opens one high-priority (Priority: u=0) stream.  Finally it drains the
socket so the server can finish and close cleanly.

This exercises the real nginx integration of the
connection-stream-priority-quota table: contention, preemption of low
streams by the high stream, and the server's preemption log lines.

Usage: h2_flood.py [host] [port] [low_count] [stall_s] [drain_s]
"""

import socket
import sys
import time


PREFACE = b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"

FRAME_DATA = 0x0
FRAME_HEADERS = 0x1
FRAME_SETTINGS = 0x4
FRAME_WINDOW_UPDATE = 0x8

FLAG_END_STREAM = 0x1
FLAG_END_HEADERS = 0x4
FLAG_ACK = 0x1


def hp_int7(value):
    """Encode an integer with a 7-bit HPACK prefix (values here are small)."""
    if value < 127:
        return bytes([value])
    raise ValueError("only short HPACK integers needed in this test client")


def header_block(path, authority, urgency):
    block = b""
    block += b"\x82"  # indexed static :method = GET (index 2)
    block += b"\x86"  # indexed static :scheme = http (index 6)

    # :path, literal without indexing, name taken from static table index 4.
    path_b = path.encode()
    block += bytes([0x04]) + hp_int7(len(path_b)) + path_b

    # :authority, literal without indexing, name from static index 1.
    auth_b = authority.encode()
    block += bytes([0x01]) + hp_int7(len(auth_b)) + auth_b

    # Priority (RFC 9218) as a literal header with a literal name.
    name = b"priority"
    value = ("u=%d" % urgency).encode()
    block += b"\x00"
    block += hp_int7(len(name)) + name
    block += hp_int7(len(value)) + value

    return block


def frame(ftype, flags, sid, payload):
    return (len(payload).to_bytes(3, "big")
            + bytes([ftype, flags])
            + (sid & 0x7FFFFFFF).to_bytes(4, "big")
            + payload)


def headers_frame(sid, path, authority, urgency, end_stream=True):
    flags = FLAG_END_HEADERS
    if end_stream:
        flags |= FLAG_END_STREAM
    return frame(FRAME_HEADERS, flags, sid,
                 header_block(path, authority, urgency))


def main():
    host = sys.argv[1] if len(sys.argv) > 1 else "127.0.0.1"
    port = int(sys.argv[2]) if len(sys.argv) > 2 else 18082
    low_count = int(sys.argv[3]) if len(sys.argv) > 3 else 64
    stall_s = float(sys.argv[4]) if len(sys.argv) > 4 else 2.5
    drain_s = float(sys.argv[5]) if len(sys.argv) > 5 else 3.0

    authority = "%s:%d" % (host, port)

    sock = socket.create_connection((host, port), timeout=10)
    sock.settimeout(1.0)

    sock.sendall(PREFACE)

    # Advertise a large per-stream initial window (SETTINGS_INITIAL_WINDOW_
    # SIZE, id 4 = 1 MiB) and a large connection window (WINDOW_UPDATE,
    # ~16 MiB).  Combined with not reading during the stall phase this lets
    # the server queue a deep backlog whose frames stay blocked in its output
    # queue, which is exactly the demand the priority-quota scheduler sees.
    settings_payload = (4).to_bytes(2, "big") + (1 << 20).to_bytes(4, "big")
    sock.sendall(frame(FRAME_SETTINGS, 0, 0, settings_payload))
    sock.sendall(frame(FRAME_WINDOW_UPDATE, 0, 0, (1 << 24).to_bytes(4, "big")))

    # Open the low-priority flood streams on odd client stream ids.
    for i in range(low_count):
        sid = 2 * i + 1
        sock.sendall(headers_frame(
            sid, "/slow?n=131072&d=0", authority, urgency=7))

    print("h2_flood: opened %d low-priority streams; stalling read for "
          "%.1fs to build backlog" % (low_count, stall_s), flush=True)
    time.sleep(stall_s)

    # One high-priority "normal" request arrives into the saturated connection.
    high_sid = 2 * low_count + 1
    sock.sendall(headers_frame(high_sid, "/big", authority, urgency=0))
    print("h2_flood: opened high-priority stream %d; holding %.1fs"
          % (high_sid, stall_s), flush=True)
    time.sleep(stall_s)

    # Drain and minimally parse frames: ACK server SETTINGS, count bytes.
    total = 0
    frames = 0
    deadline = time.time() + drain_s
    buf = b""
    while time.time() < deadline:
        try:
            chunk = sock.recv(65536)
        except socket.timeout:
            continue
        if not chunk:
            break
        total += len(chunk)
        buf += chunk

        # Parse just enough to answer SETTINGS with ACK.
        while len(buf) >= 9:
            length = int.from_bytes(buf[0:3], "big")
            ftype = buf[3]
            flags = buf[4]
            if len(buf) < 9 + length:
                break
            payload = buf[9:9 + length]
            frames += 1
            if ftype == FRAME_SETTINGS and not (flags & FLAG_ACK):
                sock.sendall(frame(FRAME_SETTINGS, FLAG_ACK, 0, b""))
            buf = buf[9 + length:]

    print("h2_flood: drained %d bytes in %d frames; done" % (total, frames),
          flush=True)
    try:
        sock.close()
    except OSError:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
