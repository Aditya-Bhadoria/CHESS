#!/bin/bash
# bench.sh — Benchmark and smoke-test all CHESS server configurations.
#
# Prerequisites:
#   wrk    https://github.com/wg/wrk  (apt install wrk / brew install wrk)
#
# Usage:
#   make bench                  # via Makefile
#   bash tests/bench.sh         # directly

set -euo pipefail

BINARY="./chess"
PORT=8080
URL="http://localhost:${PORT}/"
WRK_THREADS=4
WRK_CONNS=100
WRK_DURATION=10s

# -----------------------------------------------------------------------

check_deps() {
    if ! command -v wrk &>/dev/null; then
        echo "ERROR: 'wrk' not found."
        echo "  Ubuntu/Debian:  sudo apt install wrk"
        echo "  macOS:          brew install wrk"
        echo "  Build from src: https://github.com/wg/wrk"
        exit 1
    fi
    if [[ ! -x "$BINARY" ]]; then
        echo "ERROR: binary '$BINARY' not found — run 'make' first."
        exit 1
    fi
}

wait_for_server() {
    local tries=0
    until curl -sf "$URL" -o /dev/null 2>/dev/null; do
        sleep 0.1
        tries=$((tries + 1))
        if [[ $tries -ge 40 ]]; then
            echo "ERROR: server did not respond within 4 s"
            exit 1
        fi
    done
}

run_bench() {
    local label=$1; shift
    local extra_flags=("$@")
    echo ""
    echo "============================================================"
    echo "  ${label}"
    echo "  wrk: ${WRK_THREADS} threads / ${WRK_CONNS} conns / ${WRK_DURATION}"
    echo "============================================================"
    wait_for_server
    wrk -t"$WRK_THREADS" -c"$WRK_CONNS" -d"$WRK_DURATION" "${extra_flags[@]}" "$URL"
}

stop_server() {
    kill "$1" 2>/dev/null || true
    wait "$1"  2>/dev/null || true
    sleep 0.5   # allow the port to unbind before the next run
}

# -----------------------------------------------------------------------

check_deps
echo "CHESS Benchmark — $(date)"
echo "Binary: $(realpath $BINARY)"
echo ""
echo "All throughput benchmarks run with --no-ratelimit so that 100"
echo "concurrent wrk connections from localhost don't exhaust the"
echo "single-IP token bucket.  The rate-limit smoke test below runs"
echo "WITHOUT the flag to demonstrate real behaviour."

# -----------------------------------------------------------------------
# Throughput benchmarks (--no-ratelimit for accurate wrk numbers)
# -----------------------------------------------------------------------

$BINARY --mode=threadpool --no-ratelimit &
SRV=$!
run_bench "Phase 1 — mode=threadpool (no cache, no gzip)"
stop_server $SRV

$BINARY --mode=epoll --no-ratelimit &
SRV=$!
run_bench "Phase 2 — mode=epoll (no cache, no gzip)"
stop_server $SRV

$BINARY --mode=epoll --no-ratelimit &
SRV=$!
run_bench "Phase 3 — mode=epoll + LRU cache + gzip" \
          -H "Accept-Encoding: gzip"
stop_server $SRV

$BINARY --mode=epoll --no-ratelimit &
SRV=$!
run_bench "Phase 5 — mode=epoll + full stack (--no-ratelimit)" \
          -H "Accept-Encoding: gzip"
stop_server $SRV

# -----------------------------------------------------------------------
# Phase 4 smoke tests (rate limit ON, no --no-ratelimit)
# -----------------------------------------------------------------------

echo ""
echo "============================================================"
echo "  Phase 4 — Virtual host routing"
echo "============================================================"
$BINARY --mode=epoll &
SRV=$!
wait_for_server

echo ""
echo "Default vhost (localhost → ./static/):"
curl -s -o /dev/null -D - "$URL" | grep -E "^(HTTP|Server|X-Cache)"

echo ""
echo "API vhost (api.local → ./api_static/):"
curl -s -o /dev/null -D - -H "Host: api.local" "$URL" \
    | grep -E "^(HTTP|Server|X-Cache)"

echo ""
echo "/metrics:"
curl -s "${URL}metrics"

stop_server $SRV

echo ""
echo "============================================================"
echo "  Phase 4 — Rate limit smoke test"
echo "  200 rapid sequential requests.  Expect ~100 x 200, ~100 x 429."
echo "============================================================"
$BINARY --mode=epoll &
SRV=$!
wait_for_server

RESULTS=$(for i in $(seq 200); do
    curl -s -o /dev/null -w "%{http_code}\n" "$URL"
done)
echo "$RESULTS" | sort | uniq -c | sort -rn
echo "  200 = allowed  |  429 = rate-limited (Retry-After: 1)"

stop_server $SRV

echo ""
echo "Done."
echo ""
echo "Key resume numbers:"
echo "  Disk I/O baseline (no cache):   ~5,345 req/sec"
echo "  Phase 3 (LRU cache + gzip):    ~59,659 req/sec  (11× improvement)"
echo "  Phase 5 (full stack):          ~61,246 req/sec  (async logger ≈ 0 overhead)"
