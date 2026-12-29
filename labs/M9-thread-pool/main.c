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
    srand(time(NULL));

	int ret = 0;
    // TODO: initialize mutex and cond variables
    pthread_mutex_t req_mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t req_cond;
    pthread_attr_t attr;
    pthread_condattr_t cvattr;


    pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_JOINABLE);

	if ((ret = pthread_condattr_init(&cvattr)))
		perror("pthread_condattr_init failed.\n");
	if ((ret = pthread_cond_init(&req_cond, &cvattr)))
		perror("pthread_cond_init failed.\n");

    // TODO: initialize queue and thread pool
    queue_t* que =  queue_init(&req_mutex, &req_cond);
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

    // TODO: Perform cleanup tasks here
    queue_close(que);
    thread_pool_destroy(thread_pool);
    queue_destroy(que);
    pthread_condattr_destroy(&cvattr);
    pthread_attr_destroy(&attr);
    pthread_exit((void*)0);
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

/// @brief Creates an request of the given task_type
/// @param task_type 
/// @return a populated request
static request_t* create_request(int task_type) {
    static int msg_count = 1;
    request_t* r = malloc(sizeof(request_t));
    switch (task_type) {
        case 0:
            char* msg = malloc(64);
            snprintf(msg, 64, "Log message %d", msg_count++);
            r->work_fn = write_log;
            r->arg = msg;
            return r;

        case 1:
            int* val = malloc(sizeof(int));
            *val = rand() % 1000;
            r->work_fn = compute_sum;
            r->arg = val;
            return r;

        case 2:
            struct timespec* delay = malloc(sizeof(struct timespec));
            random_sleep_time_in_range(25, 250, delay);
            r->work_fn = delay_task;
            r->arg = delay;
            return r;

        default:
            free(r);
            fprintf(stderr, "Unknown task type %d.", task_type);
            return NULL;
    }
}