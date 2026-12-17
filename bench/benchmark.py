#!/usr/bin/env python3
"""Small stdlib-only benchmark for the server's HTTP/1.1 keep-alive mode."""

import argparse
import socket
import threading
import time


def open_connection(host, port, timeout):
    connection = socket.create_connection((host, port), timeout=timeout)
    connection.settimeout(timeout)
    return connection, connection.makefile("rb")


def request(connection, reader, host, port, path):
    connection.sendall(
        ("GET {} HTTP/1.1\r\nHost: {}:{}\r\nConnection: keep-alive\r\n\r\n".format(
            path, host, port
        )).encode("ascii")
    )
    status = reader.readline()
    if not status:
        raise OSError("server closed the connection before responding")
    content_length = 0
    while True:
        line = reader.readline()
        if not line:
            raise OSError("server closed the connection during response headers")
        if line in (b"\r\n", b"\n"):
            break
        name, separator, value = line.partition(b":")
        if separator and name.lower() == b"content-length":
            content_length = int(value.strip())
    remaining = content_length
    while remaining:
        chunk = reader.read(remaining)
        if not chunk:
            raise OSError("server closed the connection during response body")
        remaining -= len(chunk)
    return status.startswith(b"HTTP/1.1 200 ")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8080)
    parser.add_argument("--path", default="/")
    parser.add_argument("--workers", type=int, default=16)
    parser.add_argument("--duration", type=float, default=10.0)
    args = parser.parse_args()
    if args.workers < 1 or args.duration <= 0:
        parser.error("--workers and --duration must be positive")

    deadline = time.monotonic() + args.duration
    counts = [0] * args.workers
    failures = [0] * args.workers

    def run(index):
        connection = None
        reader = None
        requests_on_connection = 0
        while time.monotonic() < deadline:
            try:
                if connection is None or requests_on_connection >= 100:
                    if reader is not None:
                        reader.close()
                    if connection is not None:
                        connection.close()
                    connection, reader = open_connection(args.host, args.port, timeout=5)
                    requests_on_connection = 0
                if request(connection, reader, args.host, args.port, args.path):
                    counts[index] += 1
                else:
                    failures[index] += 1
                requests_on_connection += 1
            except OSError:
                failures[index] += 1
                if reader is not None:
                    reader.close()
                    reader = None
                if connection is not None:
                    connection.close()
                    connection = None
        if reader is not None:
            reader.close()
        if connection is not None:
            connection.close()

    started = time.monotonic()
    threads = [threading.Thread(target=run, args=(i,)) for i in range(args.workers)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    elapsed = time.monotonic() - started
    completed = sum(counts)
    failed = sum(failures)
    print("workers={} duration={:.2f}s successful={} failed={} throughput={:.1f} req/s".format(
        args.workers, elapsed, completed, failed, completed / elapsed
    ))
    if failed:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
