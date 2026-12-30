/**
 * Private queue layout, shared only with the unit tests.
 */
#ifndef QUEUE_INTERNAL_H
#define QUEUE_INTERNAL_H

#include <pthread.h>

#include "queue.h"

typedef struct queue_node {
    void* data;
    struct queue_node* next;
} queue_node_t;

struct queue {
    queue_node_t* header;  // dummy node: header->next is the first item
    queue_node_t* tail;    // last item, or header when empty
    size_t size;
    size_t capacity;
    bool isclosed;
    pthread_mutex_t mutex;     // guards everything above
    pthread_cond_t not_empty;  // signalled when an item arrives, or on close
    pthread_cond_t not_full;   // signalled when an item leaves, or on close
};

#endif
