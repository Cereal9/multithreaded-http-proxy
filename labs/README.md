# Course labs

Weekly labs from **CSCE 327 – Linux Programming** (Spring 2025, Prof. Aloia). They build up to
the [HTTP proxy](../README.md): the thread pool from M9 became its `librequest` library.

| Lab | Topic |
|---|---|
| [`M2-c-basics`](M2-c-basics) | First C programs: `hello`, `future_value` |
| [`M3-dynamic-memory`](M3-dynamic-memory) | `malloc_stats/`: heap allocation wrappers; `static_vs_dynamic/`: static and dynamic linking compared |
| [`M4-input-validation`](M4-input-validation) | Safe input parsing with `getline`, unit tested |
| [`M5-system-info`](M5-system-info) | Reading system state from `/proc` |
| [`M6-setuid`](M6-setuid) | Real and effective user IDs, dropping privileges |
| [`M8-parent-child-ipc`](M8-parent-child-ipc) | `fork` and signals between a parent and child process |
| [`M9-thread-pool`](M9-thread-pool) | Worker thread pool over a mutex and condition variable queue |

## Building

Every lab except M2 has a Makefile. From this folder:

```bash
make -C M9-thread-pool
./M9-thread-pool/request_server 4 10   # 4 threads, 10 requests
```

M2 is compiled by hand (`future_value` needs the math library):

```bash
gcc -Wall -Wextra M2-c-basics/hello.c -o M2-c-basics/hello
gcc -Wall -Wextra M2-c-basics/future_value.c -o M2-c-basics/future_value -lm
```

The unit tests in M4 and M9 need [cmocka](https://cmocka.org) (`sudo apt install libcmocka-dev`).
