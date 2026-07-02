/*
 * router.h — URI-to-handler mapping with virtual host support.
 *
 * Virtual hosts
 * -------------
 * Each VirtualHost binds a hostname (e.g. "localhost") to a static-file
 * root directory and an optional table of explicit URI handlers.
 *
 * router_dispatch() strips the port from the Host header ("localhost:8080"
 * → "localhost"), finds the matching VirtualHost, sets a thread-local
 * `tl_static_root` to that vhost's directory, then dispatches the URI.
 * Unmatched URIs fall back to handle_static_file(), which uses
 * `tl_static_root` instead of the compile-time STATIC_ROOT constant —
 * that's the only change needed to make every vhost serve its own tree.
 *
 * If no vhost matches the Host header, vhosts[0] is used as the default.
 */
#ifndef ROUTER_H
#define ROUTER_H

#include "http.h"
#include "config.h"   /* MAX_URI_LENGTH, MAX_VHOSTS */

/* ------------------------------------------------------------------ */
/*  Types                                                               */
/* ------------------------------------------------------------------ */

/* A handler receives the parsed request and writes into the response. */
typedef void (*HandlerFn)(HTTPRequest *req, HTTPResponse *res);

#define MAX_ROUTES  64

typedef struct {
    char      path[MAX_URI_LENGTH];
    HandlerFn handler;
} Route;

/*
 * One virtual host: a hostname → static_root binding plus an optional
 * table of explicit URI → handler registrations.
 */
typedef struct {
    char  hostname[256];     /* matched against Host header (port stripped)  */
    char  static_root[256];  /* filesystem path served by handle_static_file */
    Route routes[MAX_ROUTES];
    int   route_count;
} VirtualHost;

typedef struct {
    VirtualHost vhosts[MAX_VHOSTS];
    int         vhost_count;
} Router;

/* ------------------------------------------------------------------ */
/*  Functions                                                           */
/* ------------------------------------------------------------------ */

/* Zero-initialise the router. */
void router_init(Router *r);

/*
 * Register a virtual host (hostname → static_root mapping).
 * The first vhost registered is the default fallback.
 * Safe to call multiple times with the same hostname to update static_root.
 */
void router_add_vhost(Router *r, const char *hostname, const char *static_root);

/*
 * Register an explicit URI handler on a named virtual host.
 * hostname must match a previously added vhost.
 */
void router_add_route(Router *r, const char *hostname,
                      const char *path, HandlerFn handler);

/*
 * Dispatch req to the matching vhost + handler (or the static file handler
 * as fallback) and populate res.  Also sets res->keep_alive from the
 * Connection header and HTTP version.
 */
void router_dispatch(Router *r, HTTPRequest *req, HTTPResponse *res);

/* Built-in handlers — can also be registered as explicit routes. */
void handle_static_file(HTTPRequest *req, HTTPResponse *res);
void handle_not_found(HTTPRequest *req, HTTPResponse *res);

#endif /* ROUTER_H */
