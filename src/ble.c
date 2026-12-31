#include "ble.h"
#include <string.h>
#include "diag.h"
#include "esp_bt.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "host/ble_hs.h"
#include "../src/ble_hs_conn_priv.h"  // (link_inflight)
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "esp_app_desc.h"
#include "scan.h"
#include "stats.h"
#include "gatt_table.h"
#include "update.h"

static const char *TAG = "ble";

// (the services and characteristics: gatt_table.h, shared with the update loader)
static const ble_uuid128_t SVC_UUID = BTN_UUID(APP_SVC);
static const ble_uuid128_t NET_UUID = BTN_UUID(0x06);

// Two advertising sets: legacy 1M (Chrome can only connect through legacy adverts) and
// extended connectable on Coded PHY, primary and secondary (range; buttons and apps).
enum { ADV_LEGACY = 0, ADV_CODED = 1, ADV_SETS };

// Connection parameters for phones, asked of the central by PHY (units: 1.25 ms; 10 ms).
// Coded events cost about 5x the airtime of 1M ones, so the interval is longer there.
// The long supervision timeout rides out fades at range instead of dropping the link.
#define CONN_ITVL_1M_MIN 24     // 30 ms
#define CONN_ITVL_1M_MAX 40     // 50 ms
#define CONN_ITVL_CODED_MIN 64  // 80 ms
#define CONN_ITVL_CODED_MAX 80  // 100 ms
#define CONN_ITVL_OFF_MIN 320   // 400 ms: powered off, phones only, nothing is time-critical
#define CONN_ITVL_OFF_MAX 400   // 500 ms
#define CONN_SUPERVISION 2000   // 20 s
// Button-to-button links (we are central): slower, since state is only sent when it changes.
#define BTN_ITVL_MIN 180        // 225 ms
#define BTN_ITVL_MAX 220        // 275 ms
// Peripheral latency on button links: with nothing to send the peripheral answers only every other
// event, but it can send on any event, so its data still goes at once; data to it waits up to one
// more interval. (The central still transmits every event.)
#define BTN_LATENCY 1

// TX power on links (link_tick has the rules).
#define TX_BASE_DBM 9            // the controller's default (CONFIG_BT_LE_DFT_TX_POWER_LEVEL_P9)
#define TX_MAX_DBM 9             // the most a link is given (the C6 goes to +20)
#define TX_OFF_DBM 6             // off (as the adverts then: adv_configure)

// Coded scans for other buttons: 600 ms of listening (more than one 500-550 ms advert interval),
// often for the first minute after boot, then every 15 s or so. Not while powered off.
#define SCAN_MS 600
#define SCAN_OFF_MS 2600  // on 1M, for nodes that are off
static uint32_t s_scan_ms = SCAN_MS;  // the mesh scan that's going
#define SCAN_EARLY_EVERY_MS 3000
#define SCAN_EARLY_FOR_MS 180000
#define SCAN_EVERY_MS 15000
// Scanning for devices (trackers, phones; scan.c): passive, on 1M, the window the whole interval, with no
// end of its own. It stops for a Coded scan or a connect attempt and starts again after.
#define TRACK_ITVL_MS 100
enum { SCAN_NONE = 0, SCAN_CODED, SCAN_TRACK };
#define PHONE_SLOTS 2  // connections kept free for phones (buttons don't connect out into these)
#define CONNECT_TIMEOUT_MS 3000
#define CONNECT_TURN_MS 5500  // to turn a node on (connect_to)
static uint32_t s_connect_ms = CONNECT_TIMEOUT_MS;  // the pending connect's

// Link-layer data length asked for on every link: a whole 247-byte ATT MTU (244-byte frame) in one
// packet, instead of 27-byte fragments that each pay the packet overhead (about 720 us on Coded S8).
// The time allows that length on Coded S8 (17040 us, the most there is); the controller uses less on 1M.
#define DATA_LEN_OCTETS 251
#define DATA_LEN_TIME_US 17040
// Largest network frame per link: on Coded a long packet holds the radio (about 64 us a byte: a
// 244-byte frame is about 16 ms on S8, and Coded has no interleaving, so a burst of interference
// anywhere in it loses the whole packet), so keep frames short there; 1M can use the whole ATT payload.
// With the data length above, a 120-byte frame is one packet of about 9 ms on S8.
#define FRAME_MAX_CODED 120

#define VAL_MAX 80  // (config_t: 67 bytes)
#define WAKES_MAX 256  // the wake log's value (a long read past the MTU)
#define READ_MAX 512   // the largest read value (the stats: 4 + 4 sets x 116 bytes)
#define LINK_LEN 9
#define MAX_CONN CONFIG_BT_NIMBLE_MAX_CONNECTIONS

typedef struct {
    bool used;
    bool central;  // we initiated (a button link)
    uint16_t h;
    ble_addr_t peer;
    uint16_t net_h;  // central: the peer's network characteristic value handle (0 until discovered)
    uint16_t svc_end;
    volatile bool coded;
    uint8_t param_tries;  // phone links: interval requests since the last change of speed
    volatile uint8_t kind;  // LINK_*: what the other end said it is in its hello (ble_set_link_kind)
    bool len_asked;         // the data length request has gone (after any PHY change we asked for)
    uint32_t phy_try_at;    // host ms of our last request to move this link to Coded (0: none)
    // Automatic PHY and TX power (link_tick, below).
    uint8_t phy;            // our transmit PHY now (BLE_GAP_LE_PHY_*)
    bool s2;                // on Coded: our transmit coding is S2 (else S8); fixed at each move onto Coded
    bool pref_s2;           // the coding our last PHY request named (what a move onto Coded will use)
    bool have_rssi;
    int16_t rx16;           // filtered RSSI of the peer, dBm x 16
    int8_t peer_tx, peer_rssi;  // the peer's last link report: its TX power, its filtered RSSI of us (127 unknown)
    uint8_t peer_lv;        // and its transmit PHY and coding (LV_*)
    bool peer_mobile;       // and that it's mobile
    uint32_t peer_at;       // host ms of that report (0: none yet)
    int8_t tx_dbm;          // our TX power on this link
    uint32_t up_at;         // host ms the link came up
    uint32_t good_since;    // host ms the filtered RSSI has been good enough for a faster PHY (0: it isn't)
    uint32_t phy_req_at;    // host ms of our PHY request still waiting for its outcome (0: none)
    uint32_t last_faster_at, last_slower_at;  // host ms of our last move each way (0: none yet)
    uint8_t flaps;          // slower soon after faster: each one doubles the wait before trying faster again
    uint8_t req_lv;         // the level (LV_*) our pending request asked for
    bool req_faster;        // and it was a move faster
    bool phone_prefs;       // ask_coded set this link's preference to Coded only (cleared if it's a button)
    bool up;                // (central) set up: the hellos can go
    bool phone_fast;        // the page wants this link fast (ble_phone_fast)
    bool fast_expired;      // ... and has for PHONE_FAST_MAX_MS: Coded until it asks again
    uint32_t fast_at;       // host ms it asked
} conn_t;

static uint32_t host_ms(void) { return ble_npl_time_ticks_to_ms32(ble_npl_time_get()); }

static SemaphoreHandle_t s_mu;
static QueueHandle_t s_q, s_evq;
static uint8_t s_state[VAL_MAX], s_config[VAL_MAX];
static size_t s_state_len, s_config_len;
static uint16_t gatt_h[GATT_CHR_N];  // value handles, by CHR_*
static uint8_t s_own_addr_type;
static volatile uint16_t s_node_id;
static volatile bool s_synced;
static volatile int s_conns;
static volatile bool s_slow;  // "off": slow adverts at lower power, no scanning
static bool s_mobile;          // this node's place mode is mobile (ble_set_mobile)
static bool s_mesh = true;     // the mesh setting (ble_set_mesh)
static int (*s_reach)(uint16_t id);
static int reach(uint16_t id) { return s_reach ? s_reach(id) : 0; }
static bool s_adv_ready;      // both sets configured with the current speed and name (host task only)
static volatile bool s_track; // scanning for devices is wanted (the setting)
static volatile bool s_hold;  // scanning held (FTM ranging)
static uint8_t s_scan_kind;   // SCAN_*: what the running scan is (host task only)
static struct ble_npl_event s_track_ev;
static bool s_connecting;     // an outgoing connection is being set up
static uint32_t s_connecting_at, s_scan_at;  // when it started; when the running scan started (host ms)
static uint32_t s_synced_at;
static conn_t s_conn[MAX_CONN];
static struct ble_npl_event s_restart_ev;
static struct ble_npl_callout s_scan_co;
static struct ble_npl_event s_coded_ev;  // (ble_coded_scan_now: scan_start, from the schedule)
static volatile bool s_sched_coded;
static struct ble_npl_callout s_adv_co;  // advertising retry, after a failure to configure or start
static struct ble_npl_callout s_param_co;
static struct ble_npl_callout s_link_co;  // link_tick: PHY and TX power by link

static int chr_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg);
static void request_params(uint16_t conn, bool coded);
static bool ask_coded(conn_t *c);
static void set_tx(conn_t *c, int dbm);
static void link_tick_kick(void);
static void air_frame(uint16_t conn, size_t n, bool rx);
static void track_start(void);
static void track_ev_fn(struct ble_npl_event *ev);

static const struct ble_gatt_svc_def SVCS[] = GATT_TABLE;

static const char *phy_name(uint8_t phy)
{
    return phy == BLE_GAP_LE_PHY_1M      ? "1M"
           : phy == BLE_GAP_LE_PHY_2M    ? "2M"
           : phy == BLE_GAP_LE_PHY_CODED ? "Coded"
                                         : "?";
}

static uint16_t addr_node_id(const ble_addr_t *a) { return (uint16_t)(a->val[1] << 8 | a->val[0]); }

static conn_t *conn_get(uint16_t h)
{
    for (int i = 0; i < MAX_CONN; i++)
        if (s_conn[i].used && s_conn[i].h == h) return &s_conn[i];
    return NULL;
}

// The connections there are, from their slots. (Until 2026-12-29 counted up and down with the events, but one that fails
// to establish (0x3E) sends a disconnect with no connect before it: the count fell short, and a button switched off
// with a page linked took it for alone, and slept through the page's commands for up to an hour.)
static int conns_used(void)
{
    int n = 0;
    for (int i = 0; i < MAX_CONN; i++) n += s_conn[i].used;
    return n;
}

// Links known to be phones (the stats' phone-free window follows them).
static int phone_links(void)
{
    int n = 0;
    for (int i = 0; i < MAX_CONN; i++)
        if (s_conn[i].used && s_conn[i].kind == LINK_PHONE) n++;
    return n;
}

static TaskHandle_t s_notify_task;
void ble_set_notify_task(void *task) { s_notify_task = (TaskHandle_t)task; }
static size_t (*s_wakes_reader)(uint8_t *buf, size_t max);
void ble_set_wakes_reader(size_t (*fn)(uint8_t *buf, size_t max)) { s_wakes_reader = fn; }
static size_t (*s_usb_reader)(uint8_t *buf, size_t max);
void ble_set_usb_reader(size_t (*fn)(uint8_t *buf, size_t max)) { s_usb_reader = fn; }

#define EVQ_LEN 32
#define EVQ_KEEP 8  // scan report frames aren't queued with fewer places than this left
static uint32_t s_scan_dropped;

static void post_ev(uint8_t kind, uint16_t h, bool central, struct os_mbuf *om)
{
    static ble_ev_t e;  // host task only; too big for its stack
    e.kind = kind;
    e.conn = h;
    e.central = central;
    e.len = 0;
    if (om) {
        uint16_t len = 0;
        if (OS_MBUF_PKTLEN(om) > BLE_FRAME_MAX) {
            ESP_LOGW(TAG, "conn %d: frame too long (%d), dropped", h, OS_MBUF_PKTLEN(om));
            return;
        }
        if (ble_hs_mbuf_to_flat(om, e.data, sizeof e.data, &len) != 0) return;
        e.len = len;
        if (kind == BLE_EV_FRAME && len >= 2 && e.data[1] == BLE_FRAME_TYPE_SCAN && uxQueueSpacesAvailable(s_evq) < EVQ_KEEP) {
            s_scan_dropped++;
            return;
        }
        if (kind == BLE_EV_FRAME) air_frame(h, len, true);
    }
    if (xQueueSend(s_evq, &e, 0) != pdTRUE) ESP_LOGW(TAG, "conn %d: network queue full, event %d dropped", h, kind);
    else if (s_notify_task) xTaskNotifyGive(s_notify_task);  // the game loop may be in a long sleep (off)
}

// The reading connection's own link: PHYs, interval, latency, supervision timeout, RSSI.
static void link_info(uint16_t conn, uint8_t *buf)
{
    struct ble_gap_conn_desc d;
    uint8_t tx = 0, rx = 0;
    int8_t rssi = 127;  // unknown
    memset(buf, 0, LINK_LEN);
    int rc = ble_gap_conn_find(conn, &d);
    if (rc) {
        ESP_LOGW(TAG, "conn %d: link read, not found (%d)", conn, rc);
        return;
    }
    rc = ble_gap_read_le_phy(conn, &tx, &rx);
    if (rc) ESP_LOGW(TAG, "conn %d: read phy: %d", conn, rc);
    rc = ble_gap_conn_rssi(conn, &rssi);
    if (rc) {
        ESP_LOGW(TAG, "conn %d: read rssi: %d", conn, rc);
        rssi = 127;
    }
    buf[0] = tx;
    buf[1] = rx;
    buf[2] = d.conn_itvl & 0xff;
    buf[3] = d.conn_itvl >> 8;
    buf[4] = d.conn_latency & 0xff;
    buf[5] = d.conn_latency >> 8;
    buf[6] = d.supervision_timeout & 0xff;
    buf[7] = d.supervision_timeout >> 8;
    buf[8] = (uint8_t)rssi;
}

// The loader's service, in the app: the same exchange writes the loader itself (update.h), as the loader's writes the
// app. Its data goes from the mbufs it came in to the flash, here on the host task: no buffer of its own.
static volatile int s_ldr_conn = -1;  // the page writing it
void ble_ldr_status(void)
{
    int conn = s_ldr_conn;
    if (conn < 0) return;
    uint8_t b[UPDATE_STATUS_LEN];
    update_ldr_status(b);
    struct os_mbuf *om = ble_hs_mbuf_from_flat(b, sizeof b);
    if (om) ble_gatts_notify_custom((uint16_t)conn, gatt_h[CHR_LDR_CTL], om);  // (one that's lost: the page asks)
}
static int ldr_access(uint16_t conn, int which, struct ble_gatt_access_ctxt *ctxt)
{
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        char t[40];
        if (which == CHR_LDR_INFO) {  // "app": this isn't the loader; then the loader's room, and the MTU
            int n = snprintf(t, sizeof t, "app\n%lu\n%u", (unsigned long)update_ldr_room(), ble_att_mtu(conn));
            return os_mbuf_append(ctxt->om, t, (uint16_t)n) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        update_ldr_status((uint8_t *)t);
        return os_mbuf_append(ctxt->om, t, UPDATE_STATUS_LEN) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return BLE_ATT_ERR_UNLIKELY;
    uint16_t n = OS_MBUF_PKTLEN(ctxt->om);
    if (which == CHR_LDR_CTL) {
        uint8_t b[UPDATE_LDR_BEGIN_LEN];
        if (n < 1 || n > sizeof b || ble_hs_mbuf_to_flat(ctxt->om, b, sizeof b, &n)) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        if (s_ldr_conn >= 0 && s_ldr_conn != conn) return BLE_ATT_ERR_UNLIKELY;  // (another page is at it)
        if (!update_ldr_ctl(b, n)) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        bool on = update_ldr_busy();
        conn_t *c = conn_get(conn);
        if (on && c && !c->central) c->kind = LINK_PHONE;  // (an update page says no hello)
        ble_phone_fast(conn, on);
        s_ldr_conn = conn;
        ble_ldr_status();
        if (!on) s_ldr_conn = -1;
        return 0;
    }
    uint8_t o[4];
    if (which != CHR_LDR_DATA || n < 5 || os_mbuf_copydata(ctxt->om, 0, 4, o)) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    if (s_ldr_conn != conn) return 0;
    bool tell = update_ldr_data_at(o[0] | o[1] << 8 | o[2] << 16 | (uint32_t)o[3] << 24, n - 4u);
    size_t skip = 4;
    for (struct os_mbuf *m = ctxt->om; m; m = SLIST_NEXT(m, om_next)) {
        if (m->om_len > skip) tell |= update_ldr_data(m->om_data + skip, m->om_len - skip);
        skip = m->om_len > skip ? 0 : skip - m->om_len;
    }
    if (tell) ble_ldr_status();
    if (s_notify_task && update_ldr_checking()) xTaskNotifyGive(s_notify_task);  // (update_tick does the rest)
    return 0;
}
void ble_ldr_done(void)
{
    int conn = s_ldr_conn;
    ble_ldr_status();
    if (conn >= 0) ble_phone_fast((uint16_t)conn, false);
    s_ldr_conn = -1;
}

static int chr_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    int which = (int)(intptr_t)arg;
    if (which >= CHR_LDR_INFO) return ldr_access(conn, which, ctxt);
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        static uint8_t buf[READ_MAX];  // host task only
        size_t n = 0;
        if (which == CHR_WAKES) {
            n = s_wakes_reader ? s_wakes_reader(buf, WAKES_MAX) : 0;
        } else if (which == CHR_STATS) {
            n = stats_read(buf, sizeof buf);
        } else if (which == CHR_USB) {
            n = s_usb_reader ? s_usb_reader(buf, sizeof buf) : 0;
        } else if (which == CHR_DETAIL) {
            n = stats_read_detail(buf, sizeof buf);
        } else if (which == CHR_FW) {
            const esp_app_desc_t *d = esp_app_get_description();
            const uint8_t *e = d->app_elf_sha256;  // the start of the ELF hash: this exact binary
            int k = snprintf((char *)buf, sizeof buf, "git:%s elf:%02x%02x%02x%02x%02x\n%s\n%s\n%s\n%s\n%04X\n%d", d->version, e[0],
                             e[1], e[2], e[3], e[4], d->date, d->time, update_board(), update_loader_version(),
                             s_node_id, update_loader_same_address());
            n = k < 0 ? 0 : (size_t)k < sizeof buf ? (size_t)k : sizeof buf - 1;
        } else if (which == CHR_LINK) {
            link_info(conn, buf);
            n = LINK_LEN;
        } else {
            xSemaphoreTake(s_mu, portMAX_DELAY);
            if (which == CHR_STATE) {
                n = s_state_len;
                memcpy(buf, s_state, n);
            } else if (which == CHR_CONFIG) {
                n = s_config_len;
                memcpy(buf, s_config, n);
            }
            xSemaphoreGive(s_mu);
        }
        return os_mbuf_append(ctxt->om, buf, n) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR && which == CHR_NET) {
        if (OS_MBUF_PKTLEN(ctxt->om) > BLE_FRAME_MAX) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        if (uxQueueSpacesAvailable(s_evq) == 0) return BLE_ATT_ERR_INSUFFICIENT_RES;
        post_ev(BLE_EV_FRAME, conn, false, ctxt->om);
        return 0;
    }
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        ble_msg_t m = {.kind = which == CHR_CONFIG ? BLE_MSG_CONFIG : BLE_MSG_COMMAND};
        uint16_t len = 0;
        if (OS_MBUF_PKTLEN(ctxt->om) > BLE_MSG_MAX) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        if (ble_hs_mbuf_to_flat(ctxt->om, m.data, sizeof m.data, &len) != 0) return BLE_ATT_ERR_UNLIKELY;
        m.len = (uint8_t)len;
        if (xQueueSend(s_q, &m, 0) != pdTRUE) return BLE_ATT_ERR_INSUFFICIENT_RES;
        if (s_notify_task) xTaskNotifyGive(s_notify_task);  // (the game loop may be in a long sleep: off)
        return 0;
    }
    return BLE_ATT_ERR_UNLIKELY;
}

static int gap_event(struct ble_gap_event *ev, void *arg);
static volatile uint32_t s_disc_n;  // advert reports since the last ble_buf_stats
static void msys_sample(void);

// ---- advertising ------------------------------------------------------------

// ---- airtime estimate (stats.h says what it counts) ----------------------------
// Packet times by payload n (the PDU's payload, after its 2-byte header): 1M is preamble 1, access
// address 4, header 2, CRC 3 bytes at 8 us; Coded S8 is FEC block 1 (preamble, access address, CI,
// TERM1: 376 us), then header, payload and CRC at 64 us a byte, and TERM2 (24 us).
#define PKT_1M_US(n) (((n) + 10) * 8)
#define PKT_S8_US(n) (720 + (n) * 64)
// 2M: a 2-byte preamble, then as 1M at 4 us a byte. S2: FEC block 1 as S8, then header, payload and CRC at 16 us a
// byte, and TERM2 (6 us).
#define PKT_2M_US(n) (((n) + 11) * 4)
#define PKT_S2_US(n) (462 + (n) * 16)
#define LISTEN_1M_US 200  // after a connectable advert packet: the 150 us gap and long enough to hear a preamble
#define LISTEN_S8_US 500
#define ATT_L2CAP 7       // header bytes a network frame carries on the air (ATT 3, L2CAP 4)
static uint16_t s_adv_len[2], s_adv_period_ms[2] = {130, 530};
static SemaphoreHandle_t s_air_mu;
static uint32_t s_air_at;  // host ms the schedule's airtime was last brought up to

// One packet of payload n on a link: ours at our transmit PHY; the peer's (rx) at the PHY and coding its link report
// last said, else taken as ours (its coding on Coded is its own choice, and the host isn't told it).
static uint32_t pkt_us_dir(const conn_t *c, uint32_t n, bool rx)
{
    if (!c) return PKT_1M_US(n);
    int lv = rx && c->peer_at ? c->peer_lv
             : c->phy == BLE_GAP_LE_PHY_2M ? 0 : c->phy == BLE_GAP_LE_PHY_1M ? 1 : c->s2 ? 2 : 3;
    return lv == 0 ? PKT_2M_US(n) : lv == 1 ? PKT_1M_US(n) : lv == 2 ? PKT_S2_US(n) : PKT_S8_US(n);
}

// The schedule's airtime since the last call: adverts and connection events (frames and scans are
// counted as they happen).
static void air_accrue(void)
{
    if (!s_air_mu) return;
    xSemaphoreTake(s_air_mu, portMAX_DELAY);
    uint32_t now = host_ms(), dt = now - s_air_at;
    s_air_at = now;
    if (s_synced && dt && dt < 600000) {
        if (ble_gap_ext_adv_active(ADV_LEGACY) && s_adv_period_ms[ADV_LEGACY]) {
            // ADV_IND on 37, 38, 39 (address 6 + data), each followed by listening for a request.
            uint64_t tx = 3 * PKT_1M_US(6 + s_adv_len[ADV_LEGACY]), rx = 3 * LISTEN_1M_US;
            stats_air(AIR_LEGACY, (uint32_t)(dt * tx / s_adv_period_ms[ADV_LEGACY]),
                      (uint32_t)(dt * rx / s_adv_period_ms[ADV_LEGACY]));
        }
        if (ble_gap_ext_adv_active(ADV_CODED) && s_adv_period_ms[ADV_CODED]) {
            // ADV_EXT_IND on 37, 38, 39 (extended header 7: flags, ADI, AuxPtr), then AUX_ADV_IND
            // (extended header 10: flags, AdvA, ADI; then the data), then listening for a connect request.
            uint64_t tx = 3 * PKT_S8_US(7) + PKT_S8_US(10 + s_adv_len[ADV_CODED]), rx = LISTEN_S8_US;
            stats_air(AIR_CODED, (uint32_t)(dt * tx / s_adv_period_ms[ADV_CODED]),
                      (uint32_t)(dt * rx / s_adv_period_ms[ADV_CODED]));
        }
        for (int i = 0; i < MAX_CONN; i++) {
            conn_t *c = &s_conn[i];
            struct ble_gap_conn_desc d;
            if (!c->used || ble_gap_conn_find(c->h, &d) || !d.conn_itvl) continue;
            // One empty packet each way per event; a peripheral only every latency+1 events.
            uint64_t per = (uint64_t)d.conn_itvl * 1250 * (c->central ? 1 : d.conn_latency + 1);
            uint32_t tx = (uint32_t)((uint64_t)dt * 1000 * pkt_us_dir(c, 0, false) / per);
            uint32_t rx = (uint32_t)((uint64_t)dt * 1000 * pkt_us_dir(c, 0, true) / per);
            stats_air(AIR_LINKS, tx, rx);
        }
    }
    xSemaphoreGive(s_air_mu);
}

// A frame's own bytes (it takes the place of an empty packet in an event).
static void air_frame(uint16_t conn, size_t n, bool rx)
{
    conn_t *c = conn_get(conn);
    uint32_t us = pkt_us_dir(c, n + ATT_L2CAP, rx) - pkt_us_dir(c, 0, rx);
    stats_air(AIR_DATA, rx ? 0 : us, rx ? us : 0);
}

// A connect attempt is listening for the button's advert the whole time (scan window = interval).
static uint32_t s_air_connect_at;
static void air_connect_over(void)
{
    if (s_air_connect_at) stats_air(AIR_SCAN, 0, (host_ms() - s_air_connect_at) * 1000);
    s_air_connect_at = 0;
}

// Builds adv data into an mbuf and hands it to the set (set_data frees the mbuf, success or not).
static int set_adv_fields(uint8_t inst, const struct ble_hs_adv_fields *f, bool rsp)
{
    const char *what = rsp ? "scan response" : "data";
    struct os_mbuf *om = os_msys_get_pkthdr(64, 0);
    if (!om) {
        ESP_LOGW(TAG, "adv %d: no mbuf for %s", inst, what);
        return BLE_HS_ENOMEM;
    }
    int rc = ble_hs_adv_set_fields_mbuf(f, om);
    if (rc) {
        ESP_LOGW(TAG, "adv %d: build %s: %d", inst, what, rc);
        os_mbuf_free_chain(om);
        return rc;
    }
    if (!rsp && inst < ADV_SETS) s_adv_len[inst] = OS_MBUF_PKTLEN(om);
    rc = rsp ? ble_gap_ext_adv_rsp_set_data(inst, om) : ble_gap_ext_adv_set_data(inst, om);
    if (rc) ESP_LOGW(TAG, "adv %d: set %s: %d", inst, what, rc);
    return rc;
}

// Configures both sets with the current speed and name. They must not be running.
// Stress test (serial "s1", until a restart): adverts 30-40 ms (legacy) and 100-120 ms (Coded), button links made
// at 30-50 ms; the button links up now are dropped to be remade so. More radio events per minute for a soak.
static bool s_stress;
static void restart_adverts(void);
void ble_set_stress(bool on)
{
    if (on == s_stress) return;
    s_stress = on;
    restart_adverts();
    for (int i = 0; i < MAX_CONN; i++)
        if (s_conn[i].used && s_conn[i].kind == LINK_BUTTON) ble_gap_terminate(s_conn[i].h, BLE_ERR_REM_USER_CONN_TERM);
}

// The adverts' flags byte, in manufacturer data under company id 0xFFFF (the id the Bluetooth SIG keeps for tests
// and unregistered use: 5 bytes, where service data under a 16-bit UUID would need one assigned to us). Present only
// while the button wants mesh links (ADV_WANT_MESH): while off it's left out, and buttons that are on don't connect.
#define ADV_MFG_ID 0xFFFF
#define ADV_WANT_MESH 0x01
static bool want_mesh(void) { return !s_slow && s_mesh; }

static void adv_configure(void)
{
    s_adv_ready = false;
    const char *name = ble_svc_gap_device_name();
    int8_t pwr = s_slow ? 6 : 9;
    esp_power_level_t lvl = s_slow ? ESP_PWR_LVL_P6 : ESP_PWR_LVL_P9;
    esp_err_t err = esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_ADV, lvl);
    // ESP-IDF 5.5.6 refuses that for extended advertising (it asks for set 0xFF): each set by its handle instead.
    if (err != ESP_OK) err = esp_ble_tx_power_set_enhanced(ESP_BLE_ENHANCED_PWR_TYPE_ADV, ADV_LEGACY, lvl) ?:
                             esp_ble_tx_power_set_enhanced(ESP_BLE_ENHANCED_PWR_TYPE_ADV, ADV_CODED, lvl);
    if (err != ESP_OK) ESP_LOGW(TAG, "adv tx power: %s", esp_err_to_name(err));

    // Legacy ADV_IND: the service UUID; the name in the scan response (the UUID fills most of the 31 bytes).
    struct ble_gap_ext_adv_params p = {0};
    p.legacy_pdu = 1;
    p.connectable = 1;
    p.scannable = 1;
    p.own_addr_type = s_own_addr_type;
    p.primary_phy = BLE_HCI_LE_PHY_1M;
    p.secondary_phy = BLE_HCI_LE_PHY_1M;
    // (The mesh setting off: only phones, and a node turning it on, are to find it, so as seldom as on Coded.)
    p.itvl_min = s_slow ? BLE_GAP_ADV_ITVL_MS(2000) : s_stress ? BLE_GAP_ADV_ITVL_MS(30) : !s_mesh ? BLE_GAP_ADV_ITVL_MS(500) : BLE_GAP_ADV_ITVL_MS(100);
    p.itvl_max = s_slow ? BLE_GAP_ADV_ITVL_MS(2500) : s_stress ? BLE_GAP_ADV_ITVL_MS(40) : !s_mesh ? BLE_GAP_ADV_ITVL_MS(550) : BLE_GAP_ADV_ITVL_MS(150);
    p.tx_power = pwr;
    p.sid = ADV_LEGACY;
    s_adv_period_ms[ADV_LEGACY] = (p.itvl_min + p.itvl_max) * 5 / 16 + 5;  // mean interval + mean 0-10 ms delay
    int8_t sel_legacy = 127, sel_coded = 127;  // the power the controller chose for each set (HCI's answer)
    int rc = ble_gap_ext_adv_configure(ADV_LEGACY, &p, &sel_legacy, gap_event, NULL);
    if (rc) {
        ESP_LOGE(TAG, "legacy adv configure: %d", rc);
        return;
    }
    struct ble_hs_adv_fields f = {0};
    f.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    f.uuids128 = &SVC_UUID;
    f.num_uuids128 = 1;
    f.uuids128_is_complete = 1;
    static const uint8_t mfg[3] = {ADV_MFG_ID & 0xff, ADV_MFG_ID >> 8, ADV_WANT_MESH};
    if (want_mesh()) {
        f.mfg_data = mfg;
        f.mfg_data_len = sizeof mfg;
    }
    if (set_adv_fields(ADV_LEGACY, &f, false)) return;
    struct ble_hs_adv_fields r = {0};
    r.name = (const uint8_t *)name;
    r.name_len = (uint8_t)strlen(name);
    r.name_is_complete = 1;
    if (set_adv_fields(ADV_LEGACY, &r, true)) return;

    // Coded: a short ADV_EXT_IND on each primary channel pointing at one AUX_ADV_IND with UUID and name.
    // Connectable extended adverts can't be scannable or chained, so it all has to fit in that AUX packet.
    memset(&p, 0, sizeof p);
    p.connectable = 1;
    p.own_addr_type = s_own_addr_type;
    p.primary_phy = BLE_HCI_LE_PHY_CODED;
    p.secondary_phy = BLE_HCI_LE_PHY_CODED;
    p.itvl_min = s_stress ? BLE_GAP_ADV_ITVL_MS(100) : BLE_GAP_ADV_ITVL_MS(500);  // (not used while off)
    p.itvl_max = s_stress ? BLE_GAP_ADV_ITVL_MS(120) : BLE_GAP_ADV_ITVL_MS(550);
    p.tx_power = pwr;
    p.sid = ADV_CODED;
    s_adv_period_ms[ADV_CODED] = (p.itvl_min + p.itvl_max) * 5 / 16 + 5;
    rc = ble_gap_ext_adv_configure(ADV_CODED, &p, &sel_coded, gap_event, NULL);
    if (rc) {
        ESP_LOGE(TAG, "coded adv configure: %d", rc);
        return;
    }
    ESP_LOGI(TAG, "adv tx power: asked %d dBm, set to %d (legacy) and %d (Coded)", pwr, sel_legacy, sel_coded);
    f.name = r.name;
    f.name_len = r.name_len;
    f.name_is_complete = 1;
    if (set_adv_fields(ADV_CODED, &f, false)) return;
    s_adv_ready = true;
}

// Starts whichever sets aren't running (a set stops when a central connects through it).
static void adv_retry_fn(struct ble_npl_event *ev);
static void adv_retry(void) { ble_npl_callout_reset(&s_adv_co, ble_npl_time_ms_to_ticks32(1000)); }
static void advertise(void)
{
    if (!s_synced) return;
    if (!s_adv_ready) adv_configure();
    if (!s_adv_ready) {
        // A failed configure used to leave the button silent until something else restarted the adverts.
        ESP_LOGW(TAG, "adverts not configured: trying again in 1 s");
        adv_retry();
        return;
    }
    if (s_conns >= MAX_CONN) {
        ESP_LOGI(TAG, "not advertising: %d connected (the most it takes)", s_conns);
        return;
    }
    for (uint8_t i = 0; i < ADV_SETS; i++) {
        if (ble_gap_ext_adv_active(i)) continue;
        if (i == ADV_CODED && s_slow) continue;  // off: phones only (legacy), no button links
        int rc = ble_gap_ext_adv_start(i, 0, 0);
        if (rc && rc != BLE_HS_EALREADY) {
            ESP_LOGW(TAG, "adv %s start: %d (trying again in 1 s)", i == ADV_CODED ? "coded" : "legacy", rc);
            adv_retry();
        }
    }
}
static void adv_retry_fn(struct ble_npl_event *ev) { advertise(); }

// Name or speed changed: stop both sets, reconfigure, start again. Runs on the host task
// (queued from the game loop) so it can't race the GAP callbacks.
static void restart_ev_fn(struct ble_npl_event *ev)
{
    if (!s_synced) return;
    for (uint8_t i = 0; i < ADV_SETS; i++) {
        if (!ble_gap_ext_adv_active(i)) continue;
        int rc = ble_gap_ext_adv_stop(i);
        if (rc && rc != BLE_HS_EALREADY) ESP_LOGW(TAG, "adv %d stop: %d", i, rc);
    }
    s_adv_ready = false;
    advertise();
    track_ev_fn(NULL);  // off: no device scan; on: scanning again
    // Phone links follow the speed too: a 30 ms interval while off costs far more than the adverts.
    for (int i = 0; i < MAX_CONN; i++)
        if (s_conn[i].used && !s_conn[i].central) {
            s_conn[i].param_tries = 0;
            request_params(s_conn[i].h, s_conn[i].coded);
        }
    // And their TX power: low while off, the base when on (link_tick takes it from there).
    for (int i = 0; i < MAX_CONN; i++)
        if (s_conn[i].used) {
            set_tx(&s_conn[i], s_slow ? TX_OFF_DBM : TX_BASE_DBM);
        }
    link_tick_kick();
}

static void restart_adverts(void)
{
    if (s_synced) ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &s_restart_ev);
}

// ---- scanning for buttons and connecting to them ------------------------------

static void scan_later(uint32_t ms)
{
    int rc = ble_npl_callout_reset(&s_scan_co, ble_npl_time_ms_to_ticks32(ms));
    if (rc) ESP_LOGW(TAG, "scan timer: %d", rc);
}

static volatile bool s_solo = true;
static volatile uint32_t s_solo_at;  // (ms, NimBLE's clock) last solo
void ble_mesh_solo(bool solo)
{
    if (solo || s_solo) s_solo_at = ble_npl_time_ticks_to_ms32(ble_npl_time_get());
    s_solo = solo;
}
// The rush for the first link: just turned on (power or mesh, or by a hello), or told to turn others on. One long scan on
// 1M, which every node adverts on: a node to turn on is connected to as soon as it's heard, and at the scan's end the
// best of the others. Then Coded, then 1M again, and so on, one straight after the other. A connect that fails sends it
// straight back to scanning, for the nodes that haven't failed first (s_fail). A link that's made ends it: the next
// ones come at the growth's pace, while that one brings the events. So turning on runs from node to node like a string,
// and the nodes that were missed are caught, and the mesh filled in, as each grows.
#define EAGER_MS 30000
#define EAGER_GAP_MS 30
#define RUSH_1M_MS 6000
#define RUSH_CODED_MS 2000
static volatile uint32_t s_eager_at;  // host ms (0: not)
static volatile uint8_t s_rush_n;     // its scans so far
static bool grow_held(void);
static bool in_rush(void) { return s_eager_at && host_ms() - s_eager_at < EAGER_MS; }
static bool eager(void) { return in_rush() && !grow_held(); }

// Starting, solo, or for 3 minutes after either, or while turning nodes on: the mesh scan often, so the mesh fills
// out quickly (a node that's off has only a slow legacy advert to hear).
static bool scan_early(void)
{
    uint32_t t = ble_npl_time_ticks_to_ms32(ble_npl_time_get());
    return s_solo || reach(0) || eager() || t - s_synced_at < SCAN_EARLY_FOR_MS || t - s_solo_at < SCAN_EARLY_FOR_MS;
}

static uint32_t scan_gap_ms(void)
{
    if (eager()) return EAGER_GAP_MS + esp_random() % EAGER_GAP_MS;
    uint32_t base = scan_early() ? SCAN_EARLY_EVERY_MS : SCAN_EVERY_MS;
    return base - base / 5 + esp_random() % (base * 2 / 5 + 1);  // +-20 %, so buttons don't stay in step
}

static const struct ble_gap_ext_disc_params TRACK_PARAMS = {
    .itvl = BLE_GAP_SCAN_ITVL_MS(TRACK_ITVL_MS),
    .window = BLE_GAP_SCAN_WIN_MS(TRACK_ITVL_MS),
    .passive = 1,
};

// The device scan, if it's wanted and the scanner is free (host task).
// The device scan's listening as it happens: each time ble_listening() changes (the scan kind, or s_track during a
// Coded scan), its local ms, kept for the last LSN_N changes, so the scan log and the reports count the listening
// time in a span from the scan's own starts and stops, not from the game loop's passes (which in auto-off come about
// once a second: 2026-12-15, the second before a Wi-Fi window read 74 % and the window's own 16 %).
#define LSN_N 32
static portMUX_TYPE s_lsn_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_lsn_at[LSN_N];
static bool s_lsn_on[LSN_N];
static uint32_t s_lsn_n;  // changes so far (the newest is s_lsn_n - 1); before the first, not listening
static bool s_lsn_cur;

static void lsn_note(void)
{
    bool on = ble_listening();
    uint32_t t = (uint32_t)(esp_timer_get_time() / 1000);
    taskENTER_CRITICAL(&s_lsn_mux);
    if (on != s_lsn_cur) {
        s_lsn_at[s_lsn_n % LSN_N] = t;
        s_lsn_on[s_lsn_n % LSN_N] = on;
        s_lsn_n++;
        s_lsn_cur = on;
    }
    taskEXIT_CRITICAL(&s_lsn_mux);
}

static void set_kind(int k)
{
    s_scan_kind = k;
    lsn_note();
    scan_trace_state(k, s_track, s_hold, ble_listening());
}

uint32_t ble_listen_ms(uint32_t a, uint32_t b, bool *known)
{
    uint32_t at[LSN_N];
    bool on[LSN_N], cur;
    uint32_t n;
    taskENTER_CRITICAL(&s_lsn_mux);
    n = s_lsn_n;
    memcpy(at, s_lsn_at, sizeof at);
    memcpy(on, s_lsn_on, sizeof on);
    cur = s_lsn_cur;
    taskEXIT_CRITICAL(&s_lsn_mux);
    if (known) *known = true;
    if ((int32_t)(b - a) <= 0) return 0;
    // Back from now: each change ends the stretch before it (in the state before the change).
    uint32_t sum = 0, end = 0;  // end: the stretch's end (0: open, until b)
    bool state = cur, open = true;
    uint32_t kept = n < LSN_N ? n : LSN_N;
    for (uint32_t j = 0; j <= kept; j++) {
        uint32_t from;
        bool last = j == kept;
        if (!last) from = at[(n - 1 - j) % LSN_N];
        else if (n <= LSN_N) from = a;  // before the first change: not listening (state is off here)
        else {  // older than what's kept: unknown
            if (known && (int32_t)(open ? b - a : end - a) > 0) *known = false;
            break;
        }
        uint32_t lo = (int32_t)(from - a) > 0 ? from : a, hi = open ? b : (int32_t)(end - b) < 0 ? end : b;
        if (state && (int32_t)(hi - lo) > 0) sum += hi - lo;
        if ((int32_t)(from - a) <= 0) break;
        end = from;
        open = false;
        if (!last) state = !on[(n - 1 - j) % LSN_N];
    }
    return sum;
}

bool ble_listened_all(uint32_t a, uint32_t b)
{
    bool known;
    uint32_t l = ble_listen_ms(a, b, &known);
    return known && l >= b - a;
}

static void track_start(void)
{
    if (!s_synced || !s_track || s_slow || s_hold || s_connecting || ble_gap_disc_active()) return;
    int rc = ble_gap_ext_disc(s_own_addr_type, 0, 0, 0, BLE_HCI_SCAN_FILT_NO_WL, 0, &TRACK_PARAMS, NULL, gap_event, NULL);
    if (rc) {
        ESP_LOGW(TAG, "device scan start: %d", rc);
        return;
    }
    set_kind(SCAN_TRACK);
}

static void track_stop(void)
{
    if (s_scan_kind != SCAN_TRACK) return;
    int rc = ble_gap_disc_cancel();
    if (rc && rc != BLE_HS_EALREADY) ESP_LOGW(TAG, "device scan stop: %d", rc);
    set_kind(SCAN_NONE);
}

static void track_ev_fn(struct ble_npl_event *ev)
{
    if (s_track && !s_slow && !s_hold) track_start();
    else track_stop();
}

void ble_scan_hold(bool hold)
{
    if (hold == s_hold) return;
    s_hold = hold;
    scan_trace_state(s_scan_kind, s_track, s_hold, ble_listening());
    if (s_synced) ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &s_track_ev);
}

void ble_coded_scan_now(void)
{
    if (s_synced) ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &s_coded_ev);
}

void ble_coded_by_schedule(bool on) { s_sched_coded = on; }

void ble_set_scan(bool on)
{
    if (on == s_track) return;
    s_track = on;
    lsn_note();
    scan_trace_state(s_scan_kind, s_track, s_hold, ble_listening());
    if (s_synced) ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &s_track_ev);
}

// A mesh scan on 1M is a mesh scan like one on Coded (the stats count both; the scan log says which PHY). It's not a
// device scan: it only happens with that off, and nothing it hears goes to the device scan's reports or log.
static uint32_t s_mesh_scans;  // mesh scans started
static uint8_t s_scan_phase;   // which of them are on 1M while the device scan is off (bit 0; random at sync)

static void scan_start(struct ble_npl_event *ev)
{
    if (!s_synced) return;
    // In a radio schedule its mesh scans start the scans (ev: s_coded_ev); the timer's own only while early.
    if (s_sched_coded && ev != &s_coded_ev && !scan_early()) {
        scan_later(scan_gap_ms());
        return;
    }
    int skip = s_slow || (!s_mesh && !reach(0)) ? SKIP_SLOW  // (off, or the mesh setting off: mesh scans only; tracker scans go on)
               : s_connecting ? SKIP_CONNECTING
               : s_conns >= MAX_CONN - PHONE_SLOTS ? SKIP_FULL
               : (ble_gap_disc_active() && s_scan_kind != SCAN_TRACK) || s_hold ? SKIP_ACTIVE
                                                                     : -1;
    if (skip >= 0) {
        stats_scan_skip(skip);
        stats_scanlog(SL_SKIP, (uint8_t)skip);
        ESP_LOGI(TAG, "scan due, skipped (%s)", (const char *[]){"off or mesh off", "connecting", "connections full", "scan active"}[skip]);
        uint32_t gap = scan_gap_ms();
        scan_later(gap < 1000 ? 1000 : gap);  // (eager: not again and again while a connect is out, which schedules the next)
        return;
    }
    struct ble_gap_ext_disc_params mesh = {
        .itvl = BLE_GAP_SCAN_ITVL_MS(SCAN_MS),
        .window = BLE_GAP_SCAN_WIN_MS(SCAN_MS),
        .passive = 1,
    };
    // Scanning for devices: it gives way, and the Coded scan takes 1M adverts too meanwhile (the controller
    // shares the time between the two). That device scan hears buttons' legacy adverts most of the time anyway, so
    // with it on, every mesh scan is on Coded. With it off, every other mesh scan is on 1M instead, for the legacy
    // adverts (each button its own phase, picked at random: several in reach of one between them hear it sooner).
    bool track = s_track;
    // Turning nodes on, after the rush: three in four on 1M, device scan or not, and long enough to hear a node that's
    // off, which has only a legacy advert, every 2 to 2.5 s. (What a device scan would have heard still goes to it.)
    uint32_t nth = s_mesh_scans++ ^ s_scan_phase;
    bool rush = eager(), on_1m = rush ? !(s_rush_n++ & 1) : reach(0) ? (nth & 3) != 0 : !track && (nth & 1);
    s_scan_ms = rush ? (on_1m ? RUSH_1M_MS : RUSH_CODED_MS) : on_1m && reach(0) ? SCAN_OFF_MS : SCAN_MS;
    track_stop();
    int rc = ble_gap_ext_disc(s_own_addr_type, (uint16_t)(s_scan_ms / 10), 0, 0, BLE_HCI_SCAN_FILT_NO_WL, 0,
                              on_1m ? &mesh : track ? &TRACK_PARAMS : NULL, on_1m ? NULL : &mesh, gap_event, NULL);
    if (rc) {
        ESP_LOGW(TAG, "coded scan start: %d", rc);
        stats_scan_skip(SKIP_ERROR);
        stats_scanlog(SL_SCAN_FAIL, (uint8_t)rc);
        scan_later(scan_gap_ms());
        track_start();
    } else {
        set_kind(SCAN_CODED);  // (the mesh scan, on either PHY)
        s_scan_at = ble_npl_time_ticks_to_ms32(ble_npl_time_get());
        stats_scan(true);
        stats_scanlog(SL_SCAN, on_1m);
        ESP_LOGI(TAG, "scanning (%s, %d ms)", on_1m ? "1M" : track ? "Coded and 1M" : "Coded", (int)s_scan_ms);
    }
}

static bool linked_to(const ble_addr_t *a)
{
    for (int i = 0; i < MAX_CONN; i++)
        if (s_conn[i].used && ble_addr_cmp(&s_conn[i].peer, a) == 0) return true;
    return false;
}

// An advert's flags byte (ADV_MFG_ID's manufacturer data), or -1 if it has none.
static int adv_flags(const uint8_t *p, int n)
{
    for (int i = 0; i + 1 < n;) {
        uint8_t l = p[i], t = p[i + 1];
        if (!l || i + 1 + l > n) break;
        if (t == 0xFF && l >= 4 && (p[i + 2] | p[i + 3] << 8) == ADV_MFG_ID) return p[i + 4];
        i += 1 + l;
    }
    return -1;
}
static bool adv_wants_mesh(const struct ble_gap_ext_disc_desc *d)
{
    int f = adv_flags(d->data, d->length_data);
    return f >= 0 && (f & ADV_WANT_MESH);
}

// Whether to connect to a node's advert: one that wants links, while our mesh is on; and any node being turned on
// (mesh.c), whatever its advert says. While spreading a turn on, the nodes that don't want links come first, as
// they're the ones that need it: one that does is kept for the end of the scan (REACH_LATER), and taken if none of
// the others was heard by then. (Until 2026-12-30 those weren't taken at all while spreading: nodes just turned on
// didn't link to each other for 2 minutes after the last Mesh on.)
// REACH_TURN: it's to be turned on.
enum { REACH_NO, REACH_NOW, REACH_LATER, REACH_TURN };
static int may_reach(const struct ble_gap_ext_disc_desc *d)
{
    int r = reach(addr_node_id(&d->addr));
    if (r == 1) return REACH_TURN;
    if (adv_wants_mesh(d)) return !s_mesh ? REACH_NO : r == 2 ? REACH_LATER : REACH_NOW;
    return r ? REACH_TURN : REACH_NO;
}

// A Coded connectable extended advert carrying our service UUID: another button.
static bool is_button_advert(const struct ble_gap_ext_disc_desc *d)
{
    if (d->props & BLE_HCI_ADV_LEGACY_MASK) return false;
    if (!(d->props & BLE_HCI_ADV_CONN_MASK)) return false;
    if (d->prim_phy != BLE_HCI_LE_PHY_CODED) return false;
    if ((d->data_status & BLE_HCI_ADV_DATA_STATUS_MASK) != BLE_HCI_ADV_DATA_STATUS_COMPLETE) return false;
    struct ble_hs_adv_fields f;
    if (ble_hs_adv_parse_fields(&f, d->data, d->length_data) != 0) return false;
    for (int i = 0; i < f.num_uuids128; i++)
        if (ble_uuid_cmp(&f.uuids128[i].u, &SVC_UUID.u) == 0) return true;
    return false;
}

// A legacy advert carrying our service UUID: another button's 1M advert (the one phones connect through).
static bool is_legacy_button(const struct ble_gap_ext_disc_desc *d)
{
    if (!(d->props & BLE_HCI_ADV_LEGACY_MASK)) return false;
    // The UUID is a 128-bit list (0x07, or 0x06): look for it in place, without a full parse.
    for (int i = 0; i + 1 < d->length_data;) {
        uint8_t l = d->data[i], t = d->data[i + 1];
        if (!l || i + 1 + l > d->length_data) break;
        if ((t == 0x06 || t == 0x07) && l >= 17 && memcmp(d->data + i + 2, SVC_UUID.value, 16) == 0) return true;
        i += 1 + l;
    }
    return false;
}

// Whichever advert was heard (legacy on 1M or extended on Coded), the controller initiates on both PHYs and connects
// through the first advert it hears: in 1M range that's the legacy one (every 100-150 ms) and the link starts on
// 1M; beyond it, the Coded one. link_tick then moves the link to the PHY its signal suits.
// A node our connect attempt failed on, or that let go of the link soon after (its mesh is off, or it's full), isn't
// tried again for a random RETRY_MS to RETRY_MS x 2, so the others get their turn: its legacy advert
// comes every 100-150 ms, and one that can't be connected to (full, or going) would otherwise be tried again and
// again, each attempt holding the scanner for up to CONNECT_TIMEOUT_MS. A node that wants links reaches out itself,
// and others try it too, so a long hold costs little; the jitter keeps two nodes that failed on the same advert at
// once (both connecting to it) from trying together again. Other nodes can be tried meanwhile.
#define RETRY_MS 20000
#define RETRY_N 8
static struct {
    ble_addr_t a;
    uint32_t until;  // host ms (0: free)
} s_retry[RETRY_N];
static ble_addr_t s_connect_addr;  // the button our pending connect is to
#define DROPPED_SOON_MS 15000      // a link we made that's gone within this counts as a failed try
static volatile bool s_retry_clear;  // (from the game loop) a new turn on: every node may be tried again at once

static bool retry_held(const ble_addr_t *a)
{
    if (s_retry_clear) {
        s_retry_clear = false;
        memset(s_retry, 0, sizeof s_retry);
    }
    uint32_t now = host_ms();
    for (int i = 0; i < RETRY_N; i++)
        if (s_retry[i].until && (int32_t)(s_retry[i].until - now) > 0 && ble_addr_cmp(&s_retry[i].a, a) == 0) return true;
    return false;
}

static void retry_hold(const ble_addr_t *a)
{
    uint32_t now = host_ms();
    int k = -1;  // the slot: this button's, else a free or expired one, else the one ending soonest
    for (int i = 0; i < RETRY_N && k < 0; i++)
        if (s_retry[i].until && ble_addr_cmp(&s_retry[i].a, a) == 0) k = i;
    for (int i = 0; i < RETRY_N && k < 0; i++)
        if (!s_retry[i].until || (int32_t)(s_retry[i].until - now) <= 0) k = i;
    if (k < 0) {
        k = 0;
        for (int i = 1; i < RETRY_N; i++)
            if ((int32_t)(s_retry[i].until - s_retry[k].until) < 0) k = i;
    }
    s_retry[k].a = *a;
    s_retry[k].until = (now + RETRY_MS + esp_random() % (RETRY_MS + 1)) | 1;
}
// A try that failed. In the rush, or to turn a node on, that node isn't held off but comes after the others: any that
// hasn't failed is taken as soon as it's heard, and of those that have, the one that failed least, only at the end of a
// scan that heard no other. (So with one that never answers, all the rest get their try before it's tried again.)
#define FAIL_N 8
#define FAIL_FOR_MS 60000  // forgotten this long after its last
static struct {
    ble_addr_t a;
    uint32_t at;  // host ms (0: free)
    uint8_t n;
} s_fail[FAIL_N];
static int fails(const ble_addr_t *a)
{
    for (int i = 0; i < FAIL_N; i++)
        if (s_fail[i].at && host_ms() - s_fail[i].at < FAIL_FOR_MS && ble_addr_cmp(&s_fail[i].a, a) == 0) return s_fail[i].n;
    return 0;
}
static void failed(const ble_addr_t *a, bool turn)
{
    if (!in_rush() && !turn) {
        retry_hold(a);
        return;
    }
    int n = fails(a), k = 0;  // its slot, else a free one, else the oldest
    for (int i = 0; i < FAIL_N; i++) {
        if (s_fail[i].at && ble_addr_cmp(&s_fail[i].a, a) == 0) {
            k = i;
            break;
        }
        if (s_fail[k].at && (!s_fail[i].at || (int32_t)(s_fail[i].at - s_fail[k].at) < 0)) k = i;
    }
    s_fail[k].a = *a;
    s_fail[k].at = host_ms() | 1;
    s_fail[k].n = (uint8_t)(n < 255 ? n + 1 : n);
}
static bool s_connect_turn;  // the pending connect is to turn its node on
static void connect_failed_hold(void) { failed(&s_connect_addr, s_connect_turn); }

// Links grow one at a time: an outgoing connect waits GROW_MS to GROW_MS + GROW_JITTER_MS after the last link we made
// (one that failed, or was dropped at once, doesn't count: there's nothing to wait for). By then the last link has usually moved to 2M and
// brought most of what this node was missing, so the next ones repeat little of it, and the jitter keeps nodes from
// all connecting at once (with typical settings about one per mesh scan). With no link to a node yet there's no wait:
// the first link is the one that matters. Incoming links aren't held.
#define GROW_MS 7000
#define GROW_JITTER_MS 9000
static uint32_t s_grow_at;  // host ms: no outgoing connect before this (while linked to a node)
static volatile bool s_grow_clear;  // (from the game loop) turned on, or a new turn on: the next connect needn't wait
static bool grow_held(void)
{
    if (s_grow_clear) {
        s_grow_clear = false;
        s_grow_at = host_ms();
    }
    if ((int32_t)(s_grow_at - host_ms()) <= 0) return false;
    for (int i = 0; i < MAX_CONN; i++)
        if (s_conn[i].used && (s_conn[i].central || s_conn[i].kind == LINK_BUTTON)) return true;
    return false;
}

// turn: to turn it on. Heard on 1M, such a node is connected to on 1M alone (it may have no other advert, and on both
// the controller listens to each half the time), for long enough to catch two of an off node's adverts.
static void connect_to(const ble_addr_t *a, int8_t rssi, bool legacy, bool turn)
{
    int rc = ble_gap_disc_cancel();
    if (rc && rc != BLE_HS_EALREADY) ESP_LOGW(TAG, "scan cancel: %d", rc);
    if (s_scan_kind == SCAN_CODED) stats_scan(false);
    set_kind(SCAN_NONE);
    struct ble_gap_conn_params cp = {
        .scan_itvl = BLE_GAP_SCAN_ITVL_MS(100),
        .scan_window = BLE_GAP_SCAN_WIN_MS(100),
        // 30-50 ms while the link is set up (some 5 exchanges before the hellos: at the usual interval those took 2 to
        // 3 s), then the usual one (settle_params).
        .itvl_min = CONN_ITVL_1M_MIN,
        .itvl_max = CONN_ITVL_1M_MAX,
        .latency = 0,
        .supervision_timeout = CONN_SUPERVISION,
    };
    bool only_1m = turn && legacy;
    s_connect_ms = turn ? CONNECT_TURN_MS : CONNECT_TIMEOUT_MS;
    s_connect_turn = turn;
    rc = ble_gap_ext_connect(s_own_addr_type, a, (int32_t)s_connect_ms,
                             only_1m ? BLE_GAP_LE_PHY_1M_MASK : BLE_GAP_LE_PHY_1M_MASK | BLE_GAP_LE_PHY_CODED_MASK,
                             &cp, NULL, only_1m ? NULL : &cp, gap_event, NULL);
    if (rc) {
        ESP_LOGW(TAG, "connect to button %04X: %d", addr_node_id(a), rc);
        scan_later(scan_gap_ms());
        track_start();
        return;
    }
    s_connecting = true;
    s_connect_addr = *a;
    s_connecting_at = ble_npl_time_ticks_to_ms32(ble_npl_time_get());
    s_air_connect_at = s_connecting_at | 1;
    stats_connect(false);
    stats_scanlog(SL_CONNECT, (uint8_t)addr_node_id(a));
    ESP_LOGI(TAG, "connecting to button %04X (%d dBm, heard on %s)", addr_node_id(a), rssi, legacy ? "1M" : "Coded");
}

// The node kept for this scan's end: one that comes after the others (REACH_LATER, or it failed), the one that failed
// least, then the loudest.
#define LATER_MS 8000
static struct {
    ble_addr_t a;
    uint32_t at;  // host ms (0: none)
    int fails;
    int8_t rssi;
    bool legacy, turn;
} s_later;

// A node's advert that may_reach allows, with the gates passed: connect, or keep it for the scan's end.
static void reach_node(const struct ble_gap_ext_disc_desc *d, int when, bool legacy)
{
    int bad = fails(&d->addr);  // (failed lately: the others first)
    if (when != REACH_LATER && !bad) {
        connect_to(&d->addr, d->rssi, legacy, when == REACH_TURN);
        return;
    }
    uint32_t now = host_ms();
    if (s_later.at && now - s_later.at < LATER_MS &&
        (s_later.fails < bad || (s_later.fails == bad && s_later.rssi >= d->rssi))) return;
    s_later.fails = bad;
    s_later.a = d->addr;
    s_later.at = now | 1;
    s_later.rssi = d->rssi;
    s_later.legacy = legacy;
    s_later.turn = when == REACH_TURN;
}

// The mesh scan is over with nothing connected to: the one kept, if any. True if it's connecting.
static bool reach_later(void)
{
    bool fresh = s_later.at && host_ms() - s_later.at < LATER_MS;
    s_later.at = 0;
    if (!fresh || !s_mesh || s_slow || s_hold || s_connecting || s_conns >= MAX_CONN - PHONE_SLOTS) return false;
    if (linked_to(&s_later.a) || retry_held(&s_later.a) || grow_held()) return false;
    connect_to(&s_later.a, s_later.rssi, s_later.legacy, s_later.turn);
    return s_connecting;
}

// ---- central side: find the peer's network characteristic and subscribe --------

static void gattc_fail(uint16_t h, const char *what, int status)
{
    ESP_LOGW(TAG, "conn %d: %s failed (%d), dropping the link", h, what, status);
    int rc = ble_gap_terminate(h, BLE_ERR_REM_USER_CONN_TERM);
    if (rc && rc != BLE_HS_ENOTCONN) ESP_LOGW(TAG, "conn %d: terminate: %d", h, rc);
}

static int on_cccd(uint16_t h, const struct ble_gatt_error *err, struct ble_gatt_attr *attr, void *arg)
{
    if (err->status) {
        gattc_fail(h, "subscribe", err->status);
        return 0;
    }
    ESP_LOGI(TAG, "conn %d: network link up (central)", h);
    post_ev(BLE_EV_UP, h, true, NULL);
    conn_t *c = conn_get(h);
    if (c) c->up = true;  // (settled in the next param_check, once the hellos have gone)
    return 0;
}

static int on_chr(uint16_t h, const struct ble_gatt_error *err, const struct ble_gatt_chr *chr, void *arg)
{
    conn_t *c = conn_get(h);
    if (!c) return 0;
    if (err->status == 0 && chr) {
        c->net_h = chr->val_handle;
        return 0;
    }
    if (err->status != BLE_HS_EDONE) {
        gattc_fail(h, "characteristic discovery", err->status);
        return 0;
    }
    if (!c->net_h) {
        gattc_fail(h, "network characteristic", BLE_HS_ENOENT);
        return 0;
    }
    static const uint8_t on[2] = {1, 0};
    int rc = ble_gattc_write_flat(h, c->net_h + 1, on, sizeof on, on_cccd, NULL);
    if (rc) gattc_fail(h, "subscribe request", rc);
    return 0;
}

static int on_svc(uint16_t h, const struct ble_gatt_error *err, const struct ble_gatt_svc *svc, void *arg)
{
    conn_t *c = conn_get(h);
    if (!c) return 0;
    if (err->status == 0 && svc) {
        c->svc_end = svc->end_handle;
        int rc = ble_gattc_disc_chrs_by_uuid(h, svc->start_handle, svc->end_handle, &NET_UUID.u, on_chr, NULL);
        if (rc) gattc_fail(h, "characteristic discovery request", rc);
        return 0;
    }
    if (err->status == BLE_HS_EDONE && !c->svc_end) gattc_fail(h, "service discovery", BLE_HS_ENOENT);
    else if (err->status != BLE_HS_EDONE) gattc_fail(h, "service discovery", err->status);
    return 0;
}

static int on_mtu(uint16_t h, const struct ble_gatt_error *err, uint16_t mtu, void *arg)
{
    if (err->status) ESP_LOGW(TAG, "conn %d: mtu exchange: %d (carrying on with the default)", h, err->status);
    int rc = ble_gattc_disc_svc_by_uuid(h, &SVC_UUID.u, on_svc, NULL);
    if (rc) gattc_fail(h, "service discovery request", rc);
    return 0;
}

// ---- connections ---------------------------------------------------------------

// Asks the central for an interval suited to the link's PHY, and a long supervision timeout.
static void request_params(uint16_t conn, bool coded)
{
    struct ble_gap_upd_params u = {
        .itvl_min = s_slow ? CONN_ITVL_OFF_MIN : coded ? CONN_ITVL_CODED_MIN : CONN_ITVL_1M_MIN,
        .itvl_max = s_slow ? CONN_ITVL_OFF_MAX : coded ? CONN_ITVL_CODED_MAX : CONN_ITVL_1M_MAX,
        .latency = 0,
        .supervision_timeout = CONN_SUPERVISION,
    };
    int rc = ble_gap_update_params(conn, &u);
    if (rc) ESP_LOGW(TAG, "conn %d: param update request: %d", conn, rc);
}

// Every few seconds: a phone link whose interval is outside what this speed asks for gets asked
// again (a request can be lost to a PHY change in progress, or never sent when the PHY update
// event doesn't come). A few tries per change of speed, so a central that won't is left alone.
#define PARAM_CHECK_MS 5000
#define PARAM_TRIES 3
#define SETTLE_MS 3000  // a button link we made keeps its quick set-up interval this long at least

// The scan chain (scan, connect, scan again later) only goes on when one of its events comes back. If
// one never does, nothing ever starts a scan again, and the button stops finding buttons. Put it right
// here, and count it (stats heals) and log it, so how often it happens shows.
static void scan_chain_check(void)
{
    if (!s_synced) return;
    uint32_t now = ble_npl_time_ticks_to_ms32(ble_npl_time_get());
    int heal = -1;
    if (s_connecting && now - s_connecting_at > s_connect_ms + 2000) {
        int rc = ble_gap_conn_cancel();
        ESP_LOGW(TAG, "scan chain: connect pending %lu ms with no outcome (cancel: %d)", (unsigned long)(now - s_connecting_at), rc);
        s_connecting = false;
        air_connect_over();
        heal = HEAL_CONNECTING;
    } else if (!s_connecting && ble_gap_disc_active() && s_scan_kind == SCAN_CODED && now - s_scan_at > s_scan_ms + 2000) {
        int rc = ble_gap_disc_cancel();
        ESP_LOGW(TAG, "scan chain: scan running %lu ms, never reported its end (cancel: %d)", (unsigned long)(now - s_scan_at), rc);
        stats_scan(false);
        heal = HEAL_SCAN;
    } else if (!s_connecting && !ble_gap_disc_active() && !ble_npl_callout_is_active(&s_scan_co)) {
        ESP_LOGW(TAG, "scan chain: no scan scheduled");
        heal = HEAL_NO_TIMER;
    }
    // The device scan isn't counted with these: it has no end of its own, and nothing chains from it. Just
    // started again if it should be running and the scanner is free.
    if (s_track && !s_slow && !s_hold && !s_connecting && !ble_gap_disc_active()) {
        if (s_scan_kind == SCAN_TRACK) ESP_LOGW(TAG, "device scan: stopped by itself, starting it again");
        set_kind(SCAN_NONE);
        track_start();
    }
    if (heal < 0) return;
    stats_heal(heal);
    stats_scanlog(SL_HEAL, (uint8_t)heal);
    scan_later(scan_gap_ms());
}

// A link we're peripheral on that isn't on Coded (a phone that came in on 1M, or whose move to Coded
// failed): ask again now and then. A phone that can't do Coded just says no each time.
#define PHY_RETRY_MS (3 * 60 * 1000)
static void phy_retry(void)
{
    uint32_t now = host_ms();
    for (int i = 0; i < MAX_CONN; i++) {
        conn_t *c = &s_conn[i];
        if (!c->used || c->central || c->coded || c->kind == LINK_BUTTON || c->phone_fast) continue;
        if (!c->phy_try_at || now - c->phy_try_at < PHY_RETRY_MS) continue;  // (the first ask: link_tick)
        ESP_LOGI(TAG, "conn %d: on 1M, asking for Coded again", c->h);
        ask_coded(c);
    }
}

// A link we made, set up: from the quick interval it was made with to the button links' own. Asked again if it didn't
// take (each param_check).
static void settle_params(conn_t *c)
{
    if (!c->used || !c->central || !c->up || s_stress || host_ms() - c->up_at < SETTLE_MS) return;
    struct ble_gap_conn_desc d;
    if (ble_gap_conn_find(c->h, &d) || d.conn_itvl >= BTN_ITVL_MIN) return;
    struct ble_gap_upd_params u = {
        .itvl_min = BTN_ITVL_MIN, .itvl_max = BTN_ITVL_MAX, .latency = BTN_LATENCY, .supervision_timeout = CONN_SUPERVISION};
    int rc = ble_gap_update_params(c->h, &u);
    if (rc && rc != BLE_HS_EALREADY) ESP_LOGW(TAG, "conn %d: settling its interval: %d", c->h, rc);
}

static void param_check(struct ble_npl_event *ev)
{
    static uint32_t dropped_logged;
    if (s_scan_dropped != dropped_logged) {
        ESP_LOGW(TAG, "scan report frames dropped (network queue busy): %lu since the start", (unsigned long)s_scan_dropped);
        dropped_logged = s_scan_dropped;
    }
    air_accrue();
    scan_chain_check();
    phy_retry();
    for (int i = 0; i < MAX_CONN; i++) {
        conn_t *c = &s_conn[i];
        settle_params(c);
        // Phone links only, once the phone has said so (a button's link keeps the button parameters).
        if (!c->used || c->kind != LINK_PHONE || c->param_tries >= PARAM_TRIES) continue;
        struct ble_gap_conn_desc d;
        if (ble_gap_conn_find(c->h, &d)) continue;
        uint16_t lo = s_slow ? CONN_ITVL_OFF_MIN : c->coded ? CONN_ITVL_CODED_MIN : CONN_ITVL_1M_MIN;
        uint16_t hi = s_slow ? CONN_ITVL_OFF_MAX : c->coded ? CONN_ITVL_CODED_MAX : CONN_ITVL_1M_MAX;
        if (d.conn_itvl >= lo && d.conn_itvl <= hi) continue;
        c->param_tries++;
        ESP_LOGI(TAG, "conn %d: interval %d x 1.25 ms, asking for %d-%d (try %d)", c->h, d.conn_itvl, lo, hi,
                 c->param_tries);
        request_params(c->h, c->coded);
    }
    ble_npl_callout_reset(&s_param_co, ble_npl_time_ms_to_ticks32(PARAM_CHECK_MS));
}

static void log_conn(uint16_t conn, const char *what)
{
    struct ble_gap_conn_desc d;
    uint8_t tx = 0, rx = 0;
    int rc = ble_gap_conn_find(conn, &d);
    if (rc) {
        ESP_LOGW(TAG, "conn %d %s, but not found (%d)", conn, what, rc);
        return;
    }
    rc = ble_gap_read_le_phy(conn, &tx, &rx);
    if (rc) ESP_LOGW(TAG, "conn %d: read phy: %d", conn, rc);
    ESP_LOGI(TAG, "conn %d %s: %s %04X, phy tx %s rx %s, interval %d.%02d ms, latency %d, timeout %d ms", conn, what,
             d.role == BLE_GAP_ROLE_MASTER ? "we are central to" : "we are peripheral to",
             addr_node_id(&d.peer_id_addr), phy_name(tx), phy_name(rx), d.conn_itvl * 125 / 100,
             d.conn_itvl * 125 % 100, d.conn_latency, d.supervision_timeout * 10);
}

// Two links to the same button (both connected to each other at once): keep the one whose central
// has the lower node id. Both ends work this out the same way.
static bool drop_if_duplicate(conn_t *nc)
{
    for (int i = 0; i < MAX_CONN; i++) {
        conn_t *c = &s_conn[i];
        if (!c->used || c == nc || ble_addr_cmp(&c->peer, &nc->peer) != 0) continue;
        uint16_t me = s_node_id, peer = addr_node_id(&nc->peer);
        uint16_t central_old = c->central ? me : peer, central_new = nc->central ? me : peer;
        conn_t *drop = central_new >= central_old ? nc : c;
        ESP_LOGI(TAG, "two links to %04X: dropping conn %d", peer, drop->h);
        int rc = ble_gap_terminate(drop->h, BLE_ERR_REM_USER_CONN_TERM);
        if (rc && rc != BLE_HS_ENOTCONN) ESP_LOGW(TAG, "conn %d: terminate: %d", drop->h, rc);
        return drop == nc;
    }
    return false;
}

// The data length request, once per link. Not at the same moment as a PHY change we've asked for:
// two link-layer procedures started together can collide, and the PHY change was the one that failed
// (phone links then stayed on 1M for good).
static void ask_data_len(conn_t *c)
{
    if (c->len_asked) return;
    c->len_asked = true;
    int rc = ble_gap_set_data_len(c->h, DATA_LEN_OCTETS, DATA_LEN_TIME_US);
    if (rc) ESP_LOGW(TAG, "conn %d: data length request: %d", c->h, rc);
}

// Asks a link's central to move it to Coded (S8). False if the request couldn't be sent.
static bool ask_coded(conn_t *c)
{
    c->phy_try_at = host_ms() | 1;
    c->phone_prefs = true;
    int rc = ble_gap_set_prefered_le_phy(c->h, BLE_GAP_LE_PHY_CODED_MASK, BLE_GAP_LE_PHY_CODED_MASK,
                                         BLE_GAP_LE_PHY_CODED_S8);
    if (rc) ESP_LOGW(TAG, "conn %d: coded phy request: %d", c->h, rc);
    return rc == 0;
}

// ---- automatic PHY and TX power, by link -------------------------------------------
//
// Once a second while on, each link's RSSI is read (HCI Read RSSI: the stored RSSI of the last packet heard from the
// peer; no radio time) and filtered: a fall is followed fast (half the step), a rise slowly (an eighth), so the
// filter leans to the worse side. The host can't see missed events (the link layer retries a packet until it's
// acknowledged), so RSSI is the measure. On button links each end puts its TX power, its filtered RSSI and its PHY
// and coding in every heartbeat (ble_link_report), so both directions are known: the PHY follows the worse one, and
// our TX power follows how the peer hears us. Without a report (a phone, older firmware, none for PEER_FRESH_MS) the
// link is taken as symmetric: the peer hears us about as we hear it.
//
// PHY (button links, decided by their central only, so the two ends never start PHY changes against each other):
// - Slower at once, as soon as the filtered RSSI is under the PHY's floor, straight to the PHY it suits (2M can go
//   straight to Coded). A PHY change is agreed on the PHY in use, and the central's LL_PHY_UPDATE_IND names an
//   instant a few events on: a peripheral that misses it by then stays on the old PHY and the link is lost. So the
//   move has to happen while the link still works well, with margin above the old PHY's sensitivity.
// - Faster only after the RSSI has been good enough for a while: 3 s for a new link's first move (a link that
//   starts on Coded or 1M close by soon reaches 2M), then 20 s, doubled for each flap (slower within 2 minutes of
//   a move faster) up to 16x, forgotten after 10 minutes with no move slower.
// - S2 or S8: the controller fixes our transmit coding when the link moves onto Coded (the coding our last PHY
//   request named, applied at the instant: NimBLE's controller, ble_ll_conn.c); a request that names only a new
//   coding, with the PHY already Coded, starts no procedure and changes nothing. So the coding is chosen at the move
//   onto Coded, and a link on S2 that gets worse can't go to S8: it rides on S2 (boosted) or drops, and is made
//   again from the next advert on S8. Each side picks its own coding; a peripheral's is S8 (it names none).
//   A link made through a Coded advert starts on S8.
// Phone links stay on Coded (S8) as before (ask_coded): a phone that drops can only come back through a legacy
// advert, in 1M range. Only their TX power moves.
//
// TX power (every link, our own transmitter): TX_BASE_DBM, and up to TX_MAX_DBM when the link gets near its PHY's
// floor (headroom for the PHY change, and more margin on the PHY it's on). TX_MAX_DBM is +9 for now, the same as the
// base, so there's no boost yet: the power rail has shown instability around PWR_EN rising while 3V3 draws high
// current, and +20 dBm draws about three times the current. Raise it to try range at more power.
// Lower only on 2M, with plenty to spare: 0 dBm at NEAR_0_FROM, -15 dBm at NEAR_N15_FROM. A faster PHY saves more than
// a lower power (C6 datasheet, BLE TX peak: +20 dBm 315 mA, +9 190, 0 130, -15 94; RX 71), so a link is moved faster
// first and only a link already on 2M is turned down. (By those figures 2M at +20 dBm also beats 1M at +9 per byte:
// half the time at 1.7x the current.)
// All thresholds are on RSSI as it would be at TX_BASE_DBM: each measurement corrected by the sender's power (the
// peer's from its report; with no report, on a button link, taken to be ours, since it runs the same rules). A boosted
// link also moves slower BOOST_STAY_DB later (some of the boost spent on staying fast, some kept as headroom).
// Without reports, against a peer that doesn't change its power, that correction is wrong: a boosted link looks
// weaker than it is (slower sooner), a lowered one stronger (at -15 dBm we'd stay down until that peer heard us at
// about -89 dBm, near 2M's sensitivity).
// Off: every link (phones only, then) is at TX_OFF_DBM, as the off adverts, and nothing is measured or moved: off is
// for sitting on a shelf, short range is enough to turn it on. The tick runs then only while a new incoming link
// waits for its hello (its first seconds), and never with no links.
//
// Thresholds are on that corrected RSSI (dBm, at TX_BASE_DBM both ends). Sensitivities (C6 datasheet, roughly):
// 2M -93, 1M -97, Coded S2 -101, S8 -105 dBm. PHY_LEAN_DB moves them all: more leans to the slower PHYs.
#define LINK_TICK_MS 1000
#define PHY_LEAN_DB 0
#define FLOOR_2M (-80 + PHY_LEAN_DB)   // under it: off 2M
#define FLOOR_1M (-85 + PHY_LEAN_DB)   // under it: off 1M, onto Coded
#define S2_FROM (-88 + PHY_LEAN_DB)    // a move onto Coded is S2 at this or above, else S8
#define UP_2M (-68 + PHY_LEAN_DB)      // faster when held at this or above
#define UP_1M (-74 + PHY_LEAN_DB)
#define CODED_WEAK (-90 + PHY_LEAN_DB) // on Coded: boosted under it
#define PHY_MIN_AGE_MS 2000      // no PHY request in a link's first 2 s (its MTU and data length exchanges)
#define HOLD_FIRST_MS 3000
#define HOLD_FIRST_FOR_MS 60000
#define HOLD_MS 20000
#define FLAPS_MAX 4
#define FLAP_MS 120000
#define FLAPS_FORGET_MS 600000
#define PHY_REQ_WAIT_MS 10000    // a request with no outcome by then is taken as lost
#define PHONE_HELLO_MS 4000      // an incoming 1M link not known as a button by then is treated as a phone
#define BUTTON_HELLO_MS 15000    // (from a public address)
#define BOOST_MARGIN 6           // boosted within this of the PHY's floor
#define BOOST_STAY_DB 6          // boosted: the floors this much lower
#define TX_HYST 6                // back from boosted or lowered only this far past the threshold
#define PEER_FRESH_MS 5000       // a peer's link report is used this long (it comes in each 1 s heartbeat)
#define NEAR_0_FROM (-50 + PHY_LEAN_DB)    // on 2M at this or above: 0 dBm
#define NEAR_N15_FROM (-35 + PHY_LEAN_DB)  // and at this or above: -15 dBm
enum { LV_2M, LV_1M, LV_S2, LV_S8 };
static const char *const LV_NAME[] = {"2M", "1M", "Coded S2", "Coded S8"};

static int link_level(const conn_t *c)
{
    return c->phy == BLE_GAP_LE_PHY_2M ? LV_2M : c->phy == BLE_GAP_LE_PHY_1M ? LV_1M : c->s2 ? LV_S2 : LV_S8;
}

static void set_tx(conn_t *c, int dbm)
{
    esp_power_level_t l = dbm >= 20   ? ESP_PWR_LVL_P20
                          : dbm >= 18 ? ESP_PWR_LVL_P18
                          : dbm >= 15 ? ESP_PWR_LVL_P15
                          : dbm >= 12 ? ESP_PWR_LVL_P12
                          : dbm >= 9  ? ESP_PWR_LVL_P9
                          : dbm >= 6  ? ESP_PWR_LVL_P6
                          : dbm >= 3  ? ESP_PWR_LVL_P3
                          : dbm >= 0  ? ESP_PWR_LVL_N0
                                      : ESP_PWR_LVL_N15;
    esp_err_t e = esp_ble_tx_power_set_enhanced(ESP_BLE_ENHANCED_PWR_TYPE_CONN, c->h, l);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "conn %d: tx power %d dBm: %s", c->h, dbm, esp_err_to_name(e));
        return;
    }
    if (c->tx_dbm != dbm) ESP_LOGI(TAG, "conn %d: tx power %d -> %d dBm", c->h, c->tx_dbm, dbm);
    c->tx_dbm = (int8_t)dbm;
}

static bool phy_request(conn_t *c, int lv, int a, uint32_t now)
{
    uint8_t mask = lv == LV_2M ? BLE_GAP_LE_PHY_2M_MASK : lv == LV_1M ? BLE_GAP_LE_PHY_1M_MASK : BLE_GAP_LE_PHY_CODED_MASK;
    int rc = ble_gap_set_prefered_le_phy(c->h, mask, mask, lv == LV_S2 ? BLE_GAP_LE_PHY_CODED_S2 : BLE_GAP_LE_PHY_CODED_S8);
    if (rc) {
        ESP_LOGW(TAG, "conn %d: phy request (%s): %d", c->h, LV_NAME[lv], rc);
        return false;
    }
    bool faster = lv < link_level(c);
    ESP_LOGI(TAG, "conn %d: %s -> %s (RSSI %d dBm filtered, tx %d dBm)", c->h, LV_NAME[link_level(c)], LV_NAME[lv], a,
             c->tx_dbm);
    c->pref_s2 = lv == LV_S2;
    c->req_lv = (uint8_t)lv;
    c->req_faster = faster;
    c->phy_req_at = now | 1;
    c->good_since = 0;
    if (faster) {
        c->last_faster_at = now | 1;
    } else {
        if (c->last_faster_at && now - c->last_faster_at < FLAP_MS && c->flaps < FLAPS_MAX) c->flaps++;
        c->last_slower_at = now | 1;
    }
    return true;
}

// Pairs that lost a link on Coded S2 (supervision timeout) go onto Coded as S8 after (until a restart): S2 can't be
// changed to S8 in place (link_tick), so an S2 link at its edge is lost rather than slowed.
#define S8_ONLY_N 8
static ble_addr_t s_s8_only[S8_ONLY_N];
static uint8_t s_s8_only_n, s_s8_only_next;
static bool s8_only(const ble_addr_t *a)
{
    for (int i = 0; i < s_s8_only_n; i++)
        if (ble_addr_cmp(&s_s8_only[i], a) == 0) return true;
    return false;
}
static void s8_only_add(const ble_addr_t *a)
{
    if (s8_only(a)) return;
    s_s8_only[s_s8_only_next] = *a;
    s_s8_only_next = (uint8_t)((s_s8_only_next + 1) % S8_ONLY_N);
    if (s_s8_only_n < S8_ONLY_N) s_s8_only_n++;
}

static void phy_policy(conn_t *c, int a, uint32_t now)
{
    if (now - c->up_at < PHY_MIN_AGE_MS) return;
    if (c->phy_req_at) {
        if (now - c->phy_req_at < PHY_REQ_WAIT_MS) return;
        ESP_LOGW(TAG, "conn %d: phy request: no outcome in %d s", c->h, PHY_REQ_WAIT_MS / 1000);
        c->phy_req_at = 0;
    }
    int lv = link_level(c);
    int d = a + (c->tx_dbm > TX_BASE_DBM ? BOOST_STAY_DB : 0);  // (for the floors)
    if ((lv == LV_2M && d < FLOOR_2M) || (lv == LV_1M && d < FLOOR_1M)) {
        bool s2 = d >= S2_FROM && !s_mobile && !c->peer_mobile && !s8_only(&c->peer);
        int to = lv == LV_2M && d >= FLOOR_1M ? LV_1M : s2 ? LV_S2 : LV_S8;
        phy_request(c, to, a, now);
        return;
    }
    int to = a >= UP_2M ? LV_2M : a >= UP_1M ? LV_1M : lv;
    if (to >= lv) {
        c->good_since = 0;
        return;
    }
    if (c->flaps && c->last_slower_at && now - c->last_slower_at > FLAPS_FORGET_MS) c->flaps = 0;
    if (!c->good_since) c->good_since = now | 1;
    bool first = !c->last_faster_at && !c->last_slower_at && now - c->up_at < HOLD_FIRST_FOR_MS;
    uint32_t hold = first ? HOLD_FIRST_MS : (uint32_t)HOLD_MS << c->flaps;
    if (now - c->good_since >= hold) phy_request(c, to, a, now);
}

// Page links (phones): Coded S8 unless the page wants the link fast, and then 2M or 1M only with plenty of headroom.
// A phone transmits weaker than a button (and hears worse, likely), the RSSI here is of the phone, and a phone that
// drops can only come back through a legacy advert in 1M range: so slower much sooner than a button link (at
// once, while the link still works: a PHY change is agreed on the old PHY), and never S2 (it can't go to S8 later
// without going through a worse PHY). Faster only after PHONE_UP_HOLD_MS of good RSSI (HOLD_FIRST_MS for its first move) and PHONE_MOVE_GAP_MS since
// the last move: browsers take PHY changes badly, and may not take one at all: it's asked again,
// a slower move once PHY_REQ_WAIT_MS has passed with no outcome, a faster one after PHONE_MOVE_GAP_MS.
// After PHONE_FAST_MAX_MS fast, Coded until the page asks again (a phone in a pocket, a page that never says it's
// done: the rest of a backfill comes on Coded, and by then it has most of the recent events).
#define PHONE_2M_FROM (-60)
#define PHONE_2M_FLOOR (-66)
#define PHONE_1M_FROM (-68)
#define PHONE_1M_FLOOR (-74)
#define PHONE_UP_HOLD_MS 10000
#define PHONE_MOVE_GAP_MS 30000
#define PHONE_FAST_MAX_MS (5 * 60 * 1000)
static void phone_policy(conn_t *c, int rx, uint32_t now)
{
    if (c->phy_req_at) {
        if (now - c->phy_req_at < PHY_REQ_WAIT_MS) return;
        c->phy_req_at = 0;
    }
    if (c->phone_fast && !c->fast_expired && now - c->fast_at >= PHONE_FAST_MAX_MS) {
        c->fast_expired = true;
        ESP_LOGI(TAG, "conn %d: fast for %d min: Coded until the page asks again", c->h, PHONE_FAST_MAX_MS / 60000);
    }
    bool want = c->phone_fast && !c->fast_expired;
    int lv = link_level(c), to;
    if (!want) to = LV_S8;
    else if (lv == LV_2M) to = rx >= PHONE_2M_FLOOR ? LV_2M : rx >= PHONE_1M_FLOOR ? LV_1M : LV_S8;
    else if (lv == LV_1M) to = rx >= PHONE_2M_FROM ? LV_2M : rx >= PHONE_1M_FLOOR ? LV_1M : LV_S8;
    else to = rx >= PHONE_2M_FROM ? LV_2M : rx >= PHONE_1M_FROM ? LV_1M : LV_S8;
    if (to == lv) {
        c->good_since = 0;
        return;
    }
    if (to > lv) {  // slower: at once
        phy_request(c, to, rx, now);
        return;
    }
    if (!c->good_since) c->good_since = now | 1;
    if (now - c->good_since < (c->last_faster_at || c->last_slower_at ? PHONE_UP_HOLD_MS : HOLD_FIRST_MS)) return;
    if ((c->last_faster_at && now - c->last_faster_at < PHONE_MOVE_GAP_MS) ||
        (c->last_slower_at && now - c->last_slower_at < PHONE_MOVE_GAP_MS))
        return;
    phy_request(c, to, rx, now);
}

// A page's link while the page wants it fast (its history backfill, a scan-log download: mesh.c F_LINKPHY): 2M or
// 1M by the RSSI, while there's plenty of headroom, else Coded S8 (phone_policy). Chrome connects on 1M, so it has
// at least that; the wanting only delays the move to Coded that otherwise comes once its hello is in.
void ble_phone_fast(uint16_t conn, bool fast)
{
    conn_t *c = conn_get(conn);
    if (!c || c->central || c->kind == LINK_BUTTON || fast == c->phone_fast) return;
    if (fast && s_slow) return;  // (off: nothing measured or moved, so Coded as always)
    c->phone_fast = fast;
    c->fast_expired = false;
    c->fast_at = host_ms() | 1;
    ESP_LOGI(TAG, "conn %d: the page %s", c->h, fast ? "wants this link fast" : "is done: back to Coded");
    if (!fast && link_level(c) != LV_S8) phy_request(c, LV_S8, c->rx16 / 16, host_ms());
}

static void tx_policy(conn_t *c, int a)
{
    int lv = link_level(c);
    int weak = lv == LV_2M ? FLOOR_2M + BOOST_MARGIN : lv == LV_1M ? FLOOR_1M + BOOST_MARGIN : CODED_WEAK;
    int want = TX_BASE_DBM;
    if (a < weak || (c->tx_dbm > TX_BASE_DBM && a < weak + TX_HYST)) want = TX_MAX_DBM;
    else if (lv == LV_2M) {
        // (Hysteresis: a level already in use is kept down to TX_HYST under its threshold.)
        int h15 = c->tx_dbm <= -15 ? TX_HYST : 0, h0 = c->tx_dbm <= 0 ? TX_HYST : 0;
        if (a >= NEAR_N15_FROM - h15) want = -15;
        else if (a >= NEAR_0_FROM - h0) want = 0;
    }
    if (want != c->tx_dbm) set_tx(c, want);
}

// An incoming 1M link whose hello hasn't settled what it is yet (link_tick moves it once it has).
static bool hello_pending(const conn_t *c) { return c->used && !c->central && !c->coded && !c->phy_try_at; }

// The tick runs while it has something to do: on with any link; off only while a link is new (hello_pending).
static bool link_tick_wanted(void)
{
    for (int i = 0; i < MAX_CONN && s_synced; i++)
        if (s_conn[i].used && (!s_slow || hello_pending(&s_conn[i]))) return true;
    return false;
}

static void link_tick_kick(void)
{
    if (link_tick_wanted() && !ble_npl_callout_is_active(&s_link_co))
        ble_npl_callout_reset(&s_link_co, ble_npl_time_ms_to_ticks32(LINK_TICK_MS));
}

static void link_tick(struct ble_npl_event *ev)
{
    uint32_t now = host_ms();
    for (int i = 0; i < MAX_CONN && s_synced; i++) {
        conn_t *c = &s_conn[i];
        if (!c->used) continue;
        // An incoming link on 1M: a phone (Chrome connects through the legacy advert) is moved to Coded once its
        // hello says so, or once a few seconds pass without one; a button's central moves its own link.
        // (Buttons have public addresses; phones connect from random ones, so a public one waits longer for its hello.)
        if (hello_pending(c)) {
            uint32_t wait = c->peer.type == BLE_ADDR_PUBLIC ? BUTTON_HELLO_MS : PHONE_HELLO_MS;
            if (c->kind == LINK_BUTTON) {
                c->phy_try_at = now | 1;  // (nothing more to ask for: phy_retry leaves button links alone)
                ask_data_len(c);
            } else if (c->phone_fast) {
                c->phy_try_at = now | 1;  // (kept fast: the page asked before its hello was taken)
                request_params(c->h, false);
                ask_data_len(c);
            } else if (c->kind == LINK_PHONE || now - c->up_at >= wait) {
                if (!ask_coded(c)) {
                    request_params(c->h, false);
                    ask_data_len(c);
                }
            }
        }
        // A button taken for a phone (its hello came late): our preference back to any PHY, or its central could
        // never move it off Coded (a PHY change is to one both ends prefer).
        if (c->phone_prefs && c->kind == LINK_BUTTON) {
            c->phone_prefs = false;
            int rc = ble_gap_set_prefered_le_phy(c->h, BLE_GAP_LE_PHY_ANY_MASK, BLE_GAP_LE_PHY_ANY_MASK, BLE_GAP_LE_PHY_CODED_ANY);
            ESP_LOGI(TAG, "conn %d: a button after all: any PHY (%d)", c->h, rc);
        }
        if (s_slow) continue;  // (off: nothing measured or moved)
        int8_t rssi = 127;
        if (ble_gap_conn_rssi(c->h, &rssi) || rssi == 127) continue;
        bool button = c->kind == LINK_BUTTON;
        int16_t q = (int16_t)(rssi * 16);
        if (!c->have_rssi) c->rx16 = q;
        else c->rx16 += (int16_t)((q - c->rx16) / (q < c->rx16 ? 2 : 8));
        c->have_rssi = true;
        // Each direction as it would be heard at TX_BASE_DBM: ours from the peer's reported power, the peer's of us
        // from its report. Without a report (a phone, older firmware, or none for a while), the peer is taken to hear
        // us as we hear it, at the power we use (on a button link: it runs the same rules).
        bool peer = button && c->peer_at && now - c->peer_at < PEER_FRESH_MS;
        int rx = c->rx16 / 16;
        int rx_n = rx - (peer ? c->peer_tx - TX_BASE_DBM : button ? c->tx_dbm - TX_BASE_DBM : 0);
        int tx_n = peer && c->peer_rssi != 127 ? c->peer_rssi - (c->tx_dbm - TX_BASE_DBM) : rx_n;
        int a = rx_n < tx_n ? rx_n : tx_n;  // the PHY: the worse direction
        if (c->central && button) phy_policy(c, a, now);
        else if (!c->central && c->kind == LINK_PHONE && (c->phone_fast || link_level(c) != LV_S8)) phone_policy(c, rx, now);
        tx_policy(c, tx_n);  // our power: how the peer hears us
    }
    if (link_tick_wanted()) ble_npl_callout_reset(&s_link_co, ble_npl_time_ms_to_ticks32(LINK_TICK_MS));
}

static void on_connect(uint16_t h)
{
    struct ble_gap_conn_desc d;
    int rc = ble_gap_conn_find(h, &d);
    if (rc) {
        ESP_LOGW(TAG, "conn %d: connected, but not found (%d)", h, rc);
        return;
    }
    conn_t *c = NULL;
    for (int i = 0; i < MAX_CONN && !c; i++)
        if (!s_conn[i].used) c = &s_conn[i];
    if (!c) {
        ESP_LOGW(TAG, "conn %d: no slot", h);
        return;
    }
    memset(c, 0, sizeof *c);
    c->used = true;
    c->h = h;
    c->central = d.role == BLE_GAP_ROLE_MASTER;
    c->peer = d.peer_id_addr;
    uint8_t tx = 0, rx = 0;
    rc = ble_gap_read_le_phy(h, &tx, &rx);
    if (rc) ESP_LOGW(TAG, "conn %d: read phy: %d", h, rc);
    c->coded = rc == 0 && tx == BLE_GAP_LE_PHY_CODED && rx == BLE_GAP_LE_PHY_CODED;
    c->phy = rc == 0 ? tx : BLE_GAP_LE_PHY_1M;  // (on Coded from a connect: S8)
    c->up_at = host_ms();
    c->tx_dbm = s_slow ? TX_OFF_DBM : TX_BASE_DBM;
    set_tx(c, c->tx_dbm);  // (a connection handle keeps the power it was last given, link to link)
    if (c->central) c->kind = LINK_BUTTON;  // (we only connect to buttons' adverts)
    if (drop_if_duplicate(c)) return;

    if (c->central) {
        // A button we found: find its network characteristic.
        ask_data_len(c);
        rc = ble_gattc_exchange_mtu(h, on_mtu, NULL);
        if (rc) gattc_fail(h, "mtu exchange request", rc);
    } else if (c->coded) {
        // Connected on Coded already (a button or an app): the central has chosen its parameters.
        ask_data_len(c);
    }
    // Otherwise on 1M: a phone (Chrome can only connect through the legacy adverts) or a button that found our legacy
    // advert. link_tick tells which from the hello, and moves a phone's link to Coded where the central supports it
    // (interval, timeout and data length once the PHY has settled); a button's central moves its own.
}

static int gap_event(struct ble_gap_event *ev, void *arg)
{
    switch (ev->type) {
    case BLE_GAP_EVENT_CONNECT: {
        bool was_connecting = s_connecting;
        if (ev->connect.status != 0) {
            // Includes our own connect attempts timing out.
            ESP_LOGW(TAG, "connect failed: %d%s", ev->connect.status, was_connecting ? " (ours: scanning again later)" : "");
            if (was_connecting) {
                stats_scanlog(SL_CONNECT_FAIL, (uint8_t)ev->connect.status);
                air_connect_over();
                connect_failed_hold();
            }
            s_connecting = false;
            if (was_connecting) scan_later(scan_gap_ms());
            advertise();
            track_start();
            break;
        }
        uint16_t h = ev->connect.conn_handle;
        log_conn(h, "connected");
        struct ble_gap_conn_desc d;
        if (ble_gap_conn_find(h, &d) == 0 && d.role == BLE_GAP_ROLE_MASTER) {
            if (s_connecting) stats_connect(true);
            s_grow_at = host_ms() + GROW_MS + esp_random() % (GROW_JITTER_MS + 1);
            for (int i = 0; i < FAIL_N; i++)
                if (ble_addr_cmp(&s_fail[i].a, &d.peer_id_addr) == 0) s_fail[i].at = 0;
            stats_scanlog(SL_CONNECTED, 0);
            air_connect_over();
            s_connecting = false;
            scan_later(scan_gap_ms());
        } else {
            stats_scanlog(SL_INCOMING, s_connecting);
            if (s_connecting) ESP_LOGI(TAG, "conn %d: incoming link while our connect is pending", h);
        }
        on_connect(h);
        s_conns = conns_used();
        ESP_LOGI(TAG, "%d connected", s_conns);
        link_tick_kick();
        advertise();  // stay visible for more centrals while there are free slots
        track_start();
        break;
    }
    case BLE_GAP_EVENT_DISCONNECT: {
        uint16_t h = ev->disconnect.conn.conn_handle;
        conn_t *c = conn_get(h);
        if (s_ldr_conn == h) {
            s_ldr_conn = -1;
            update_ldr_gone();
        }
        if (c) {
            if (c->phy == BLE_GAP_LE_PHY_CODED && c->s2 && ev->disconnect.reason == BLE_HS_HCI_ERR(BLE_ERR_CONN_SPVN_TMO)) {
                ESP_LOGW(TAG, "conn %d: lost on Coded S2: S8 with this node from now on", h);
                s8_only_add(&c->peer);
            }
            post_ev(BLE_EV_DOWN, h, c->central, NULL);
            c->used = false;
            stats_phones(phone_links());
            // (not a duplicate dropped: the other link to it is there)
            if (c->central && host_ms() - c->up_at < DROPPED_SOON_MS && !linked_to(&c->peer)) {
                failed(&c->peer, false);
                s_grow_at = host_ms();
                if (!s_connecting) scan_later(scan_gap_ms());
            }
        } else if (s_connecting && ev->disconnect.conn.role == BLE_GAP_ROLE_MASTER) {
            // Our connect, made but dead before its first packets (0x3E): NimBLE sends no connect event for one. A
            // failed connect then, at once (until 2026-12-30 scan_chain_check found it, 5 to 10 s later).
            stats_scanlog(SL_CONNECT_FAIL, (uint8_t)ev->disconnect.reason);
            air_connect_over();
            connect_failed_hold();
            s_connecting = false;
            scan_later(scan_gap_ms());
            track_start();
        }
        s_conns = conns_used();
        ESP_LOGI(TAG, "conn %d disconnected (reason 0x%x, %d left)%s", h, ev->disconnect.reason, s_conns, c ? "" : ": it was never up");
        advertise();
        break;
    }
    case BLE_GAP_EVENT_EXT_DISC: {
        const struct ble_gap_ext_disc_desc *d = &ev->ext_disc;
        s_disc_n++;
        msys_sample();
        if (d->prim_phy != BLE_HCI_LE_PHY_CODED) {
            // A device on 1M (trackers, phones, buttons' legacy adverts): RSSI on Coded isn't comparable, and
            // buttons on Coded are mesh links already.
            bool button = is_legacy_button(d);
            if (s_track) scan_seen(d->addr.val, d->addr.type, d->rssi, d->data, d->length_data, button);
            // A button's legacy advert starts a link too (heard in the device scan, or a mesh scan on 1M; every
            // 100-150 ms where the Coded one is every 500 ms), with the gates scan_start has for the mesh scan, if
            // the advert says the button wants mesh links.
            int when = button && (d->props & BLE_HCI_ADV_CONN_MASK) ? may_reach(d) : REACH_NO;
            if (!when) break;
            if (s_slow || s_hold || s_connecting || s_conns >= MAX_CONN - PHONE_SLOTS) break;
            if (linked_to(&d->addr) || addr_node_id(&d->addr) == s_node_id || retry_held(&d->addr)) break;
            if (grow_held()) break;
            reach_node(d, when, true);
            break;
        }
        int when = is_button_advert(d) ? may_reach(d) : REACH_NO;
        if (s_connecting || !when || linked_to(&d->addr)) break;
        if (addr_node_id(&d->addr) == s_node_id || retry_held(&d->addr)) break;
        if (grow_held()) break;
        reach_node(d, when, false);
        break;
    }
    case BLE_GAP_EVENT_DISC_COMPLETE:
        if (s_scan_kind != SCAN_CODED) {  // (the device scan has no end of its own: it was stopped)
            set_kind(SCAN_NONE);
            track_start();
            break;
        }
        set_kind(SCAN_NONE);
        stats_scan(false);
        stats_scan_done();
        stats_scanlog(SL_SCAN_DONE, 0);
        ESP_LOGI(TAG, "scan done%s", s_connecting ? " (connecting: no next scan yet)" : "");
        if (reach_later()) break;
        if (!s_connecting) scan_later(scan_gap_ms());
        track_start();
        break;
    case BLE_GAP_EVENT_NOTIFY_RX: {
        conn_t *c = conn_get(ev->notify_rx.conn_handle);
        if (c && c->central && ev->notify_rx.attr_handle == c->net_h)
            post_ev(BLE_EV_FRAME, c->h, true, ev->notify_rx.om);
        break;
    }
    case BLE_GAP_EVENT_PHY_UPDATE_COMPLETE: {
        uint16_t h = ev->phy_updated.conn_handle;
        bool coded = ev->phy_updated.status == 0 && ev->phy_updated.tx_phy == BLE_GAP_LE_PHY_CODED &&
                     ev->phy_updated.rx_phy == BLE_GAP_LE_PHY_CODED;
        conn_t *c = conn_get(h);
        if (ev->phy_updated.status)
            ESP_LOGW(TAG, "conn %d: phy update failed: %d", h, ev->phy_updated.status);
        else
            ESP_LOGI(TAG, "conn %d: phy tx %s rx %s", h, phy_name(ev->phy_updated.tx_phy),
                     phy_name(ev->phy_updated.rx_phy));
        if (c) {
            c->coded = coded;
            if (ev->phy_updated.status == 0) {
                c->phy = ev->phy_updated.tx_phy;
                if (c->phy == BLE_GAP_LE_PHY_CODED) c->s2 = c->pref_s2;  // (fixed at the instant: link_tick says why)
            }
            // Ours asked for faster and it didn't happen (the peer prefers otherwise): wait longer before trying again.
            if (c->phy_req_at && c->req_faster && link_level(c) > c->req_lv && c->flaps < FLAPS_MAX) c->flaps++;
            c->phy_req_at = 0;
            c->have_rssi = false;  // (the filter starts again on the new PHY)
            if (!c->central && c->kind != LINK_BUTTON) request_params(h, coded);  // (a button's central has its own)
            ask_data_len(c);
        }
        break;
    }
    case BLE_GAP_EVENT_CONN_UPDATE_REQ:
    case BLE_GAP_EVENT_L2CAP_UPDATE_REQ: {
        // A button that asks a button link for other parameters (older firmware asked for the phone
        // ones, not knowing what was at the other end) gets the button link's own.
        conn_t *c = conn_get(ev->conn_update_req.conn_handle);
        if (c && c->kind == LINK_BUTTON) {
            struct ble_gap_upd_params *u = ev->conn_update_req.self_params;
            u->itvl_min = BTN_ITVL_MIN;
            u->itvl_max = BTN_ITVL_MAX;
            u->latency = BTN_LATENCY;
            u->supervision_timeout = CONN_SUPERVISION;
        }
        break;
    }
    case BLE_GAP_EVENT_CONN_UPDATE:
        if (ev->conn_update.status)
            ESP_LOGW(TAG, "conn %d: param update failed: %d", ev->conn_update.conn_handle, ev->conn_update.status);
        else
            log_conn(ev->conn_update.conn_handle, "updated");
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        if (ev->adv_complete.reason)
            ESP_LOGI(TAG, "adv %d ended: %d", ev->adv_complete.instance, ev->adv_complete.reason);
        advertise();
        break;
    case BLE_GAP_EVENT_DATA_LEN_CHG:
        ESP_LOGI(TAG, "conn %d: data length tx %d B %d us, rx %d B %d us", ev->data_len_chg.conn_handle,
                 ev->data_len_chg.max_tx_octets, ev->data_len_chg.max_tx_time, ev->data_len_chg.max_rx_octets,
                 ev->data_len_chg.max_rx_time);
        break;
    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "conn %d: mtu %d", ev->mtu.conn_handle, ev->mtu.value);
        break;
    default:
        break;
    }
    return 0;
}

static void on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc) ESP_LOGE(TAG, "no BT address: %d", rc);
    rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc) ESP_LOGE(TAG, "address type: %d", rc);
    uint8_t a[6] = {0};
    rc = ble_hs_id_copy_addr(s_own_addr_type, a, NULL);
    if (rc) ESP_LOGE(TAG, "own address: %d", rc);
    s_node_id = (uint16_t)(a[1] << 8 | a[0]);
    s_synced_at = ble_npl_time_ticks_to_ms32(ble_npl_time_get());
    s_synced = true;
    s_scan_phase = (uint8_t)(esp_random() & 1);
    s_adv_ready = false;
    advertise();
    set_kind(SCAN_NONE);
    track_start();
    scan_later(500 + esp_random() % 1500);
    ble_npl_callout_reset(&s_param_co, ble_npl_time_ms_to_ticks32(PARAM_CHECK_MS));
    ESP_LOGI(TAG, "advertising as \"%s\" (legacy 1M + Coded), node %04X", ble_svc_gap_device_name(), s_node_id);
}

static void on_reset(int reason)
{
    ESP_LOGW(TAG, "host reset, reason %d", reason);
    s_synced = false;
    s_adv_ready = false;
    s_connecting = false;
    set_kind(SCAN_NONE);
}

static void host_task(void *arg)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

void ble_init(const char *name)
{
    s_mu = xSemaphoreCreateMutex();
    s_air_mu = xSemaphoreCreateMutex();
    stats_set_accrue(air_accrue);
    s_q = xQueueCreate(8, sizeof(ble_msg_t));
    s_evq = xQueueCreate(EVQ_LEN, sizeof(ble_ev_t));

    diag_radio(DIAG_RADIO_PORT);
    esp_err_t err = nimble_port_init();
    diag_radio(DIAG_RADIO_PORT_DONE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble init failed: %s", esp_err_to_name(err));
        return;
    }
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;

    ble_svc_gap_init();
    ble_svc_gatt_init();
    int rc = ble_gatts_count_cfg(SVCS);
    if (rc == 0) rc = ble_gatts_add_svcs(SVCS);
    if (rc) ESP_LOGE(TAG, "gatt setup failed: %d", rc);
    diag_radio(DIAG_RADIO_GATT);
    rc = ble_svc_gap_device_name_set(name);
    if (rc) ESP_LOGW(TAG, "set name: %d", rc);

    ble_npl_event_init(&s_restart_ev, restart_ev_fn, NULL);
    ble_npl_event_init(&s_track_ev, track_ev_fn, NULL);
    ble_npl_callout_init(&s_scan_co, nimble_port_get_dflt_eventq(), scan_start, NULL);
    ble_npl_event_init(&s_coded_ev, scan_start, NULL);
    ble_npl_callout_init(&s_adv_co, nimble_port_get_dflt_eventq(), adv_retry_fn, NULL);
    ble_npl_callout_init(&s_param_co, nimble_port_get_dflt_eventq(), param_check, NULL);
    ble_npl_callout_init(&s_link_co, nimble_port_get_dflt_eventq(), link_tick, NULL);
    nimble_port_freertos_init(host_task);
    diag_radio(DIAG_RADIO_HOST);
}

// Before deep sleep: the host stopped and the controller disabled and freed, as IDF asks (the radio is
// powered down in deep sleep either way, but this takes the controller's sleep-clock and wake-source
// requests down with it). Links just drop. Not from the host task.
void ble_stop(void)
{
    if (!s_mu) return;
    s_synced = false;
    int rc = nimble_port_stop();
    if (rc) ESP_LOGW(TAG, "nimble stop: %d", rc);
    else nimble_port_deinit();
}

void ble_set_name(const char *name)
{
    int rc = ble_svc_gap_device_name_set(name);
    if (rc) ESP_LOGW(TAG, "set name: %d", rc);
    restart_adverts();
}

bool ble_poll(ble_msg_t *m) { return s_q && xQueueReceive(s_q, m, 0) == pdTRUE; }

static void publish(uint8_t *dst, size_t *dst_len, uint16_t handle, const void *p, size_t n)
{
    if (!s_mu) return;
    if (n > VAL_MAX) n = VAL_MAX;
    xSemaphoreTake(s_mu, portMAX_DELAY);
    memcpy(dst, p, n);
    *dst_len = n;
    xSemaphoreGive(s_mu);
    if (s_synced && s_conns > 0 && handle) ble_gatts_chr_updated(handle);
}

void ble_publish_state(const void *p, size_t n) { publish(s_state, &s_state_len, gatt_h[CHR_STATE], p, n); }
void ble_publish_config(const void *p, size_t n) { publish(s_config, &s_config_len, gatt_h[CHR_CONFIG], p, n); }
int ble_connections(void) { return s_conns; }
int ble_phone_links(void) { return phone_links(); }

// NimBLE's shared buffer pool (msys: the ACL packets and HCI events the host takes in), for the status line:
// the fewest free since the last call (sampled at each advert report), and the advert reports in that time.
static volatile int s_msys_min = 1 << 30;
static void msys_sample(void)
{
    int f = os_msys_num_free();
    if (f < s_msys_min) s_msys_min = f;
}
// The host's count of free ACL buffers in the controller (NimBLE's own; host/src/ble_hs_hci.c). A frame waits in
// the host's queues, holding msys buffers, until the controller has room for it. (A global only with
// CONFIG_BT_NIMBLE_STATIC_TO_DYNAMIC off, ESP-IDF 5.5.2 on: -1 where it isn't one.) Private, like the per-link
// counts below: see LINK_INFLIGHT_MAX for an alternative with public API only.
extern uint16_t ble_hs_hci_avail_pkts __attribute__((weak));
int ble_acl_credits(void) { return &ble_hs_hci_avail_pkts ? ble_hs_hci_avail_pkts : -1; }

// 2026-12-10: a button's pool went to 0 free when a neighbour vanished (rebooted) and stayed there after that
// link dropped: no scan reports, no frames either way, links up but silent, new links unanswered. Sending
// stops at MSYS_RESERVE free, so queueing to a dead link can't take the rest; and a pool empty for
// MSYS_STARVED_MS restarts the button (main.c), the network state being kept.
// The controller's ACL buffers (24) are shared by all links, and a frame keeps one until it's sent: a link gone
// silent (its button restarting, out of range) holds every buffer its frames are in until the supervision timeout,
// and with nothing to stop it, its backlog takes all 24 (seen 22:31: acl=0 on every button while neighbours were
// being reflashed) and every other link stalls behind it, its queue filling the msys pool. So each link may have at
// most LINK_INFLIGHT_MAX frames in the controller or waiting for room there; past that, ble_send_frame says busy
// and mesh.c retries. NimBLE's own per-link counts (host/src/ble_hs_conn_priv.h: private, read under its lock).
// An alternative with public API only, if these internals change again (ESP-IDF 5.5.2 already hid
// ble_hs_hci_avail_pkts unless CONFIG_BT_NIMBLE_STATIC_TO_DYNAMIC is off): build each frame in an mbuf pool of our
// own (os_mempool_init + os_mbuf_pool_init) and send it with ble_gatts_notify_custom / ble_gattc_write_no_rsp, which
// take the mbuf and free it back to its own pool once the controller is done with it (ble_send_frame now copies the
// frame into msys: ble_gattc_write_no_rsp_flat, ble_hs_mbuf_from_flat). Sending then can't take the msys buffers that receiving needs, and a pool of
// LINK_INFLIGHT_MAX blocks per link caps what each link has queued or in the controller, with no NimBLE counts read.
// Not tried. To check first: whether anything on the way down still takes msys (ACL fragmentation of a frame larger
// than the controller's ACL buffer), and that our blocks leave room in front for the ATT, L2CAP and ACL headers
// (otherwise each prepend takes a second block from our pool).
#define LINK_INFLIGHT_MAX 4
void ble_hs_lock(void);
void ble_hs_unlock(void);
static int link_inflight(uint16_t h)
{
    int n = 0;
    ble_hs_lock();
    struct ble_hs_conn *c = ble_hs_conn_find(h);
    if (c) {
        n = c->bhc_outstanding_pkts;
        struct os_mbuf_pkthdr *p;
        STAILQ_FOREACH(p, &c->bhc_tx_q, omp_next) n++;
    }
    ble_hs_unlock();
    return n;
}

// All links together: at most TX_INFLIGHT_MAX. A frame in the controller still holds its msys buffer, and frames
// over 128 B take the 24 large ones (320 B), the same ones the controller needs to take in a link's large packets.
// 22:35 (stress test): two buttons' controllers held 24 frames each (acl=0) for each other and neither could take
// in the other's: stuck for good, links up, nothing moving. Half the large buffers stay for receiving.
#define TX_INFLIGHT_MAX 12
// Those caps are for the stream: events (live and catch-up), scan reports, names, ranges and the scan log, which
// mesh.c resends from what it holds when refused. Small one-off frames (hello, heartbeat, event summary, mute) may
// go past them, up to the CONTROL caps: behind the stream's 4 per link they were refused most of the time, and a
// hello refused was never sent again (2026-12-12: pages connected with every button "not heard from"). Only frames
// of CONTROL_SMALL_MAX bytes or less: they sit in the small (128 B) msys blocks, so even at the control caps the
// large blocks that receiving needs stay as the stream's caps leave them (half free). A larger control frame (a
// long event summary) counts as stream.
#define LINK_INFLIGHT_CONTROL 8
#define TX_INFLIGHT_CONTROL   18
#define CONTROL_SMALL_MAX     64
int ble_link_inflight(uint16_t conn) { return link_inflight(conn); }

int ble_tx_inflight(void)
{
    int n = 0;
    for (int i = 0; i < MAX_CONN; i++)
        if (s_conn[i].used) n += link_inflight(s_conn[i].h);
    return n;
}

#define MSYS_RESERVE    16
#define MSYS_STARVED_MS 30000
static uint32_t s_msys_low_since;
bool ble_buf_starved(uint32_t now)
{
    // (Or the controller with no room for 30 s: with the caps above it never has all 24 of ours.)
    if (os_msys_num_free() > 2 && ble_acl_credits() != 0) {
        s_msys_low_since = 0;
        return false;
    }
    if (!s_msys_low_since) s_msys_low_since = now ? now : 1;
    return now - s_msys_low_since >= MSYS_STARVED_MS;
}

void ble_buf_stats(int *free_now, int *free_min, int *total, uint32_t *reports)
{
    msys_sample();
    *free_now = os_msys_num_free();
    *free_min = s_msys_min;
    *total = os_msys_count();
    *reports = s_disc_n;
    s_msys_min = 1 << 30;
    s_disc_n = 0;
}

void ble_set_slow(bool slow)
{
    if (slow == s_slow) return;
    s_slow = slow;
    restart_adverts();
    if (!slow && s_mesh) ble_reach_again();
}

// ---- network transport, for mesh.c --------------------------------------------

bool ble_listening(void) { return s_scan_kind == SCAN_TRACK || (s_scan_kind == SCAN_CODED && s_track); }

bool ble_finding(void) { return s_connecting || s_scan_kind == SCAN_CODED; }

uint16_t ble_node_id(void) { return s_synced ? s_node_id : 0; }

bool ble_poll_event(ble_ev_t *e) { return s_evq && xQueueReceive(s_evq, e, 0) == pdTRUE; }

int ble_send_frame(uint16_t conn, const uint8_t *p, size_t n, bool control)
{
    conn_t *c = conn_get(conn);
    if (!c) return BLE_HS_ENOTCONN;
    if (os_msys_num_free() < MSYS_RESERVE) return BLE_HS_ENOMEM;  // (mesh.c keeps it and retries)
    bool small = control && n <= CONTROL_SMALL_MAX;
    if (link_inflight(conn) >= (small ? LINK_INFLIGHT_CONTROL : LINK_INFLIGHT_MAX) ||
        ble_tx_inflight() >= (small ? TX_INFLIGHT_CONTROL : TX_INFLIGHT_MAX))
        return BLE_HS_EBUSY;
    int rc;
    if (c->central) {
        if (!c->net_h) return BLE_HS_ENOTCONN;
        rc = ble_gattc_write_no_rsp_flat(conn, c->net_h, p, (uint16_t)n);
    } else {
        struct os_mbuf *om = ble_hs_mbuf_from_flat(p, (uint16_t)n);
        if (!om) return BLE_HS_ENOMEM;
        rc = ble_gatts_notify_custom(conn, gatt_h[CHR_NET], om);  // consumes om
    }
    if (rc == 0) air_frame(conn, n, false);
    return rc;
}

size_t ble_frame_max(uint16_t conn)
{
    conn_t *c = conn_get(conn);
    uint16_t mtu = ble_att_mtu(conn);
    size_t n = mtu > 3 ? mtu - 3u : 20u;
    if (n > BLE_FRAME_MAX) n = BLE_FRAME_MAX;
    if (c && c->coded && n > FRAME_MAX_CODED) n = FRAME_MAX_CODED;
    return n;
}

uint32_t ble_conn_itvl_ms(uint16_t conn)
{
    struct ble_gap_conn_desc d;
    if (ble_gap_conn_find(conn, &d) != 0) return 0;
    return d.conn_itvl * 5u / 4u;
}

bool ble_link_quality(uint16_t conn, int8_t *rssi, uint8_t *phy)
{
    conn_t *c = conn_get(conn);
    if (!c) return false;
    *phy = c->phy;
    int rc = ble_gap_conn_rssi(conn, rssi);
    if (rc) {
        ESP_LOGW(TAG, "conn %d: read rssi: %d", conn, rc);
        *rssi = 127;
    }
    return true;
}

void ble_set_mobile(bool mobile) { s_mobile = mobile; }
void ble_set_reach_fn(int (*fn)(uint16_t id)) { s_reach = fn; }
void ble_set_mesh(bool on)
{
    if (on == s_mesh) return;
    s_mesh = on;
    // The adverts again, for the flag (want_mesh): advertise() alone only starts sets that aren't going, so until
    // 2026-12-30 the flag stayed as it was at the last restart of the adverts (power on or off, a restart).
    restart_adverts();
    if (on) ble_reach_again();  // (and look for the others at once)
}
void ble_reach_again(void)
{
    s_retry_clear = s_grow_clear = true;
    s_rush_n = 0;
    s_eager_at = host_ms() | 1;
    ble_coded_scan_now();
}
uint16_t ble_link_node_id(uint16_t conn)
{
    conn_t *c = conn_get(conn);
    return c ? addr_node_id(&c->peer) : 0;
}

bool ble_link_report(uint16_t conn, uint8_t *out)
{
    conn_t *c = conn_get(conn);
    if (!c) return false;
    int tx = (c->tx_dbm + 24 + 1) / 3;  // (the nearest 3 dB step; +20 is sent as +21)
    tx = tx < 0 ? 0 : tx > 15 ? 15 : tx;
    int r = 0;
    if (c->have_rssi) {
        r = c->rx16 / 16;
        r = (r < -120 ? -120 : r > 6 ? 6 : r) + 121;
    }
    uint16_t v = (uint16_t)(link_level(c) | tx << 2 | r << 6 | (s_mobile ? 1 << 13 : 0));
    out[0] = (uint8_t)v;
    out[1] = (uint8_t)(v >> 8);
    return true;
}

void ble_link_peer(uint16_t conn, const uint8_t *in)
{
    conn_t *c = conn_get(conn);
    if (!c) return;
    uint16_t v = (uint16_t)(in[0] | in[1] << 8);
    int r = v >> 6 & 0x7f;
    c->peer_lv = v & 3;
    c->peer_tx = (int8_t)(-24 + 3 * (v >> 2 & 15));
    c->peer_rssi = (int8_t)(r ? r - 121 : 127);
    c->peer_mobile = v >> 13 & 1;
    c->peer_at = host_ms() | 1;
}

void ble_set_link_kind(uint16_t conn, int kind)
{
    for (int i = 0; i < MAX_CONN; i++) {
        conn_t *c = &s_conn[i];
        if (!c->used || c->h != conn || c->kind == kind) continue;
        c->kind = (uint8_t)kind;
        ESP_LOGI(TAG, "conn %d: %s link", conn, kind == LINK_BUTTON ? "button" : kind == LINK_PHONE ? "phone" : "unknown");
    }
    stats_phones(phone_links());
}

void ble_drop(uint16_t conn)
{
    int rc = ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
    if (rc && rc != BLE_HS_ENOTCONN) ESP_LOGW(TAG, "conn %d: terminate: %d", conn, rc);
}
