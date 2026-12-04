#!/usr/bin/env python3
"""
Tiny HTTP/1.1 upstream backend for the nginx HTTP/2 priority-quota e2e
smoke test.  Pure standard library so it runs offline.

Endpoints:
  /            -> small "ok" response
  /big         -> ~2 MiB of deterministic data
  /slow?n=N&d=D -> N bytes streamed in chunks with D ms delay between chunks
  /code/XXX    -> reply with status XXX
"""

import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs


CHUNK = 16 * 1024


class Backend(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        sys.stderr.write("backend: %s\n" % (fmt % args))

    def _send(self, status, body, ctype="text/plain"):
        if isinstance(body, str):
            body = body.encode()
        self.send_response(status)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def do_GET(self):
        parsed = urlparse(self.path)
        qs = parse_qs(parsed.query)

        if parsed.path == "/":
            self._send(200, b"ok\n")
            return

        if parsed.path == "/code":
            code = int(qs.get("c", ["200"])[0])
            self._send(code, "status %d\n" % code)
            return

        if parsed.path == "/big":
            total = 2 * 1024 * 1024
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(total))
            self.send_header("Connection", "close")
            self.end_headers()
            block = b"pq" * (CHUNK // 2)
            written = 0
            while written < total:
                chunk = block[: min(CHUNK, total - written)]
                self.wfile.write(chunk)
                written += len(chunk)
            return

        if parsed.path == "/slow":
            total = int(qs.get("n", ["200000"])[0])
            delay_ms = int(qs.get("d", ["50"])[0])
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(total))
            self.send_header("Connection", "close")
            self.end_headers()
            block = b"x" * CHUNK
            written = 0
            while written < total:
                chunk = block[: min(CHUNK, total - written)]
                self.wfile.write(chunk)
                written += len(chunk)
                self.wfile.flush()
                if delay_ms:
                    time.sleep(delay_ms / 1000.0)
            return

        self._send(404, b"not found\n")

    def do_HEAD(self):
        self.do_GET()


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 18081
    server = ThreadingHTTPServer(("127.0.0.1", port), Backend)
    sys.stderr.write("backend listening on 127.0.0.1:%d\n" % port)
    sys.stderr.flush()
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
