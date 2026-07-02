# CHESS — Makefile
# Usage:
#   make            build the server binary (./chess)
#   make clean      remove objects, binary, and log files
#   make bench      run the full benchmark suite (requires wrk)

CC      := gcc
CFLAGS  := -Wall -Wextra -pthread -O2 -Isrc
LDFLAGS := -lz          # zlib for gzip compression
TARGET  := chess

SRCS    := src/server.c       \
           src/epoll_server.c \
           src/http.c         \
           src/router.c       \
           src/cache.c        \
           src/compress.c     \
           src/threadpool.c   \
           src/ratelimit.c    \
           src/logger.c

OBJS    := $(SRCS:.c=.o)

# -------------------------------------------------------------------

.PHONY: all clean bench

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

src/%.o: src/%.c
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(OBJS) $(TARGET)
	rm -f logs/access.log logs/access.log.1

bench: $(TARGET)
	bash tests/bench.sh

# -------------------------------------------------------------------
# Header dependencies (keeps incremental builds correct)

src/server.o:       src/server.c       src/config.h src/http.h src/router.h src/cache.h src/ratelimit.h src/logger.h src/threadpool.h src/server.h src/epoll_server.h
src/epoll_server.o: src/epoll_server.c src/config.h src/http.h src/router.h src/epoll_server.h src/server.h src/ratelimit.h src/logger.h
src/http.o:         src/http.c         src/config.h src/http.h
src/router.o:       src/router.c       src/config.h src/http.h src/router.h src/cache.h src/compress.h
src/cache.o:        src/cache.c        src/config.h src/cache.h
src/compress.o:     src/compress.c     src/compress.h
src/threadpool.o:   src/threadpool.c   src/config.h src/threadpool.h
src/ratelimit.o:    src/ratelimit.c    src/config.h src/ratelimit.h
src/logger.o:       src/logger.c       src/config.h src/logger.h
