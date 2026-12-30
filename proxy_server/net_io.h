/**
 * Socket I/O with deadlines, for non-blocking sockets.
 *
 * SO_RCVTIMEO limits each recv() on its own, so a client that sends one byte
 * every few seconds restarts it forever and keeps its worker. A deadline is
 * a fixed point in time: it only moves when real progress is made.
 *
 * Calls that run out of time fail with errno == ETIMEDOUT.
 */
#ifndef NET_IO_H
#define NET_IO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/// @brief A point on CLOCK_MONOTONIC, in milliseconds.
typedef int64_t deadline_t;

/// @brief Sets how long a silent peer is tolerated. Call before any worker
/// starts.
extern void io_set_timeout(int seconds);
extern int io_timeout_seconds(void);

/// @brief A deadline ms milliseconds from now.
extern deadline_t deadline_after_ms(int64_t ms);

/// @brief A deadline one full timeout from now.
extern deadline_t deadline_start(void);

/// @brief Earns more time for bytes transferred: 1 ms per byte, never more
/// than one full timeout from now. A peer averaging under about 1000 bytes/s
/// therefore runs out, while a large but steady transfer never does.
extern deadline_t deadline_extend(deadline_t deadline, size_t bytes);

/// @brief Gives I/O already in progress grace_ms to finish; after that every
/// call here times out. Bounds how long shutdown can take.
extern void io_begin_shutdown(int64_t grace_ms);

/// @return bytes read, 0 at end of stream, or -1 with errno set
extern ssize_t io_recv(int fd, void* buffer, size_t len, deadline_t deadline);

/// @brief Sends all len bytes.
/// @return false with errno set on failure
extern bool io_send_all(int fd, const char* data, size_t len, deadline_t deadline);

/// @brief Resolves host and connects, trying each address in turn. The
/// deadline covers connecting, shared evenly between the addresses not yet
/// tried; the name lookup has the resolver's own limits.
/// @param timed_out set to true if an address did not answer in time
/// @return a non-blocking socket, or -1
extern int io_connect(const char* host, const char* port, deadline_t deadline, bool* timed_out);

#endif
