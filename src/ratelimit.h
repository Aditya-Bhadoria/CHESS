/*
 * ratelimit.h — Token-bucket rate limiter, one bucket per client IP.
 *
 * Algorithm
 * ---------
 * Each IP gets a token bucket that starts full (RATELIMIT_MAX_TOKENS).
 * Every request consumes one token.  Tokens refill at RATELIMIT_REFILL_RATE
 * per second up to the maximum.  When the bucket is empty, the request is
 * rejected with HTTP 429 and the caller should send Retry-After: 1.
 *
 * Data structure
 * --------------
 * A flat array of RATELIMIT_BUCKETS linked-list heads.  Each IP hashes to
 * a bucket with `ip % RATELIMIT_BUCKETS`; collisions are chained via the
 * `next` pointer.  This is a simple open-chaining hash table.
 *
 * Thread safety
 * -------------
 * A single mutex serialises all bucket lookups and token updates.  Because
 * the critical section is tiny (a lookup + two arithmetic ops), contention
 * is negligible even under the thread-pool backend's 8 concurrent workers.
 */
#ifndef RATELIMIT_H
#define RATELIMIT_H

#include <stdint.h>   /* uint32_t  */
#include <stddef.h>   /* size_t    */
#include <time.h>     /* time_t    */
#include <pthread.h>  /* pthread_mutex_t */
#include "config.h"   /* RATELIMIT_BUCKETS */

/* ------------------------------------------------------------------ */
/*  Types                                                               */
/* ------------------------------------------------------------------ */

/*
 * One entry per unique client IP.
 * Allocated on first request from that IP; never freed (tiny: ~40 B each,
 * and the number of distinct IPs is bounded in practice).
 */
typedef struct RateLimitEntry {
    uint32_t              ip;          /* client IPv4 in host byte order   */
    double                tokens;      /* current token count [0, MAX]     */
    time_t                last_refill; /* when tokens were last topped up  */
    struct RateLimitEntry *next;       /* collision chain in the hash table */
} RateLimitEntry;

typedef struct {
    RateLimitEntry *table[RATELIMIT_BUCKETS]; /* hash table heads           */
    pthread_mutex_t lock;                     /* guards all fields          */
    size_t          total_limited;            /* lifetime rejected requests */
} RateLimiter;

/* ------------------------------------------------------------------ */
/*  Functions                                                           */
/* ------------------------------------------------------------------ */

/* Zero-initialise and set up the mutex. */
void ratelimit_init(RateLimiter *r);

/*
 * Check whether ip is allowed to make a request.
 * Refills tokens based on elapsed time, then consumes one if available.
 * Returns 1 (allowed) or 0 (rate-limited; Retry-After: 1 should be sent).
 */
int ratelimit_check(RateLimiter *r, uint32_t ip);

/* Free all bucket entries and destroy the mutex. */
void ratelimit_destroy(RateLimiter *r);

#endif /* RATELIMIT_H */
