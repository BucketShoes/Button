// Host test for the tracker sighting log: builds the firmware's own src/track.c against stubs (stub/) and runs
// simulated devices through it (buttons, iTags moving about, phones coming and going, a burst of new ones, button
// scans taking the radio, a network time jump, logging off and on, a reboot) into a small flash ring (so it
// wraps), then downloads it through its own pump. It writes:
//   stream.bin  the download's notifications, each as u16 length + bytes (what the page receives)
//   check.html  track_test.html with docs/trackers.js and the stream inlined: the page's own receiver, decoder
//               and view, run on it (one file, as the browser pane opens a local page without its neighbours)
// A byte written twice (each must be written once, whole) is counted: the exit code says.
//
// Build and run from the repo root (WinLibs GCC; run the .exe from PowerShell):
//   gcc -O1 -Wall -I tools/track_test/stub -I src -o tools/track_test/out/track_test.exe tools/track_test/track_test.c
//   tools/track_test/out/track_test.exe tools/track_test/out [sectors] [minutes]
#include "host_stubs.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "../../src/track.c"

int host_log = 0;

// ---- stubs --------------------------------------------------------------------------------
static int64_t g_us;       // uptime
static int64_t g_net_off;  // network ms - uptime ms
int64_t esp_timer_get_time(void) { return g_us; }
int64_t mesh_net_ms64(void) { return g_us / 1000 + g_net_off; }

static uint8_t *g_flash, *g_written;  // the ring; which bytes have been written since their erase
static esp_partition_t g_part;
static long g_flash_errors;
const esp_partition_t *esp_partition_find_first(esp_partition_type_t t, esp_partition_subtype_t sub, const char *label)
{
    return sub == SUBTYPE && !strcmp(label, "trackers") ? &g_part : NULL;
}
esp_err_t esp_partition_read(const esp_partition_t *p, size_t off, void *dst, size_t n)
{
    if (off + n > p->size) return ESP_FAIL;
    memcpy(dst, g_flash + off, n);
    return ESP_OK;
}
// Every byte is to be written once after its erase, whole: a second write to one is counted as an error.
esp_err_t esp_partition_write(const esp_partition_t *p, size_t off, const void *src, size_t n)
{
    if (off + n > p->size) return ESP_FAIL;
    const uint8_t *s = src;
    for (size_t i = 0; i < n; i++) {
        if (g_written[off + i]) g_flash_errors++;
        g_written[off + i] = 1;
        g_flash[off + i] &= s[i];
    }
    return ESP_OK;
}
esp_err_t esp_partition_erase_range(const esp_partition_t *p, size_t off, size_t n)
{
    if (off % 4096 || n % 4096 || off + n > p->size) return ESP_FAIL;
    memset(g_flash + off, 0xFF, n);
    memset(g_written + off, 0, n);
    return ESP_OK;
}

static FILE *g_stream;
static long g_notifies, g_busy;
int ble_log_notify(uint16_t conn, const uint8_t *p, size_t n)
{
    if (++g_busy % 5 == 0) return 1;  // (now and then: no buffers)
    uint8_t h[2] = {(uint8_t)n, (uint8_t)(n >> 8)};
    fwrite(h, 1, 2, g_stream);
    fwrite(p, 1, n, g_stream);
    g_notifies++;
    return 0;
}
size_t ble_log_chunk_max(uint16_t conn) { return 244; }

// ---- simulated devices --------------------------------------------------------------------
enum { BUTTON, ITAG, PHONE };
typedef struct {
    int kind;
    uint8_t a[6], atype, adv[31], adv_n;
    int itvl_ms, phase_ms, rssi, miss_pct;
    double swing_s;         // iTags: RSSI swings +-15 dB over this period (carried about)
    int64_t on_ms, off_ms;  // heard between these (network ms)
} dev_t;
#define NDEV 64
static dev_t g_dev[NDEV];
static int g_ndev;
static const uint8_t SVC[16] = {0x50, 0x4f, 0x3c, 0x2d, 0x1e, 0x6b, 0x3a, 0x9f, 0x2b, 0x4d, 0x1e, 0x7a, 1, 0x00, 0x0b, 0x5c};

static int rnd(int n) { return rand() % n; }

static dev_t *dev_new(int kind, int itvl, int rssi)
{
    dev_t *d = &g_dev[g_ndev++];
    memset(d, 0, sizeof *d);
    d->kind = kind;
    for (int i = 0; i < 6; i++) d->a[i] = (uint8_t)rnd(256);
    d->atype = kind == BUTTON ? 0 : 1;
    d->itvl_ms = itvl;
    d->phase_ms = rnd(itvl);
    d->rssi = rssi;
    d->off_ms = INT64_MAX;
    uint8_t *p = d->adv;
    *p++ = 2, *p++ = 1, *p++ = 6;  // flags
    if (kind == BUTTON) {
        *p++ = 17, *p++ = 7;
        memcpy(p, SVC, 16), p += 16;
    } else if (kind == ITAG) {
        *p++ = 3, *p++ = 3, *p++ = 0xE0, *p++ = 0xFF;
        *p++ = 17, *p++ = 9;
        memcpy(p, "iTAG            ", 16), p += 16;  // (padded, as iTags do)
        d->miss_pct = 20;
        d->swing_s = 300 + rnd(900);
    } else {
        *p++ = 5, *p++ = 0xFF, *p++ = 0x4C, *p++ = 0x00, *p++ = (uint8_t)rnd(256), *p++ = (uint8_t)rnd(256);
        d->miss_pct = 30;
    }
    d->adv_n = (uint8_t)(p - d->adv);
    return d;
}

// One frame of TRK_FRAME_MS starting at uptime frame_ms: reports (none in a button scan), then the close.
static void frame(int64_t frame_ms, bool button_scan, bool quiet)
{
    int64_t net0 = frame_ms + g_net_off;
    bool stopped = false;
    for (int ms = 0; ms < TRK_FRAME_MS; ms++) {
        g_us = (frame_ms + ms) * 1000;
        if (button_scan && ms == 200) track_scan_state(false), stopped = true;
        if (button_scan && ms == 800) track_scan_state(true), stopped = false;
        if (stopped || quiet) continue;
        for (int i = 0; i < g_ndev; i++) {
            dev_t *d = &g_dev[i];
            int64_t t = net0 + ms;
            if (t < d->on_ms || t >= d->off_ms || (t + d->phase_ms) % d->itvl_ms) continue;
            if (rnd(100) < d->miss_pct) continue;
            int r = d->rssi + rnd(13) - 6;
            if (d->swing_s) r += (int)(15 * sin(t / 1000.0 / d->swing_s * 6.2832));
            track_seen(d->a, d->atype, 0x13, (int8_t)r, d->adv, d->adv_n);
        }
    }
    g_us = (frame_ms + TRK_FRAME_MS) * 1000;
    frame_close(frame_ms);
}

// Copies a file into another (false if it can't be read).
static bool copy_in(FILE *out, const char *path)
{
    FILE *in = fopen(path, "rb");
    if (!in) return false;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
    fclose(in);
    return true;
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : ".";
    int sectors = argc > 2 ? atoi(argv[2]) : 16;
    int frames = (argc > 3 ? atoi(argv[3]) : 240) * 60;  // minutes simulated
    char path[512];
    srand(12345);
    g_part.size = (uint32_t)sectors * SECTOR;
    g_flash = malloc(g_part.size);
    memset(g_flash, 0xA5, g_part.size);  // (never erased: as after the partition table changed)
    g_written = calloc(g_part.size, 1);
    sprintf(path, "%s/stream.bin", dir);
    g_stream = fopen(path, "wb");
    if (!g_stream) return printf("can't write to %s\n", dir), 1;

    g_net_off = 1000000;
    for (int i = 0; i < 6; i++) dev_new(BUTTON, 100 + rnd(50), -50 - rnd(30));
    for (int i = 0; i < 12; i++) dev_new(ITAG, 3500, -70 - rnd(15));
    for (int i = 0; i < 20; i++) {  // phones, at random
        dev_t *d = dev_new(PHONE, 300 + rnd(700), -60 - rnd(35));
        d->on_ms = g_net_off + 5000 + (int64_t)rnd(frames * 3 / 4) * 1000;
        d->off_ms = d->on_ms + (int64_t)(frames / 24 + rnd(frames / 4)) * 1000;
    }
    for (int i = 0; i < 20; i++) {  // a burst: 20 new at once (16 fit a frame), for 30 s
        dev_t *d = dev_new(PHONE, 200, -80);
        d->on_ms = g_net_off + (int64_t)(frames / 8) * 1000;
        d->off_ms = d->on_ms + 30 * 1000;
    }

    track_init(SVC);
    track_set_node(0x1234);
    int64_t up = 0;  // uptime ms of the next frame
    // Logging off for a while half way, a network time jump at 5/8, a reboot at 3/4.
    const int f_off = frames / 2, f_jump = frames * 5 / 8, f_reboot = frames * 3 / 4;
    run_start();
    for (int f = 0; f < frames; f++) {
        if (f == f_off) {  // off (the task's own stop), then on again
            run_stop();
            up += (int64_t)(frames / 48) * 1000;
            g_us = up * 1000;
            run_start();
        }
        if (f == f_jump) g_net_off += 5000;
        if (f == f_reboot) {  // a reboot (the bits not yet in flash lost): uptime from 0, network time carried on
            int64_t net = up + g_net_off;
            up = 3000;
            g_net_off = net + 20000 - up;
            g_us = up * 1000;
            s_running = false, s_open = false;
            s_set_n = s_new_n = 0;
            s_seq = s_first = 0;
            track_init(SVC);
            track_set_node(0x1234);
            run_start();
        }
        if (f == 0 || f == f_off || f == f_reboot) track_scan_state(true);
        frame(up, f % 15 == 7, false);
        up += TRK_FRAME_MS;
    }
    // The download, with frames still being written meanwhile (nothing heard in them).
    track_request(1, 1, 0);
    int during = 0;
    for (int k = 0; s_req || s_dl != DL_IDLE; k++) {
        pump();
        if (k % 4 == 3) frame(up, false, true), up += TRK_FRAME_MS, during++;
    }
    fclose(g_stream);
    printf("%d frames, %d devices, %d sectors (newest %lu, oldest %lu), %ld notifications (%ld busy), %d frames during "
           "the download, bytes written twice: %ld\n",
           frames, g_ndev, sectors, (unsigned long)s_seq, (unsigned long)s_first, g_notifies, g_busy / 5, during,
           g_flash_errors);

    // check.html: the template with its two scripts inlined.
    sprintf(path, "%s/check.html", dir);
    FILE *html = fopen(path, "w"), *tpl = fopen("tools/track_test/track_test.html", "rb");
    if (!html || !tpl) return printf("run it from the repo root (it reads tools/track_test/track_test.html)\n"), 1;
    char line[1024];
    while (fgets(line, sizeof line, tpl)) {
        if (strstr(line, "<script src=\"../../docs/trackers.js\">")) {
            fputs("<script>\n", html);
            if (!copy_in(html, "docs/trackers.js")) return printf("can't read docs/trackers.js\n"), 1;
            fputs("</script>\n", html);
        } else if (strstr(line, "<script src=\"out/stream.js\">")) {
            fputs("<script>\nconst STREAM = \"", html);
            sprintf(path, "%s/stream.bin", dir);
            FILE *in = fopen(path, "rb");
            static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            uint8_t b[3];
            size_t n;
            while ((n = fread(b, 1, 3, in)) > 0) {
                uint32_t v = (uint32_t)b[0] << 16 | (n > 1 ? b[1] << 8 : 0) | (n > 2 ? b[2] : 0);
                fprintf(html, "%c%c%c%c", B64[v >> 18], B64[v >> 12 & 63], n > 1 ? B64[v >> 6 & 63] : '=',
                        n > 2 ? B64[v & 63] : '=');
            }
            fclose(in);
            fputs("\";\n</script>\n", html);
        } else {
            fputs(line, html);
        }
    }
    fclose(tpl);
    fclose(html);
    return g_flash_errors ? 1 : 0;
}
