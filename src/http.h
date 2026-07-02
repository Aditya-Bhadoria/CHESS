/*
 * http.h — HTTP/1.1 request parsing and response serialisation.
 *
 * Workflow:
 *   1. recv() raw bytes into a buffer.
 *   2. http_parse_request()  → fills HTTPRequest.
 *   3. Application builds an HTTPResponse.
 *   4. http_build_response() → serialises it into a send buffer.
 */
#ifndef HTTP_H
#define HTTP_H

#include "config.h"

/* ------------------------------------------------------------------ */
/*  Data structures                                                     */
/* ------------------------------------------------------------------ */

typedef struct {
    char method[8];                         /* GET, POST, PUT, …          */
    char uri[MAX_URI_LENGTH];               /* /path?query                */
    char version[16];                       /* HTTP/1.1                   */
    char headers[MAX_HEADERS][2][256];      /* [i][0]=key, [i][1]=value   */
    int  header_count;
    char body[4096];
    int  body_len;
    char host[256];                         /* extracted from Host header  */
} HTTPRequest;

typedef struct {
    int  status_code;                       /* 200, 404, 500, …           */
    char status_text[64];                   /* "OK", "Not Found", …       */
    char content_type[64];                  /* "text/html; charset=utf-8" */
    char body[65536];
    int  body_len;
    int  keep_alive;                        /* 1 = send Connection: keep-alive */

    /* Phase 3: response decoration — zero-initialised by router_dispatch */
    int  is_gzip;     /* 1 → emit Content-Encoding: gzip + Vary: Accept-Encoding */
    char x_cache[8];  /* "HIT" or "MISS" → emit X-Cache header; "" → omit        */

    /* Phase 4: rate-limiting signal */
    int  retry_after; /* > 0 → emit Retry-After: N (used in 429 Too Many Requests) */
} HTTPResponse;

/* ------------------------------------------------------------------ */
/*  Functions                                                           */
/* ------------------------------------------------------------------ */

/*
 * Parse a raw HTTP request buffer into req.
 * buf must be NUL-terminated (recv_buf[nbytes] = '\0').
 * Returns 0 on success, -1 if the request is malformed.
 */
int http_parse_request(const char *buf, int len, HTTPRequest *req);

/*
 * Serialise res into out_buf.
 * out_buf must be at least MAX_RESPONSE_SIZE bytes.
 * Sets *out_len to the number of bytes written.
 * Returns 0 on success, -1 on error.
 */
int http_build_response(const HTTPResponse *res, char *out_buf, int *out_len);

#endif /* HTTP_H */
