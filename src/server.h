/*
 * server.h — Shared globals and backend declarations for CHESS.
 *
 * Both backends (threadpool and epoll) include this header to access:
 *   - g_running    SIGINT flag; set to 0 to stop the event loop
 *   - g_router     one global Router shared by both backends
 *   - g_limiter    token-bucket rate limiter, one bucket per client IP
 *   - g_logger     async ring-buffer logger (background drain thread)
 *   - g_*          server-wide statistics for the /metrics endpoint
 *
 * All globals are defined in server.c; this header provides extern decls.
 */
#ifndef SERVER_H
#define SERVER_H

#include <signal.h>  /* sig_atomic_t */
#include <time.h>    /* time_t       */
#include "router.h"
#include "ratelimit.h"
#include "logger.h"

/* ------------------------------------------------------------------ */
/*  Shared state                                                        */
/* ------------------------------------------------------------------ */

/* Cleared to 0 by the SIGINT handler; both event loops poll this. */
extern volatile sig_atomic_t g_running;

/* Single global router — configured in main(), used by both backends. */
extern Router g_router;

/* Phase 4: token-bucket rate limiter (one entry per unique client IP). */
extern RateLimiter g_limiter;

/* Phase 4: async request logger (ring buffer → background thread → file). */
extern Logger g_logger;

/* Phase 4: server-wide statistics for the /metrics handler. */
extern time_t      g_start_time;        /* set in main() before serving         */
extern long        g_requests_total;    /* incremented atomically per request   */
extern int         g_active_conns;      /* incremented/decremented per conn     */
extern const char *g_mode_name;         /* "threadpool" or "epoll"              */
extern int         g_ratelimit_enabled; /* 0 when --no-ratelimit is passed      */

/* ------------------------------------------------------------------ */
/*  Backend entry points                                                */
/* ------------------------------------------------------------------ */

int threadpool_server_run(void);
int epoll_server_run(void);

#endif /* SERVER_H */
