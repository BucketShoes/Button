// Check that make_test_audio.py's ADPCM encoder (a Python port) stays bit-exact with the firmware's decoder:
// decode a clip image with src/adpcm.c, exactly as the button does, and compare with the preview .wav the script
// wrote next to it.
//
//   gcc -O2 -Isrc tools/adpcm_check.c src/adpcm.c -o build/adpcm_check.exe
//   build\adpcm_check.exe audio\test_audio.bin audio\test_audio.wav
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "adpcm.h"

static unsigned char *slurp(const char *path, long *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    *len = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *b = malloc(*len);
    if (fread(b, 1, *len, f) != (size_t)*len) *len = 0;
    fclose(f);
    return b;
}

static unsigned rd32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (unsigned)p[3] << 24; }

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: adpcm_check CLIP.bin PREVIEW.wav\n");
        return 2;
    }
    long nb, nw;
    unsigned char *bin = slurp(argv[1], &nb), *wav = slurp(argv[2], &nw);
    if (!bin || !wav || nb < 16 || nw < 44 || memcmp(bin, "PCM1", 4)) {
        fprintf(stderr, "can't read the inputs\n");
        return 2;
    }
    unsigned count = rd32(bin + 8), bits = rd32(bin + 12);
    if (bits < 2 || bits > 6) {
        fprintf(stderr, "not an ADPCM clip (format %u)\n", bits);
        return 2;
    }
    long data = 12;  // the WAV's "data" chunk
    while (data + 8 <= nw && memcmp(wav + data, "data", 4)) data += 8 + rd32(wav + data + 4);
    if (data + 8 > nw || rd32(wav + data + 4) / 2 != count) {
        fprintf(stderr, "the preview doesn't have %u samples\n", count);
        return 1;
    }
    const unsigned char *ref = wav + data + 8;
    int16_t out[ADPCM_BLOCK];
    unsigned bad = 0, len = ADPCM_BLOCK_BYTES(bits);
    for (unsigned b = 0; b * ADPCM_BLOCK < count; b++) {
        if (16 + (long)(b + 1) * len > nb) {
            fprintf(stderr, "clip truncated at block %u\n", b);
            return 1;
        }
        adpcm_decode_block(bin + 16 + (long)b * len, (int)bits, out);
        for (unsigned i = 0; i < ADPCM_BLOCK && b * ADPCM_BLOCK + i < count; i++) {
            unsigned k = b * ADPCM_BLOCK + i;
            int16_t r = (int16_t)(ref[2 * k] | ref[2 * k + 1] << 8);
            if (out[i] != r && bad++ < 5) printf("sample %u: decoder %d, preview %d\n", k, out[i], r);
        }
    }
    printf("%u samples, ADPCM%u: %s (%u differ)\n", count, bits, bad ? "MISMATCH" : "bit-exact", bad);
    return bad != 0;
}
