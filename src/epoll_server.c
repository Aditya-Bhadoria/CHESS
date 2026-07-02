/*
 * epoll_server.c — Edge-triggered epoll event loop (Phase 2 backend).
 *
 * The event loop is single-threaded.  All I/O is non-blocking; the kernel
 * notifies us via epoll when a fd is ready, and we do as much work as
 * possible without blocking before returning to epoll_wait().
 *
 * Concurrency model vs thread-pool model
 * ---------------------------------------
 * Thread-pool (Phase 1): one thread blocks on each connection.  Simple,
 * but 8 threads == 8 concurrent connections max before queuing.
 *
 * epoll (Phase 2): one thread handles thousands of connections by never
 * blocking.  Throughput is higher; latency for CPU-bound work can be
 * worse because there's no parallelism.  For I/O-bound workloads (static
 * file serving, proxying) epoll wins clearly.
 *
 * ET drain requirement (see epoll_server.h for the full explanation):
 * Every EPOLLIN/EPOLLOUT handler loops until recv/send returns EAGAIN.
 * Failing to drain means the fd won't fire again, causing a stall.
 *
 * Phase 4 additions
 * -----------------
 * - client_ip recorded at accept time for rate limiting and logging.
 * - g_active_conns incremented on accept, decremented on close.
 * - handle_read: checks ratelimit_check() after parsing; stores log fields.
 * - handle_write: computes latency from req_start; calls logger_log().
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "config.h"
#include "http.h"
#include "router.h"
#include "epoll_server.h"
#include "server.h"   /* g_running, g_router, g_limiter, g_logger, g_active_conns … */

/* ------------------------------------------------------------------ */
/*  Connection table                                                    */
/* ------------------------------------------------------------------ */

/*
 * Flat array indexed by fd.  Since the kernel assigns the lowest
 * available fd, active fds cluster near zero.  MAX_CONNECTIONS matches
 * the typical per-process fd limit (ulimit -n), so this is safe in
 * practice; we bounds-check every accepted fd before indexing.
 *
 * Memory note: each Connection is ~75 KB; 1024 entries = ~75 MB in BSS.
 * BSS is demand-paged on Linux, so only pages for active connections are
 * ever faulted in.  A production server would use a pool allocator.
 */
static Connection conns[MAX_CONNECTIONS];

/* ------------------------------------------------------------------ */
/*  Helpers                                                             */
/* ------------------------------------------------------------------ */

static void set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) flags = 0;
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

/*
 * Remove fd from epoll, close it, and zero its Connection slot.
 * Also decrements g_active_conns so the /metrics counter stays accurate.
 */
static void close_conn(int epfd, Connection *conn) {
    epoll_ctl(epfd, EPOLL_CTL_DEL, conn->fd, NULL);
    close(conn->fd);
    __atomic_fetch_sub(&g_active_conns, 1, __ATOMIC_RELAXED);
    memset(conn, 0, sizeof(*conn));
    conn->fd = -1;
}

/* ------------------------------------------------------------------ */
/*  Accept all pending connections (ET: must loop until EAGAIN)         */
/* ------------------------------------------------------------------ */

static void accept_connections(int epfd, int listen_fd) {
    while (1) {
        struct sockaddr_in addr;
        socklen_t len = sizeof(addr);

        int cfd = accept(listen_fd, (struct sockaddr *)&addr, &len);
        if (cfd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            perror("accept");
            break;
        }

        if (cfd >= MAX_CONNECTIONS) {
            fprintf(stderr, "[CHESS] fd %d >= MAX_CONNECTIONS (%d), dropping\n",
                    cfd, MAX_CONNECTIONS);
            close(cfd);
            continue;
        }

        set_nonblocking(cfd);

        Connection *conn = &conns[cfd];
        memset(conn, 0, sizeof(*conn));
        conn->fd        = cfd;
        conn->state     = CONN_READING;
        conn->client_ip = ntohl(addr.sin_addr.s_addr); /* Phase 4: for rate limit + log */

        struct epoll_event ev = {
            .events  = EPOLLIN | EPOLLET,
            .data.fd = cfd,
        };
        if (epoll_ctl(epfd, EPOLL_CTL_ADD, cfd, &ev) < 0) {
            perror("epoll_ctl ADD");
            close(cfd);
            conn->fd = -1;
            continue;
        }

        /* Count this connection for the /metrics endpoint. */
        __atomic_fetch_add(&g_active_conns, 1, __ATOMIC_RELAXED);
    }
}

/* ------------------------------------------------------------------ */
/*  EPOLLIN handler — accumulate request, then build response           */
/* ------------------------------------------------------------------ */

static void handle_read(int epfd, Connection *conn) {
    /*
     * ET rule: loop recv() until EAGAIN to drain the socket completely.
     * If we stop early, the fd won't fire EPOLLIN again for the bytes
     * we left behind.
     */
    while (1) {
        int space = RECV_BUFFER_SIZE - conn->recv_len - 1;
        if (space <= 0) {
            conn->state = CONN_CLOSING;
            return;
        }

        ssize_t n = recv(conn->fd, conn->recv_buf + conn->recv_len,
                         (size_t)space, 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            conn->state = CONN_CLOSING;
            return;
        }
        if (n == 0) {
            conn->state = CONN_CLOSING;
            return;
        }
        conn->recv_len += (int)n;
    }

    conn->recv_buf[conn->recv_len] = '\0';
    if (!strstr(conn->recv_buf, "\r\n\r\n")) return;

    /*
     * A complete request is in recv_buf.  Record the receipt timestamp
     * now — handle_write will compute end-to-end latency from this.
     */
    clock_gettime(CLOCK_MONOTONIC, &conn->req_start);

    HTTPRequest  req;
    HTTPResponse res;
    if (http_parse_request(conn->recv_buf, conn->recv_len, &req) < 0) {
        conn->state = CONN_CLOSING;
        return;
    }

    /* ---- Phase 4: rate limit check ---- */
    if (g_ratelimit_enabled && !ratelimit_check(&g_limiter, conn->client_ip)) {
        /*
         * Bucket is empty — build a 429 response directly into send_buf.
         * Set keep_alive = 0 so the connection closes after sending.
         */
        memset(&res, 0, sizeof(res));
        res.status_code = 429;
        strncpy(res.status_text,  "Too Many Requests", sizeof(res.status_text)  - 1);
        strncpy(res.content_type, "text/plain",        sizeof(res.content_type) - 1);
        const char *body429 = "429 Too Many Requests";
        res.body_len    = (int)strlen(body429);
        memcpy(res.body, body429, (size_t)res.body_len);
        res.retry_after = 1;
        res.keep_alive  = 0;

        conn->send_len    = 0;
        conn->send_offset = 0;
        if (http_build_response(&res, conn->send_buf, &conn->send_len) < 0) {
            conn->state = CONN_CLOSING;
            return;
        }
        conn->keep_alive  = 0;
        conn->log_status  = 429;
        conn->log_bytes   = conn->send_len;
        memcpy(conn->log_method, req.method, sizeof(conn->log_method) - 1);
        conn->log_method[sizeof(conn->log_method) - 1] = '\0';
        memcpy(conn->log_uri, req.uri, sizeof(conn->log_uri) - 1);
        conn->log_uri[sizeof(conn->log_uri) - 1] = '\0';
        conn->state = CONN_WRITING;

        struct epoll_event ev = { .events = EPOLLOUT | EPOLLET, .data.fd = conn->fd };
        epoll_ctl(epfd, EPOLL_CTL_MOD, conn->fd, &ev);
        return;
    }

    /* ---- Normal dispatch ---- */
    router_dispatch(&g_router, &req, &res);

    conn->send_len    = 0;
    conn->send_offset = 0;
    if (http_build_response(&res, conn->send_buf, &conn->send_len) < 0) {
        conn->state = CONN_CLOSING;
        return;
    }
    conn->keep_alive  = res.keep_alive;
    conn->log_status  = res.status_code;
    conn->log_bytes   = conn->send_len;
    memcpy(conn->log_method, req.method, sizeof(conn->log_method) - 1);
    conn->log_method[sizeof(conn->log_method) - 1] = '\0';
    memcpy(conn->log_uri, req.uri, sizeof(conn->log_uri) - 1);
    conn->log_uri[sizeof(conn->log_uri) - 1] = '\0';
    conn->state = CONN_WRITING;

    struct epoll_event ev = {
        .events  = EPOLLOUT | EPOLLET,
        .data.fd = conn->fd,
    };
    epoll_ctl(epfd, EPOLL_CTL_MOD, conn->fd, &ev);
}

/* ------------------------------------------------------------------ */
/*  EPOLLOUT handler — flush the send buffer                           */
/* ------------------------------------------------------------------ */

static void handle_write(int epfd, Connection *conn) {
    /*
     * ET rule: loop send() until EAGAIN or the buffer is fully flushed.
     * Partial sends happen when the kernel's socket send buffer is full
     * (e.g., slow client, large response); we track the offset and
     * resume on the next EPOLLOUT event.
     */
    while (conn->send_offset < conn->send_len) {
        ssize_t n = send(conn->fd,
                         conn->send_buf + conn->send_offset,
                         (size_t)(conn->send_len - conn->send_offset),
                         MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            conn->state = CONN_CLOSING;
            return;
        }
        conn->send_offset += (int)n;
    }

    /* Full response sent — log the completed request. */
    struct timespec t_now;
    clock_gettime(CLOCK_MONOTONIC, &t_now);
    long lat = (t_now.tv_sec  - conn->req_start.tv_sec)  * 1000000L
             + (t_now.tv_nsec - conn->req_start.tv_nsec) / 1000L;
    __atomic_fetch_add(&g_requests_total, 1, __ATOMIC_RELAXED);
    logger_log(&g_logger,
               conn->log_method, conn->log_uri,
               conn->log_status, conn->log_bytes,
               conn->client_ip, lat);

    if (conn->keep_alive) {
        /* Reset for the next request on this persistent connection. */
        conn->recv_len    = 0;
        conn->send_len    = 0;
        conn->send_offset = 0;
        conn->state       = CONN_READING;

        struct epoll_event ev = {
            .events  = EPOLLIN | EPOLLET,
            .data.fd = conn->fd,
        };
        epoll_ctl(epfd, EPOLL_CTL_MOD, conn->fd, &ev);
    } else {
        conn->state = CONN_CLOSING;
    }
}

/* ------------------------------------------------------------------ */
/*  Event loop                                                          */
/* ------------------------------------------------------------------ */

int epoll_server_run(void) {
    int epfd = epoll_create1(0);
    if (epfd < 0) { perror("epoll_create1"); return 1; }

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) { perror("socket"); close(epfd); return 1; }

    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    set_nonblocking(listen_fd);

    struct sockaddr_in addr = {
        .sin_family      = AF_INET,
        .sin_addr.s_addr = INADDR_ANY,
        .sin_port        = htons(DEFAULT_PORT),
    };

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind"); close(listen_fd); close(epfd); return 1;
    }
    if (listen(listen_fd, MAX_CONNECTIONS) < 0) {
        perror("listen"); close(listen_fd); close(epfd); return 1;
    }

    for (int i = 0; i < MAX_CONNECTIONS; i++) conns[i].fd = -1;

    struct epoll_event ev = {
        .events  = EPOLLIN | EPOLLET,
        .data.fd = listen_fd,
    };
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, listen_fd, &ev) < 0) {
        perror("epoll_ctl ADD listen"); close(listen_fd); close(epfd); return 1;
    }

    printf("[CHESS] mode=epoll  listening on http://localhost:%d\n", DEFAULT_PORT);
    printf("[CHESS] Press Ctrl+C to stop.\n");

    struct epoll_event events[MAX_EVENTS];

    while (g_running) {
        int nev = epoll_wait(epfd, events, MAX_EVENTS, 100);
        if (nev < 0) {
            if (errno == EINTR) continue;
            perror("epoll_wait");
            break;
        }

        for (int i = 0; i < nev; i++) {
            int fd = events[i].data.fd;

            if (fd == listen_fd) {
                accept_connections(epfd, listen_fd);
                continue;
            }

            if (fd < 0 || fd >= MAX_CONNECTIONS || conns[fd].fd < 0) continue;

            Connection *conn = &conns[fd];

            if (events[i].events & (EPOLLERR | EPOLLHUP)) {
                close_conn(epfd, conn);
                continue;
            }

            if (events[i].events & EPOLLIN)  handle_read(epfd, conn);
            if (events[i].events & EPOLLOUT) handle_write(epfd, conn);

            if (conn->fd >= 0 && conn->state == CONN_CLOSING)
                close_conn(epfd, conn);
        }
    }

    printf("\n[CHESS] Shutting down epoll server...\n");
    for (int i = 0; i < MAX_CONNECTIONS; i++) {
        if (conns[i].fd >= 0) close(conns[i].fd);
    }
    close(listen_fd);
    close(epfd);

    /* Flush the logger now that no more requests can arrive. */
    logger_destroy(&g_logger);
    ratelimit_destroy(&g_limiter);

    printf("[CHESS] Done.\n");
    return 0;
}
