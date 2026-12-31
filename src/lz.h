// A small LZ77 packer, for what's sent out over BLE (the loader's reads: loader/src/main.c; unpacked in docs/update.js).
#pragma once
#include <stddef.h>
#include <stdint.h>

#define LZ_HASH_N 4096
#define LZ_BLOCK_MAX 32768                    // (its positions are kept in 16 bits, and matches reach back over all of it)
#define LZ_ROOM(n) ((n) + (n) / 255 + 16)     // the most n bytes can come to

// Packs n bytes (up to LZ_BLOCK_MAX) of s into d (LZ_ROOM(n) long); returns the length. Each call stands alone. The format
// is LZ4's block: a token (u4 literals, u4 match length - 4, 15: more bytes follow, each added, until one under 255),
// the literals, u16 how far back the match is; the last one is literals only. hash: working memory.
size_t lz_pack(const uint8_t *s, size_t n, uint8_t *d, uint16_t hash[LZ_HASH_N]);
