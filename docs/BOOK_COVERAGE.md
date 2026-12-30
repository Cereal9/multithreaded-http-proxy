# Book coverage

How the final project (the HTTP proxy in `proxy_server/` and the queue and
thread pool library in `librequest/`) demonstrates each chapter of
*Hands-On System Programming with Linux* (Kaiwan N Billimoria, Packt). The
book's sample code is in [Packt's repository](https://github.com/PacktPublishing/Hands-on-System-Programming-with-Linux),
one folder per chapter.

Each feature is one a real proxy needs. Code comments cite the chapter they
come from, e.g. `(ch 4)`.

**Status:** ✅ done · 🟡 partial · ⬜ planned

| Ch | Topic | Status | Where |
|---|---|---|---|
| 1 | System architecture | 🟡 | stdout for progress, stderr for diagnostics; `curl-api.sh` is a separate tool that sends the test requests. Planned: register dump in the crash handler (stage 4) |
| 2 | Virtual memory | ✅ | `/proxy-status` prints text/data/bss/heap/stack addresses and `/proc/self/maps`: [proc_status.c `write_memory_layout`](../proxy_server/proc_status.c#L91) |
| 3 | Resource limits | ✅ | Soft limit raised to hard for `RLIMIT_NOFILE` and `RLIMIT_CORE` at startup, with a warning if descriptors are too few: [proc_status.c `raise_soft_to_hard`](../proxy_server/proc_status.c#L54); all limits listed on `/proxy-status` |
| 4 | Dynamic memory | ✅ | Request buffer grows with `realloc`: [http_proxy.c](../proxy_server/http_proxy.c#L152); `calloc` and dummy-node queue in [queue.c](../librequest/src/queue.c); `mallinfo2`, `sbrk(0)`, mmap threshold on `/proxy-status`; `open_memstream`. Planned: `mmap`/`mprotect`/`mlock` cache memory (stage 2) |
| 5 | Memory issues | ✅ | `realloc` result kept in a temporary so a failure can't leak the old block; the parser works on pointer + length slices, so it never reads past the request; ownership of every `malloc` documented (who frees what) |
| 6 | Memory debugging tools | ✅ | `make asan`, `make ubsan`, `make valgrind`, `make malloc-check` (`MALLOC_CHECK_` + `MALLOC_PERTURB_`), `make cov` + `make coverage` (gcov): [Makefile](../proxy_server/Makefile) |
| 7 | Process credentials | ⬜ | Stage 4: start as root to bind a low port, drop to `nobody` with `setresgid`/`setresuid`, verify the drop |
| 8 | Capabilities | ⬜ | Stage 4: `setcap cap_net_bind_service` instead of root; clear every other capability with libcap |
| 9 | Process execution | ⬜ | Stage 4: `SIGHUP` re-runs the binary with `execv`, passing the listening socket down so no connection is dropped |
| 10 | Process creation | ⬜ | Stage 4: supervisor `fork`s the proxy, `waitpid`s it, restarts it on a crash; optional `-d` daemon (double fork + `setsid`) |
| 11 | Signals I | 🟡 | `volatile sig_atomic_t` flag; shutdown signals stay blocked except inside `ppoll`, so one can't slip in between the check and the wait; `MSG_NOSIGNAL`, and `SIGPIPE` ignored so losing a log reader isn't fatal: [main.c `accept_loop`](../proxy_server/main.c#L168). Planned: `SIGCHLD` + `SA_NOCLDSTOP`, `SIGUSR1` stats |
| 12 | Signals II | ⬜ | Stage 3: `signalfd`. Stage 4: `SA_SIGINFO` `SIGSEGV` handler on an alternate stack printing `si_addr`, registers, backtrace |
| 13 | Timers | 🟡 | Every wait has a deadline on `CLOCK_MONOTONIC` that moves only when data does, so a client trickling bytes can't hold a worker: too slow a client gets 408, too slow a target 504. After Ctrl-C, requests in progress get 5 s: [net_io.c](../proxy_server/net_io.c#L43). Planned (stage 3): `timerfd` for periodic stats |
| 14 | Pthreads essentials | 🟡 | Worker pool, `pthread_create`/`pthread_join`, a heap params struct per thread: [thread_pool.c](../librequest/src/thread_pool.c#L18). Planned (stage 2): attributes (stack size, guard), `pthread_setname_np`, default size from `sysconf(_SC_NPROCESSORS_ONLN)` |
| 15 | Synchronization | 🟡 | Bounded queue with an error-checking mutex and two condition variables, `while` loop around `pthread_cond_wait`, broadcast on close: [queue.c](../librequest/src/queue.c#L72); `make tsan`. Planned (stage 2): `pthread_rwlock` cache, lock ordering (idea: a dining-philosophers deadlock demo) |
| 16 | Thread safety | 🟡 | `getaddrinfo` instead of non-reentrant `gethostbyname`. Planned (stage 2): `__thread` per-worker counters, cancellation cleanup handlers, a dedicated signal thread |
| 17 | CPU scheduling | ⬜ | Stage 2: optional `--affinity` (`pthread_setaffinity_np`) and `--rt` (`SCHED_FIFO`) |
| 18 | Advanced file I/O | ⬜ | Stage 3: `epoll` event loop. Planned: access log with `writev`, disk cache served with `pread`/`sendfile`, blocklist reloaded with `inotify` |
| 19 | Troubleshooting | 🟡 | `/proc/self/status` and `/proc/self/maps` on `/proxy-status`. Planned: `scripts/` for `strace -f`, `perf record`, running under a cgroup with `systemd-run -p MemoryMax=` |

## Stages

1. ✅ **Memory, limits, debug builds** (ch 2–6, 19)
2. ⬜ **Threads**: bounded queue, rwlock cache, TLS stats, attributes, affinity (ch 4, 14–17)
3. ⬜ **Event loop and timers**: `epoll` + `signalfd` + `timerfd` (ch 11–13, 18); I/O deadlines done early, after slow peers froze shutdown
4. ⬜ **Process model**: supervisor, privileges, capabilities, exec reload, crash handler (ch 1, 7–10, 12)

Every milestone below ends with the same gate before it is ticked:
`make && make -C ../librequest test`, then a run of `make asan`, `make tsan`
and `make valgrind` with `curl-api.sh` against it, all clean.

### Stage 2: Threads (ch 4, 14–17)

- [x] **2.1 Bounded queue** (ch 15). `queue_init(capacity)` owns its mutex and
  two condvars (`not_empty`, `not_full`); `queue_enqueue` blocks when full,
  new `queue_try_enqueue` returns false. Mutex is `PTHREAD_MUTEX_ERRORCHECK`.
  *Done when:* cmocka tests cover full/closed cases; a flood of requests with
  1 worker gets `503 Service Unavailable` instead of stalling `accept`.
- [ ] **2.2 Thread attributes** (ch 14). Explicit joinable state, stack size
  and guard size via `pthread_attr_*`; `pthread_setname_np("worker-N")`;
  thread count optional, default from `sysconf(_SC_NPROCESSORS_ONLN)`.
  *Done when:* `top -H -p $(pidof http_proxy)` shows `worker-1…N`.
- [ ] **2.3 Per-worker stats with TLS** (ch 16). `__thread` worker id set in
  `do_work`; per-worker counters (requests, bytes in/out, 4xx/5xx) updated
  with relaxed atomics; queue depth and 503 count.
  *Done when:* `/proxy-status` has a per-worker table plus totals, and TSan
  reports no race while it is polled under load.
- [ ] **2.4 Thread list on the status page** (ch 14, 19). Walk
  `/proc/self/task/*` for TID, name, last CPU, context switches.
- [ ] **2.5 Response cache with `pthread_rwlock`** (ch 15). Cache `200` GET
  responses (no `Authorization`, no `no-store`/`private`), TTL + size cap,
  LRU eviction under the write lock; hits copy out under the read lock so a
  slow client never blocks writers. Add `X-Cache: HIT` on hits. Document the
  lock order (queue and cache locks are never nested).
  *Done when:* a repeated `curl` shows `X-Cache: HIT` and hit/miss/eviction
  counts appear on `/proxy-status`.
- [ ] **2.6 Cache memory with `mmap`/`mprotect`** (ch 4). Each entry's bytes
  live in their own anonymous mapping, made `PROT_READ` once filled, freed
  with `munmap`. *Done when:* a deliberate write to an entry (debug flag)
  segfaults at the right address.
- [ ] **2.7 CPU affinity and real-time scheduling** (ch 17). `--affinity`
  pins worker *i* to CPU *i* mod *n* (`pthread_attr_setaffinity_np`);
  `--rt=PRIO` uses `SCHED_FIFO` with `PTHREAD_EXPLICIT_SCHED`, falling back
  with a warning on `EPERM`. *Done when:* `ps -eLo tid,psr,cls,rtprio,comm`
  shows the pinning and policy.

### Stage 3: Event loop and timers (ch 11–13, 18)

- [ ] **3.1 `signalfd`** (ch 12). Block `SIGINT`/`SIGTERM`/`SIGHUP`/`SIGUSR1`
  in every thread and read them from a `signalfd` instead of a handler.
- [ ] **3.2 `epoll` accept loop** (ch 18). Main thread waits on the
  listening socket, the `signalfd` and a `timerfd` with one `epoll_wait`.
  *Done when:* Ctrl-C shuts down cleanly without relying on `EINTR`.
- [ ] **3.3 `timerfd` periodic stats** (ch 13). Every 30 s print a one-line
  summary (requests/s, cache hit rate, queue depth) to stderr.
- [ ] **3.4 `SIGUSR1` dumps stats on demand** (ch 11).
- [ ] **3.5 Access log with `writev`** (ch 18). One line per request in
  Common Log Format, written atomically with `O_APPEND` + `writev`.
- [ ] **3.6 Blocklist reloaded with `inotify`** (ch 18). Hosts listed in
  `blocklist.txt` get `403`; edits take effect without a restart.
  *Done when:* adding a host to the file blocks it within a second.

### Stage 4: Process model (ch 1, 7–10, 12)

- [ ] **4.1 Supervisor** (ch 10). Parent `fork`s the proxy, `waitpid`s it,
  restarts it after a crash (with backoff), reports exit status/signal;
  `SIGCHLD` with `SA_NOCLDSTOP` (ch 11).
- [ ] **4.2 Daemon mode** (ch 10, appendix B). `-d`: double fork, `setsid`,
  `chdir("/")`, `umask`, stdio to `/dev/null` or the log.
- [ ] **4.3 Privilege drop** (ch 7). Started as root to bind port 80, the
  worker switches to `nobody` with `setresgid`/`setgroups`/`setresuid` and
  checks that `setuid(0)` now fails. *Done when:* `ps -o uid,euid,suid`
  shows no root id left.
- [ ] **4.4 Capabilities** (ch 8). Alternative to 4.3: binary gets
  `cap_net_bind_service` via `setcap`; at startup libcap drops every other
  capability. *Done when:* `getpcaps` shows only that one.
- [ ] **4.5 Zero-downtime reload** (ch 9). `SIGHUP` re-`execv`s the binary,
  passing the listening socket fd in an environment variable (no
  `FD_CLOEXEC` on it). *Done when:* `curl-api.sh` in a loop sees no failures
  across a reload.
- [ ] **4.6 Crash handler** (ch 1, 12). `SA_SIGINFO` handler for `SIGSEGV`/
  `SIGBUS` on a `sigaltstack`: prints `si_addr`, `si_code`, registers from
  the `ucontext_t`, and `backtrace_symbols_fd`, then re-raises for the core.
  *Done when:* the 2.6 debug write produces a readable report and a core.
- [ ] **4.7 Troubleshooting scripts** (ch 19). `scripts/strace.sh`
  (`strace -f`), `scripts/perf.sh` (`perf record -g`), `scripts/cgroup.sh`
  (`systemd-run --user -p MemoryMax=`).

## Trying it

With the origin server and proxy running (see the top-level README):

```bash
curl http://localhost:8080/proxy-status
```

Debug builds, from `proxy_server`:

```bash
make asan && ./http_proxy_asan 4      # Ctrl-C prints any leaks
make tsan && ./http_proxy_tsan 4      # reports data races as they happen
make valgrind                         # Memcheck on the normal build
make cov && ./http_proxy_cov 4        # send requests, Ctrl-C, then: make coverage
```
