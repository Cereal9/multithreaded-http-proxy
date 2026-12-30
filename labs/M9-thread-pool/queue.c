/**
 * A mutex and condition variable request queue.
 */
#define _GNU_SOURCE

#include <stdlib.h>
#include <stdio.h>
#include "queue_internal.h"
#include "common.h"


typedef struct queue queue_t;

/// @brief Create a queue with the given
/// mutex and condition variables.
/// @param mutex used to synchronize access to critcal sections
/// @param cond_var
/// @return queue
queue_t *queue_init(pthread_mutex_t *mutex, pthread_cond_t *cond_var){
    // Allocate memory for the queue
    queue_t *que = (queue_t *) malloc(sizeof(queue_t));

    if (!que){
        perror("queue_init:malloc");
        exit(EXIT_FAILURE);
    }

    
    que->size = 0;
    que->mutex = mutex;
    que->cond_var = cond_var;
    que->isclosed = false;

    que->header = calloc(1,sizeof(queue_node_t));

    if(!que->header){
        perror("queue_init:header");
        exit(EXIT_FAILURE);
    }

    que->tail = que->header;

    return que;
}

/// @brief Add the data to the back of the queue.
/// @param que the queue
/// @param data the data
void queue_enqueue(queue_t* que, void* data){
    if(!que){
        handle_error_en(EINVAL, "queue_enqueue: NULL queue");
    }

    if(!data){
        handle_error_en(EINVAL, "queue_enqueue: NULL data");
    }

    queue_node_t* node = malloc(sizeof(queue_node_t));
    if (!node) {
        handle_error("queue_enqueue:malloc");
    }

    node->data = data;
    node->next = NULL;
    //BEGIN CS
    LOCK_MTX(que->mutex);
    que->tail->next = node;
    que->tail = node;
    que->size +=1;
    pthread_cond_signal(que->cond_var);  // wake one waiting worker
    //END CS
    UNLOCK_MTX(que->mutex);
 }

 /// @brief Remove the header data from the queue. Blocks while the queue
 /// is empty and still open.
 /// @param que 
 /// @return the data, or NULL once the queue is closed and empty
void* queue_dequeue(queue_t *que) {
    if (que == NULL) return NULL;

    LOCK_MTX(que->mutex);

    while (que->header->next == NULL && !que->isclosed) {
        pthread_cond_wait(que->cond_var, que->mutex);
    }

    queue_node_t *first = que->header->next;
    if (first == NULL) {
        // Closed and drained.
        UNLOCK_MTX(que->mutex);
        return NULL;
    }

    void *data = first->data;
    que->header->next = first->next;

    if (que->tail == first) {
        que->tail = que->header;
    }

    que->size -= 1; 
    free(first);

    UNLOCK_MTX(que->mutex);
    return data;
}




 /// @brief 
 /// @param que 
 void queue_close(queue_t* que){
    LOCK_MTX(que->mutex);
    que->isclosed = true;
    pthread_cond_broadcast(que->cond_var);  // wake every waiting worker
    UNLOCK_MTX(que->mutex);
 }




/// @brief 
/// @param que 
/// @return 
int queue_size(queue_t* que){
    int size;
    LOCK_MTX(que->mutex);
    size = que->size;
    UNLOCK_MTX(que->mutex);
    return size;
}




/// @brief 
/// @param que 
/// @return 
bool queue_isclose(queue_t* que){
    bool closed = false;
    LOCK_MTX(que->mutex);
    closed = que->isclosed;
    UNLOCK_MTX(que->mutex);
    return closed;
}



/// @brief Frees all resources associated with the queue.
/// Data still in the queue belongs to the caller and is not freed.
/// @param que The queue to destroy.
void queue_destroy(queue_t* que) {
    if (!que) return;
    queue_node_t* node = que->header;
    while (node) {
        queue_node_t* next = node->next;
        free(node);
        node = next;
    }
    free(que);
}