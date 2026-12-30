#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#include "common.h"
#include "queue.h"
#include "tasks.h"
#include "thread_pool.h"

static bool parse_int_arg(const char* text, int low, int high, int* value);
static request_t* create_request(int task_type);
static void random_sleep_time_in_range(int min_ms, int max_ms, struct timespec* ts);
static void* checked_malloc(size_t size);
static void nap_random();

int main(int argc, char* argv[]) {
    int num_threads = 0;
    int num_requests = 0;
    if (argc != 3 ||
        !parse_int_arg(argv[1], 1, MAX_WORKER_THREADS, &num_threads) ||
        !parse_int_arg(argv[2], 0, INT_MAX, &num_requests)) {
        fprintf(stderr, "Usage: %s <num_threads 1-%d> <num_requests>\n",
                argv[0], MAX_WORKER_THREADS);
        return EXIT_FAILURE;
    }

    // seed random number to vary results between program executions
    srand((unsigned)time(NULL));

    pthread_mutex_t req_mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t req_cond = PTHREAD_COND_INITIALIZER;

    queue_t* que = queue_init(&req_mutex, &req_cond);
    struct thread_pool* thread_pool = thread_pool_init(que, num_threads);
    if (thread_pool == NULL) {
        queue_destroy(que);
        return EXIT_FAILURE;
    }
    int count = 1;
    while (count <= num_requests) {
        int task_type = rand() % 3;
        queue_enqueue(que, create_request(task_type));
        nap_random();
        count++;
    }

    // Closing first lets the workers drain the queue and exit.
    queue_close(que);
    thread_pool_destroy(thread_pool);
    queue_destroy(que);
    pthread_cond_destroy(&req_cond);
    pthread_mutex_destroy(&req_mutex);
    return EXIT_SUCCESS;
}

/// @brief Parses a whole number in the range [low, high].
/// @param text the command-line argument
/// @param value set to the parsed number on success
/// @return true if text is a valid number in range
static bool parse_int_arg(const char* text, int low, int high, int* value) {
    char* end = NULL;
    errno = 0;
    long parsed = strtol(text, &end, 10);
    if (end == text || *end != '\0' || errno != 0) {
        return false;
    }
    if (parsed < low || parsed > high) {
        return false;
    }
    *value = (int)parsed;
    return true;
}

/// @brief Sleep for random milliseconds in range [50, 500]
static void nap_random() {
    struct timespec sleep_time;
    random_sleep_time_in_range(50, 500, &sleep_time);
    nanosleep(&sleep_time, NULL);
}

/// @brief a struct timespec with a random sleep time in the given range.
/// @param min_ms Minimum number of milliseconds (inclusive)
/// @param max_ms Maximum number of milliseconds (inclusive)
/// @param ts Pointer to struct timespec to be filled
static void random_sleep_time_in_range(int min_ms, int max_ms, struct timespec* ts) {
    if (min_ms > max_ms || min_ms < 0) {
        // Invalid range, default to 0
        min_ms = max_ms = 0;
    }

    int millis = min_ms + rand() % (max_ms - min_ms + 1);

    ts->tv_sec = millis / 1000;
    ts->tv_nsec = (millis % 1000) * 1000000L;
}

/// @brief malloc that exits the program instead of returning NULL.
static void* checked_malloc(size_t size) {
    void* ptr = malloc(size);
    if (!ptr) {
        handle_error("malloc");
    }
    return ptr;
}

/// @brief Creates an request of the given task_type
/// @param task_type 
/// @return a populated request
static request_t* create_request(int task_type) {
    static int msg_count = 1;
    request_t* r = checked_malloc(sizeof(request_t));
    switch (task_type) {
        case 0: {
            char* msg = checked_malloc(64);
            snprintf(msg, 64, "Log message %d", msg_count++);
            r->work_fn = write_log;
            r->arg = msg;
            return r;
        }

        case 1: {
            int* val = checked_malloc(sizeof(int));
            *val = rand() % 1000;
            r->work_fn = compute_sum;
            r->arg = val;
            return r;
        }

        case 2: {
            struct timespec* delay = checked_malloc(sizeof(struct timespec));
            random_sleep_time_in_range(25, 250, delay);
            r->work_fn = delay_task;
            r->arg = delay;
            return r;
        }

        default:
            free(r);
            fprintf(stderr, "Unknown task type %d.", task_type);
            return NULL;
    }
}