#pragma once

/* Thin C API for Apple LZVN inflate (decmpfs types 7/8). */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Length-tolerant: stops at EOS (0x06); trailing bytes after EOS are ignored.
 * Returns uncompressed byte count on success, or (size_t)-1 on failure. */
size_t atlas_lzvn_inflate(const uint8_t *src, size_t srcLen, uint8_t *dst, size_t dstMax);

#ifdef __cplusplus
}
#endif
