#define _GNU_SOURCE

#include "net_io.h"

#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_TIMEOUT_SECONDS 10
#define POLL_SLICE_MS 250  // how soon a waiting worker notices a shutdown

static int timeout_seconds = DEFAULT_TIMEOUT_SECONDS;  // fixed before threads start
static _Atomic int64_t shutdown_deadline = INT64_MAX;

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void io_set_timeout(int seconds) {
    timeout_seconds = seconds;
}

int io_timeout_seconds(void) {
    return timeout_seconds;
}

deadline_t deadline_after_ms(int64_t ms) {
    return now_ms() + ms;
}

deadline_t deadline_start(void) {
    return deadline_after_ms((int64_t)timeout_seconds * 1000);
}

deadline_t deadline_extend(deadline_t deadline, size_t bytes) {
    deadline_t extended = deadline + (int64_t)bytes;
    deadline_t latest = deadline_start();
    return extended < latest ? extended : latest;
}

void io_begin_shutdown(int64_t grace_ms) {
    atomic_store(&shutdown_deadline, now_ms() + grace_ms);
}

/// @return milliseconds left, 0 or less once time is up
static int64_t time_left(deadline_t deadline) {
    int64_t stop = atomic_load(&shutdown_deadline);
    return (deadline < stop ? deadline : stop) - now_ms();
}

/// @brief Waits until fd is ready for events (or has failed, which the next
/// call on it will report).
static bool wait_ready(int fd, short events, deadline_t deadline) {
    for (;;) {
        int64_t left = time_left(deadline);
        if (left <= 0) {
            errno = ETIMEDOUT;
            return false;
        }
        struct pollfd pfd = {.fd = fd, .events = events};
        int ready = poll(&pfd, 1, left < POLL_SLICE_MS ? (int)left : POLL_SLICE_MS);
        if (ready > 0) return true;
        if (ready < 0 && errno != EINTR) return false;
    }
}

static bool would_block(int err) {
    return err == EAGAIN || err == EWOULDBLOCK;
}

ssize_t io_recv(int fd, void* buffer, size_t len, deadline_t deadline) {
    for (;;) {
        // Checked even when data is ready, or a peer that never pauses
        // could outlast any deadline.
        if (time_left(deadline) <= 0) {
            errno = ETIMEDOUT;
            return -1;
        }
        ssize_t n = recv(fd, buffer, len, MSG_DONTWAIT);
        if (n >= 0) return n;
        if (errno == EINTR) continue;
        if (!would_block(errno) || !wait_ready(fd, POLLIN, deadline)) return -1;
    }
}

bool io_send_all(int fd, const char* data, size_t len, deadline_t deadline) {
    while (len > 0) {
        // Sends before looking at the clock, so a short error message still
        // goes out when time has just run out.
        ssize_t n = send(fd, data, len, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n >= 0) {
            data += n;
            len -= (size_t)n;
        } else if (errno != EINTR &&
                   (!would_block(errno) || !wait_ready(fd, POLLOUT, deadline))) {
            return false;
        }
    }
    return true;
}

/// @brief Connects a non-blocking socket.
static bool connect_before(int fd, const struct addrinfo* ai, deadline_t deadline) {
    if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) return true;
    // Interrupted or not, the connection attempt goes on in the background.
    if (errno != EINPROGRESS && errno != EINTR) return false;
    if (!wait_ready(fd, POLLOUT, deadline)) return false;

    int err = 0;
    socklen_t len = sizeof(err);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0) return false;
    errno = err;
    return err == 0;
}

int io_connect(const char* host, const char* port, deadline_t deadline, bool* timed_out) {
    struct addrinfo hints = {0};
    hints.ai_family = AF_UNSPEC;  // IPv4 or IPv6
    hints.ai_socktype = SOCK_STREAM;

    // getaddrinfo, unlike gethostbyname, is safe to call from many threads.
    struct addrinfo* results;
    int rc = getaddrinfo(host, port, &hints, &results);
    if (rc != 0) {
        fprintf(stderr, "Cannot resolve '%s:%s': %s\n", host, port, gai_strerror(rc));
        return -1;
    }

    int untried = 0;
    for (struct addrinfo* ai = results; ai != NULL; ai = ai->ai_next) {
        untried++;
    }

    int fd = -1;
    int err = 0;
    for (struct addrinfo* ai = results; ai != NULL; ai = ai->ai_next) {
        // An even share of the time left, so an address that never answers
        // can't use up the time of the ones after it.
        deadline_t share = deadline_after_ms(time_left(deadline) / untried--);
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC,
                    ai->ai_protocol);
        if (fd < 0) {
            err = errno;
            continue;
        }
        if (connect_before(fd, ai, share)) break;
        err = errno;
        if (err == ETIMEDOUT) {
            *timed_out = true;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(results);

    if (fd < 0) {
        fprintf(stderr, "Cannot connect to %s:%s: %s\n", host, port, strerror(err));
    }
    return fd;
}
