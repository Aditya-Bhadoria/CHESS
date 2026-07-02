/*
 * server.c — Entry point, shared globals, and thread-pool backend.
 *
 * Program flow:
 *
 *   main()
 *     ├── parse --mode= flag
 *     ├── sigaction(SIGINT)        shared: clears g_running
 *     ├── signal(SIGPIPE, SIG_IGN) shared: turns broken-pipe into -1/EPIPE
 *     ├── cache_init()             shared LRU cache
 *     ├── ratelimit_init()         shared token-bucket table
 *     ├── logger_init()            opens logs/access.log, starts drain thread
 *     ├── router_init()            zero the router struct
 *     ├── router_add_vhost()       register name→directory mappings
 *     ├── router_add_route()       register explicit URI handlers
 *     └── dispatch to backend:
 *           ├── threadpool_server_run()   mode=threadpool
 *           └── epoll_server_run()        mode=epoll
 *
 * Thread-pool backend (threadpool_server_run):
 *
 *   threadpool_create()
 *   accept loop
 *     └── threadpool_submit(client_fd)
 *           └── [worker] handle_connection(fd)
 *                 ├── getpeername()          get client IP
 *                 ├── recv() / parse         read request
 *                 ├── ratelimit_check()      429 if bucket empty
 *                 ├── router_dispatch()      call the right handler
 *                 ├── http_build_response()
 *                 ├── send()
 *                 ├── logger_log()           async enqueue log line
 *                 └── loop on keep-alive, else close(fd)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "config.h"
#include "http.h"
#include "router.h"
#include "cache.h"
#include "ratelimit.h"
#include "logger.h"
#include "threadpool.h"
#include "server.h"

/* ------------------------------------------------------------------ */
/*  Shared globals (extern-declared in server.h)                        */
/* ------------------------------------------------------------------ */

volatile sig_atomic_t g_running          = 1;
Router                g_router;
RateLimiter           g_limiter;
Logger                g_logger;
time_t                g_start_time      = 0;
long                  g_requests_total  = 0;
int                   g_active_conns    = 0;
const char           *g_mode_name       = "unknown";
int                   g_ratelimit_enabled = 1; /* cleared by --no-ratelimit */

/* ------------------------------------------------------------------ */
/*  Signal handler                                                      */
/* ------------------------------------------------------------------ */

static void sigint_handler(int sig) {
    (void)sig;
    g_running = 0;
}

/* ------------------------------------------------------------------ */
/*  /metrics handler                                                    */
/* ------------------------------------------------------------------ */

/*
 * Returns plaintext server statistics.  All values are approximate
 * (no locking across the individual reads) but that's acceptable for
 * a metrics endpoint — precise ordering matters less than low overhead.
 */
static void handle_metrics(HTTPRequest *req, HTTPResponse *res) {
    (void)req;

    time_t now    = time(NULL);
    time_t uptime = now - g_start_time;
    long   reqs   = __atomic_load_n(&g_requests_total, __ATOMIC_RELAXED);
    int    active = __atomic_load_n(&g_active_conns,   __ATOMIC_RELAXED);
    double rps    = uptime > 0 ? (double)reqs / (double)uptime : 0.0;

    size_t hits = 0, misses = 0;
    cache_stats(&hits, &misses);
    size_t total_cache = hits + misses;
    double hit_rate    = total_cache > 0
                       ? 100.0 * (double)hits / (double)total_cache
                       : 0.0;

    /* Read rate-limiter counter under its own lock for accuracy. */
    pthread_mutex_lock(&g_limiter.lock);
    size_t limited = g_limiter.total_limited;
    pthread_mutex_unlock(&g_limiter.lock);

    /* dropped is volatile; a racy load is fine for a metrics counter. */
    size_t dropped = g_logger.dropped;

    char body[512];
    int n = snprintf(body, sizeof(body),
        "uptime_seconds=%ld\n"
        "requests_total=%ld\n"
        "requests_per_sec=%.1f\n"
        "cache_hits=%zu\n"
        "cache_misses=%zu\n"
        "cache_hit_rate=%.1f%%\n"
        "rate_limited_total=%zu\n"
        "active_connections=%d\n"
        "dropped_logs=%zu\n"
        "mode=%s\n",
        (long)uptime, reqs, rps,
        hits, misses, hit_rate,
        limited, active,
        dropped,
        g_mode_name);

    res->status_code = 200;
    strncpy(res->status_text,  "OK",                       sizeof(res->status_text)  - 1);
    strncpy(res->content_type, "text/plain; charset=utf-8", sizeof(res->content_type) - 1);
    if (n > 0 && n < (int)sizeof(body)) {
        memcpy(res->body, body, (size_t)n);
        res->body_len = n;
    }
}

/* ------------------------------------------------------------------ */
/*  Connection handler — runs on each thread-pool worker thread         */
/* ------------------------------------------------------------------ */

/*
 * Handles the full HTTP lifecycle for one client fd.
 * Loops while the client requests keep-alive.
 * SO_RCVTIMEO of 30 s prevents idle threads being tied up forever.
 */
static void handle_connection(int fd) {
    struct timeval tv = { .tv_sec = 30, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    /* Resolve the client IP once per connection (not per request). */
    struct sockaddr_in peer;
    socklen_t peer_len = sizeof(peer);
    getpeername(fd, (struct sockaddr *)&peer, &peer_len);
    uint32_t client_ip = ntohl(peer.sin_addr.s_addr);

    __atomic_fetch_add(&g_active_conns, 1, __ATOMIC_RELAXED);

    char recv_buf[RECV_BUFFER_SIZE];
    char send_buf[MAX_RESPONSE_SIZE];

    while (1) {
        ssize_t nbytes = recv(fd, recv_buf, sizeof(recv_buf) - 1, 0);
        if (nbytes <= 0) break;
        recv_buf[nbytes] = '\0';

        /* Start the request clock after we have bytes to parse. */
        struct timespec t_start;
        clock_gettime(CLOCK_MONOTONIC, &t_start);

        HTTPRequest  req;
        HTTPResponse res;
        if (http_parse_request(recv_buf, (int)nbytes, &req) < 0) break;

        int out_len = 0;

        /* ---- Rate limit check ---- */
        if (g_ratelimit_enabled && !ratelimit_check(&g_limiter, client_ip)) {
            memset(&res, 0, sizeof(res));
            res.status_code = 429;
            strncpy(res.status_text,  "Too Many Requests", sizeof(res.status_text)  - 1);
            strncpy(res.content_type, "text/plain",        sizeof(res.content_type) - 1);
            const char *body429 = "429 Too Many Requests";
            res.body_len    = (int)strlen(body429);
            memcpy(res.body, body429, (size_t)res.body_len);
            res.retry_after = 1;
            res.keep_alive  = 0;
            http_build_response(&res, send_buf, &out_len);
            send(fd, send_buf, out_len, MSG_NOSIGNAL);

            struct timespec t_end;
            clock_gettime(CLOCK_MONOTONIC, &t_end);
            long lat = (t_end.tv_sec  - t_start.tv_sec)  * 1000000L
                     + (t_end.tv_nsec - t_start.tv_nsec) / 1000L;
            __atomic_fetch_add(&g_requests_total, 1, __ATOMIC_RELAXED);
            logger_log(&g_logger, req.method, req.uri, 429, out_len, client_ip, lat);
            break; /* always close after 429 */
        }

        /* ---- Normal request ---- */
        router_dispatch(&g_router, &req, &res);

        if (http_build_response(&res, send_buf, &out_len) < 0) break;

        ssize_t total = 0;
        int     ok    = 1;
        while (total < out_len) {
            ssize_t n = send(fd, send_buf + total,
                             (size_t)(out_len - total), MSG_NOSIGNAL);
            if (n <= 0) { ok = 0; break; }
            total += n;
        }

        struct timespec t_end;
        clock_gettime(CLOCK_MONOTONIC, &t_end);
        long lat = (t_end.tv_sec  - t_start.tv_sec)  * 1000000L
                 + (t_end.tv_nsec - t_start.tv_nsec) / 1000L;
        __atomic_fetch_add(&g_requests_total, 1, __ATOMIC_RELAXED);
        logger_log(&g_logger, req.method, req.uri,
                   res.status_code, out_len, client_ip, lat);

        if (!ok || !res.keep_alive) break;
    }

    __atomic_fetch_sub(&g_active_conns, 1, __ATOMIC_RELAXED);
    close(fd);
}

/* ------------------------------------------------------------------ */
/*  Thread-pool backend                                                 */
/* ------------------------------------------------------------------ */

int threadpool_server_run(void) {
    ThreadPool pool;
    if (threadpool_create(&pool, handle_connection) != 0) {
        fprintf(stderr, "[CHESS] Failed to create thread pool\n");
        return 1;
    }

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) { perror("socket"); return 1; }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {
        .sin_family      = AF_INET,
        .sin_addr.s_addr = INADDR_ANY,
        .sin_port        = htons(DEFAULT_PORT),
    };

    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind"); close(server_fd); return 1;
    }
    if (listen(server_fd, MAX_CONNECTIONS) < 0) {
        perror("listen"); close(server_fd); return 1;
    }

    printf("[CHESS] mode=threadpool  listening on http://localhost:%d\n", DEFAULT_PORT);
    printf("[CHESS] Press Ctrl+C to stop.\n");

    while (g_running) {
        struct sockaddr_in client_addr;
        socklen_t          client_len = sizeof(client_addr);
        int client_fd = accept(server_fd, (struct sockaddr *)&client_addr, &client_len);
        if (client_fd < 0) {
            if (!g_running) break;
            perror("accept");
            continue;
        }
        if (threadpool_submit(&pool, client_fd) != 0) {
            fprintf(stderr, "[CHESS] Work queue full, dropping connection\n");
            close(client_fd);
        }
    }

    printf("\n[CHESS] Shutting down thread-pool server...\n");
    close(server_fd);
    threadpool_destroy(&pool);
    printf("[CHESS] Done.\n");
    return 0;
}

/* ------------------------------------------------------------------ */
/*  Entry point                                                         */
/* ------------------------------------------------------------------ */

int main(int argc, char *argv[]) {
    /* Parse CLI flags. */
    const char *mode = "threadpool";
    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], "--mode=", 7) == 0)
            mode = argv[i] + 7;
        else if (strcmp(argv[i], "--no-ratelimit") == 0)
            g_ratelimit_enabled = 0;
    }

    /* Shared signal setup — applies to both backends. */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigint_handler;
    sigaction(SIGINT, &sa, NULL);

    /*
     * Ignore SIGPIPE so send() to a closed socket returns -1/EPIPE instead
     * of killing the process.  Essential for keep-alive connections where
     * the client may disconnect between requests.
     */
    signal(SIGPIPE, SIG_IGN);

    /* Record server start time for the /metrics uptime counter. */
    g_start_time = time(NULL);
    g_mode_name  = mode;
    if (!g_ratelimit_enabled)
        printf("[CHESS] rate limiting disabled (--no-ratelimit)\n");

    /* Shared LRU cache — Phase 3. */
    cache_init();

    /* Phase 4: rate limiter + async logger. */
    ratelimit_init(&g_limiter);
    logger_init(&g_logger);

    /*
     * Virtual host configuration.
     *
     * Two vhosts are registered:
     *   localhost → ./static/      (the default; serves the CHESS demo page)
     *   api.local → ./api_static/  (simulate a separate API origin)
     *
     * Both share the same LRU cache (keys are full file paths, so they
     * can't collide).  The /metrics route is only on the default vhost.
     *
     * To test api.local:
     *   curl -H "Host: api.local" http://localhost:8080/
     */
    router_init(&g_router);
    router_add_vhost(&g_router, "localhost", "./static");
    router_add_vhost(&g_router, "api.local", "./api_static");
    router_add_route(&g_router, "localhost", "/metrics", handle_metrics);

    if (strcmp(mode, "threadpool") == 0) return threadpool_server_run();
    if (strcmp(mode, "epoll")      == 0) return epoll_server_run();

    fprintf(stderr,
            "[CHESS] Unknown mode '%s'. Use --mode=threadpool or --mode=epoll\n",
            mode);

    logger_destroy(&g_logger);
    ratelimit_destroy(&g_limiter);
    return 1;
}
