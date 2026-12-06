/*
 * Freestanding LZFSE inflate — calls Apple's lzfse_decode with caller scratch.
 * Does not compile lzfse_decode.c (malloc path).
 */

#include "atlas_lzfse_inflate.h"

#include "lzfse_internal.h"

#include <string.h>

size_t atlas_lzfse_scratch_size(void)
{
    return sizeof(lzfse_decoder_state);
}

size_t atlas_lzfse_inflate(const uint8_t *src, size_t srcLen, uint8_t *dst, size_t dstMax,
                          void *scratch, size_t scratchSize)
{
    lzfse_decoder_state *s;
    int status;

    if ((src == NULL && srcLen != 0) || dst == NULL || scratch == NULL)
    {
        return (size_t)-1;
    }
    if (scratchSize < sizeof(lzfse_decoder_state))
    {
        return (size_t)-1;
    }

    s = (lzfse_decoder_state *)scratch;
    memset(s, 0, sizeof(*s));
    s->src = src;
    s->src_begin = src;
    s->src_end = src + srcLen;
    s->dst = dst;
    s->dst_begin = dst;
    s->dst_end = dst + dstMax;

    status = lzfse_decode(s);
    if (status == LZFSE_STATUS_DST_FULL)
    {
        return dstMax;
    }
    if (status != LZFSE_STATUS_OK)
    {
        return (size_t)-1;
    }
    return (size_t)(s->dst - dst);
}
