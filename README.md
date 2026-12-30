# Multithreaded HTTP proxy in C, and CSCE 327 labs

Coursework for **CSCE 327 – Linux Programming** (Spring 2025, Prof. Aloia) — Cesar Real.
C systems programming: memory, processes, signals, threads, and sockets.

![The final project running: 50 requests through a 4-thread HTTP proxy, then its /proxy-status page](Final/docs/demo.gif)

*The [final project](#final-project): an origin server (top left), the multithreaded proxy in C
(top right), and a client firing 50 parallel requests through it, then reading the proxy's
`/proxy-status` page (memory layout, resource limits, malloc stats).*

## Layout

| Path | What's in it |
|---|---|
| `labs/` | Weekly module labs, `M2` … `M9` (see below) |
| `Final/` | Final project — a multithreaded HTTP proxy |
| `linux_practice/` | Shell / command-line practice files and notes |
| `booksrc/` | Sample code from *Hands-On System Programming with Linux* (third-party, reference only) |

## Labs

| Lab | Topic |
|---|---|
| `M2-c-basics` | First C programs — `hello`, `future_value` |
| `M3-dynamic-memory` | `malloc_stats/` heap allocation wrappers; `static_vs_dynamic/` static vs. dynamic linking |
| `M4-input-validation` | Safe stdin parsing with `getline`, unit tested |
| `M5-system-info` | Reading system state from `/proc` and `sysinfo` |
| `M6-setuid` | Real vs. effective UID, privilege dropping |
| `M8-parent-child-ipc` | `fork()` + signal-based parent/child IPC |
| `M9-thread-pool` | Worker thread pool over a mutex/condvar request queue |

## Building

Every lab except `M2` has a `Makefile`:

```bash
cd labs/M9-thread-pool
make          # build
make clean    # remove binaries
```

`M2` has no Makefile, so compile it by hand (`future_value` needs the math library):

```bash
cd labs/M2-c-basics
gcc -Wall -Wextra hello.c -o hello
gcc -Wall -Wextra future_value.c -o future_value -lm
```

The unit tests in `M4-input-validation`, `M9-thread-pool` and `Final/librequest` need [cmocka](https://cmocka.org):

```bash
sudo apt install libcmocka-dev
```

## Final project

A threaded HTTP proxy that sits in front of a small Python web server.

![How the proxy handles a request](Final/docs/proxy-architecture.svg)

It needs three terminals. Run each command from the repo root; the `( … )`
keeps the `cd` inside the command, so the order you paste them in doesn't matter.

```bash
# Terminal 1: origin server on :8000 (leave it running)
(cd Final/target_server && python3 web_server.py)

# Terminal 2: build and start the proxy on 127.0.0.1:8080 with 4 workers (1-20)
make -C Final/proxy_server && (cd Final/proxy_server && ./http_proxy 4)

# Terminal 3: send 50 requests through the proxy
(cd Final/proxy_server && ./curl-api.sh)
```

### Behavior under load and abuse

| Situation | What the proxy does |
|---|---|
| Started without `-b` | Accepts connections from this machine only. With `-b 0.0.0.0` it warns, and turns `/proxy-status` off |
| A client or server goes silent, or trickles bytes | Gives up after 10 s (`-t`). Slow transfers earn more time as long as they average about 1 KB/s |
| Every worker is busy | Up to 128 connections wait (`-q`); any more get `503 Service Unavailable` at once |
| Out of file descriptors | Pauses and retries instead of spinning |
| A request two servers could read differently (`Content-Length : 5`, a bare newline, conflicting lengths) | Rejected with 400, never forwarded |
| The `Host` header doesn't match the URL | Replaced with the URL's host |

Known limits: no HTTPS (`CONNECT`), no chunked request bodies (501), one request per
connection, and name lookups are bounded only by the system resolver. The proxy has no
authentication, so don't expose it to a network you don't trust. Run
`./http_proxy` with no arguments to see every option.

Ctrl-C (or SIGTERM) in terminal 2 stops accepting, gives requests in progress 5 seconds
to finish, and exits. If the origin server isn't running, requests get `502 Bad Gateway`.

To check for memory leaks, run the proxy under Valgrind in terminal 2 instead, then
Ctrl-C it after the requests finish to see the leak summary:

```bash
make -C Final/proxy_server && (cd Final/proxy_server && valgrind --leak-check=full ./http_proxy 4)
```

Ask the proxy about itself (memory layout, resource limits, malloc stats, `/proc`):

```bash
curl http://localhost:8080/proxy-status
```

Sanitizer and coverage builds (`make asan`, `ubsan`, `tsan`, `cov`, `malloc-check`) are
described in [`Final/docs/BOOK_COVERAGE.md`](Final/docs/BOOK_COVERAGE.md), which also maps each
chapter of the textbook to the code that demonstrates it.

Unit tests for the library (need cmocka, see above):

```bash
make -C Final/librequest test
```

Parser unit tests (cmocka) and end-to-end tests (Python 3) for the proxy. They pick free
ports, so a running proxy doesn't get in the way:

```bash
make -C Final/proxy_server test
```

[GitHub Actions](.github/workflows/ci.yml) runs all of these on every push, plus the
end-to-end tests against the address, undefined-behavior and thread sanitizer builds.

| Path | What's in it |
|---|---|
| `Final/librequest/` | Static library `librequest.a`: bounded blocking queue + worker thread pool. `include/` is the public API (`queue.h`, an opaque `thread_pool_t`), `src/` the private implementation, `tests/` cmocka tests (`make test`). Built from the M9 lab code. |
| `Final/proxy_server/` | The proxy. Its `make` builds `librequest` first, so it links from a clean checkout. |
| `Final/target_server/` | Python origin server with static pages and a `/api/*` passthrough to JSONPlaceholder. |

## Notes

Build output (executables, `.o`, `.a`) is gitignored — run `make` to regenerate it.
