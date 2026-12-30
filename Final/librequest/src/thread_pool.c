#define _GNU_SOURCE

#include "thread_pool.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>

#include "worker_thread.h"

/// @brief The pool's private layout; callers only see thread_pool_t*.
struct thread_pool {
    int num_threads;     // number of workers started
    pthread_t* threads;  // one handle per worker, for pthread_join
};

/// @return 0 or an errno value
static int start_worker(pthread_t* thread, queue_t* que, int thread_id) {
    struct worker_thread_params* params = malloc(sizeof(*params));
    if (!params) return ENOMEM;
    params->que = que;
    params->thread_id = thread_id;

    // Joinable by default. On success the worker owns and frees params.
    int err = pthread_create(thread, NULL, do_work, params);
    if (err != 0) {
        free(params);
    }
    return err;
}

thread_pool_t* thread_pool_init(queue_t* que, int num_threads) {
    if (!que || num_threads < 1 || num_threads > MAX_WORKER_THREADS) {
        errno = EINVAL;
        return NULL;
    }

    thread_pool_t* pool = calloc(1, sizeof(*pool));
    if (!pool) return NULL;
    pool->threads = calloc((size_t)num_threads, sizeof(*pool->threads));
    if (!pool->threads) {
        free(pool);
        return NULL;
    }

    for (int i = 0; i < num_threads; i++) {
        int err = start_worker(&pool->threads[i], que, i + 1);
        if (err != 0) {
            // Stop the workers that did start, so none outlives this call.
            queue_close(que);
            thread_pool_destroy(pool);
            errno = err;
            return NULL;
        }
        pool->num_threads++;
    }
    return pool;
}

void thread_pool_destroy(thread_pool_t* pool) {
    if (!pool) return;
    for (int i = 0; i < pool->num_threads; i++) {
        pthread_join(pool->threads[i], NULL);
    }
    free(pool->threads);
    free(pool);
}
