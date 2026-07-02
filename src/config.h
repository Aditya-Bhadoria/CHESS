/*
 * config.h — Compile-time constants for CHESS.
 *
 * All tuneable parameters live here so they're easy to find and change
 * without hunting through implementation files.
 */
#ifndef CONFIG_H
#define CONFIG_H

/* Network */
#define DEFAULT_PORT        8080
#define MAX_CONNECTIONS     1024    /* listen backlog + work-queue depth   */

/* Thread pool */
#define THREAD_POOL_SIZE    8       /* fixed number of worker threads       */

/* I/O */
#define RECV_BUFFER_SIZE    8192    /* bytes read per recv() call           */
#define MAX_RESPONSE_SIZE   (65536 + 1024)  /* body + headers upper bound  */

/* HTTP parsing */
#define MAX_URI_LENGTH      2048
#define MAX_HEADERS         32      /* max header lines per request         */

/* Static file serving */
#define STATIC_ROOT         "./static"

/* epoll event loop */
#define MAX_EVENTS          128     /* max events returned per epoll_wait() */

/* LRU response cache */
#define CACHE_CAPACITY          128   /* max cached URIs (hash table + LRU list) */
#define CACHE_DEFAULT_MAX_AGE   60    /* TTL in seconds before a cache entry is stale */
#define CACHE_MIN_COMPRESS_SIZE 256   /* files smaller than this are not compressed  */

/* Rate limiting — token bucket, one bucket per client IP */
#define RATELIMIT_BUCKETS     256    /* hash table width; collisions chain via linked list */
#define RATELIMIT_MAX_TOKENS  100.0  /* burst limit: max tokens in any bucket             */
#define RATELIMIT_REFILL_RATE  10.0  /* steady-state rate: tokens added per second        */

/* Async request logging — ring buffer drained by a background thread */
#define LOG_BUFFER_SIZE  4096              /* ring entries; each entry holds a 256-byte line */
#define LOG_FILE         "logs/access.log" /* relative to server's working directory         */
#define LOG_MAX_SIZE     (10 * 1024 * 1024)/* rotate the log file when it exceeds 10 MB     */

/* Virtual hosts — max number of name-based virtual hosts */
#define MAX_VHOSTS  8

#endif /* CONFIG_H */
