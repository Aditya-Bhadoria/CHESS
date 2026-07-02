/*
 * http.c — HTTP/1.1 request parser and response serialiser.
 *
 * Parsing strategy (single-pass, no malloc):
 *   - Walk a pointer through the buffer locating \r\n boundaries.
 *   - Copy fields directly into the fixed-size HTTPRequest struct.
 *   - Everything stays on the stack; no heap allocation needed.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include "http.h"

/* Lowercase s in-place. */
static void str_tolower(char *s) {
    for (; *s; s++)
        *s = (char)tolower((unsigned char)*s);
}

/* ------------------------------------------------------------------ */

int http_parse_request(const char *buf, int len, HTTPRequest *req) {
    if (!buf || len <= 0 || !req) return -1;
    memset(req, 0, sizeof(*req));

    const char *p   = buf;
    const char *end = buf + len;

    /* ---- Request line: METHOD SP URI SP VERSION CRLF ---- */

    const char *line_end = strstr(p, "\r\n");
    if (!line_end || line_end >= end) return -1;

    /* Method */
    const char *sp = memchr(p, ' ', (size_t)(line_end - p));
    if (!sp) return -1;
    int flen = (int)(sp - p);
    if (flen <= 0 || flen >= (int)sizeof(req->method)) return -1;
    memcpy(req->method, p, (size_t)flen);
    req->method[flen] = '\0';
    p = sp + 1;

    /* URI */
    sp = memchr(p, ' ', (size_t)(line_end - p));
    if (!sp) return -1;
    flen = (int)(sp - p);
    if (flen <= 0 || flen >= MAX_URI_LENGTH) return -1;
    memcpy(req->uri, p, (size_t)flen);
    req->uri[flen] = '\0';
    p = sp + 1;

    /* Version */
    flen = (int)(line_end - p);
    if (flen <= 0 || flen >= (int)sizeof(req->version)) return -1;
    memcpy(req->version, p, (size_t)flen);
    req->version[flen] = '\0';
    p = line_end + 2;  /* skip CRLF */

    /* ---- Headers: Key ":" SP Value CRLF, terminated by bare CRLF ---- */

    int content_length = 0;

    while (p < end) {
        line_end = strstr(p, "\r\n");
        if (!line_end || line_end >= end) break;

        if (line_end == p) {
            /* Blank line — end of headers */
            p = line_end + 2;
            break;
        }

        if (req->header_count < MAX_HEADERS) {
            const char *colon = memchr(p, ':', (size_t)(line_end - p));
            if (colon && colon < line_end) {
                /* Key */
                int klen = (int)(colon - p);
                if (klen >= 256) klen = 255;
                memcpy(req->headers[req->header_count][0], p, (size_t)klen);
                req->headers[req->header_count][0][klen] = '\0';

                /* Value — skip leading whitespace */
                const char *val = colon + 1;
                while (val < line_end && (*val == ' ' || *val == '\t')) val++;
                int vlen = (int)(line_end - val);
                if (vlen >= 256) vlen = 255;
                memcpy(req->headers[req->header_count][1], val, (size_t)vlen);
                req->headers[req->header_count][1][vlen] = '\0';

                /* Extract well-known headers while we have them lowercased */
                char key_lc[256];
                memcpy(key_lc, req->headers[req->header_count][0], (size_t)klen + 1);
                str_tolower(key_lc);

                if (strcmp(key_lc, "host") == 0) {
                    strncpy(req->host,
                            req->headers[req->header_count][1],
                            sizeof(req->host) - 1);
                } else if (strcmp(key_lc, "content-length") == 0) {
                    content_length = atoi(req->headers[req->header_count][1]);
                }

                req->header_count++;
            }
        }

        p = line_end + 2;
    }

    /* ---- Body (if Content-Length was present) ---- */

    if (content_length > 0 && p < end) {
        int available = (int)(end - p);
        req->body_len = (content_length < available) ? content_length : available;
        if (req->body_len > (int)sizeof(req->body) - 1)
            req->body_len = (int)sizeof(req->body) - 1;
        memcpy(req->body, p, (size_t)req->body_len);
        req->body[req->body_len] = '\0';
    }

    return 0;
}

/* ------------------------------------------------------------------ */

int http_build_response(const HTTPResponse *res, char *out_buf, int *out_len) {
    if (!res || !out_buf || !out_len) return -1;

    /*
     * Build optional headers into a small scratch buffer so the main
     * snprintf stays clean.  Each optional header ends with \r\n; the
     * main format string appends the final blank \r\n.
     */
    char opt[256];
    int  opt_len = 0;
    opt[0] = '\0';

    if (res->is_gzip)
        opt_len += snprintf(opt + opt_len, sizeof(opt) - (size_t)opt_len,
                            "Content-Encoding: gzip\r\n"
                            "Vary: Accept-Encoding\r\n");

    if (res->status_code == 200)
        opt_len += snprintf(opt + opt_len, sizeof(opt) - (size_t)opt_len,
                            "Cache-Control: max-age=%d\r\n",
                            CACHE_DEFAULT_MAX_AGE);

    if (res->x_cache[0])
        opt_len += snprintf(opt + opt_len, sizeof(opt) - (size_t)opt_len,
                            "X-Cache: %s\r\n", res->x_cache);

    if (res->retry_after > 0)
        opt_len += snprintf(opt + opt_len, sizeof(opt) - (size_t)opt_len,
                            "Retry-After: %d\r\n", res->retry_after);

    /* Fixed headers + optional block, terminated by the blank line. */
    char hdr[1024];
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Server: CHESS/1.0\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %d\r\n"
        "Connection: %s\r\n"
        "%s"   /* optional headers (Content-Encoding, Cache-Control, X-Cache) */
        "\r\n",
        res->status_code,
        res->status_text,
        res->content_type[0] ? res->content_type : "text/plain",
        res->body_len,
        res->keep_alive ? "keep-alive" : "close",
        opt
    );

    if (hlen < 0 || hlen >= (int)sizeof(hdr)) return -1;

    memcpy(out_buf, hdr, (size_t)hlen);
    if (res->body_len > 0)
        memcpy(out_buf + hlen, res->body, (size_t)res->body_len);

    *out_len = hlen + res->body_len;
    return 0;
}
