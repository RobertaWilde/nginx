#!/usr/bin/env python3

import argparse
import socket
import time


class Reader:
    def __init__(self, sock, timeout=2.0):
        self.sock = sock
        self.sock.settimeout(timeout)
        self.buf = b""

    def read_response(self):
        while b"\r\n\r\n" not in self.buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise RuntimeError("connection closed before response headers")
            self.buf += chunk

        head, self.buf = self.buf.split(b"\r\n\r\n", 1)
        lines = head.split(b"\r\n")
        status = int(lines[0].split(b" ")[1])
        headers = {}

        for line in lines[1:]:
            name, value = line.split(b":", 1)
            headers[name.strip().lower()] = value.strip()

        length = int(headers.get(b"content-length", b"0"))

        while len(self.buf) < length:
            chunk = self.sock.recv(4096)
            if not chunk:
                break
            self.buf += chunk

        body = self.buf[:length]
        self.buf = self.buf[length:]

        return status, headers, body


def connect(port):
    sock = socket.create_connection(("127.0.0.1", port), timeout=2.0)
    sock.settimeout(2.0)
    return sock


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--mode", required=True)
    args = parser.parse_args()

    if args.mode == "pipeline":
        sock = connect(args.port)
        reader = Reader(sock)
        sock.sendall(
            b"GET /a HTTP/1.1\r\nHost: example\r\n\r\n"
            b"GET /b HTTP/1.1\r\nHost: example\r\n\r\n"
        )
        first = reader.read_response()
        second = reader.read_response()
        sock.close()

        if first[0] != 200 or first[2] != b"a\n":
            raise SystemExit("first pipelined response mismatch")
        if second[0] != 200 or second[2] != b"b\n":
            raise SystemExit("second pipelined response mismatch")

    elif args.mode == "half":
        sock = connect(args.port)
        reader = Reader(sock)
        sock.sendall(b"GET /a HTTP/1.1\r\nHost: exa")
        time.sleep(0.05)
        sock.sendall(b"mple\r\n\r\n")
        response = reader.read_response()
        sock.close()

        if response[0] != 200 or response[2] != b"a\n":
            raise SystemExit("half-packet response mismatch")

    elif args.mode == "duplicate":
        sock = connect(args.port)
        reader = Reader(sock)
        sock.sendall(
            b"POST /a HTTP/1.1\r\n"
            b"Host: example\r\n"
            b"Content-Length: 4\r\n"
            b"Content-Length: 0\r\n"
            b"\r\n"
            b"GET /b HTTP/1.1\r\nHost: example\r\n\r\n"
        )
        response = reader.read_response()

        if response[0] != 400:
            raise SystemExit("duplicate Content-Length was not rejected")

        sock.settimeout(0.2)
        leaked = b""

        try:
            while True:
                chunk = sock.recv(4096)
                if not chunk:
                    break
                leaked += chunk
        except socket.timeout:
            pass

        sock.close()

        if b"b\n" in leaked:
            raise SystemExit("pipelined response leaked through rejection")

    elif args.mode == "chunked":
        sock = connect(args.port)
        reader = Reader(sock)
        sock.sendall(
            b"POST /a HTTP/1.1\r\n"
            b"Host: example\r\n"
            b"Transfer-Encoding: chunked\r\n"
            b"\r\n"
            b"4\r\ntest\r\n"
            b"0\r\n\r\n"
            b"GET /b HTTP/1.1\r\nHost: example\r\n\r\n"
        )
        first = reader.read_response()
        second = reader.read_response()
        sock.close()

        if first[0] != 405:
            raise SystemExit("chunked POST should reach static 405")
        if second[0] != 200 or second[2] != b"b\n":
            raise SystemExit("request after chunked body was not preserved")

    elif args.mode == "longheader":
        sock = connect(args.port)
        reader = Reader(sock)
        sock.sendall(
            b"GET /a HTTP/1.1\r\nHost: example\r\nX-Long: "
            + b"a" * 12000
            + b"\r\n\r\n"
        )
        response = reader.read_response()
        sock.close()

        if response[0] not in (400, 414, 431):
            raise SystemExit("oversized header was not rejected")

    elif args.mode == "early":
        sock = connect(args.port)
        sock.sendall(b"GET /a HTTP/1.1\r\nHost: exa")
        sock.close()

    else:
        raise SystemExit("unknown mode")


if __name__ == "__main__":
    main()
