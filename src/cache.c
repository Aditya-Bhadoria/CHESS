/*
 * cache.c — LRU response cache implementation.
 *
 * Hash table layout (open addressing, linear probing)
 * ---------------------------------------------------
 * entries[CACHE_CAPACITY] holds CacheEntry pointers.
 * Three possible slot states:
 *   NULL     — never used (empty)
 *   DELETED  — was used, now tombstoned (skip during probe, reuse on insert)
 *   pointer  — live entry
 *
 * Using tombstones (rather than Robin Hood or backward-shift deletion)
 * keeps the code simple at the cost of slightly longer probes when the
 * table has many deleted slots.  Since CACHE_CAPACITY == 128 the
 * worst-case probe sequence is short enough to not matter in practice.
 *
 * FNV-1a hash
 * -----------
 * 32-bit FNV-1a is fast, has good avalanche for URI strings, and needs
 * no seed — important so the hash function is deterministic and doesn't
 * require initialisation.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <stdint.h>
#include "cache.h"
#include "config.h"

/* ------------------------------------------------------------------ */
/*  Internal constants                                                   */
/* ------------------------------------------------------------------ */

/* Tombstone sentinel — pointer value that is never a valid heap address. */
#define DELETED ((CacheEntry *)1)

/* ------------------------------------------------------------------ */
/*  Global cache instance                                               */
/* ------------------------------------------------------------------ */

static LRUCache g_cache;

/* ------------------------------------------------------------------ */
/*  FNV-1a hash                                                          */
/* ------------------------------------------------------------------ */

static uint32_t fnv1a(const char *s) {
    uint32_t h = 2166136261u;       /* FNV offset basis */
    while (*s) {
        h ^= (uint8_t)*s++;
        h *= 16777619u;             /* FNV prime */
    }
    return h;
}

/* ------------------------------------------------------------------ */
/*  Doubly-linked list helpers (called under lock)                      */
/* ------------------------------------------------------------------ */

/* Insert e at the head (MRU end) of the list. */
static void dll_prepend(CacheEntry *e) {
    e->prev = NULL;
    e->next = g_cache.head;
    if (g_cache.head) g_cache.head->prev = e;
    g_cache.head = e;
    if (!g_cache.tail) g_cache.tail = e;
}

/* Detach e from wherever it currently sits in the list. */
static void dll_remove(CacheEntry *e) {
    if (e->prev) e->prev->next = e->next; else g_cache.head = e->next;
    if (e->next) e->next->prev = e->prev; else g_cache.tail = e->prev;
    e->prev = e->next = NULL;
}

/* ------------------------------------------------------------------ */
/*  Hash table helpers (called under lock)                              */
/* ------------------------------------------------------------------ */

/*
 * Find the slot index that holds an entry for uri.
 * Returns -1 if no live entry exists.
 */
static int ht_find(const char *uri) {
    uint32_t start = fnv1a(uri) % CACHE_CAPACITY;
    for (int i = 0; i < CACHE_CAPACITY; i++) {
        int slot = (int)((start + (uint32_t)i) % CACHE_CAPACITY);
        if (g_cache.entries[slot] == NULL)    return -1;   /* probe stop */
        if (g_cache.entries[slot] == DELETED) continue;    /* skip tomb  */
        if (strcmp(g_cache.entries[slot]->uri, uri) == 0)
            return slot;
    }
    return -1;
}

/*
 * Find the best slot for inserting an entry with the given uri.
 * Returns the index of the first empty or tombstone slot along the probe
 * sequence.  Callers must ensure count < CACHE_CAPACITY before calling.
 */
static int ht_insert_slot(const char *uri) {
    uint32_t start       = fnv1a(uri) % CACHE_CAPACITY;
    int      first_tomb  = -1;
    for (int i = 0; i < CACHE_CAPACITY; i++) {
        int slot = (int)((start + (uint32_t)i) % CACHE_CAPACITY);
        if (g_cache.entries[slot] == NULL)
            return (first_tomb >= 0) ? first_tomb : slot;
        if (g_cache.entries[slot] == DELETED && first_tomb < 0)
            first_tomb = slot;
    }
    return first_tomb;  /* -1 only if the table is completely full of tombstones */
}

/* Mark slot as deleted (tombstone).  Does not free the entry. */
static void ht_remove_slot(int slot) {
    g_cache.entries[slot] = DELETED;
}

/* ------------------------------------------------------------------ */
/*  Entry lifecycle (called under lock)                                 */
/* ------------------------------------------------------------------ */

static void free_entry(CacheEntry *e) {
    free(e->data);
    free(e);
}

/* Evict the LRU entry (tail) to make room.  No-op if the list is empty. */
static void evict_lru(void) {
    CacheEntry *lru = g_cache.tail;
    if (!lru) return;

    int slot = ht_find(lru->uri);
    if (slot >= 0) ht_remove_slot(slot);

    dll_remove(lru);
    free_entry(lru);
    g_cache.count--;
}

/* ------------------------------------------------------------------ */
/*  Public API                                                          */
/* ------------------------------------------------------------------ */

void cache_init(void) {
    memset(&g_cache, 0, sizeof(g_cache));
    pthread_mutex_init(&g_cache.lock, NULL);
}

int cache_get(const char *uri,
              char *body_buf,        size_t body_buf_size, size_t *out_len,
              char *content_type_buf, size_t ct_size,
              int  *is_compressed) {
    pthread_mutex_lock(&g_cache.lock);

    int slot = ht_find(uri);
    if (slot < 0) {
        g_cache.misses++;
        pthread_mutex_unlock(&g_cache.lock);
        return 0;
    }

    CacheEntry *e = g_cache.entries[slot];

    /* TTL check — evict stale entries transparently. */
    if ((time_t)(time(NULL) - e->cached_at) > e->max_age) {
        dll_remove(e);
        ht_remove_slot(slot);
        g_cache.count--;
        free_entry(e);
        g_cache.misses++;
        pthread_mutex_unlock(&g_cache.lock);
        return 0;
    }

    /* Promote to MRU. */
    dll_remove(e);
    dll_prepend(e);

    /*
     * Copy data into the caller's buffer while still holding the lock.
     * This avoids a use-after-free if another thread evicts this entry
     * the moment we release the lock.  memcpy of ≤65 KB is fast.
     */
    size_t copy_len = (e->data_len < body_buf_size) ? e->data_len : body_buf_size;
    memcpy(body_buf, e->data, copy_len);
    *out_len = copy_len;

    strncpy(content_type_buf, e->content_type, ct_size - 1);
    content_type_buf[ct_size - 1] = '\0';

    *is_compressed = e->is_compressed;

    g_cache.hits++;
    pthread_mutex_unlock(&g_cache.lock);
    return 1;
}

void cache_put(const char *uri,
               const char *data, size_t data_len,
               const char *content_type,
               int         is_compressed) {
    if (!uri || !data || data_len == 0) return;

    pthread_mutex_lock(&g_cache.lock);

    /* If already present (e.g. two threads both missed and are now
     * storing), update the existing entry rather than creating a duplicate. */
    int slot = ht_find(uri);
    if (slot >= 0) {
        CacheEntry *e    = g_cache.entries[slot];
        char       *copy = malloc(data_len);
        if (copy) {
            free(e->data);
            e->data          = copy;
            e->data_len      = data_len;
            e->is_compressed = is_compressed;
            e->cached_at     = time(NULL);
            memcpy(e->data, data, data_len);
        }
        dll_remove(e);
        dll_prepend(e);
        pthread_mutex_unlock(&g_cache.lock);
        return;
    }

    /* Evict LRU if at capacity. */
    if (g_cache.count >= CACHE_CAPACITY) evict_lru();

    /* Allocate and populate the new entry. */
    CacheEntry *e    = calloc(1, sizeof(CacheEntry));
    char       *copy = e ? malloc(data_len) : NULL;
    if (!e || !copy) {
        free(e); free(copy);
        pthread_mutex_unlock(&g_cache.lock);
        return;
    }

    strncpy(e->uri,          uri,          MAX_URI_LENGTH - 1);
    strncpy(e->content_type, content_type, sizeof(e->content_type) - 1);
    memcpy(copy, data, data_len);
    e->data          = copy;
    e->data_len      = data_len;
    e->cached_at     = time(NULL);
    e->max_age       = CACHE_DEFAULT_MAX_AGE;
    e->is_compressed = is_compressed;

    /* Insert into hash table. */
    int ins = ht_insert_slot(uri);
    if (ins < 0) {
        /* Should not happen — we evicted one entry just above. */
        free_entry(e);
        pthread_mutex_unlock(&g_cache.lock);
        return;
    }

    g_cache.entries[ins] = e;
    dll_prepend(e);
    g_cache.count++;

    pthread_mutex_unlock(&g_cache.lock);
}

void cache_stats(size_t *hits_out, size_t *misses_out) {
    pthread_mutex_lock(&g_cache.lock);
    *hits_out   = g_cache.hits;
    *misses_out = g_cache.misses;
    pthread_mutex_unlock(&g_cache.lock);
}
