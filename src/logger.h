/*
 * logger.h — Asynchronous request logger using an MPSC ring buffer.
 *
 * Design
 * ------
 * Writers (request-handler threads) enqueue pre-formatted log lines
 * under a tiny mutex-protected critical section (memcpy of 256 bytes).
 * A single background thread wakes on a condition variable, drains the
 * ring buffer to disk, and rotates the file when it hits LOG_MAX_SIZE.
 *
 * Non-blocking guarantee
 * ----------------------
 * If the ring buffer is full, logger_log() drops the entry and increments
 * `dropped` — it NEVER blocks the request handler.  Under normal load
 * (LOG_BUFFER_SIZE=4096 entries) drops should not occur.
 *
 * Ring buffer invariants
 * ----------------------
 *   buf[tail .. head-1]  =  occupied (data waiting to be written to disk)
 *   buf[head .. tail-1]  =  free     (available for new log lines)
 *   empty: head == tail
 *   full:  (head + 1) % LOG_BUFFER_SIZE == tail
 *
 * The consumer (logger thread) is the sole modifier of `tail`, so it can
 * read `tail` without the lock.  `head` is modified by producers and
 * is always read/written under the lock.
 */
#ifndef LOGGER_H
#define LOGGER_H

#include <stdint.h>   /* uint32_t        */
#include <stddef.h>   /* size_t          */
#include <stdio.h>    /* FILE            */
#include <pthread.h>  /* pthread_mutex_t, pthread_cond_t, pthread_t */
#include "config.h"   /* LOG_BUFFER_SIZE */

/* ------------------------------------------------------------------ */
/*  Types                                                               */
/* ------------------------------------------------------------------ */

/* One slot in the ring buffer — a single formatted log line. */
typedef struct {
    char line[256];
} LogEntry;

typedef struct {
    LogEntry        buf[LOG_BUFFER_SIZE]; /* the ring buffer            */
    volatile int    head;   /* producer write index (next slot to fill) */
    volatile int    tail;   /* consumer read index  (next slot to drain) */
    pthread_mutex_t lock;   /* guards head, dropped, and cond signalling */
    pthread_cond_t  cond;   /* logger thread sleeps here when empty      */
    FILE           *file;   /* output file handle (logs/access.log)      */
    pthread_t       thread; /* background drain thread                   */
    volatile int    running;       /* set to 0 on shutdown              */
    volatile size_t dropped;       /* entries lost due to full buffer   */
} Logger;

/* ------------------------------------------------------------------ */
/*  Functions                                                           */
/* ------------------------------------------------------------------ */

/* Open log file and start the background drain thread. */
void logger_init(Logger *l);

/*
 * Format and enqueue one log line.  Never blocks.
 * Log format: [YYYY-MM-DD HH:MM:SS] METHOD URI STATUS bytes ip latency_ms
 * client_ip is the IPv4 address in host byte order.
 * latency_us is end-to-end request latency in microseconds.
 */
void logger_log(Logger *l,
                const char *method, const char *uri,
                int status, int bytes_sent,
                uint32_t client_ip, long latency_us);

/* Drain remaining entries, flush, close file, join background thread. */
void logger_destroy(Logger *l);

#endif /* LOGGER_H */
