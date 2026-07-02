/*
 * compress.c — gzip compression using zlib.
 *
 * zlib's deflate has two output formats:
 *   windowBits =  15      → zlib format (RFC 1950, used by HTTP Transfer-Encoding)
 *   windowBits = 15 | 16  → gzip format (RFC 1952, used by HTTP Content-Encoding)
 *
 * We use gzip because that's what browsers and curl parse when they see
 * "Content-Encoding: gzip".  Mixing up the two formats causes garbled output.
 */
#include <string.h>
#include <zlib.h>
#include "compress.h"

int gzip_compress(const char *in,  size_t in_len,
                  char       *out_buf, size_t out_buf_size,
                  size_t     *out_len) {
    if (!in || !out_buf || !out_len || in_len == 0) return -1;

    z_stream zs;
    memset(&zs, 0, sizeof(zs));

    /*
     * Z_DEFAULT_COMPRESSION balances speed and ratio.
     * windowBits = 15 | 16 → gzip wrapper (see file header comment).
     * memLevel = 8 → default memory usage for the compression state.
     */
    int rc = deflateInit2(&zs,
                          Z_DEFAULT_COMPRESSION,
                          Z_DEFLATED,
                          15 | 16,          /* gzip format */
                          8,                /* memLevel   */
                          Z_DEFAULT_STRATEGY);
    if (rc != Z_OK) return -1;

    /* deflate() does not modify its input, but zlib uses non-const Bytef*. */
    zs.next_in   = (Bytef *)((void *)in);
    zs.avail_in  = (uInt)in_len;
    zs.next_out  = (Bytef *)out_buf;
    zs.avail_out = (uInt)out_buf_size;

    rc = deflate(&zs, Z_FINISH);
    deflateEnd(&zs);

    if (rc != Z_STREAM_END) return -1;

    /*
     * Only advertise success if the compressed stream is strictly smaller.
     * Callers use this to decide whether to serve gzip or fall back to raw.
     */
    if (zs.total_out >= in_len) return -1;

    *out_len = (size_t)zs.total_out;
    return 0;
}
