#include "atlas_zlib_inflate.h"

#define MINIZ_NO_STDIO
#define MINIZ_NO_TIME
#define MINIZ_NO_DEFLATE_APIS
#define MINIZ_NO_ARCHIVE_APIS
#define MINIZ_NO_ARCHIVE_WRITING_APIS
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES

/* Amalgamated implementation (inflate subset via the defines above). */
#include "miniz.c"

size_t atlas_zlib_inflate(const uint8_t *src, size_t srcLen, uint8_t *dst, size_t dstMax)
{
    if (src == NULL || dst == NULL || srcLen == 0 || dstMax == 0)
    {
        return (size_t)-1;
    }

    const size_t n = tinfl_decompress_mem_to_mem(
        dst, dstMax, src, srcLen, TINFL_FLAG_PARSE_ZLIB_HEADER);
    if (n == TINFL_DECOMPRESS_MEM_TO_MEM_FAILED)
    {
        return (size_t)-1;
    }
    return n;
}
