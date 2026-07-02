/*
 * threadpool.c — Thread pool implementation.
 *
 * Each worker spins in a loop:
 *   1. Lock, wait on cond while queue is empty (releases lock while sleeping).
 *   2. Dequeue one fd.
 *   3. Unlock.
 *   4. Call pool->handler(fd)  — all I/O happens here, outside the lock.
 *
 * Shutdown: set pool->shutdown = 1, broadcast to wake all workers, join them.
 * Workers drain remaining items before exiting so in-flight requests finish.
 */
#include <stdio.h>
#include <string.h>
#include "threadpool.h"

/* ------------------------------------------------------------------ */
/*  Worker thread                                                        */
/* ------------------------------------------------------------------ */

static void *worker_thread(void *arg) {
    ThreadPool *pool = (ThreadPool *)arg;

    for (;;) {
        pthread_mutex_lock(&pool->lock);

        /* Sleep while there is no work and we haven't been asked to stop. */
        while (pool->queue.count == 0 && !pool->shutdown)
            pthread_cond_wait(&pool->not_empty, &pool->lock);

        /* On shutdown, drain whatever is left then exit. */
        if (pool->shutdown && pool->queue.count == 0) {
            pthread_mutex_unlock(&pool->lock);
            break;
        }

        /* Dequeue one fd from the circular buffer. */
        int fd = pool->queue.fds[pool->queue.head];
        pool->queue.head  = (pool->queue.head + 1) % MAX_CONNECTIONS;
        pool->queue.count--;

        pthread_mutex_unlock(&pool->lock);

        /* Handle the connection — no lock held during I/O. */
        pool->handler(fd);
    }

    return NULL;
}

/* ------------------------------------------------------------------ */
/*  Public API                                                          */
/* ------------------------------------------------------------------ */

int threadpool_create(ThreadPool *pool, ConnectionHandler handler) {
    memset(pool, 0, sizeof(*pool));
    pool->handler = handler;

    if (pthread_mutex_init(&pool->lock, NULL) != 0)    return -1;
    if (pthread_cond_init(&pool->not_empty, NULL) != 0) return -1;

    for (int i = 0; i < THREAD_POOL_SIZE; i++) {
        if (pthread_create(&pool->threads[i], NULL, worker_thread, pool) != 0) {
            /* Partial creation — caller should call threadpool_destroy. */
            return -1;
        }
    }

    return 0;
}

int threadpool_submit(ThreadPool *pool, int fd) {
    pthread_mutex_lock(&pool->lock);

    if (pool->queue.count >= MAX_CONNECTIONS) {
        pthread_mutex_unlock(&pool->lock);
        return -1;  /* queue full — caller should close(fd) */
    }

    pool->queue.fds[pool->queue.tail] = fd;
    pool->queue.tail  = (pool->queue.tail + 1) % MAX_CONNECTIONS;
    pool->queue.count++;

    /* Wake exactly one sleeping worker. */
    pthread_cond_signal(&pool->not_empty);
    pthread_mutex_unlock(&pool->lock);
    return 0;
}

void threadpool_destroy(ThreadPool *pool) {
    pthread_mutex_lock(&pool->lock);
    pool->shutdown = 1;
    pthread_cond_broadcast(&pool->not_empty);   /* wake all workers */
    pthread_mutex_unlock(&pool->lock);

    for (int i = 0; i < THREAD_POOL_SIZE; i++)
        pthread_join(pool->threads[i], NULL);

    pthread_mutex_destroy(&pool->lock);
    pthread_cond_destroy(&pool->not_empty);
}
