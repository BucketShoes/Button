// Diagnostics in RTC RAM: see diag.h.
#include "diag.h"
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_brownout.h"
#include "esp_core_dump.h"
#include "esp_flash.h"
#include "esp_partition.h"
#include "esp_task_wdt.h"
#include "esp_log.h"
#include "esp_private/esp_clk.h"
#include "esp_private/system_internal.h"
#include "esp_rom_sys.h"
#include "esp_rtc_time.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/brownout_ll.h"
#include "soc/lp_timer_reg.h"
#include "soc/rtc.h"
#include "soc/soc.h"
#include "sdkconfig.h"
#include "config.h"

static const char *TAG = "diag";

#define DIAG_RING 48
#define DIAG_MAGIC 0xD1A90003u  // changes with the layout (tools/diag_read.py)
#define DIAG_RADIO_GUARD_MS 6000

typedef struct {
    uint32_t ms;  // LP timer
    uint8_t kind, a;
    uint16_t b;
} diag_ev_t;

typedef struct {
    uint32_t ms;  // LP timer at the last loop pass or radio step
    uint8_t pwr, step, flags, pad;
} diag_hb_t;

typedef struct {
    uint32_t magic;
    uint32_t check;  // magic ^ head ^ count << 16 ^ bod_n ^ hang_n << 8
    uint16_t head, count;
    uint32_t boot_reset;    // reset reason of this start
    diag_ev_t ev[DIAG_RING];
    diag_hb_t hb;
    // The last brown-out interrupt (IDF's ISR calls diag_bod just before its software reset).
    uint32_t bod_n;         // since power-on
    uint64_t bod_ticks;     // LP timer then, raw (converted at the next start: bod_ms)
    uint32_t bod_ms;
    diag_hb_t bod_hb;       // the heartbeat then
    uint16_t bod_head, bod_pad;
    uint32_t bod_regs[2];   // brown-out control, raw interrupt
    // The last radio-start hang.
    uint32_t hang_n;
    uint32_t hang_ms;
    uint8_t hang_step, hang_reset, hang_pad[2];
    uint32_t hang_regs[8];  // see HANG_REGS
    uint32_t test;          // a test asked for (diag_test_take), written over JTAG
} diag_t;

// tools/diag_read.py reads these offsets.
_Static_assert(offsetof(diag_t, ev) == 16 && offsetof(diag_t, hb) == 400 && offsetof(diag_t, bod_n) == 408 &&
                   offsetof(diag_t, bod_ticks) == 416 && offsetof(diag_t, bod_hb) == 428 && offsetof(diag_t, bod_head) == 436 &&
                   offsetof(diag_t, bod_regs) == 440 && offsetof(diag_t, hang_n) == 448 && offsetof(diag_t, hang_regs) == 460 &&
                   offsetof(diag_t, test) == 492,
               "diag_t layout changed: update tools/diag_read.py and DIAG_MAGIC");
static RTC_NOINIT_ATTR diag_t s_diag;
static bool s_persist;
static esp_timer_handle_t s_guard;
static uint32_t s_boot_count;  // (diag_init)
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static const uint32_t HANG_REGS[8] = {
    0x600A00C0, 0x600A00CC,  // the RF register libphy polls (bit 8 of 0xCC never set in the hang)
    0x600B2C00, 0x600B2C10,  // LP_ANA: brown-out mode0 control, raw interrupts
    0x60096110,              // PCR SYSCLK_CONF
    0x600AF018,              // MODEM_LPCON clock config
    0x600B0068, 0x600B007C,  // PMU (differed between the stuck and the healthy state)
};

static inline IRAM_ATTR uint32_t seal_of(void)
{
    return s_diag.magic ^ s_diag.head ^ ((uint32_t)s_diag.count << 16) ^ s_diag.bod_n ^ (s_diag.hang_n << 8);
}
static inline IRAM_ATTR void seal(void) { s_diag.check = seal_of(); }

static uint32_t lp_ms(void) { return (uint32_t)(esp_rtc_get_time_us() / 1000); }

// From IDF's brown-out ISR (IRAM, flash may be off: registers and RTC RAM only).
static void IRAM_ATTR diag_bod(void)
{
    REG_SET_BIT(LP_TIMER_UPDATE_REG, LP_TIMER_MAIN_TIMER_UPDATE);
    uint32_t lo = REG_READ(LP_TIMER_MAIN_BUF0_LOW_REG), hi = REG_READ(LP_TIMER_MAIN_BUF0_HIGH_REG) & 0xFFFF;
    s_diag.bod_ticks = ((uint64_t)hi << 32) | lo;
    s_diag.bod_ms = 0;
    s_diag.bod_hb = s_diag.hb;
    s_diag.bod_head = s_diag.head;
    s_diag.bod_regs[0] = REG_READ(0x600B2C00);
    s_diag.bod_regs[1] = REG_READ(0x600B2C10);
    s_diag.bod_n++;
    seal();
}

static void print(void)
{
    if (s_diag.bod_n)
        ESP_LOGW(TAG, "brown-outs since power-on %lu; the last at %lu ms: pwr %d, step %d, flags 0x%02x, beat %lu ms",
                 (unsigned long)s_diag.bod_n, (unsigned long)s_diag.bod_ms, s_diag.bod_hb.pwr, s_diag.bod_hb.step,
                 s_diag.bod_hb.flags, (unsigned long)s_diag.bod_hb.ms);
    if (s_diag.hang_n)
        ESP_LOGW(TAG, "radio-start hangs %lu; the last at %lu ms, step %d, after reset %d; 0x600A00CC %08lx",
                 (unsigned long)s_diag.hang_n, (unsigned long)s_diag.hang_ms, s_diag.hang_step, s_diag.hang_reset,
                 (unsigned long)s_diag.hang_regs[1]);
    int n = s_diag.count < 16 ? s_diag.count : 16;
    for (int i = n; i > 0; i--) {
        const diag_ev_t *e = &s_diag.ev[(s_diag.head + DIAG_RING - i) % DIAG_RING];
        ESP_LOGI(TAG, "  %10lu ms  ev %d  %d  %d", (unsigned long)e->ms, e->kind, e->a, e->b);
    }
}

void diag_init(int reset_reason, uint32_t boot_count)
{
    bool valid = s_diag.magic == DIAG_MAGIC && s_diag.check == seal_of() && s_diag.head < DIAG_RING &&
                 s_diag.count <= DIAG_RING;
    if (reset_reason == ESP_RST_POWERON || !valid) {
        memset(&s_diag, 0, sizeof s_diag);
        s_diag.magic = DIAG_MAGIC;
        seal();
    }
    // A brown-out's LP time, raw in the ISR, in ms now that the slow clock's calibration is known.
    if (s_diag.bod_n && !s_diag.bod_ms && s_diag.bod_ticks)
        s_diag.bod_ms = (uint32_t)((((s_diag.bod_ticks >> 8) * esp_clk_slowclk_cal_get()) >> (RTC_CLK_CAL_FRACT - 8)) / 1000);
    s_persist = reset_reason == ESP_RST_BROWNOUT || reset_reason == ESP_RST_PANIC || reset_reason == ESP_RST_INT_WDT ||
                reset_reason == ESP_RST_TASK_WDT || reset_reason == ESP_RST_WDT;
    s_diag.boot_reset = (uint32_t)reset_reason;
    s_boot_count = boot_count;
    s_diag.hb.step = 0;
    diag_ev(DEV_BOOT, (uint8_t)reset_reason, (uint16_t)boot_count);
    esp_brownout_register_callback(diag_bod);
    print();
}

// The fault list in NVS: the first FAULT_MAX abnormal resets since it was last cleared, each with the
// diagnostics record and the wake log as they were at that reset. A list, not a ring: once full nothing more
// is written, so a fault that repeats forever can't wear the flash, and the first faults (the ones that
// say how it started) are kept. Cleared by diag_clear (a new firmware image, default settings).
// Keys "f0".."f9", and "fn" the number used. tools/diag_read.py finds the entries by FAULT_MAGIC in a dump
// of the NVS partition (blob data sits contiguous in it).
#define FAULT_MAGIC 0xFA017001u
#define FAULT_MAX 10
#define FAULT_WLOG 256
typedef struct {
    uint32_t magic, index, wlog_len;
    uint8_t wlog[FAULT_WLOG];  // the wake log characteristic's value (main.c wake_log_read)
    diag_t diag;
} fault_t;

// Core dumps: the coredump partition holds one, and every panic used to erase and rewrite it (64 KB) with no
// limit. Now only the first DUMP_MAX since the last clear are written by the guard (the first is the one that shows
// how a fault started); after that it resets the same way, with the same reset reason, but without a dump. Counted
// in NVS ("cd") at the start after each such reset; diag_clear resets the count (the dump itself stays until the
// next one overwrites it). Other panics (an assert, a bad access) still write one each, over whatever was there.
//
// The task watchdog keeps its own: its first dump since the last clear is copied, at the next start, from the
// coredump partition to the "wdtdump" partition (WDT_HDR bytes of header, then the dump image as the coredump
// partition holds it), where later panics don't reach it. Until that copy is there, the watchdog writes a dump each
// time; once it is, it resets without one. Read it with esptool read-flash 0x610000 0x10000 and skip the header.
#define DUMP_MAX 1
#define WDT_DUMP_SUBTYPE 0x43
#define WDT_DUMP_MAGIC 0xD0D7A5C1u
#define WDT_MARK 0x7D0D7A5Eu
#define WDT_HDR 16
typedef struct {
    uint32_t magic, size, lp_ms, boot;  // boot: the boot count of the start that copied it
} wdt_hdr_t;
static bool s_dump_ok = true;      // the guard may write a dump
static bool s_wdt_dump_ok = true;  // the task watchdog may write one (its own copy is still empty)
static RTC_NOINIT_ATTR uint32_t s_wdt_mark;  // WDT_MARK: the watchdog's reset wrote a dump (copied at the next start)
// The checksum (its last 4 bytes) of the dump the coredump partition held at the last start: a watchdog reset's
// dump is copied only if the one there now is new, so a dump write that failed doesn't pass the one before it (an
// assert's, say) off as the watchdog's. (A watchdog panic records no reason text to tell them apart by.)
#define SEEN_CHECK 0x5EE4D0C5u
static RTC_NOINIT_ATTR uint32_t s_dump_seen, s_dump_seen_check;

static const esp_partition_t *wdt_part(void)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)WDT_DUMP_SUBTYPE, "wdtdump");
}

static bool wdt_kept(const esp_partition_t *p)
{
    wdt_hdr_t h;
    return p && esp_partition_read(p, 0, &h, sizeof h) == ESP_OK && h.magic == WDT_DUMP_MAGIC;
}

static uint32_t dump_sum(void)
{
    size_t addr = 0, size = 0;
    uint32_t sum = 0;
    if (esp_core_dump_image_get(&addr, &size) != ESP_OK || size < 8 || esp_flash_read(NULL, &sum, addr + size - 4, 4) != ESP_OK)
        return 0;
    return sum ? sum : 1;
}

static void dump_seen_note(uint32_t sum)
{
    s_dump_seen = sum;
    s_dump_seen_check = sum ^ SEEN_CHECK;
}

// The dump the watchdog's reset just wrote, into its own partition: the data first, the header last, so a copy cut
// short doesn't read as kept.
static bool wdt_copy(const esp_partition_t *p)
{
    size_t addr = 0, size = 0;
    if (esp_core_dump_image_check() != ESP_OK || esp_core_dump_image_get(&addr, &size) != ESP_OK || !size ||
        size > p->size - WDT_HDR) {
        ESP_LOGW(TAG, "task watchdog reset: no usable core dump to keep");
        return false;
    }
    uint32_t span = (WDT_HDR + size + 4095) & ~4095u;
    if (esp_partition_erase_range(p, 0, span) != ESP_OK) return false;
    uint8_t *buf = malloc(1024);
    if (!buf) return false;
    bool ok = true;
    for (size_t off = 0; ok && off < size; off += 1024) {
        size_t n = size - off < 1024 ? size - off : 1024;
        ok = esp_flash_read(NULL, buf, addr + off, n) == ESP_OK && esp_partition_write(p, WDT_HDR + off, buf, n) == ESP_OK;
    }
    free(buf);
    wdt_hdr_t h = {.magic = WDT_DUMP_MAGIC, .size = (uint32_t)size, .lp_ms = lp_ms(), .boot = s_boot_count};
    if (ok) ok = esp_partition_write(p, 0, &h, sizeof h) == ESP_OK;
    ESP_LOGW(TAG, "task watchdog reset: core dump (%u bytes) %s", (unsigned)size, ok ? "kept in wdtdump" : "copy FAILED");
    return ok;
}

static void dump_count(void)
{
    int r = (int)s_diag.boot_reset;
    uint8_t n = 0;
    config_blob_load("cd", &n, 1);
    if ((r == ESP_RST_PANIC || r == ESP_RST_INT_WDT) && n < DUMP_MAX) {
        n++;
        config_blob_save("cd", &n, 1);
    }
    s_dump_ok = n < DUMP_MAX;
    if (!s_dump_ok) ESP_LOGI(TAG, "core dump already kept: later guard resets go without one");
    const esp_partition_t *p = wdt_part();
    bool kept = wdt_kept(p);
    uint32_t sum = dump_sum();
    bool fresh = sum && (s_dump_seen_check != (s_dump_seen ^ SEEN_CHECK) || sum != s_dump_seen);
    if (p && !kept && r == ESP_RST_TASK_WDT && s_wdt_mark == WDT_MARK) {
        if (fresh) kept = wdt_copy(p);
        else ESP_LOGW(TAG, "task watchdog reset: its core dump wasn't written (the partition holds the one before)");
    }
    s_wdt_mark = 0;
    dump_seen_note(sum);
    s_wdt_dump_ok = p && !kept;
    if (kept) ESP_LOGI(TAG, "task watchdog core dump already kept: later watchdog resets go without one");
}

static void wdt_dump_forget(void)
{
    const esp_partition_t *p = wdt_part();
    if (p && wdt_kept(p)) esp_partition_erase_range(p, 0, 4096);
}
// A reset that reads as the one it stands for (as IDF's brown-out ISR does it), without a dump.
static void IRAM_ATTR reset_no_dump(esp_reset_reason_t why)
{
    esp_reset_reason_set_hint(why);
    esp_rom_software_reset_system();
}
// IDF's task watchdog calls this (if defined) just before its panic.
void IRAM_ATTR esp_task_wdt_isr_user_handler(void)
{
    if (!s_wdt_dump_ok) reset_no_dump(ESP_RST_TASK_WDT);
    s_wdt_mark = WDT_MARK;  // (the panic writes the dump: the next start keeps it)
}

void diag_persist(const uint8_t *wlog, size_t wlog_len)
{
    dump_count();
    if (!s_persist) return;
    s_persist = false;
    uint8_t n = 0;
    config_blob_load("fn", &n, 1);
    if (n >= FAULT_MAX) {
        ESP_LOGW(TAG, "abnormal reset (%lu): the fault list is full (%d), not saved", (unsigned long)s_diag.boot_reset, n);
        return;
    }
    fault_t *f = calloc(1, sizeof *f);
    if (!f) return;
    f->magic = FAULT_MAGIC;
    f->index = n;
    f->wlog_len = wlog_len > FAULT_WLOG ? FAULT_WLOG : wlog_len;
    if (wlog) memcpy(f->wlog, wlog, f->wlog_len);
    f->diag = s_diag;
    char key[4] = {'f', (char)('0' + n), 0};
    config_blob_save(key, f, sizeof *f);
    free(f);
    n++;
    config_blob_save("fn", &n, 1);
    ESP_LOGW(TAG, "abnormal reset (%lu): saved as fault %d of %d in NVS", (unsigned long)s_diag.boot_reset, n, FAULT_MAX);
}

void diag_clear(void)
{
    memset(&s_diag, 0, sizeof s_diag);
    s_diag.magic = DIAG_MAGIC;
    seal();
    s_persist = false;
    char key[4] = {'f', '0', 0};
    for (int i = 0; i < FAULT_MAX; i++) {
        key[1] = (char)('0' + i);
        config_blob_erase(key);
    }
    config_blob_erase("fn");
    config_blob_erase("diag");  // (the single copy before the list)
    config_blob_erase("cd");
    s_dump_ok = true;  // (the dump itself is left: the next fault's overwrites it)
    wdt_dump_forget();
    s_wdt_dump_ok = wdt_part() != NULL;
    dump_seen_note(dump_sum());
    ESP_LOGI(TAG, "diagnostics and the fault list cleared");
}

void diag_ev(uint8_t kind, uint8_t a, uint16_t b)
{
    uint32_t ms = lp_ms();
    taskENTER_CRITICAL(&s_mux);
    s_diag.ev[s_diag.head] = (diag_ev_t){.ms = ms, .kind = kind, .a = a, .b = b};
    s_diag.head = (s_diag.head + 1) % DIAG_RING;
    if (s_diag.count < DIAG_RING) s_diag.count++;
    seal();
    taskEXIT_CRITICAL(&s_mux);
}

void diag_beat(uint8_t pwr, uint8_t flags)
{
    s_diag.hb.ms = lp_ms();
    s_diag.hb.pwr = pwr;
    s_diag.hb.flags = flags;
}

static void (*s_hang_hook)(void);
void diag_set_hang_hook(void (*fn)(void)) { s_hang_hook = fn; }

// The guard (esp_timer task, above the game loop's priority, so it runs while that spins).
static void guard_fired(void *arg)
{
    s_diag.hang_n++;
    s_diag.hang_ms = lp_ms();
    s_diag.hang_step = s_diag.hb.step;
    s_diag.hang_reset = (uint8_t)s_diag.boot_reset;
    for (int i = 0; i < 8; i++) s_diag.hang_regs[i] = REG_READ(HANG_REGS[i]);
    seal();
    diag_ev(DEV_HANG, s_diag.hang_step, (uint16_t)s_diag.boot_reset);
    ESP_LOGE(TAG, "radio start hung at step %d (start after reset %lu): 0x600A00CC = %08lx; aborting for a core dump",
             s_diag.hang_step, (unsigned long)s_diag.boot_reset, (unsigned long)s_diag.hang_regs[1]);
    if (s_hang_hook) s_hang_hook();
    if (!s_dump_ok) reset_no_dump(ESP_RST_PANIC);
    abort();
}

void diag_radio(uint8_t step)
{
    s_diag.hb.step = step == DIAG_RADIO_DONE ? 0 : step;
    s_diag.hb.ms = lp_ms();
    diag_ev(DEV_RADIO, step, 0);
    if (step == DIAG_RADIO_START) {
        if (!s_guard) {
            const esp_timer_create_args_t a = {.callback = guard_fired, .name = "radio_guard"};
            esp_timer_create(&a, &s_guard);
        }
        if (s_guard) esp_timer_start_once(s_guard, DIAG_RADIO_GUARD_MS * 1000ULL);
    } else if (step == DIAG_RADIO_DONE && s_guard) {
        esp_timer_stop(s_guard);
    }
}

int diag_test_take(void)
{
    int t = (int)s_diag.test;
    if (t) s_diag.test = 0;
    return t >= 1 && t <= 2 ? t : 0;
}

void diag_test_run(int kind)
{
    diag_ev(DEV_BOD_TEST, (uint8_t)kind, 0);
    if (kind == 1) {
        // Meant as a real brown-out interrupt at a good supply: level 0 is the highest threshold (2 is
        // 3.27 V). If the rail is below it, the detector acts as on a sag (RF and flash power-down) and
        // IDF's ISR resets; on units 1 and 4 the rail is above it and nothing happens.
        ESP_LOGW(TAG, "test: brown-out threshold raised to level 0");
        vTaskDelay(pdMS_TO_TICKS(50));
        brownout_ll_set_threshold(0);
        vTaskDelay(pdMS_TO_TICKS(500));
        brownout_ll_set_threshold(CONFIG_ESP_BROWNOUT_DET_LVL);
        ESP_LOGW(TAG, "test: no brown-out at level 0 (the rail is above it); threshold back to %d", CONFIG_ESP_BROWNOUT_DET_LVL);
    } else if (kind == 2) {
        ESP_LOGW(TAG, "test: the software reset IDF's brown-out ISR does, with its hint");
        vTaskDelay(pdMS_TO_TICKS(50));
        esp_reset_reason_set_hint(ESP_RST_BROWNOUT);
        esp_rom_software_reset_system();
    }
}
