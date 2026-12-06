#pragma once

/* Thin C API for zlib inflate used by HFS+ decmpfs (miniz tinfl). */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Returns uncompressed byte count on success, or (size_t)-1 on failure. */
size_t atlas_zlib_inflate(const uint8_t *src, size_t srcLen, uint8_t *dst, size_t dstMax);

#ifdef __cplusplus
}
#endif
