/*
 * logger.c — Asynchronous MPSC ring-buffer logger.
 *
 * Writers (request handlers in any thread) call logger_log():
 *   1. Format the log line locally (outside the lock).
 *   2. Acquire the lock.
 *   3. If full: increment `dropped`, release lock, return.
 *   4. Copy line into buf[head], advance head, signal condition variable.
 *   5. Release lock.
 *
 * Consumer (background logger thread):
 *   1. Wait on condition variable until head != tail (or shutdown).
 *   2. Snapshot head under lock, release lock.
 *   3. Write buf[tail .. snap_head-1] to disk WITHOUT holding the lock.
 *      This is safe: tail belongs exclusively to the consumer, and the
 *      producer can only write to positions >= head (beyond snap_head).
 *   4. Advance tail to snap_head.
 *   5. Flush; rotate log if >= LOG_MAX_SIZE.
 *
 * Step 3 is the key insight: because we haven't moved `tail` yet, producers
 * see the ring as still full for those positions and will not overwrite them
 * before we finish writing to disk.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdint.h>
#include <pthread.h>
#include "logger.h"
#include "config.h"

/* ------------------------------------------------------------------ */
/*  Background drain thread                                             */
/* ------------------------------------------------------------------ */

static void *logger_thread(void *arg) {
    Logger *l = (Logger *)arg;

    while (1) {
        pthread_mutex_lock(&l->lock);

        /* Sleep until there is data or a shutdown request. */
        while (l->head == l->tail && l->running)
            pthread_cond_wait(&l->cond, &l->lock);

        /* If shutdown was requested and the buffer is now empty, exit. */
        if (!l->running && l->head == l->tail) {
            pthread_mutex_unlock(&l->lock);
            break;
        }

        /*
         * Snapshot the write index.  We read head under the lock to get
         * a consistent value.  tail is ours — no lock needed for that.
         */
        int snap_head = l->head;
        pthread_mutex_unlock(&l->lock);

        /*
         * Drain entries from tail to snap_head without the lock.
         * Producers cannot touch positions in [tail, snap_head) because
         * tail hasn't moved and the full-check guards those slots.
         */
        while (l->tail != snap_head) {
            if (l->file)
                fputs(l->buf[l->tail].line, l->file);
            l->tail = (l->tail + 1) % LOG_BUFFER_SIZE;
        }

        if (!l->file) continue;

        fflush(l->file);

        /* Rotate log file when it reaches LOG_MAX_SIZE. */
        long pos = ftell(l->file);
        if (pos >= (long)LOG_MAX_SIZE) {
            fclose(l->file);
            rename(LOG_FILE, LOG_FILE ".1");
            l->file = fopen(LOG_FILE, "a");
            if (!l->file)
                perror("[CHESS] logger: fopen after rotation");
        }
    }

    return NULL;
}

/* ------------------------------------------------------------------ */
/*  Public API                                                          */
/* ------------------------------------------------------------------ */

void logger_init(Logger *l) {
    memset(l, 0, sizeof(*l));
    pthread_mutex_init(&l->lock, NULL);
    pthread_cond_init(&l->cond, NULL);
    l->running = 1;

    l->file = fopen(LOG_FILE, "a");
    if (!l->file)
        perror("[CHESS] logger: fopen " LOG_FILE " (create logs/ if missing)");

    pthread_create(&l->thread, NULL, logger_thread, l);
}

void logger_log(Logger *l,
                const char *method, const char *uri,
                int status, int bytes_sent,
                uint32_t client_ip, long latency_us) {
    /* Format the line before acquiring the lock to keep the critical section
     * as short as possible (a memcpy rather than a sprintf under the lock). */
    char line[256];
    time_t now = time(NULL);
    struct tm tm_buf;
    localtime_r(&now, &tm_buf);
    char ts[32];
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_buf);

    snprintf(line, sizeof(line),
             "[%s] %s %s %d %d %u.%u.%u.%u %.2fms\n",
             ts,
             method[0] ? method : "-",
             uri[0]    ? uri    : "-",
             status,
             bytes_sent,
             (client_ip >> 24) & 0xFFu,
             (client_ip >> 16) & 0xFFu,
             (client_ip >>  8) & 0xFFu,
              client_ip        & 0xFFu,
             (double)latency_us / 1000.0);

    /* Enqueue under lock. */
    pthread_mutex_lock(&l->lock);

    int next_head = (l->head + 1) % LOG_BUFFER_SIZE;
    if (next_head == l->tail) {
        /* Ring buffer full — drop and count, never block the caller. */
        l->dropped++;
        pthread_mutex_unlock(&l->lock);
        return;
    }

    /* Copy into the ring; signal the drain thread. */
    memcpy(l->buf[l->head].line, line, sizeof(l->buf[l->head].line));
    l->buf[l->head].line[255] = '\0';
    l->head = next_head;
    pthread_cond_signal(&l->cond);
    pthread_mutex_unlock(&l->lock);
}

void logger_destroy(Logger *l) {
    /* Wake the drain thread and tell it to stop. */
    pthread_mutex_lock(&l->lock);
    l->running = 0;
    pthread_cond_signal(&l->cond);
    pthread_mutex_unlock(&l->lock);

    pthread_join(l->thread, NULL);

    if (l->file) {
        fflush(l->file);
        fclose(l->file);
        l->file = NULL;
    }

    pthread_mutex_destroy(&l->lock);
    pthread_cond_destroy(&l->cond);
}
