#!/usr/bin/env python3

import gzip
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


BODIES = {
    "/empty": b"",
    "/exact": b"A" * 4096,
    "/size-over": b"A" * 4097,
    "/ratio-over": b"A" * (1024 * 1024),
    "/plain": b"plain response",
}


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        if self.path == "/invalid":
            body = b"this is not a gzip stream"
            encoding = "gzip"
        else:
            payload = BODIES.get(self.path)
            if payload is None:
                self.send_error(404)
                return
            body = gzip.compress(payload, mtime=0)
            encoding = "gzip"

        self.send_response(200)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Content-Encoding", encoding)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, fmt, *args):
        sys.stderr.write("backend: " + (fmt % args) + "\n")


def main():
    if len(sys.argv) != 2:
        raise SystemExit("usage: backend.py PORT")

    port = int(sys.argv[1])
    server = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    server.serve_forever()


if __name__ == "__main__":
    main()
