/*
 * cache.h — LRU response cache for static files.
 *
 * Data structure
 * --------------
 * Two interlinked structures share the same CacheEntry nodes:
 *
 *   Hash table  entries[CACHE_CAPACITY]   open-addressed with FNV-1a,
 *                                          linear probing, tombstone eviction
 *   Doubly-linked list   head ↔ ... ↔ tail
 *                         MRU                LRU
 *
 * Every operation that "uses" a URI moves that entry to the head of the
 * list (most-recently-used).  When the cache is full, the tail (LRU) is
 * evicted to make room.
 *
 * Thread safety
 * -------------
 * A single pthread_mutex_t protects the entire cache.  Both the hash
 * table and the linked list are mutated under the same lock.  Data is
 * copied out of the entry into the caller's buffer before the lock is
 * released, so callers never need to hold the lock themselves.
 *
 * This is the same slab-cache reasoning noted in the Phase 3 spec:
 * simple, provably correct, and fast enough for a single-mutex workload.
 * A production implementation would use per-shard RW locks.
 */
#ifndef CACHE_H
#define CACHE_H

#include <stddef.h>
#include <time.h>
#include <pthread.h>
#include "config.h"

/* ------------------------------------------------------------------ */
/*  Data structures                                                     */
/* ------------------------------------------------------------------ */

typedef struct CacheEntry {
    char   uri[MAX_URI_LENGTH];
    char  *data;            /* heap-allocated body (raw bytes or gzip stream) */
    size_t data_len;
    char   content_type[64];
    time_t cached_at;       /* unix timestamp of when this entry was stored    */
    time_t max_age;         /* TTL in seconds; default CACHE_DEFAULT_MAX_AGE   */
    int    is_compressed;   /* 1 if data is a gzip stream, 0 if raw bytes      */

    struct CacheEntry *prev; /* list: ← more recently used  */
    struct CacheEntry *next; /* list:   less recently used → */
} CacheEntry;

typedef struct {
    CacheEntry     *head;                      /* MRU end of the list */
    CacheEntry     *tail;                      /* LRU end of the list */
    CacheEntry     *entries[CACHE_CAPACITY];   /* open-addressed hash table */
    int             count;
    pthread_mutex_t lock;
    size_t          hits;
    size_t          misses;
} LRUCache;

/* ------------------------------------------------------------------ */
/*  API                                                                 */
/* ------------------------------------------------------------------ */

/* Initialise the global cache.  Must be called before any other function. */
void cache_init(void);

/*
 * Look up uri in the cache.
 *
 * On HIT:
 *   - Checks TTL; evicts and returns 0 if stale.
 *   - Promotes entry to MRU.
 *   - Copies data into body_buf (up to body_buf_size bytes).
 *   - Writes data length to *out_len.
 *   - Copies content_type into content_type_buf.
 *   - Sets *is_compressed.
 *   - Returns 1.
 *
 * On MISS: returns 0.
 *
 * Thread-safe (locks internally, releases before returning).
 */
int cache_get(const char *uri,
              char *body_buf,       size_t body_buf_size, size_t *out_len,
              char *content_type_buf, size_t ct_size,
              int  *is_compressed);

/*
 * Insert or update an entry for uri.
 * cache_put makes its own heap copy of data.
 * Evicts the LRU entry first if the cache is at capacity.
 * Thread-safe.
 */
void cache_put(const char *uri,
               const char *data, size_t data_len,
               const char *content_type,
               int         is_compressed);

/* Return current hit/miss counts (thread-safe). */
void cache_stats(size_t *hits_out, size_t *misses_out);

#endif /* CACHE_H */
