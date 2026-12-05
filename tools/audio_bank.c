// Pack clips (from audio_preview --clip) into the audio partition's clip bank, which src/audio.c plays.
//
//   audio_bank OUT.bin LIST.txt
//
// LIST.txt: one clip per line, "name | file.clip" (blank lines and lines starting with # are skipped). The
// clips are numbered from 1 in that order; the page plays clip k as sound id 31 + k. Also writes OUT.txt, the
// numbered list, which the control page can load to label its clip buttons.
//
// Bank layout (all little-endian):
//   0     "BNK1" | u32 count | u32 1 (version) | u32 0
//   16    count x { u32 offset | u32 bytes | char name[24] }      (up to 127 clips)
//   4096  the clips, each at a 4 KB boundary: "CLP1" | u32 rate | u32 samples | u8 bits | 3 x u8 0 | data
//
//   gcc -O2 -std=c11 -Wall tools/audio_bank.c -o build/audio_bank.exe
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PART_SIZE (4 * 1024 * 1024)
#define MAX_CLIPS 127
#define ALIGN 4096

static void die(const char *m, const char *x)
{
    fprintf(stderr, "audio_bank: %s%s%s\n", m, x ? ": " : "", x ? x : "");
    exit(1);
}

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = 0;
    return s;
}

int main(int argc, char **argv)
{
    if (argc != 3) die("usage: audio_bank OUT.bin LIST.txt", NULL);
    FILE *lf = fopen(argv[2], "r");
    if (!lf) die("can't open", argv[2]);
    uint8_t *img = calloc(1, PART_SIZE);
    char names[MAX_CLIPS][24], line[1024], listpath[1024];
    uint32_t off = ALIGN, count = 0;
    while (fgets(line, sizeof line, lf)) {
        char *l = trim(line), *bar = strchr(l, '|');
        if (!*l || *l == '#') continue;
        if (!bar) die("no '|' in", l);
        *bar = 0;
        char *name = trim(l), *path = trim(bar + 1);
        if (count == MAX_CLIPS) die("too many clips (127 max)", NULL);
        FILE *cf = fopen(path, "rb");
        if (!cf) die("can't open", path);
        fseek(cf, 0, SEEK_END);
        long n = ftell(cf);
        fseek(cf, 0, SEEK_SET);
        if (off + (uint64_t)n > PART_SIZE) die("the bank is full (4 MB) at", name);
        if (fread(img + off, 1, n, cf) != (size_t)n || memcmp(img + off, "CLP1", 4)) die("not a clip:", path);
        fclose(cf);
        uint32_t rate, samples, bits;
        memcpy(&rate, img + off + 4, 4), memcpy(&samples, img + off + 8, 4), bits = img[off + 12];
        uint8_t *e = img + 16 + count * 32;
        memcpy(e, &off, 4);
        uint32_t bytes = (uint32_t)n;
        memcpy(e + 4, &bytes, 4);
        strncpy((char *)e + 8, name, 23);
        snprintf(names[count], sizeof names[count], "%s", name);
        printf("%3u  %-24s %5.1f kHz %-6s %5.1f s  %7.1f kB at 0x%06x\n", (unsigned)count + 1, names[count],
               rate / 1000.0, bits == 16 ? "PCM16" : (char[]){'A', 'D', 'P', 'C', 'M', (char)('0' + bits), 0},
               samples / (double)rate, n / 1024.0, (unsigned)off);
        count++;
        off = (off + (uint32_t)n + ALIGN - 1) / ALIGN * ALIGN;
    }
    fclose(lf);
    memcpy(img, "BNK1", 4);
    uint32_t ver = 1;
    memcpy(img + 4, &count, 4), memcpy(img + 8, &ver, 4);
    FILE *f = fopen(argv[1], "wb");
    if (!f) die("can't write", argv[1]);
    fwrite(img, 1, off, f);  // up to the end of the last clip: the rest of the partition isn't written
    fclose(f);
    snprintf(listpath, sizeof listpath, "%.*s.txt", (int)(strrchr(argv[1], '.') ? strrchr(argv[1], '.') - argv[1]
                                                                                   : (long)strlen(argv[1])), argv[1]);
    FILE *t = fopen(listpath, "w");
    if (!t) die("can't write", listpath);
    for (uint32_t i = 0; i < count; i++) fprintf(t, "%u %s\n", (unsigned)i + 1, names[i]);
    fclose(t);
    printf("wrote %s: %u clips, %.2f MB of 4; list %s\n", argv[1], (unsigned)count, off / 1048576.0, listpath);
    return 0;
}
