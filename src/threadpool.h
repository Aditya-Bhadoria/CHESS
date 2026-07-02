/*
 * threadpool.h — Fixed-size thread pool with a circular work queue.
 *
 * The pool owns THREAD_POOL_SIZE permanent worker threads.  The caller
 * submits client socket fds via threadpool_submit(); workers dequeue
 * them and invoke the ConnectionHandler callback.
 */
#ifndef THREADPOOL_H
#define THREADPOOL_H

#include <pthread.h>
#include "config.h"

/* ------------------------------------------------------------------ */
/*  Types                                                               */
/* ------------------------------------------------------------------ */

/* Called by a worker thread for each accepted client socket fd. */
typedef void (*ConnectionHandler)(int fd);

/* Circular buffer queue of pending client fds. */
typedef struct {
    int fds[MAX_CONNECTIONS];   /* storage ring                       */
    int head;                   /* next slot to dequeue               */
    int tail;                   /* next slot to enqueue               */
    int count;                  /* items currently in queue           */
} WorkQueue;

typedef struct {
    pthread_t        threads[THREAD_POOL_SIZE];
    WorkQueue        queue;
    pthread_mutex_t  lock;
    pthread_cond_t   not_empty; /* workers wait on this               */
    int              shutdown;  /* set to 1 to begin graceful stop    */
    ConnectionHandler handler;  /* called once per dequeued fd        */
} ThreadPool;

/* ------------------------------------------------------------------ */
/*  Functions                                                           */
/* ------------------------------------------------------------------ */

/*
 * Initialise the pool and spawn THREAD_POOL_SIZE worker threads.
 * handler is called on each dequeued fd.
 * Returns 0 on success, -1 on error.
 */
int  threadpool_create(ThreadPool *pool, ConnectionHandler handler);

/*
 * Enqueue a client fd.  Signals one waiting worker.
 * Returns 0 on success, -1 if the queue is full.
 */
int  threadpool_submit(ThreadPool *pool, int fd);

/*
 * Signal shutdown, drain the queue, then join all worker threads.
 * Blocks until all workers have exited.
 */
void threadpool_destroy(ThreadPool *pool);

#endif /* THREADPOOL_H */
