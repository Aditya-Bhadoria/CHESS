/*
 * epoll_server.h — Phase 2 epoll event-loop backend.
 *
 * Design overview
 * ---------------
 * Each connection is a non-blocking fd tracked by a Connection struct.
 * The structs live in a flat array indexed by fd number:
 *
 *   Connection conns[MAX_CONNECTIONS];   // conns[fd] is valid when fd < MAX_CONNECTIONS
 *
 * The event loop drives a per-connection state machine:
 *
 *   CONN_READING  ──recv loop──► full request ──► CONN_WRITING
 *        ▲                                              │
 *        │ keep-alive                        send loop  │
 *        └──────────────────────────────────────────────┘
 *                                                       │ Connection: close
 *                                                  CONN_CLOSING ──► close(fd)
 *
 * Edge-triggered (ET) vs level-triggered (LT) epoll
 * --------------------------------------------------
 * LT (default) fires an event repeatedly as long as data is available.
 * ET fires exactly once per state transition (empty→non-empty).
 *
 * ET is more efficient under high concurrency because epoll_wait() returns
 * far fewer events — each wakeup is meaningful, not repetitive.  The
 * trade-off: the application MUST drain the socket completely on each
 * notification (loop recv/send until EAGAIN), otherwise the fd will
 * never become "newly readable" again and data silently stalls.
 *
 * Phase 4 additions
 * -----------------
 * client_ip   — captured at accept time for rate limiting and logging.
 * req_start   — CLOCK_MONOTONIC timestamp set when \r\n\r\n is received;
 *               used in handle_write to compute end-to-end latency.
 * log_*       — request metadata stored in handle_read so handle_write
 *               can call logger_log() after the response is fully sent.
 */
#ifndef EPOLL_SERVER_H
#define EPOLL_SERVER_H

#include <stdint.h>   /* uint32_t      */
#include <time.h>     /* struct timespec */
#include "config.h"
#include "http.h"

/* ------------------------------------------------------------------ */
/*  Per-connection state machine                                        */
/* ------------------------------------------------------------------ */

typedef enum {
    CONN_READING,   /* still accumulating the request into recv_buf    */
    CONN_WRITING,   /* serialised response in send_buf, sending it out */
    CONN_CLOSING,   /* send complete (or error) — close on next pass   */
} ConnState;

typedef struct {
    int       fd;
    ConnState state;

    /* Receive side: accumulate bytes until \r\n\r\n is seen. */
    char recv_buf[RECV_BUFFER_SIZE];
    int  recv_len;

    /* Send side: serialised HTTP response waiting to be flushed. */
    char send_buf[MAX_RESPONSE_SIZE];
    int  send_len;
    int  send_offset;   /* bytes of send_buf already written */

    int  keep_alive;    /* mirrors HTTPResponse.keep_alive for this conn */

    /* Phase 4: client identity and per-request logging fields ---------- */
    uint32_t        client_ip;      /* IPv4 in host byte order             */
    struct timespec req_start;      /* CLOCK_MONOTONIC when \r\n\r\n seen  */
    char            log_method[8];  /* stored in handle_read for write-side logging */
    char            log_uri[64];    /* truncated URI                        */
    int             log_status;     /* HTTP status code of the response     */
    int             log_bytes;      /* total bytes serialised into send_buf */
} Connection;

/* ------------------------------------------------------------------ */

/*
 * Run the epoll event loop on DEFAULT_PORT.
 * Blocks until g_running == 0 (SIGINT).  Returns 0 on clean shutdown.
 */
int epoll_server_run(void);

#endif /* EPOLL_SERVER_H */
