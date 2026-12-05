#include "adpcm.h"

#include <string.h>

static const int16_t STEP[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,    25,    28,
    31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
    130,   143,   157,   173,   190,   209,   230,   253,   279,   307,   337,   371,   408,   449,   494,
    544,   598,   658,   724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
    2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,
    9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
static const int8_t ADJ8[8] = {-1, -1, -1, -1, 2, 4, 6, 8};  // IMA's, for 8 magnitude levels
static const int8_t ADJ4[4] = {-1, -1, 2, 4};                 // 3 bits
static const int8_t ADJ2[2] = {-1, 2};                        // 2 bits

// One step of the decoder: magnitude q (0..m-1) and sign -> the new prediction; the state moves on.
static inline int16_t step(adpcm_state_t *st, int q, int neg, int bits)
{
    int m = 1 << (bits - 1), s = STEP[st->idx];
    int diff = (2 * q + 1) * s / m;  // the middle of the quantiser's bin: +-(1/m .. 2) steps
    int p = st->pred + (neg ? -diff : diff);
    st->pred = p > 32767 ? 32767 : p < -32768 ? -32768 : p;
    int adj = bits == 2 ? ADJ2[q] : bits == 3 ? ADJ4[q] : ADJ8[q * 8 / m];
    int i = st->idx + adj;
    st->idx = i < 0 ? 0 : i > 88 ? 88 : i;
    return (int16_t)st->pred;
}

void adpcm_decode_block(const uint8_t *blk, int bits, int16_t *out)
{
    adpcm_state_t st = {(int16_t)(blk[0] | blk[1] << 8), blk[2] > 88 ? 88 : blk[2]};
    const uint8_t *p = blk + 4;
    uint32_t acc = 0, mask = (1u << bits) - 1, sign = 1u << (bits - 1);
    int have = 0;
    for (int i = 0; i < ADPCM_BLOCK; i++) {
        if (have < bits) acc |= (uint32_t)*p++ << have, have += 8;
        uint32_t c = acc & mask;
        acc >>= bits, have -= bits;
        out[i] = step(&st, (int)(c & (sign - 1)), (c & sign) != 0, bits);
    }
}

void adpcm_encode_block(adpcm_state_t *st, const int16_t *in, int bits, uint8_t *blk)
{
    blk[0] = (uint8_t)st->pred, blk[1] = (uint8_t)(st->pred >> 8), blk[2] = (uint8_t)st->idx, blk[3] = 0;
    uint8_t *p = blk + 4;
    memset(p, 0, ADPCM_BLOCK * bits / 8);
    uint32_t acc = 0;
    int have = 0, m = 1 << (bits - 1);
    for (int i = 0; i < ADPCM_BLOCK; i++) {
        int d = in[i] - st->pred, neg = d < 0, mag = neg ? -d : d;
        int q = (int)(((int64_t)mag * m) / (2 * STEP[st->idx]));
        if (q > m - 1) q = m - 1;
        step(st, q, neg, bits);  // track the decoder exactly
        acc |= (uint32_t)(neg << (bits - 1) | q) << have, have += bits;
        while (have >= 8) *p++ = (uint8_t)acc, acc >>= 8, have -= 8;
    }
}
