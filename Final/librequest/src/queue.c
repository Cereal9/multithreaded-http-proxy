#define _GNU_SOURCE

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "queue_internal.h"

/// @brief A pthread error here means a bug (the mutex is error-checking, so
/// that includes relocking and unlocking from the wrong thread). Nothing
/// after it can be trusted, so stop and leave a core dump.
static void check(int err, const char* what) {
    if (err != 0) {
        fprintf(stderr, "queue: %s: %s\n", what, strerror(err));
        abort();
    }
}

static void lock(queue_t* que) {
    check(pthread_mutex_lock(&que->mutex), "pthread_mutex_lock");
}

static void unlock(queue_t* que) {
    check(pthread_mutex_unlock(&que->mutex), "pthread_mutex_unlock");
}

static int init_mutex(pthread_mutex_t* mutex) {
    pthread_mutexattr_t attr;
    int err = pthread_mutexattr_init(&attr);
    if (err != 0) return err;
    err = pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK);
    if (err == 0) {
        err = pthread_mutex_init(mutex, &attr);
    }
    pthread_mutexattr_destroy(&attr);
    return err;
}

queue_t* queue_init(size_t capacity) {
    if (capacity == 0) {
        errno = EINVAL;
        return NULL;
    }

    queue_t* que = calloc(1, sizeof(*que));
    if (!que) return NULL;
    que->capacity = capacity;

    int err = ENOMEM;
    que->header = calloc(1, sizeof(*que->header));
    if (!que->header) goto fail_header;
    que->tail = que->header;

    if ((err = init_mutex(&que->mutex)) != 0) goto fail_mutex;
    if ((err = pthread_cond_init(&que->not_empty, NULL)) != 0) goto fail_not_empty;
    if ((err = pthread_cond_init(&que->not_full, NULL)) != 0) goto fail_not_full;
    return que;

fail_not_full:
    pthread_cond_destroy(&que->not_empty);
fail_not_empty:
    pthread_mutex_destroy(&que->mutex);
fail_mutex:
    free(que->header);
fail_header:
    free(que);
    errno = err;
    return NULL;
}

static bool enqueue(queue_t* que, void* data, bool wait) {
    if (!que || !data) return false;

    // Allocated before locking, to keep the critical section short.
    queue_node_t* node = malloc(sizeof(*node));
    if (!node) return false;
    node->data = data;
    node->next = NULL;

    lock(que);
    while (wait && que->size == que->capacity && !que->isclosed) {
        check(pthread_cond_wait(&que->not_full, &que->mutex), "pthread_cond_wait");
    }
    if (que->isclosed || que->size == que->capacity) {
        unlock(que);
        free(node);
        return false;
    }
    que->tail->next = node;
    que->tail = node;
    que->size++;
    pthread_cond_signal(&que->not_empty);
    unlock(que);
    return true;
}

bool queue_enqueue(queue_t* que, void* data) {
    return enqueue(que, data, true);
}

bool queue_try_enqueue(queue_t* que, void* data) {
    return enqueue(que, data, false);
}

void* queue_dequeue(queue_t* que) {
    if (!que) return NULL;

    lock(que);
    // A loop, not an if: wakeups can be spurious, and another worker may
    // have taken the item first.
    while (que->size == 0 && !que->isclosed) {
        check(pthread_cond_wait(&que->not_empty, &que->mutex), "pthread_cond_wait");
    }
    if (que->size == 0) {  // closed and drained
        unlock(que);
        return NULL;
    }

    queue_node_t* first = que->header->next;
    void* data = first->data;
    que->header->next = first->next;
    if (que->tail == first) {
        que->tail = que->header;
    }
    que->size--;
    pthread_cond_signal(&que->not_full);
    unlock(que);

    free(first);
    return data;
}

void queue_close(queue_t* que) {
    if (!que) return;
    lock(que);
    que->isclosed = true;
    pthread_cond_broadcast(&que->not_empty);
    pthread_cond_broadcast(&que->not_full);
    unlock(que);
}

size_t queue_size(queue_t* que) {
    lock(que);
    size_t size = que->size;
    unlock(que);
    return size;
}

bool queue_isclose(queue_t* que) {
    lock(que);
    bool closed = que->isclosed;
    unlock(que);
    return closed;
}

void queue_destroy(queue_t* que) {
    if (!que) return;
    queue_node_t* node = que->header;
    while (node) {
        queue_node_t* next = node->next;
        free(node);
        node = next;
    }
    pthread_cond_destroy(&que->not_full);
    pthread_cond_destroy(&que->not_empty);
    pthread_mutex_destroy(&que->mutex);
    free(que);
}
