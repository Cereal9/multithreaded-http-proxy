/**
 * Unit tests for the queue and the thread pool, using real threads.
 */
#include <errno.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

// cmocka.h must be included after all other includes
#include <cmocka.h>

#include "common.h"
#include "queue_internal.h"
#include "thread_pool.h"

#define UNUSED(x) (void)(x)

static void sleep_ms(long ms) {
    struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

// --- queue, one thread --------------------------------------------------

static void test_init(void** state) {
    UNUSED(state);
    queue_t* que = queue_init(4);
    assert_non_null(que);
    assert_int_equal(queue_size(que), 0);
    assert_false(queue_isclose(que));
    assert_ptr_equal(que->header, que->tail);
    queue_destroy(que);
}

static void test_init_rejects_zero_capacity(void** state) {
    UNUSED(state);
    errno = 0;
    assert_null(queue_init(0));
    assert_int_equal(errno, EINVAL);
}

static void test_dequeue_removes_in_fifo_order(void** state) {
    UNUSED(state);
    int items[3] = {1, 2, 3};
    queue_t* que = queue_init(3);
    for (int i = 0; i < 3; i++) {
        assert_true(queue_enqueue(que, &items[i]));
    }
    for (int i = 0; i < 3; i++) {
        assert_int_equal(queue_size(que), 3 - i);
        assert_ptr_equal(queue_dequeue(que), &items[i]);
    }
    assert_int_equal(queue_size(que), 0);
    assert_ptr_equal(que->tail, que->header);

    // Still usable after emptying: catches a dangling tail pointer.
    assert_true(queue_enqueue(que, &items[0]));
    assert_ptr_equal(queue_dequeue(que), &items[0]);
    queue_destroy(que);
}

static void test_try_enqueue_fails_when_full(void** state) {
    UNUSED(state);
    int item = 0;
    queue_t* que = queue_init(2);
    assert_true(queue_try_enqueue(que, &item));
    assert_true(queue_try_enqueue(que, &item));
    assert_false(queue_try_enqueue(que, &item));
    assert_int_equal(queue_size(que), 2);
    assert_non_null(queue_dequeue(que));
    assert_true(queue_try_enqueue(que, &item));
    queue_destroy(que);  // also frees the nodes still inside
}

static void test_enqueue_rejects_null(void** state) {
    UNUSED(state);
    queue_t* que = queue_init(1);
    assert_false(queue_enqueue(que, NULL));
    assert_false(queue_enqueue(NULL, que));
    assert_int_equal(queue_size(que), 0);
    queue_destroy(que);
}

static void test_closed_queue_drains_then_returns_null(void** state) {
    UNUSED(state);
    int item = 0;
    queue_t* que = queue_init(2);
    assert_true(queue_enqueue(que, &item));
    queue_close(que);
    assert_true(queue_isclose(que));
    assert_false(queue_enqueue(que, &item));
    assert_false(queue_try_enqueue(que, &item));
    assert_ptr_equal(queue_dequeue(que), &item);
    assert_null(queue_dequeue(que));
    queue_destroy(que);
}

// --- queue, blocking ----------------------------------------------------

struct blocked_call {
    queue_t* que;
    void* item;
    atomic_bool returned;
    bool enqueued;
    void* dequeued;
};

static void* call_enqueue(void* arg) {
    struct blocked_call* call = arg;
    call->enqueued = queue_enqueue(call->que, call->item);
    atomic_store(&call->returned, true);
    return NULL;
}

static void* call_dequeue(void* arg) {
    struct blocked_call* call = arg;
    call->dequeued = queue_dequeue(call->que);
    atomic_store(&call->returned, true);
    return NULL;
}

static void test_enqueue_blocks_until_there_is_room(void** state) {
    UNUSED(state);
    int first = 1, second = 2;
    struct blocked_call call = {.que = queue_init(1), .item = &second};
    assert_true(queue_enqueue(call.que, &first));

    pthread_t thread;
    assert_int_equal(pthread_create(&thread, NULL, call_enqueue, &call), 0);
    sleep_ms(50);
    assert_false(atomic_load(&call.returned));

    assert_ptr_equal(queue_dequeue(call.que), &first);
    pthread_join(thread, NULL);
    assert_true(call.enqueued);
    assert_ptr_equal(queue_dequeue(call.que), &second);
    queue_destroy(call.que);
}

static void test_dequeue_blocks_until_an_item_arrives(void** state) {
    UNUSED(state);
    int item = 1;
    struct blocked_call call = {.que = queue_init(1)};
    pthread_t thread;
    assert_int_equal(pthread_create(&thread, NULL, call_dequeue, &call), 0);
    sleep_ms(50);
    assert_false(atomic_load(&call.returned));

    assert_true(queue_enqueue(call.que, &item));
    pthread_join(thread, NULL);
    assert_ptr_equal(call.dequeued, &item);
    queue_destroy(call.que);
}

static void test_close_wakes_blocked_threads(void** state) {
    UNUSED(state);
    int item = 1;
    struct blocked_call reader = {.que = queue_init(1)};
    struct blocked_call writer = {.que = queue_init(1), .item = &item};
    assert_true(queue_enqueue(writer.que, &item));

    pthread_t threads[2];
    assert_int_equal(pthread_create(&threads[0], NULL, call_dequeue, &reader), 0);
    assert_int_equal(pthread_create(&threads[1], NULL, call_enqueue, &writer), 0);
    sleep_ms(50);
    queue_close(reader.que);
    queue_close(writer.que);
    pthread_join(threads[0], NULL);
    pthread_join(threads[1], NULL);
    assert_null(reader.dequeued);
    assert_false(writer.enqueued);
    queue_destroy(reader.que);
    queue_destroy(writer.que);
}

// --- thread pool --------------------------------------------------------

static void add_one(void* arg) {
    atomic_fetch_add((atomic_int*)arg, 1);
}

static void test_pool_runs_every_job_once(void** state) {
    UNUSED(state);
    enum { JOBS = 500 };
    atomic_int done = 0;
    queue_t* que = queue_init(8);  // far fewer than JOBS, so enqueue blocks
    thread_pool_t* pool = thread_pool_init(que, 4);
    assert_non_null(pool);
    for (int i = 0; i < JOBS; i++) {
        request_t* job = malloc(sizeof(*job));
        assert_non_null(job);
        job->work_fn = add_one;
        job->arg = &done;
        assert_true(queue_enqueue(que, job));
    }
    queue_close(que);
    thread_pool_destroy(pool);
    assert_int_equal(atomic_load(&done), JOBS);
    queue_destroy(que);
}

static void test_pool_rejects_bad_arguments(void** state) {
    UNUSED(state);
    queue_t* que = queue_init(1);
    assert_null(thread_pool_init(NULL, 1));
    assert_null(thread_pool_init(que, 0));
    assert_null(thread_pool_init(que, MAX_WORKER_THREADS + 1));
    thread_pool_destroy(NULL);
    queue_destroy(que);
}

int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_init),
        cmocka_unit_test(test_init_rejects_zero_capacity),
        cmocka_unit_test(test_dequeue_removes_in_fifo_order),
        cmocka_unit_test(test_try_enqueue_fails_when_full),
        cmocka_unit_test(test_enqueue_rejects_null),
        cmocka_unit_test(test_closed_queue_drains_then_returns_null),
        cmocka_unit_test(test_enqueue_blocks_until_there_is_room),
        cmocka_unit_test(test_dequeue_blocks_until_an_item_arrives),
        cmocka_unit_test(test_close_wakes_blocked_threads),
        cmocka_unit_test(test_pool_runs_every_job_once),
        cmocka_unit_test(test_pool_rejects_bad_arguments),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
