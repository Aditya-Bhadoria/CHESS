/*
 * compress.h — gzip compression via zlib.
 *
 * Only one function; keep it simple.  Caller decides whether the output
 * is worth using (compare out_len to in_len).
 */
#ifndef COMPRESS_H
#define COMPRESS_H

#include <stddef.h>

/*
 * Compress in[0..in_len) with gzip encoding (RFC 1952).
 *
 * Writes the compressed stream to out_buf (caller must provide at least
 * out_buf_size bytes).  Sets *out_len on success.
 *
 * Uses zlib deflateInit2() with windowBits = 15 | 16:
 *   - 15  → maximum window size (best compression)
 *   - |16 → write a gzip wrapper instead of a raw zlib header
 *     This is the format browsers expect in a Content-Encoding: gzip body.
 *
 * Returns:
 *   0   success; *out_len < in_len (compressed is strictly smaller)
 *  -1   error OR compressed output >= in_len (caller should use raw data)
 */
int gzip_compress(const char *in,  size_t in_len,
                  char       *out_buf, size_t out_buf_size,
                  size_t     *out_len);

#endif /* COMPRESS_H */
