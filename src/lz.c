#include "lz.h"
#include <string.h>

static uint32_t rd4(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint8_t *more(uint8_t *o, size_t n)  // what's left of a length of 15 or more
{
    for (n -= 15; n >= 255; n -= 255) *o++ = 255;
    *o++ = (uint8_t)n;
    return o;
}

size_t lz_pack(const uint8_t *s, size_t n, uint8_t *d, uint16_t hash[LZ_HASH_N])
{
    uint8_t *o = d;
    size_t i = 1, from = 0;  // from: the first literal not yet written
    memset(hash, 0, LZ_HASH_N * sizeof hash[0]);
    while (i + 4 <= n) {
        uint32_t v = rd4(s + i), h = (v * 2654435761u) >> 20;
        size_t at = hash[h];  // (0: none yet, or the start: both looked at, as the bytes are compared anyway)
        hash[h] = (uint16_t)i;
        if (rd4(s + at) != v) {
            i++;
            continue;
        }
        size_t len = 4, lit = i - from;
        while (i + len < n && s[at + len] == s[i + len]) len++;
        *o++ = (uint8_t)((lit < 15 ? lit : 15) << 4 | (len - 4 < 15 ? len - 4 : 15));
        if (lit >= 15) o = more(o, lit);
        memcpy(o, s + from, lit);
        o += lit;
        *o++ = (uint8_t)(i - at);
        *o++ = (uint8_t)((i - at) >> 8);
        if (len - 4 >= 15) o = more(o, len - 4);
        i += len;
        from = i;
    }
    size_t lit = n - from;
    *o++ = (uint8_t)((lit < 15 ? lit : 15) << 4);
    if (lit >= 15) o = more(o, lit);
    memcpy(o, s + from, lit);
    return (size_t)(o + lit - d);
}
