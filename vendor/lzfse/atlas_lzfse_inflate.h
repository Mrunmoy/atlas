#pragma once

/* Thin C API for Apple LZFSE inflate (decmpfs types 11/12). */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Scratch must be at least atlas_lzfse_scratch_size() bytes (caller-owned). */
size_t atlas_lzfse_scratch_size(void);

/* Returns uncompressed byte count on success, or (size_t)-1 on failure. */
size_t atlas_lzfse_inflate(const uint8_t *src, size_t srcLen, uint8_t *dst, size_t dstMax,
                          void *scratch, size_t scratchSize);

#ifdef __cplusplus
}
#endif
