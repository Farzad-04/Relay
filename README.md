# Relay HTTP server

A C++17 HTTP/1.1 static-file server built with POSIX sockets, `std::thread`,
and a bounded worker-thread pool. It supports `GET` and `HEAD`, serves files
from a configurable document root, and handles HTTP/1.1 keep-alive for up to
100 requests per connection with a five-second idle timeout. A bounded queue
applies backpressure: when all workers and queue slots are occupied, new
connections receive `503 Service Unavailable` instead of growing memory use
without limit.

## Run

Requires a C++17 compiler and POSIX sockets (Linux or macOS).

```sh
make
./out/http_server --port 8080 --root public --threads 8 --queue 256
```

Options: `--port` (default `8080`), `--root` (default `public`), `--threads`
(default `4`), and `--queue` (default `256`). Port `0` selects an available
port. Directories resolve to
`index.html`. The server validates request/header size, rejects request bodies
and unsupported methods, and checks normalized and canonical paths to prevent
escaping the document root.

The built-in page at `/` is an interactive workbench: send `GET` or `HEAD`
requests to a chosen path, inspect response metadata/body, or run a small
browser-based concurrency check. The UI is plain HTML, CSS, and JavaScript, so
it adds no frontend build step or external runtime dependency. Use the CLI
benchmark below for more repeatable throughput measurements.

## Tests

```sh
make test
```

## Benchmark

Start the server first, then run the stdlib-only concurrent client:

```sh
python3 bench/benchmark.py --host 127.0.0.1 --port 8080 --path / --workers 16 --duration 10
```

It reports completed requests per second and failed requests. For repeatable
comparisons, use the same machine, file, client worker count, duration, and
server thread/queue settings; benchmark a few worker counts rather than
assuming that more threads always improve throughput. File-system cache,
client CPU, and connection reuse all affect results. The benchmark reuses
HTTP/1.1 connections (reconnecting after the server's 100-request limit) to
measure request throughput without paying for a TCP handshake per request.

On the development machine, a short 3-second run with 16 client workers served
the bundled page at about 22,000 requests/second with one server thread,
52,000 with four, and 39,000 with eight. This informed the four-thread default;
these figures are a local comparison, not a portable performance guarantee.
