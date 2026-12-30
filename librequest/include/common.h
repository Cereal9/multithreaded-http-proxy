/**
 * The unit of work a thread pool runs.
 */
#ifndef COMMON_H
#define COMMON_H

/// @brief A job: a worker calls work_fn(arg), then frees the request_t.
/// arg belongs to work_fn.
typedef struct request {
    void (*work_fn)(void*);
    void* arg;
} request_t;

#endif
