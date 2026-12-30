# Multithreaded HTTP proxy in C

[![CI](https://github.com/Cereal9/multithreaded-http-proxy/actions/workflows/ci.yml/badge.svg)](https://github.com/Cereal9/multithreaded-http-proxy/actions/workflows/ci.yml)

An HTTP proxy for Linux, written in C with POSIX threads and sockets. It sits between a client
and a web server: the client sends its request to the proxy, a worker thread forwards it, and
the response is streamed back.

![50 requests going through the proxy with 4 worker threads, then its /proxy-status page](docs/demo.gif)

- **Worker thread pool** fed by a bounded queue, in its own small library (`librequest`)
- **Stands up to bad clients:** deadlines on all socket I/O, strict request parsing, and `503`
  when it is full
- **Tested** with unit tests and end-to-end tests, which also run under AddressSanitizer,
  UndefinedBehaviorSanitizer and ThreadSanitizer on every push
- **Shows its own internals** at `/proxy-status`: memory layout, resource limits, malloc statistics

It began as the final project for CSCE 327 (Linux Programming); the coursework that led up to it
is in [`labs/`](labs).

## Quick start

You need Linux, GCC, Make and curl.

```bash
make                          # build
./proxy_server/http_proxy 4   # run with 4 worker threads; Ctrl-C stops it
```

In a second terminal, send a request through it:

```bash
curl --proxy http://localhost:8080 http://example.com/
curl http://localhost:8080/proxy-status
```

`./proxy_server/http_proxy -h` lists the options (address, port, queue size,
timeout).

<details>
<summary>Run the demo from the GIF</summary>

This uses the small origin server in `target_server/`, which needs Python 3. Run each command
from the repo root, in its own terminal, with the proxy already running:

```bash
python3 target_server/web_server.py           # origin server on :8000
```

```bash
./proxy_server/curl-api.sh                    # 50 requests at once
```

The origin fetches its `/api/*` data from jsonplaceholder.typicode.com, so this needs internet
access.

</details>

## How it works

![How the proxy handles a request](docs/proxy-architecture.svg)

1. The **main thread** only accepts connections. It puts each one in the queue and goes back to
   accepting. It never waits: if the queue is full, it answers `503` straight away.
2. A **worker thread** takes a connection from the queue, then reads and checks the request.
3. The worker connects to the server named in the URL, sends the request on, and streams the
   response back.
4. On **Ctrl-C** the proxy stops accepting, gives requests in progress 5 seconds, and exits.

## Finding your way around

| Path | What's in it |
|---|---|
| [`proxy_server/`](proxy_server) | The proxy itself |
| [`librequest/`](librequest) | The queue and thread pool library it links |
| [`target_server/`](target_server) | A small Python web server to test against |
| [`docs/`](docs) | Diagram, demo, and the [roadmap](docs/BOOK_COVERAGE.md) |
| [`labs/`](labs) | Earlier course labs |

New to the code? Read it in the order a request travels:

| # | File | What it does |
|---|---|---|
| 1 | [`proxy_server/main.c`](proxy_server/main.c) | Options, the accept loop, shutdown |
| 2 | [`librequest/src/queue.c`](librequest/src/queue.c) | Bounded queue: one mutex, two condition variables |
| 3 | [`librequest/src/worker_thread.c`](librequest/src/worker_thread.c) | The loop every worker runs |
| 4 | [`proxy_server/http_proxy.c`](proxy_server/http_proxy.c) | One request from start to finish |
| 5 | [`proxy_server/http_request.c`](proxy_server/http_request.c) | Parsing the request and rewriting it for the server |
| 6 | [`proxy_server/net_io.c`](proxy_server/net_io.c) | Socket reads, writes and connects with deadlines |

## Behavior under load and abuse

| Situation | What the proxy does |
|---|---|
| Started without `-b` | Accepts connections from this machine only. With `-b 0.0.0.0` it prints a warning and turns `/proxy-status` off |
| A client or server goes silent, or trickles bytes | Gives up after 10 s (`-t`). Slow transfers earn more time as long as they average about 1 KB/s |
| Every worker is busy | Up to 128 connections wait (`-q`); any more get `503 Service Unavailable` at once |
| Out of file descriptors | Pauses and retries instead of spinning |
| A request two servers could read differently (`Content-Length : 5`, a bare newline, conflicting lengths) | Rejected with `400`, never forwarded |
| The `Host` header doesn't match the URL | Replaced with the URL's host |
| The server is down, or closes without answering | `502 Bad Gateway` |
| One of a server's addresses never answers | Tries the next, keeping back a share of the time for it |

### Known limits

- **Don't expose it to a network you don't trust.** It has no authentication.
- Each worker handles one connection at a time, so clients that keep reconnecting and sending
  slowly can still tie the workers up. Moving connections to `epoll` would fix that.
- No HTTPS (`CONNECT`), and no chunked request bodies (`501`).
- One request per connection.
- Name lookups are limited only by the system resolver's own timeouts.

## Tests

The tests need [cmocka](https://cmocka.org) and Python 3. They pick free ports, so a running
proxy doesn't get in the way.

```bash
sudo apt install libcmocka-dev
make test
```

| Tests | What they cover |
|---|---|
| [`librequest/tests/`](librequest/tests) | The queue and thread pool, with real threads under ThreadSanitizer |
| [`test_http_request.c`](proxy_server/tests/test_http_request.c) | The request parser, including corrupted input |
| [`test_net_io.c`](proxy_server/tests/test_net_io.c) | Connecting to servers with several addresses, some of them dead |
| [`test_proxy.py`](proxy_server/tests/test_proxy.py) | The whole proxy over real sockets: errors, large bodies, slow clients, overload, shutdown |

To run the end-to-end tests against a sanitizer build (`asan`, `ubsan` or `tsan`):

```bash
make -C proxy_server asan integration-test BINARY=./http_proxy_asan
```

[`proxy_server/Makefile`](proxy_server/Makefile) also has Valgrind, coverage and malloc-checking
targets.

## Roadmap

[`docs/BOOK_COVERAGE.md`](docs/BOOK_COVERAGE.md) lists what is done and what is next. It follows
*Hands-On System Programming with Linux* by Kaiwan N Billimoria, matching each chapter to the
code that uses it. Next up are named worker threads, per-worker statistics and a response cache,
then an `epoll` event loop.

## License

[MIT](LICENSE)
