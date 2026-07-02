# CHESS

**Concurrent Hybrid Event-driven Scalable Server**

CHESS is a from-scratch HTTP/1.1 server written in C, built phase by phase to demonstrate systems programming depth. It implements two distinct concurrency architectures — a fixed thread pool and a single-threaded edge-triggered epoll event loop — switchable at startup with a CLI flag, so both models can be benchmarked and compared under identical conditions. On top of that core it adds an LRU response cache with FNV-1a hashing, gzip compression via zlib, a token-bucket rate limiter, an asynchronous ring-buffer request logger, and name-based virtual host routing — all without any third-party frameworks.

---

## Quick start

```sh
make
./chess --mode=epoll                          # epoll event loop (recommended)
./chess --mode=threadpool                     # blocking thread pool
./chess --mode=epoll --no-ratelimit           # disable rate limiting (for benchmarks)
```

```sh
# Virtual host (Host header dispatch)
curl -H "Host: api.local" http://localhost:8080/

# Live metrics
curl http://localhost:8080/metrics

# Benchmark (requires wrk)
make bench
```

---

## Architecture

CHESS has two independently implemented backends that share the same router, cache, rate limiter, and logger. `main()` parses `--mode=` and dispatches to one; both call the same `router_dispatch()` on every request.

```
┌─────────────────────────────────────────────────────┐
│                      main()                         │
│  parse --mode=  ──►  cache_init()                   │
│                       ratelimit_init()               │
│                       logger_init()                  │
│                       router_add_vhost/route()       │
└────────────┬───────────────────────┬────────────────┘
             │                       │
    --mode=threadpool         --mode=epoll
             │                       │
┌────────────▼───────────┐  ┌────────▼────────────────┐
│   Thread-pool backend  │  │    Epoll backend         │
│                        │  │                          │
│  blocking accept()     │  │  epoll_create1(0)        │
│       │                │  │  listen_fd: O_NONBLOCK   │
│  threadpool_submit(fd) │  │  EPOLLIN | EPOLLET       │
│       │                │  │       │                  │
│  [8 worker threads]    │  │  epoll_wait() (100 ms)   │
│       │                │  │       │                  │
│  handle_connection()   │  │  ┌────▼─────────────┐   │
│    getpeername()       │  │  │ Connection state  │   │
│    ratelimit_check()   │  │  │ machine per fd   │   │
│    router_dispatch()   │  │  │                  │   │
│    http_build_resp()   │  │  │ CONN_READING      │   │
│    send() loop         │  │  │   recv() → EAGAIN │   │
│    logger_log()        │  │  │   ratelimit_check │   │
│    close(fd)           │  │  │   router_dispatch │   │
└────────────────────────┘  │  │   http_build_resp │   │
                            │  │      ↓            │   │
                            │  │ CONN_WRITING      │   │
                            │  │   send() → EAGAIN │   │
                            │  │   logger_log()    │   │
                            │  │      ↓            │   │
                            │  │ CONN_CLOSING      │   │
                            │  │   close(fd)       │   │
                            │  └───────────────────┘   │
                            └─────────────────────────-┘
```

### Why edge-triggered epoll?

Level-triggered (LT) epoll fires on every `epoll_wait` call as long as data is ready — many wakeups per active fd. Edge-triggered (ET) fires exactly **once** per state transition (empty → non-empty). Under 100 concurrent connections, ET means far fewer `epoll_wait` syscalls; each wakeup is meaningful work. The mandatory trade-off: every `EPOLLIN`/`EPOLLOUT` handler must loop `recv`/`send` until `EAGAIN`, or the fd stalls permanently.

---

## Features

| Feature | Detail |
|---|---|
| HTTP/1.1 parsing | Single-pass, pointer-walking, zero heap allocation |
| Keep-alive | Per-connection; respects `Connection` header; 30 s `SO_RCVTIMEO` |
| Static file serving | Served from configurable root per virtual host |
| Path safety | Rejects any URI containing `..` |
| MIME types | html, css, js, json, png, jpg, ico, txt |
| Thread pool | 8 fixed workers, circular fd queue, pthread mutex + condvar |
| ET epoll | `EPOLLIN\|EPOLLET`; drains socket to `EAGAIN` on every event |
| LRU cache | FNV-1a hash table (open addressing) + doubly-linked list; 128 slots; 60 s TTL |
| Gzip compression | zlib `deflateInit2` with gzip wrapper; stored in cache regardless of client capability |
| Rate limiting | Token bucket per IP: 100-token burst, 10 tokens/sec steady-state; HTTP 429 + `Retry-After: 1` |
| Async logging | MPSC ring buffer (4096 entries); background thread drains to `logs/access.log`; rotates at 10 MB; never blocks request handlers |
| Virtual hosts | `Host` header dispatch; each vhost has its own static root and route table |
| `/metrics` endpoint | Plaintext live stats: uptime, req/sec, cache hit rate, rate-limited count, dropped logs |
| Clean shutdown | SIGINT drains in-flight requests, flushes log, joins threads |
| `--no-ratelimit` | Disables the token bucket (use for throughput benchmarks from a single test IP) |

---

## Benchmark results

Environment: Linux WSL2, wrk 4 threads, 100 connections, 10 s, `./chess --no-ratelimit`

| Configuration | Req/sec | Avg latency | Notes |
|---|---|---|---|
| Phase 1 `--mode=threadpool` | 56,397 | 116 µs | 10 dropped conns (queue saturated) |
| Phase 2 `--mode=epoll` | 66,381 | 1.54 ms | Zero errors; zero dropped connections |
| Phase 2 `--mode=epoll`, disk-only | 5,345 | 18.6 ms | Cache disabled; 4 syscalls/request |
| **Phase 3 `--mode=epoll` + LRU + gzip** | **59,659** | **1.68 ms** | **11× over disk; zero disk I/O after warmup** |
| Phase 5 `--mode=epoll` + full stack | 61,246 | 1.67 ms | Async logger overhead ≈ 0 |

### The 11× cache effect

Without the cache every `GET /index.html` requires four syscalls: `open`, `fstat`, `read`, `close`. Under wrk with 100 connections these disk syscalls become the bottleneck at 5,345 req/sec.

After the first request warms the cache, `cache_get()` replaces all four with a mutex lock and a `memcpy`. Throughput jumps to 59,659 req/sec — an 11× improvement — and disk I/O drops to zero for the remainder of the run.

### The "always compress at insert" strategy

The cache stores the **gzip-compressed** bytes regardless of whether the first client that triggered the cache miss could accept gzip. This means every subsequent gzip-capable client gets a cache hit with compressed data, and non-gzip clients get the raw bytes from disk (a cold miss) once and then also cache-hit. One disk read warms the cache for everyone.

Compression ratios on the demo assets: `index.html` 1,113 B → 458 B (−58%); `style.css` 1,825 B → 711 B (−61%).

### Rate limiting note

Under `wrk -c100` all 100 connections originate from `127.0.0.1`, sharing one token bucket. The 100-token burst is exhausted almost immediately and the server correctly returns 429 for subsequent requests. Use `--no-ratelimit` for throughput benchmarks; use the default (rate limiting on) for the smoke test that verifies the 429 behaviour.

---

## How to build and run

```sh
make                                # compile everything → ./chess
make clean                          # remove objects, binary, and log files
make bench                          # run tests/bench.sh (requires wrk)
```

```sh
# Start in epoll mode (recommended)
./chess --mode=epoll

# Start in thread-pool mode
./chess --mode=threadpool

# Disable rate limiting (for benchmarks or development)
./chess --mode=epoll --no-ratelimit
```

```sh
# Static file from default vhost (localhost → ./static/)
curl http://localhost:8080/

# Static file from second vhost (api.local → ./api_static/)
curl -H "Host: api.local" http://localhost:8080/

# Live metrics
curl http://localhost:8080/metrics

# Verify gzip
curl -H "Accept-Encoding: gzip" http://localhost:8080/ | file -

# Rate limit smoke test (200 rapid requests → ~100 x 200, ~100 x 429)
for i in $(seq 200); do curl -s -o /dev/null -w "%{http_code}\n" http://localhost:8080/; done | sort | uniq -c
```

---

## Adding a route

In `server.c`, after `router_add_vhost()`:

```c
static void handle_health(HTTPRequest *req, HTTPResponse *res) {
    (void)req;
    res->status_code = 200;
    strcpy(res->status_text,  "OK");
    strcpy(res->content_type, "application/json");
    const char *body = "{\"status\":\"ok\"}";
    res->body_len = (int)strlen(body);
    memcpy(res->body, body, (size_t)res->body_len);
}

// in main(), after router_add_vhost():
router_add_route(&g_router, "localhost", "/health", handle_health);
```

---

## Directory layout

```
CHESS/
├── src/
│   ├── config.h          compile-time constants (ports, limits, rates)
│   ├── http.h / .c       HTTP/1.1 parser + response serialiser
│   ├── router.h / .c     virtual host dispatch, URI routing, static handler
│   ├── cache.h / .c      LRU response cache (FNV-1a hash + DLL)
│   ├── compress.h / .c   gzip via zlib
│   ├── ratelimit.h / .c  token-bucket rate limiter (per client IP)
│   ├── logger.h / .c     async MPSC ring-buffer logger
│   ├── threadpool.h / .c fixed thread pool (Phase 1 backend)
│   ├── epoll_server.h/.c epoll event loop + connection state machine (Phase 2)
│   └── server.h / .c     main(), shared globals, CLI dispatch
├── static/               default vhost files (index.html, style.css)
├── api_static/           api.local vhost files (index.html)
├── logs/                 access.log written here at runtime
├── tests/
│   └── bench.sh          wrk benchmark + Phase 4 smoke tests
└── Makefile
```

---

## Roadmap

| Phase | Status | What was built |
|---|---|---|
| 1 | ✅ | HTTP/1.1 parsing, thread pool, static file serving |
| 2 | ✅ | Edge-triggered epoll, connection state machine, `--mode=` flag |
| 3 | ✅ | LRU response cache (FNV-1a + DLL), gzip compression via zlib |
| 4 | ✅ | Token-bucket rate limiting, async ring-buffer logger, virtual hosts, `/metrics` |
| 5 | ✅ | `--no-ratelimit` flag, clean README, `make bench` target |
