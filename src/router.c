/*
 * router.c — URI routing, virtual hosts, static file serving, cache, gzip.
 *
 * Virtual host dispatch flow
 * --------------------------
 * 1. Strip port from Host header ("localhost:8080" → "localhost").
 * 2. Find the matching VirtualHost by hostname; fall back to vhosts[0].
 * 3. Set tl_static_root (thread-local) to that vhost's static_root.
 * 4. Exact-match the URI against vhost->routes[]; call the handler if found.
 * 5. Fall back to handle_static_file(), which reads tl_static_root instead
 *    of the compile-time STATIC_ROOT — the only change from Phase 1/2/3.
 *
 * Cache key
 * ---------
 * The cache key is the full filesystem path (static_root + uri) rather than
 * just the URI.  This prevents collisions between vhosts that serve different
 * files at the same URI (e.g. localhost/index.html ≠ api.local/index.html).
 *
 * Phase 3 cache+gzip logic is unchanged; only the key and the root path
 * source (tl_static_root vs STATIC_ROOT) differ.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include "router.h"
#include "cache.h"
#include "compress.h"
#include "config.h"

/* ------------------------------------------------------------------ */
/*  Thread-local static root                                            */
/* ------------------------------------------------------------------ */

/*
 * router_dispatch() sets this to the matched vhost's static_root before
 * calling any handler.  handle_static_file() reads it instead of the
 * compile-time constant.  __thread means each pthread worker has its own
 * copy — no race between workers serving different vhosts simultaneously.
 */
static __thread const char *tl_static_root = STATIC_ROOT;

/* ------------------------------------------------------------------ */
/*  MIME type table                                                      */
/* ------------------------------------------------------------------ */

static const struct { const char *ext; const char *mime; } MIME_TYPES[] = {
    { ".html", "text/html; charset=utf-8"  },
    { ".css",  "text/css"                  },
    { ".js",   "application/javascript"    },
    { ".json", "application/json"          },
    { ".png",  "image/png"                 },
    { ".jpg",  "image/jpeg"                },
    { ".jpeg", "image/jpeg"                },
    { ".ico",  "image/x-icon"              },
    { ".txt",  "text/plain; charset=utf-8" },
    { NULL, NULL }
};

static const char *get_mime_type(const char *path) {
    const char *dot = strrchr(path, '.');
    if (!dot) return "application/octet-stream";
    for (int i = 0; MIME_TYPES[i].ext; i++)
        if (strcmp(dot, MIME_TYPES[i].ext) == 0)
            return MIME_TYPES[i].mime;
    return "application/octet-stream";
}

/* ------------------------------------------------------------------ */
/*  Helpers                                                              */
/* ------------------------------------------------------------------ */

static int uri_is_safe(const char *uri) {
    return strstr(uri, "..") == NULL;
}

static int accepts_gzip(const HTTPRequest *req) {
    for (int i = 0; i < req->header_count; i++) {
        char key_lc[256];
        strncpy(key_lc, req->headers[i][0], sizeof(key_lc) - 1);
        key_lc[255] = '\0';
        for (char *c = key_lc; *c; c++) *c = (char)tolower((unsigned char)*c);
        if (strcmp(key_lc, "accept-encoding") == 0 &&
            strstr(req->headers[i][1], "gzip"))
            return 1;
    }
    return 0;
}

static int is_text_mime(const char *ct) {
    return strstr(ct, "text/")                  != NULL ||
           strstr(ct, "application/javascript") != NULL ||
           strstr(ct, "application/json")       != NULL;
}

/*
 * Copy hostname without its port into host_out.
 * "localhost:8080" → "localhost";  "api.local" → "api.local"
 */
static void strip_port(const char *host_in, char *host_out, size_t size) {
    const char *colon = strchr(host_in, ':');
    if (!colon) {
        snprintf(host_out, size, "%s", host_in);
    } else {
        size_t len = (size_t)(colon - host_in);
        if (len >= size) len = size - 1;
        memcpy(host_out, host_in, len);
        host_out[len] = '\0';
    }
}

/* ------------------------------------------------------------------ */
/*  Built-in handlers                                                   */
/* ------------------------------------------------------------------ */

void handle_not_found(HTTPRequest *req, HTTPResponse *res) {
    (void)req;
    res->status_code = 404;
    strncpy(res->status_text, "Not Found", sizeof(res->status_text) - 1);
    strncpy(res->content_type, "text/html; charset=utf-8",
            sizeof(res->content_type) - 1);
    const char *body =
        "<!DOCTYPE html><html><body>"
        "<h1>404 Not Found</h1><p>CHESS Server</p>"
        "</body></html>";
    res->body_len = (int)strlen(body);
    memcpy(res->body, body, (size_t)res->body_len);
}

void handle_static_file(HTTPRequest *req, HTTPResponse *res) {
    /* Scratch buffer for gzip output. */
    char gz_buf[MAX_RESPONSE_SIZE];

    /* ---- Path safety ---- */
    if (!uri_is_safe(req->uri)) {
        res->status_code = 400;
        strncpy(res->status_text, "Bad Request", sizeof(res->status_text) - 1);
        strncpy(res->content_type, "text/plain", sizeof(res->content_type) - 1);
        const char *body = "400 Bad Request";
        res->body_len = (int)strlen(body);
        memcpy(res->body, body, (size_t)res->body_len);
        return;
    }

    /* "/" → "/index.html" */
    const char *uri = (strcmp(req->uri, "/") == 0) ? "/index.html" : req->uri;

    /*
     * Build the filesystem path from tl_static_root (set per-request by
     * router_dispatch to the matched vhost's directory).  Using the full
     * path as the cache key gives each vhost its own cache namespace.
     */
    char filepath[256 + MAX_URI_LENGTH + 4];
    snprintf(filepath, sizeof(filepath), "%s%s", tl_static_root, uri);

    int client_gzip = accepts_gzip(req);

    /* ---- Cache lookup ---- */
    {
        size_t cached_len;
        char   cached_ct[64];
        int    cached_compressed;

        if (cache_get(filepath,
                      res->body,  sizeof(res->body), &cached_len,
                      cached_ct,  sizeof(cached_ct),
                      &cached_compressed)) {
            if (!cached_compressed || client_gzip) {
                res->status_code = 200;
                strncpy(res->status_text, "OK", sizeof(res->status_text) - 1);
                snprintf(res->content_type, sizeof(res->content_type),
                         "%s", cached_ct);
                res->body_len = (int)cached_len;
                res->is_gzip  = cached_compressed;
                strncpy(res->x_cache, "HIT", sizeof(res->x_cache) - 1);
                return;
            }
            /* Compressed cache + non-gzip client: fall through to disk. */
        }
    }

    strncpy(res->x_cache, "MISS", sizeof(res->x_cache) - 1);

    /* ---- Read file from disk ---- */
    int fd = open(filepath, O_RDONLY);
    if (fd < 0) {
        handle_not_found(req, res);
        return;
    }

    struct stat st;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        handle_not_found(req, res);
        return;
    }

    if (st.st_size > (off_t)sizeof(res->body)) {
        close(fd);
        res->status_code = 500;
        strncpy(res->status_text, "Internal Server Error",
                sizeof(res->status_text) - 1);
        strncpy(res->content_type, "text/plain", sizeof(res->content_type) - 1);
        const char *body = "500 File too large to serve";
        res->body_len = (int)strlen(body);
        memcpy(res->body, body, (size_t)res->body_len);
        return;
    }

    ssize_t n = read(fd, res->body, (size_t)st.st_size);
    close(fd);
    if (n < 0) {
        handle_not_found(req, res);
        return;
    }

    const char *content_type = get_mime_type(filepath);

    /* ---- Compression + caching ---- */
    int compressible = ((size_t)n >= CACHE_MIN_COMPRESS_SIZE &&
                        is_text_mime(content_type));

    if (compressible) {
        size_t gz_len;
        if (gzip_compress(res->body, (size_t)n,
                          gz_buf, sizeof(gz_buf), &gz_len) == 0) {
            cache_put(filepath, gz_buf, gz_len, content_type, 1 /*compressed*/);
            if (client_gzip) {
                memcpy(res->body, gz_buf, gz_len);
                res->body_len = (int)gz_len;
                res->is_gzip  = 1;
            } else {
                res->body_len = (int)n;
            }
            goto done;
        }
    }

    cache_put(filepath, res->body, (size_t)n, content_type, 0 /*raw*/);
    res->body_len = (int)n;

done:
    res->status_code = 200;
    strncpy(res->status_text, "OK", sizeof(res->status_text) - 1);
    strncpy(res->content_type, content_type, sizeof(res->content_type) - 1);
}

/* ------------------------------------------------------------------ */
/*  Router                                                              */
/* ------------------------------------------------------------------ */

void router_init(Router *r) {
    memset(r, 0, sizeof(*r));
}

void router_add_vhost(Router *r, const char *hostname, const char *static_root) {
    /* Update in place if this hostname is already registered. */
    for (int i = 0; i < r->vhost_count; i++) {
        if (strcmp(r->vhosts[i].hostname, hostname) == 0) {
            strncpy(r->vhosts[i].static_root, static_root,
                    sizeof(r->vhosts[i].static_root) - 1);
            return;
        }
    }
    if (r->vhost_count >= MAX_VHOSTS) return;
    strncpy(r->vhosts[r->vhost_count].hostname,    hostname,    sizeof(r->vhosts[0].hostname)    - 1);
    strncpy(r->vhosts[r->vhost_count].static_root, static_root, sizeof(r->vhosts[0].static_root) - 1);
    r->vhost_count++;
}

void router_add_route(Router *r, const char *hostname,
                      const char *path, HandlerFn handler) {
    for (int i = 0; i < r->vhost_count; i++) {
        if (strcmp(r->vhosts[i].hostname, hostname) == 0) {
            VirtualHost *vh = &r->vhosts[i];
            if (vh->route_count >= MAX_ROUTES) return;
            strncpy(vh->routes[vh->route_count].path, path, MAX_URI_LENGTH - 1);
            vh->routes[vh->route_count].handler = handler;
            vh->route_count++;
            return;
        }
    }
}

void router_dispatch(Router *r, HTTPRequest *req, HTTPResponse *res) {
    memset(res, 0, sizeof(*res));

    /* Default keep-alive policy per HTTP version. */
    res->keep_alive = (strcmp(req->version, "HTTP/1.1") == 0) ? 1 : 0;

    /* Connection header overrides. */
    for (int i = 0; i < req->header_count; i++) {
        char key_lc[256], val_lc[256];
        strncpy(key_lc, req->headers[i][0], sizeof(key_lc) - 1); key_lc[255] = '\0';
        strncpy(val_lc, req->headers[i][1], sizeof(val_lc) - 1); val_lc[255] = '\0';
        for (char *c = key_lc; *c; c++) *c = (char)tolower((unsigned char)*c);
        for (char *c = val_lc; *c; c++) *c = (char)tolower((unsigned char)*c);
        if (strcmp(key_lc, "connection") == 0) {
            if (strstr(val_lc, "keep-alive")) res->keep_alive = 1;
            else if (strstr(val_lc, "close")) res->keep_alive = 0;
            break;
        }
    }

    if (r->vhost_count == 0) {
        handle_not_found(req, res);
        return;
    }

    /*
     * Match Host header (port stripped) to a registered VirtualHost.
     * Fall back to vhosts[0] (the first-registered, "default" host).
     */
    char host[256];
    strip_port(req->host, host, sizeof(host));

    VirtualHost *vhost = &r->vhosts[0];
    for (int i = 0; i < r->vhost_count; i++) {
        if (strcmp(r->vhosts[i].hostname, host) == 0) {
            vhost = &r->vhosts[i];
            break;
        }
    }

    /* Tell handle_static_file() which directory to serve from. */
    tl_static_root = vhost->static_root;

    /* Exact-match explicit routes within this vhost. */
    for (int i = 0; i < vhost->route_count; i++) {
        if (strcmp(vhost->routes[i].path, req->uri) == 0) {
            vhost->routes[i].handler(req, res);
            return;
        }
    }

    handle_static_file(req, res);
}
