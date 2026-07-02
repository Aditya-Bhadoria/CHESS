/*
 * ratelimit.c — Token-bucket rate limiter implementation.
 *
 * Token bucket recap:
 *   - Each IP starts with RATELIMIT_MAX_TOKENS tokens.
 *   - Every request consumes one token.
 *   - Tokens refill at RATELIMIT_REFILL_RATE per second (wall-clock time).
 *   - If the bucket is empty the request is rejected (return 0).
 *
 * Memory management:
 *   RateLimitEntry objects are malloc'd on first request from a new IP.
 *   They are freed only in ratelimit_destroy().  For a typical server the
 *   number of distinct IPs is small enough that this never becomes an issue.
 */
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "ratelimit.h"
#include "config.h"

/* ------------------------------------------------------------------ */
/*  Internal helpers                                                    */
/* ------------------------------------------------------------------ */

/*
 * Find the entry for ip in the hash table, or create one if absent.
 * Caller must hold r->lock.
 * Returns NULL only if malloc fails — in that case the request is allowed
 * (fail open: allocation failure is not the client's fault).
 */
static RateLimitEntry *find_or_create(RateLimiter *r, uint32_t ip) {
    unsigned int bucket = ip % RATELIMIT_BUCKETS;

    /* Walk the collision chain looking for a matching entry. */
    RateLimitEntry *e = r->table[bucket];
    while (e) {
        if (e->ip == ip) return e;
        e = e->next;
    }

    /* New IP — allocate a fresh entry with a full token bucket. */
    e = calloc(1, sizeof(*e));
    if (!e) return NULL;

    e->ip          = ip;
    e->tokens      = RATELIMIT_MAX_TOKENS;
    e->last_refill = time(NULL);

    /* Prepend to the bucket's chain (O(1) insertion). */
    e->next          = r->table[bucket];
    r->table[bucket] = e;
    return e;
}

/* ------------------------------------------------------------------ */
/*  Public API                                                          */
/* ------------------------------------------------------------------ */

void ratelimit_init(RateLimiter *r) {
    memset(r, 0, sizeof(*r));
    pthread_mutex_init(&r->lock, NULL);
}

int ratelimit_check(RateLimiter *r, uint32_t ip) {
    pthread_mutex_lock(&r->lock);

    RateLimitEntry *e = find_or_create(r, ip);
    if (!e) {
        /* malloc failure — allow the request rather than penalising the client. */
        pthread_mutex_unlock(&r->lock);
        return 1;
    }

    /*
     * Refill tokens based on elapsed wall-clock seconds.
     * difftime() gives a double, so sub-second accuracy is available once
     * the implementation switches to clock_gettime; with time_t it's 1 s
     * resolution, which is fine for the burst scenario being demonstrated.
     */
    time_t now     = time(NULL);
    double elapsed = difftime(now, e->last_refill);
    if (elapsed > 0.0) {
        e->tokens += elapsed * RATELIMIT_REFILL_RATE;
        if (e->tokens > RATELIMIT_MAX_TOKENS)
            e->tokens = RATELIMIT_MAX_TOKENS;
        e->last_refill = now;
    }

    int allowed;
    if (e->tokens >= 1.0) {
        e->tokens -= 1.0;
        allowed = 1;
    } else {
        r->total_limited++;
        allowed = 0;
    }

    pthread_mutex_unlock(&r->lock);
    return allowed;
}

void ratelimit_destroy(RateLimiter *r) {
    pthread_mutex_lock(&r->lock);
    for (int i = 0; i < RATELIMIT_BUCKETS; i++) {
        RateLimitEntry *e = r->table[i];
        while (e) {
            RateLimitEntry *next = e->next;
            free(e);
            e = next;
        }
        r->table[i] = NULL;
    }
    pthread_mutex_unlock(&r->lock);
    pthread_mutex_destroy(&r->lock);
}
