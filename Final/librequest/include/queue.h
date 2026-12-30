/**
 * Public interface for a bounded, thread-safe FIFO queue.
 *
 * The queue owns its mutex and condition variables. Failures are returned
 * to the caller; the library never exits the process. (A mutex error means
 * the queue itself is corrupt or misused, and aborts.)
 */
#ifndef QUEUE_H
#define QUEUE_H

#include <stdbool.h>
#include <stddef.h>

typedef struct queue queue_t;

/// @brief Creates an empty queue.
/// @param capacity most items it holds at once, at least 1
/// @return the queue, or NULL with errno set
extern queue_t* queue_init(size_t capacity);

/// @brief Adds data to the back, blocking while the queue is full.
/// @param data the item; not NULL. Still the caller's if this fails.
/// @return false if the queue is closed or memory ran out
extern bool queue_enqueue(queue_t* que, void* data);

/// @brief Like queue_enqueue, but returns false at once if the queue is full.
extern bool queue_try_enqueue(queue_t* que, void* data);

/// @brief Removes the front item, blocking while the queue is empty and open.
/// @return the item, or NULL once the queue is closed and drained
extern void* queue_dequeue(queue_t* que);

/// @brief Refuses new items and wakes every blocked thread. Items already
/// queued can still be dequeued. Closing twice is harmless.
extern void queue_close(queue_t* que);

/// @brief Number of items waiting right now.
extern size_t queue_size(queue_t* que);

/// @brief True once queue_close has been called.
extern bool queue_isclose(queue_t* que);

/// @brief Frees the queue (NULL is ignored). No thread may still be using
/// it. Items left inside belong to the caller and are not freed.
extern void queue_destroy(queue_t* que);

#endif
