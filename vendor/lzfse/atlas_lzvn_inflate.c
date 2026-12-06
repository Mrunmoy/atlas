/*
 * Wrapper around Apple's lzvn_decode (BSD-3 from vendor/lzfse).
 */

#include "atlas_lzvn_inflate.h"

#include "lzvn_decode_base.h"

#include <string.h>

size_t atlas_lzvn_inflate(const uint8_t *src, size_t srcLen, uint8_t *dst, size_t dstMax)
{
    lzvn_decoder_state s;

    if ((src == NULL && srcLen != 0) || dst == NULL)
    {
        return (size_t)-1;
    }

    memset(&s, 0, sizeof(s));
    s.src = src;
    s.src_end = src + srcLen;
    s.dst = dst;
    s.dst_begin = dst;
    s.dst_end = dst + dstMax;

    lzvn_decode(&s);

    /* Prefer EOS; also accept exact fill when the caller sized dst to the
     * known uncompressed length (decmpfs header). */
    if (!s.end_of_stream && (size_t)(s.dst - s.dst_begin) != dstMax)
    {
        /* Partial without EOS and without filling — corrupt / truncated. */
        if (s.src >= s.src_end && (size_t)(s.dst - s.dst_begin) == 0)
        {
            return (size_t)-1;
        }
        if (!s.end_of_stream && s.dst < s.dst_end && s.src >= s.src_end)
        {
            /* Ran out of input mid-stream. */
            return (size_t)-1;
        }
    }

    return (size_t)(s.dst - s.dst_begin);
}
