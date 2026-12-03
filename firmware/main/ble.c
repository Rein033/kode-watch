/* SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * @file ble.c
 * @brief The iPhone over Bluetooth LE (see ble.h).
 *
 * The watch is the peripheral; once the link is encrypted it is also the GATT
 * client of the phone's Apple services:
 *   ANCS  notifications: Notification Source tells of one, the Control Point
 *         asks its app, title and message, the Data Source answers.
 *   AMS   music: Entity Update tells the track and the player's state, the
 *         Remote Command plays, pauses and skips.
 *   CTS   the phone's local time.
 *
 * Every GATT call is made from the NimBLE host task: other tasks queue an
 * operation and post an event; one operation is on the air at a time.
 */
#include "esp_attr.h"
#include "sdkconfig.h"
#if !CONFIG_BT_ENABLED
/* Bluetooth is off in this build: the OS sees a radio that never comes up. */
#include "ble.h"
#include <string.h>
void ble_init(void) {}
bool ble_recv(char *buf, int cap) { (void)buf; (void)cap; return false; }
void ble_status(ble_status_t *st) { memset(st, 0, sizeof(*st)); st->playing = -1; }
void ble_pair_answer(bool yes) { (void)yes; }
void ble_music(int cmd) { (void)cmd; }
void ble_notif_action(uint32_t uid, bool positive) { (void)uid; (void)positive; }
void ble_forget(void) {}
void ble_stop(void) {}
void ble_dot_mode(bool on) { (void)on; }
bool fhn_line(const char *line, char *out, size_t cap) { (void)line; (void)out; (void)cap; return false; }
bool ble_dot_mode_get(void) { return false; }
void ble_dot_set_state(bool wifi_up, const char *ssid, const char *ip, int bright, bool sound_on)
{
    (void)wifi_up; (void)ssid; (void)ip; (void)bright; (void)sound_on;
}
void ble_dot_set_apps(const char *const *names, int n) { (void)names; (void)n; }
void ble_dot_set_power(int pct, bool charging, bool vbus) { (void)pct; (void)charging; (void)vbus; }
void ble_dot_status(char *serial, int scap, unsigned *cmds, char *last, int lcap, bool *listening)
{
    if ( scap > 0 ) { serial[0] = 0; }
    if ( lcap > 0 ) { last[0] = 0; }
    *cmds = 0;
    *listening = false;
}
#else
#include "ble.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "driver/usb_serial_jtag.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "esp_central.h"
#include "esp_coexist.h"
#include "esp_mac.h"
#include <time.h>

#define TAG "ble"

void ble_store_config_init(void);

/* ---- UUIDs ---- */

static ble_uuid_any_t U_ANCS, U_NS, U_CP, U_DS, U_AMS, U_RC, U_EU;
static const ble_uuid16_t U_CTS = BLE_UUID16_INIT(0x1805);
static const ble_uuid16_t U_CT = BLE_UUID16_INIT(0x2A2B);
static const ble_uuid16_t U_GAP = BLE_UUID16_INIT(0x1800);
static const ble_uuid16_t U_NAME = BLE_UUID16_INIT(0x2A00);
static const ble_uuid16_t U_CCCD = BLE_UUID16_INIT(0x2902);
static ble_uuid128_t s_sol;   /* ANCS, solicited in the advert */

/* ---- state ---- */

static SemaphoreHandle_t s_mu;
static ble_status_t s_st;
static uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_pk_conn = BLE_HS_CONN_HANDLE_NONE;
static uint8_t s_own;
static uint16_t h_ns, h_cp, h_ds, h_rc, h_eu, h_ct, h_name;

/* posing as a Kode Dot (see "posing as a Kode Dot" below) */
#define DOT_KODEOS_VER "0.1.5"   /* what `info` says kodeOS is: the release Kode's app knows */

#define KODE_UUID(n) BLE_UUID128_INIT(0x61, 0x3a, 0x5f, 0x9b, 0x0e, 0x7c, 0xd1, 0xa2, \
                                      0x53, 0x4f, (n), 0x00, 0x45, 0x44, 0x4f, 0x4b)
static const ble_uuid128_t U_KSVC = KODE_UUID(0x01);
static const ble_uuid128_t U_KRX = KODE_UUID(0x02);
static const ble_uuid128_t U_KTX = KODE_UUID(0x03);
static const ble_uuid128_t U_KMIR = KODE_UUID(0x04);

static volatile bool s_dot;
static char s_serial[16] = "KODE-DOT";
static uint8_t s_mac[6];
static volatile int s_bpct = -1;
static volatile bool s_bchg, s_bvbus;
static uint16_t h_ktx, h_kmir;
static volatile bool s_ksub;
static uint16_t s_mtu = 23;
EXT_RAM_BSS_ATTR static char s_kline[240];
static int s_klen;
static bool s_kdrop;
#define KQ 4
EXT_RAM_BSS_ATTR static char s_kq[KQ][240];
static unsigned s_kqh, s_kqt;
static struct ble_npl_event s_kev;
/* who asked: the answer goes back the same way (the Kode app talks over Bluetooth or the cable) */
static bool s_kser;
static SemaphoreHandle_t s_kmx;
static unsigned s_kcmds;
static char s_klast[32];
static volatile bool s_wup, s_snd = true;
static char s_ssid[33], s_ip[16];
static volatile int s_bright = 80;
#define DOT_APPS 40
static const char *s_apps[DOT_APPS];
static int s_napps;
/* the hub's watch apps, for install: a Dot app of the same name is put on as its watch build */
static char s_store_id[16][24], s_store_name[16][24];
static int s_nstore;
/* install src=terminal: the image streams in raw after >|ready; it is counted, not kept */
static uint32_t s_raw_left, s_raw_chunk;
static bool s_raw_ser;
static char s_raw_get[32];
static char s_raw_name[40];
static uint8_t s_raw_head[128];
static uint32_t s_raw_got;
#define KOUT 8192
EXT_RAM_BSS_ATTR static char s_kout[KOUT];
static unsigned s_koh, s_kot;
static void kpump(void);

#define NCALL 4
static uint32_t s_calls[NCALL];

/* lines for the OS */
#define RQ 12
#define RLEN 200
EXT_RAM_BSS_ATTR static char s_rq[RQ][RLEN];
static unsigned s_rh, s_rt;

/* the GATT operations, one at a time */
enum { OP_WRITE, OP_READ };
typedef struct {
    uint8_t kind;
    uint8_t len;
    uint16_t h;
    uint8_t d[20];
} op_t;
#define NOPS 24
static op_t s_ops[NOPS];
static unsigned s_oh, s_ot;
static bool s_busy;
static struct ble_npl_event s_kick;

/* the Data Source's answer, in pieces */
EXT_RAM_BSS_ATTR static uint8_t s_ds[640];
static int s_dsn;

static void adv(void);
static int gap_event(struct ble_gap_event *ev, void *arg);

#define LOCK() xSemaphoreTake(s_mu, portMAX_DELAY)
#define UNLOCK() xSemaphoreGive(s_mu)

static void push_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void push_line(const char *fmt, ...)
{
    LOCK();
    if ( (s_rh - s_rt) < RQ )
    {
        va_list ap;
        va_start(ap, fmt);
        (void)vsnprintf(s_rq[s_rh % RQ], RLEN, fmt, ap);
        va_end(ap);
        ++s_rh;
    }
    UNLOCK();
}

bool ble_recv(char *buf, int cap)
{
    if ( NULL == s_mu ) { return false; }
    bool got = false;
    LOCK();
    if ( s_rh != s_rt )
    {
        (void)snprintf(buf, (size_t)cap, "%s", s_rq[s_rt % RQ]);
        ++s_rt;
        got = true;
    }
    UNLOCK();
    return got;
}

void ble_status(ble_status_t *st)
{
    if ( NULL == s_mu ) { memset(st, 0, sizeof(*st)); st->playing = -1; return; }
    LOCK();
    *st = s_st;
    UNLOCK();
}

/* ---- text: UTF-8 folded to the watch's ASCII ---- */

static void fold(const uint8_t *s, int n, char *out, int cap)
{
    static const char L1[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
    int o = 0;
    for ( int i = 0; (i < n) && (o < cap - 4); )
    {
        uint32_t c = s[i];
        int k = 1;
        if ( c >= 0xF0 ) { k = 4; c &= 0x07; }
        else if ( c >= 0xE0 ) { k = 3; c &= 0x0F; }
        else if ( c >= 0xC0 ) { k = 2; c &= 0x1F; }
        for ( int j = 1; (j < k) && (i + j < n); ++j ) { c = (c << 6) | (s[i + j] & 0x3F); }
        i += k;
        if ( 0 == c ) { break; }
        if ( (c == '\n') || (c == '\r') || (c == '\t') || (c == '|') ) { c = ' '; }
        if ( c < 0x20 ) { continue; }
        if ( c < 0x7F ) { out[o++] = (char)c; }
        else if ( (c >= 0xC0) && (c <= 0xFF) ) { out[o++] = L1[c - 0xC0]; }
        else if ( (0x2018 == c) || (0x2019 == c) ) { out[o++] = '\''; }
        else if ( (0x201C == c) || (0x201D == c) ) { out[o++] = '"'; }
        else if ( (0x2013 == c) || (0x2014 == c) ) { out[o++] = '-'; }
        else if ( 0x2026 == c ) { out[o++] = '.'; out[o++] = '.'; out[o++] = '.'; }
        else if ( (0xA0 == c) || (0x202F == c) ) { out[o++] = ' '; }
        /* the rest (emoji and other scripts) has no glyph: left out */
    }
    while ( (o > 0) && (' ' == out[o - 1]) ) { --o; }
    out[o] = '\0';
}

static const char *app_name(const char *id)
{
    static const struct { const char *id, *name; } M[] = {
        { "com.apple.MobileSMS", "Messages" }, { "com.apple.mobilephone", "Phone" },
        { "com.apple.mobilemail", "Mail" }, { "com.apple.mobilecal", "Calendar" },
        { "com.apple.reminders", "Reminders" }, { "com.apple.facetime", "FaceTime" },
        { "net.whatsapp.WhatsApp", "WhatsApp" }, { "ph.telegra.Telegraph", "Telegram" },
        { "com.burbn.instagram", "Instagram" }, { "com.toyopagroup.picaboo", "Snapchat" },
        { "com.hammerandchisel.discord", "Discord" }, { "com.google.Gmail", "Gmail" },
        { "com.spotify.client", "Spotify" }, { "com.zhiliaoapp.musically", "TikTok" },
    };
    for ( size_t i = 0; i < sizeof(M) / sizeof(M[0]); ++i ) { if ( 0 == strcmp(id, M[i].id) ) { return M[i].name; } }
    const char *d = strrchr(id, '.');
    return d ? d + 1 : id;
}

/* ---- the operation queue ---- */

static void pump(void);

static void op_push(uint8_t kind, uint16_t h, const uint8_t *d, int len)
{
    if ( (0 == h) || (len > (int)sizeof(s_ops[0].d)) ) { return; }
    LOCK();
    if ( (s_oh - s_ot) < NOPS )
    {
        op_t *o = &s_ops[s_oh % NOPS];
        o->kind = kind;
        o->h = h;
        o->len = (uint8_t)len;
        if ( len ) { memcpy(o->d, d, (size_t)len); }
        ++s_oh;
    }
    UNLOCK();
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &s_kick);
}

static void subscribe(const struct peer *p, const ble_uuid_t *svc, const ble_uuid_t *chr)
{
    const struct peer_dsc *d = peer_dsc_find_uuid(p, svc, chr, &U_CCCD.u);
    static const uint8_t on[2] = { 0x01, 0x00 };
    if ( d ) { op_push(OP_WRITE, d->dsc.handle, on, 2); }
}

static int64_t days_from_civil(int y, int m, int d)
{
    y -= (m <= 2);
    int64_t const era = (y >= 0 ? y : y - 399) / 400;
    int64_t const yoe = y - era * 400;
    int64_t const doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t const doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static void on_time(const uint8_t *b, int n)
{
    if ( n < 7 ) { return; }
    int const y = b[0] | (b[1] << 8);
    if ( (y < 2020) || (b[2] < 1) || (b[2] > 12) || (b[3] < 1) ) { return; }
    int64_t const t = days_from_civil(y, b[2], b[3]) * 86400 + b[4] * 3600 + b[5] * 60 + b[6];
    push_line("btime %lld", (long long)t);
}

static int on_read(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *attr, void *arg)
{
    (void)conn;
    (void)arg;
    if ( (0 == err->status) && attr && attr->om )
    {
        uint8_t b[64];
        uint16_t n = 0;
        (void)ble_hs_mbuf_to_flat(attr->om, b, sizeof(b), &n);
        if ( attr->handle == h_name )
        {
            char nm[32];
            fold(b, n, nm, sizeof(nm));
            LOCK();
            (void)snprintf(s_st.peer, sizeof(s_st.peer), "%s", nm);
            UNLOCK();
        }
        else if ( attr->handle == h_ct ) { on_time(b, n); }
    }
    if ( BLE_HS_EDONE == err->status ) { return 0; }
    s_busy = false;
    pump();
    return 0;
}

static int on_write(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *attr, void *arg)
{
    (void)conn;
    (void)arg;
    if ( err->status ) { ESP_LOGW(TAG, "write 0x%04x: %d", attr ? attr->handle : 0, err->status); }
    s_busy = false;
    pump();
    return 0;
}

static void pump(void)
{
    while ( !s_busy && (BLE_HS_CONN_HANDLE_NONE != s_conn) )
    {
        op_t o;
        LOCK();
        bool const have = (s_oh != s_ot);
        if ( have ) { o = s_ops[s_ot % NOPS]; ++s_ot; }
        UNLOCK();
        if ( !have ) { return; }
        int rc = (OP_READ == o.kind) ? ble_gattc_read(s_conn, o.h, on_read, NULL)
                                     : ble_gattc_write_flat(s_conn, o.h, o.d, o.len, on_write, NULL);
        if ( 0 == rc ) { s_busy = true; }
        else { ESP_LOGW(TAG, "op 0x%04x: %d", o.h, rc); }
    }
}

static void kick(struct ble_npl_event *ev)
{
    (void)ev;
    pump();
}

/* ---- the Apple services ---- */

static bool is_call(uint32_t uid)
{
    for ( int i = 0; i < NCALL; ++i ) { if ( s_calls[i] == uid ) { return true; } }
    return false;
}

static void ancs_source(const uint8_t *d, int n)
{
    if ( n < 8 ) { return; }
    uint8_t const ev = d[0], flags = d[1], cat = d[2];
    uint32_t const uid = d[4] | (d[5] << 8) | (d[6] << 16) | ((uint32_t)d[7] << 24);
    if ( 0 == ev )
    {
        if ( flags & 0x04 ) { return; }   /* pre-existing: already seen on the phone */
        if ( 1 == cat )
        {
            for ( int i = 0; i < NCALL; ++i ) { if ( 0 == s_calls[i] ) { s_calls[i] = uid; break; } }
        }
        /* app id, title (40), message (90) */
        uint8_t q[12] = { 0, d[4], d[5], d[6], d[7], 0, 1, 40, 0, 3, 90, 0 };
        op_push(OP_WRITE, h_cp, q, sizeof(q));
    }
    else if ( 2 == ev )
    {
        for ( int i = 0; i < NCALL; ++i ) { if ( s_calls[i] == uid ) { s_calls[i] = 0; } }
        push_line("bnrm %lu", (unsigned long)uid);
    }
}

static void ancs_data(const uint8_t *d, int n)
{
    if ( s_dsn + n > (int)sizeof(s_ds) ) { s_dsn = 0; }
    if ( n > (int)sizeof(s_ds) ) { return; }
    memcpy(s_ds + s_dsn, d, (size_t)n);
    s_dsn += n;
    for ( ;; )
    {
        if ( s_dsn < 5 ) { return; }
        if ( 0 != s_ds[0] ) { s_dsn = 0; return; }
        uint32_t const uid = s_ds[1] | (s_ds[2] << 8) | (s_ds[3] << 16) | ((uint32_t)s_ds[4] << 24);
        char app[40] = "", title[48] = "", msg[100] = "";
        int p = 5;
        for ( int got = 0; got < 3; ++got )
        {
            if ( p + 3 > s_dsn ) { return; }   /* the rest is on its way */
            int const id = s_ds[p], len = s_ds[p + 1] | (s_ds[p + 2] << 8);
            if ( p + 3 + len > s_dsn ) { return; }
            char *dst = (0 == id) ? app : (1 == id) ? title : msg;
            int const cap = (0 == id) ? sizeof(app) : (1 == id) ? sizeof(title) : sizeof(msg);
            if ( 0 == id )
            {
                int const k = (len < cap - 1) ? len : cap - 1;
                memcpy(app, s_ds + p + 3, (size_t)k);
                app[k] = '\0';
            }
            else { fold(s_ds + p + 3, len, dst, cap); }
            p += 3 + len;
        }
        if ( is_call(uid) ) { push_line("bcall %lu %s", (unsigned long)uid, title[0] ? title : "Unknown"); }
        else { push_line("bnote %lu %s|%s|%s", (unsigned long)uid, app_name(app), title, msg); }
        memmove(s_ds, s_ds + p, (size_t)(s_dsn - p));
        s_dsn -= p;
    }
}

static void ams_update(const uint8_t *d, int n)
{
    if ( n < 3 ) { return; }
    char v[48];
    fold(d + 3, n - 3, v, sizeof(v));
    LOCK();
    if ( (0 == d[0]) && (1 == d[1]) ) { s_st.playing = (n > 3) ? ((d[3] == '1') ? 1 : 0) : -1; }
    else if ( (2 == d[0]) && (0 == d[1]) ) { (void)snprintf(s_st.artist, sizeof(s_st.artist), "%s", v); }
    else if ( (2 == d[0]) && (2 == d[1]) ) { (void)snprintf(s_st.title, sizeof(s_st.title), "%s", v); }
    UNLOCK();
}

static void on_disc(const struct peer *p, int status, void *arg)
{
    (void)arg;
    if ( 0 != status ) { ESP_LOGW(TAG, "discovery: %d", status); }
    const struct peer_chr *c;
    h_name = (c = peer_chr_find_uuid(p, &U_GAP.u, &U_NAME.u)) ? c->chr.val_handle : 0;
    h_ct = (c = peer_chr_find_uuid(p, &U_CTS.u, &U_CT.u)) ? c->chr.val_handle : 0;
    h_ns = (c = peer_chr_find_uuid(p, &U_ANCS.u, &U_NS.u)) ? c->chr.val_handle : 0;
    h_cp = (c = peer_chr_find_uuid(p, &U_ANCS.u, &U_CP.u)) ? c->chr.val_handle : 0;
    h_ds = (c = peer_chr_find_uuid(p, &U_ANCS.u, &U_DS.u)) ? c->chr.val_handle : 0;
    h_rc = (c = peer_chr_find_uuid(p, &U_AMS.u, &U_RC.u)) ? c->chr.val_handle : 0;
    h_eu = (c = peer_chr_find_uuid(p, &U_AMS.u, &U_EU.u)) ? c->chr.val_handle : 0;
    ESP_LOGI(TAG, "found: ancs %d ams %d cts %d", h_ns && h_cp && h_ds, h_rc && h_eu, h_ct != 0);
    LOCK();
    s_st.ancs = h_ns && h_cp && h_ds;
    s_st.ams = h_rc && h_eu;
    s_st.cts = (0 != h_ct);
    UNLOCK();

    if ( h_name ) { op_push(OP_READ, h_name, NULL, 0); }
    if ( h_ct ) { op_push(OP_READ, h_ct, NULL, 0); subscribe(p, &U_CTS.u, &U_CT.u); }
    if ( h_eu )
    {
        subscribe(p, &U_AMS.u, &U_EU.u);
        static const uint8_t track[3] = { 2, 0, 2 }, player[2] = { 0, 1 };
        op_push(OP_WRITE, h_eu, track, 3);
        op_push(OP_WRITE, h_eu, player, 2);
    }
    /* the Data Source before the Notification Source, so no answer is missed */
    if ( h_ds ) { subscribe(p, &U_ANCS.u, &U_DS.u); }
    if ( h_ns ) { subscribe(p, &U_ANCS.u, &U_NS.u); }

    /* Discovery done: a slow link from now on, so Wi-Fi keeps the radio.
     * Within Apple's rules: max >= min + 15 ms, max * (latency + 1) * 3 < timeout. */
    struct ble_gap_upd_params const up = { .itvl_min = 96, .itvl_max = 144, .latency = 2,
                                           .supervision_timeout = 500, .min_ce_len = 0, .max_ce_len = 0 };
    int const rc = ble_gap_update_params(p->conn_handle, &up);
    if ( rc ) { ESP_LOGW(TAG, "conn params %d", rc); }
}

/* ---- GAP ---- */

static void forget_conn(void)
{
    s_conn = BLE_HS_CONN_HANDLE_NONE;
    s_busy = false;
    h_ns = h_cp = h_ds = h_rc = h_eu = h_ct = h_name = 0;
    s_dsn = 0;
    memset(s_calls, 0, sizeof(s_calls));
    LOCK();
    s_oh = s_ot = 0;
    s_st.connected = s_st.secure = false;
    s_st.ancs = s_st.ams = s_st.cts = false;
    s_st.numcmp_pending = s_st.passkey_show = false;
    s_st.playing = -1;
    s_st.title[0] = s_st.artist[0] = '\0';
    UNLOCK();
}

static void count_bonds(void)
{
    ble_addr_t a[2];
    int n = 0;
    (void)ble_store_util_bonded_peers(a, &n, 2);
    LOCK();
    s_st.bonded_any = (n > 0);
    UNLOCK();
}

static int gap_event(struct ble_gap_event *ev, void *arg)
{
    (void)arg;
    struct ble_gap_conn_desc desc;
    switch ( ev->type )
    {
    case BLE_GAP_EVENT_CONNECT:
        ESP_LOGI(TAG, "connect %d", ev->connect.status);
        if ( 0 != ev->connect.status ) { adv(); return 0; }
        s_conn = ev->connect.conn_handle;
        (void)peer_add(s_conn);
        LOCK();
        s_st.connected = true;
        UNLOCK();
        (void)ble_gap_security_initiate(s_conn);
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "disconnect 0x%x", ev->disconnect.reason);
        (void)peer_delete(ev->disconnect.conn.conn_handle);
        s_ksub = false;
        s_klen = 0;
        s_mtu = 23;
        s_kot = s_koh;
        forget_conn();
        count_bonds();
        adv();
        return 0;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        adv();
        return 0;

    case BLE_GAP_EVENT_ENC_CHANGE:
        ESP_LOGI(TAG, "encryption %d", ev->enc_change.status);
        if ( 0 != ev->enc_change.status )
        {
            /* the phone forgot us (or we it): drop our half and start over */
            if ( 0 == ble_gap_conn_find(ev->enc_change.conn_handle, &desc) ) { (void)ble_store_util_delete_peer(&desc.peer_id_addr); }
            (void)ble_gap_terminate(ev->enc_change.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            return 0;
        }
        LOCK();
        s_st.secure = true;
        s_st.numcmp_pending = s_st.passkey_show = false;
        UNLOCK();
        count_bonds();
        if ( 0 != peer_disc_all(ev->enc_change.conn_handle, on_disc, NULL) ) { ESP_LOGW(TAG, "discovery did not start"); }
        return 0;

    case BLE_GAP_EVENT_REPEAT_PAIRING:
        if ( 0 == ble_gap_conn_find(ev->repeat_pairing.conn_handle, &desc) ) { (void)ble_store_util_delete_peer(&desc.peer_id_addr); }
        return BLE_GAP_REPEAT_PAIRING_RETRY;

    case BLE_GAP_EVENT_PASSKEY_ACTION:
        s_pk_conn = ev->passkey.conn_handle;
        if ( BLE_SM_IOACT_NUMCMP == ev->passkey.params.action )
        {
            LOCK();
            s_st.numcmp = ev->passkey.params.numcmp;
            s_st.numcmp_pending = true;
            s_st.passkey_show = false;
            UNLOCK();
            push_line("bpair");
        }
        else if ( BLE_SM_IOACT_DISP == ev->passkey.params.action )
        {
            struct ble_sm_io io = { .action = BLE_SM_IOACT_DISP, .passkey = esp_random() % 1000000U };
            LOCK();
            s_st.numcmp = io.passkey;
            s_st.passkey_show = true;
            s_st.numcmp_pending = false;
            UNLOCK();
            (void)ble_sm_inject_io(s_pk_conn, &io);
            push_line("bpair");
        }
        return 0;

    case BLE_GAP_EVENT_SUBSCRIBE:
        if ( ev->subscribe.attr_handle == h_ktx ) { s_ksub = ev->subscribe.cur_notify; ESP_LOGI(TAG, "dot console %s", s_ksub ? "on" : "off"); }
        return 0;

    case BLE_GAP_EVENT_NOTIFY_TX:
        if ( ev->notify_tx.attr_handle == h_ktx ) { kpump(); }
        return 0;

    case BLE_GAP_EVENT_MTU:
        s_mtu = ev->mtu.value;
        return 0;

    case BLE_GAP_EVENT_NOTIFY_RX:
    {
        uint8_t b[256];
        uint16_t n = 0;
        (void)ble_hs_mbuf_to_flat(ev->notify_rx.om, b, sizeof(b), &n);
        uint16_t const h = ev->notify_rx.attr_handle;
        if ( h && (h == h_ns) ) { ancs_source(b, n); }
        else if ( h && (h == h_ds) ) { ancs_data(b, n); }
        else if ( h && (h == h_eu) ) { ams_update(b, n); }
        else if ( h && (h == h_ct) ) { on_time(b, n); }
        return 0;
    }

    default:
        return 0;
    }
}


/* ---- posing as a Kode Dot ---------------------------------------------------
 * kode-sdk's kdrv_ble.c and console_ao.c, as far as a phone app sees them: the
 * console service 4b4f4445-0001-4f53-a2d1-7c0e9b5f3a61 with RX (write) 0002,
 * TX (notify) 0003 and the mirror (notify) 0004; the advert carries the
 * service's UUID and the scan response the serial; the console takes text
 * lines and answers records ">|k=v ...", then ">ok" or ">err code=N msg=w". */


static const char ALPHA32[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

/** @brief The serial a Dot with this radio's MAC would have (khal_identity: Crockford base32 + Luhn mod 32). */
static void dot_serial(void)
{
    (void)esp_read_mac(s_mac, ESP_MAC_BT);
    uint64_t v = 0;
    for ( int i = 0; i < 6; ++i ) { v = (v << 8) | s_mac[i]; }
    uint8_t sym[10];
    memcpy(s_serial, "KODE", 4);
    for ( int i = 0; i < 10; ++i )
    {
        sym[i] = (uint8_t)((v >> (50 - (i + 1) * 5)) & 31U);
        s_serial[4 + i] = ALPHA32[sym[i]];
    }
    uint32_t sum = 0, factor = 2;
    for ( int k = 10; k > 0; --k )
    {
        uint32_t const p = factor * sym[k - 1];
        sum += p / 32U + p % 32U;
        factor = (2U == factor) ? 1U : 2U;
    }
    s_serial[14] = ALPHA32[(32U - sum % 32U) % 32U];
    s_serial[15] = 0;
}


static void ksend(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void ksend(const char *fmt, ...)
{
    char line[244];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
    va_end(ap);
    if ( n < 0 ) { return; }
    if ( n > (int)sizeof(line) - 2 ) { n = (int)sizeof(line) - 2; }
    if ( 0 != strcmp(line, ">|ack") ) { ESP_LOGI(TAG, "dot >> %s", line); }   /* 900 acks would flood the port */
    line[n++] = '\n';
    if ( s_kser )
    {
        (void)usb_serial_jtag_write_bytes(line, (size_t)n, pdMS_TO_TICKS(50));
        return;
    }
    if ( (BLE_HS_CONN_HANDLE_NONE == s_conn) || !s_ksub ) { return; }
    /* into the outbox: a long answer (app_list) outruns NimBLE's buffers, so it goes out as they free up */
    if ( (KOUT - (s_koh - s_kot)) < (unsigned)n ) { ESP_LOGW(TAG, "dot: outbox full, line dropped"); return; }
    for ( int i = 0; i < n; ++i ) { s_kout[(s_koh + (unsigned)i) % KOUT] = line[i]; }
    s_koh += (unsigned)n;
    kpump();
}

/** @brief Host task: send what the outbox holds while NimBLE has buffers; NOTIFY_TX calls again. */
static void kpump(void)
{
    /* notify_custom raises NOTIFY_TX right away, which calls here again: without this guard
     * every chunk of a long answer went one call deeper until nimble_host overflowed its stack */
    static bool s_in;
    if ( s_in ) { return; }
    if ( (BLE_HS_CONN_HANDLE_NONE == s_conn) || !s_ksub ) { s_kot = s_koh; return; }
    s_in = true;
    int const chunk = (s_mtu > 3) ? (s_mtu - 3) : 20;
    uint8_t b[256];
    while ( s_kot != s_koh )
    {
        unsigned avail = s_koh - s_kot;
        unsigned k = (avail < (unsigned)chunk) ? avail : (unsigned)chunk;
        if ( k > sizeof(b) ) { k = sizeof(b); }
        for ( unsigned i = 0; i < k; ++i ) { b[i] = (uint8_t)s_kout[(s_kot + i) % KOUT]; }
        struct os_mbuf *om = ble_hs_mbuf_from_flat(b, (uint16_t)k);
        if ( NULL == om ) { break; }                        /* no buffer now: NOTIFY_TX brings us back */
        if ( 0 != ble_gatts_notify_custom(s_conn, h_ktx, om) ) { break; }
        s_kot += k;
    }
    s_in = false;
}

/** @brief A key's value on a console line: `key=word` or `key="quoted"`. */
static bool karg(const char *line, const char *key, char *out, int cap)
{
    size_t const kl = strlen(key);
    for ( const char *p = line; (p = strstr(p, key)) != NULL; ++p )
    {
        if ( ((p != line) && (' ' != p[-1])) || ('=' != p[kl]) ) { continue; }
        p += kl + 1;
        int n = 0;
        if ( '"' == *p )
        {
            ++p;
            while ( *p && ('"' != *p) && (n < cap - 1) ) { out[n++] = *p++; }
        }
        else
        {
            while ( *p && (' ' != *p) && (n < cap - 1) ) { out[n++] = *p++; }
        }
        out[n] = 0;
        return true;
    }
    return false;
}

/** @brief A name to compare: lower case letters and digits, without a leading kode/kw. */
static void knorm(const char *in, char *out, int cap)
{
    int n = 0;
    for ( ; *in && (n < cap - 1); ++in )
    {
        char c = *in;
        if ( (c >= 'A') && (c <= 'Z') ) { c = (char)(c - 'A' + 'a'); }
        if ( ((c >= 'a') && (c <= 'z')) || ((c >= '0') && (c <= '9')) ) { out[n++] = c; }
    }
    out[n] = 0;
    const char *t = out;
    if ( 0 == strncmp(t, "kode", 4) && t[4] ) { t += 4; }
    else if ( 0 == strncmp(t, "kw", 2) && t[2] ) { t += 2; }
    if ( t != out ) { memmove(out, t, strlen(t) + 1); }
}

/**
 * @brief install: a Dot app cannot run here (P4 RISC-V, this is an S3), so a name the
 * watch knows is put on as the watch's own build: a hub Store app is fetched, a built-in
 * one opened. The image is still taken in (>|ready, >|ack per 4096) so the app finishes.
 */
static void kinstall(const char *line)
{
    char src[16] = "", dst[12] = "", size[16] = "", name[40] = "";
    (void)karg(line, "src", src, sizeof(src));
    (void)karg(line, "dst", dst, sizeof(dst));
    (void)karg(line, "size", size, sizeof(size));
    (void)karg(line, "name", name, sizeof(name));
    if ( 0 != strcmp(src, "terminal") ) { ksend(">err code=5 msg=src"); return; }
    if ( 0 != strcmp(dst, "app") ) { ksend(">err code=5 msg=dst"); return; }
    uint32_t const n = (uint32_t)strtoul(size, NULL, 10);
    if ( 0U == n ) { ksend(">err code=2 msg=size"); return; }
    (void)snprintf(s_raw_name, sizeof(s_raw_name), "%s", name);
    ESP_LOGI(TAG, "dot: install '%s', %lu bytes", name, (unsigned long)n);
    s_raw_ser = s_kser;
    s_raw_chunk = 0;
    s_raw_got = 0;
    s_raw_left = n;
    ksend(">|ready chunk=4096");
}

/** @brief Find the watch build of @p name: sets s_raw_get, "" when there is none. */
static void kmatch(const char *name)
{
    char want[40], have[40];
    knorm(name, want, sizeof(want));
    s_raw_get[0] = 0;
    for ( int i = 0; want[0] && !s_raw_get[0] && (i < s_nstore); ++i )
    {
        knorm(s_store_id[i], have, sizeof(have));
        bool hit = (0 == strcmp(have, want));
        knorm(s_store_name[i], have, sizeof(have));
        hit = hit || (0 == strcmp(have, want));
        if ( hit ) { (void)snprintf(s_raw_get, sizeof(s_raw_get), "get %s", s_store_id[i]); }
    }
    for ( int a = 0; want[0] && !s_raw_get[0] && (a < s_napps); ++a )
    {
        if ( NULL == s_apps[a] ) { continue; }
        knorm(s_apps[a], have, sizeof(have));
        if ( 0 == strcmp(have, want) ) { (void)snprintf(s_raw_get, sizeof(s_raw_get), "open %s", s_apps[a]); }
    }
}

/** @brief Raw image bytes after >|ready. @return how many it took (0: not streaming). */
static int kraw(const uint8_t *d, int n, bool ser)
{
    if ( (0U == s_raw_left) || (ser != s_raw_ser) ) { return 0; }
    uint32_t take = ((uint32_t)n < s_raw_left) ? (uint32_t)n : s_raw_left;
    uint32_t const room = 4096U - s_raw_chunk;
    if ( take > room ) { take = room; }
    for ( uint32_t q = 0; (q < take) && (s_raw_got + q < sizeof(s_raw_head)); ++q ) { s_raw_head[s_raw_got + q] = d[q]; }
    s_raw_got += take;
    s_raw_left -= take;
    s_raw_chunk += take;
    bool const s = s_kser;
    s_kser = ser;
    if ( 0U == s_raw_left )
    {
        /* no name= from the app: the image says it (esp_app_desc_t.project_name, file offset 0x50) */
        if ( !s_raw_name[0] && (s_raw_got >= 0x70U) && (0xE9 == s_raw_head[0]) )
        {
            (void)snprintf(s_raw_name, sizeof(s_raw_name), "%.32s", (const char *)&s_raw_head[0x50]);
        }
        kmatch(s_raw_name);
        if ( s_raw_get[0] )
        {
            ESP_LOGI(TAG, "dot: install '%s' -> %s", s_raw_name, s_raw_get);
            push_line("bdot %s", s_raw_get);
            ksend(">ok");
        }
        else
        {
            ESP_LOGW(TAG, "dot: install '%s': no watch build (store %d apps)", s_raw_name, s_nstore);
            ksend(">err code=5 msg=%s", (0 == s_nstore) ? "nostore" : "nowatch");
        }
    }
    else if ( 4096U == s_raw_chunk )
    {
        s_raw_chunk = 0;
        ksend(">|ack");
        if ( 0U == (s_raw_got % (256U * 4096U)) ) { ESP_LOGI(TAG, "dot: install %lu KB in", (unsigned long)(s_raw_got / 1024U)); }
    }
    s_kser = s;
    return (int)take;
}

static void kcmd(const char *line)
{
    char verb[24];
    int i = 0;
    while ( line[i] && (' ' != line[i]) && (i < (int)sizeof(verb) - 1) ) { verb[i] = line[i]; ++i; }
    verb[i] = 0;
    ESP_LOGI(TAG, "dot << %s", line);
    ++s_kcmds;
    (void)snprintf(s_klast, sizeof(s_klast), "%s", verb);
    int const pct = (s_bpct < 0) ? 50 : s_bpct;
    if ( 0 == strcmp(verb, "ping") ) { ksend(">|pong"); ksend(">ok"); }
    else if ( 0 == strcmp(verb, "info") )
    {
        ksend(">|serial=%s product=\"KODE-DOT\" board=\"DVT\"", s_serial);
        ksend(">|mac_p4=%02x:%02x:%02x:%02x:%02x:%02x mac_c5=%02x:%02x:%02x:%02x:%02x:%02x", s_mac[0], s_mac[1], s_mac[2],
              s_mac[3], s_mac[4], (uint8_t)(s_mac[5] - 2U), s_mac[0], s_mac[1], s_mac[2], s_mac[3], s_mac[4], s_mac[5]);
        ksend(">|slot=factory addr=0x020000 size_kb=4096 state=running project=\"kodeos\" version=\"%s\" idf=\"v6.1\"", DOT_KODEOS_VER);
        ksend(">|slot=ota_0 addr=0x420000 size_kb=4096 state=empty project=- version=- idf=-");
        ksend(">|slot=ota_1 addr=0x820000 size_kb=4096 state=empty project=- version=- idf=-");
        ksend(">|coredump=none");
        ksend(">|log=warn source=default");
        ksend(">ok");
    }
    else if ( 0 == strcmp(verb, "bat_info") )
    {
        ksend(">|vbat_mv=%d vbus_mv=%d vbus=%s boost=off current_ma=%d soc=%d charging=%d fault=0", 3500 + pct * 7,
              s_bvbus ? 5000 : 0, s_bvbus ? "on" : "off", s_bchg ? 300 : -120, pct, s_bchg ? 1 : 0);
        ksend(">ok");
    }
    else if ( 0 == strcmp(verb, "btn_read") )
    {
        static const char *const B[] = { "up", "down", "left", "right", "top", "bot" };
        for ( int b = 0; b < 6; ++b ) { ksend(">|btn=%s pressed=off", B[b]); }
        ksend(">ok");
    }
    else if ( 0 == strcmp(verb, "time") )
    {
        time_t const t = time(NULL);
        if ( t < 1700000000 ) { ksend(">|time state=unset"); }
        else
        {
            struct tm tm;
            char b[24];
            (void)gmtime_r(&t, &tm);
            (void)strftime(b, sizeof(b), "%Y-%m-%dT%H:%M:%SZ", &tm);
            ksend(">|time state=set utc=\"%s\" source=watch", b);
        }
        ksend(">ok");
    }
    else if ( 0 == strcmp(verb, "temp") ) { ksend(">|temp=p4 c=32.0"); ksend(">ok"); }
    else if ( 0 == strcmp(verb, "help") )
    {
        /* console_ao.c's help: one ">|cmd=<verb> args=<key:type:req|opt,...>" per verb; the app reads it */
        static const char *const H[][2] = {
            { "info", "-" }, { "help", "-" }, { "ping", "-" }, { "time", "-" }, { "temp", "-" },
            { "bat_info", "-" }, { "btn_read", "-" },
            { "btn", "id:enum(up|down|left|right|top|bot):req,state:enum(press|release|hold|double):req" },
            { "config", "key:string:opt,value:row:opt" },
            { "wifi_info", "-" }, { "wifi_scan", "-" },
            { "app_list", "-" }, { "app_run", "name:string:req" },
            { "install", "src:string:req,dst:enum(os|c5|pending|storage|app):req,run:bool:opt,size:uint:opt,crc32:uint:opt,name:string:opt" },
        };
        for ( unsigned k = 0; k < sizeof(H) / sizeof(H[0]); ++k ) { ksend(">|cmd=%s args=%s", H[k][0], H[k][1]); }
        ksend(">ok");
    }
    else if ( 0 == strcmp(verb, "btn") )
    {
        char id[12], stt[12];
        if ( !karg(line, "id", id, sizeof(id)) || !karg(line, "state", stt, sizeof(stt)) ) { ksend(">err code=2 msg=id"); return; }
        static const char *const IDS[] = { "up", "down", "left", "right", "top", "bot" };
        bool ok = false;
        for ( int b = 0; b < 6; ++b ) { if ( 0 == strcmp(id, IDS[b]) ) { ok = true; } }
        if ( !ok ) { ksend(">err code=3 msg=id"); return; }
        if ( 0 == strcmp(stt, "press") ) { push_line("bdot btn %s", id); }   /* the OS turns it into a key or a swipe */
        ksend(">ok");
    }
    else if ( 0 == strcmp(verb, "config") )
    {
        char key[16], val[16];
        bool const has_key = karg(line, "key", key, sizeof(key));
        bool const has_val = karg(line, "value", val, sizeof(val));
        if ( has_key && has_val )
        {
            if ( 0 == strcmp(key, "bright") )
            {
                int v = atoi(val);
                if ( (v < 5) || (v > 100) ) { ksend(">err code=3 msg=value"); return; }
                if ( v < 10 ) { v = 10; }
                s_bright = v;
                push_line("bdot bright %d", v);
            }
            else if ( 0 == strcmp(key, "vol") ) { s_snd = (atoi(val) > 0); push_line("bdot sound %d", s_snd ? 1 : 0); }
            else if ( 0 == strcmp(key, "mute") )
            {
                s_snd = !((0 == strcmp(val, "on")) || (0 == strcmp(val, "1")) || (0 == strcmp(val, "true")));
                push_line("bdot sound %d", s_snd ? 1 : 0);
            }
            else { ksend(">err code=3 msg=key"); return; }
        }
        bool const all = !has_key;
        if ( all || (0 == strcmp(key, "bright")) ) { ksend(">|config key=\"bright\" value=%d stored=yes", s_bright); }
        if ( all || (0 == strcmp(key, "vol")) ) { ksend(">|config key=\"vol\" value=%d stored=yes", s_snd ? 80 : 0); }
        if ( all || (0 == strcmp(key, "mute")) ) { ksend(">|config key=\"mute\" value=%s stored=yes", s_snd ? "off" : "on"); }
        if ( !all && strcmp(key, "bright") && strcmp(key, "vol") && strcmp(key, "mute") ) { ksend(">err code=3 msg=key"); return; }
        ksend(">ok");
    }
    else if ( 0 == strcmp(verb, "wifi_info") )
    {
        ksend(">|wifi=%s ssid=\"%s\" ip=%s rssi=%d en=1", s_wup ? "got_ip" : "idle", s_ssid, s_wup ? s_ip : "-", s_wup ? -55 : 0);
        ksend(">ok");
    }
    else if ( 0 == strcmp(verb, "wifi_scan") )
    {
        /* the watch scans in its own Wi-Fi screen; over Bluetooth it reports the network it is on */
        if ( s_wup && s_ssid[0] ) { ksend(">|ssid=\"%s\" rssi=-55 ch=1 auth=3 bssid=00:00:00:00:00:00", s_ssid); }
        ksend(">ok");
    }
    else if ( 0 == strcmp(verb, "app_list") )
    {
        for ( int a = 0; a < s_napps; ++a )
        {
            if ( s_apps[a] ) { ksend(">|name=\"%s\" version=1.0.0 size_kb=0 category=\"watch\" display=\"%s\"", s_apps[a], s_apps[a]); }
        }
        ksend(">ok");
    }
    else if ( 0 == strcmp(verb, "app_run") )
    {
        char nm[32];
        if ( !karg(line, "name", nm, sizeof(nm)) ) { ksend(">err code=2 msg=name"); return; }
        push_line("bdot open %s", nm);
        ksend(">ok");
    }
    else if ( (0 == strcmp(verb, "appdata_ls")) || (0 == strcmp(verb, "variable_list")) ||
              (0 == strcmp(verb, "function_list")) || (0 == strcmp(verb, "nvs_list")) ) { ksend(">ok"); }
    else if ( 0 == strncmp(verb, "ident_", 6) ) { ksend(">err code=5 msg=cable"); }
    else if ( 0 == strcmp(verb, "install") ) { kinstall(line); }
    else if ( (0 == strcmp(verb, "file_put")) || (0 == strcmp(verb, "file_get")) ||
              (0 == strcmp(verb, "screenshot")) || (0 == strcmp(verb, "write")) || (0 == strncmp(verb, "mirror", 6)) )
    {
        ksend(">err code=5 msg=%s", verb);   /* a watch cannot take a Dot's app or show a Dot's screen */
    }
    else { ksend(">err code=1 msg=%s", verb); }
}

/** @brief Host task: answer the lines the phone wrote. */
static void kev(struct ble_npl_event *ev)
{
    (void)ev;
    while ( s_kqt != s_kqh )
    {
        if ( NULL != s_kmx ) { (void)xSemaphoreTake(s_kmx, portMAX_DELAY); }
        s_kser = false;
        kcmd(s_kq[s_kqt % KQ]);
        if ( NULL != s_kmx ) { (void)xSemaphoreGive(s_kmx); }
        ++s_kqt;
    }
}

static void krx(const uint8_t *d, int n)
{
    for ( int i = 0; i < n; ++i )
    {
        if ( s_raw_left && !s_raw_ser )
        {
            i += kraw(&d[i], n - i, false) - 1;
            continue;
        }
        char const c = (char)d[i];
        if ( ('\r' == c) || ('\n' == c) )
        {
            if ( !s_kdrop && (s_klen > 0) && ((s_kqh - s_kqt) < KQ) )
            {
                s_kline[s_klen] = 0;
                (void)snprintf(s_kq[s_kqh % KQ], sizeof(s_kq[0]), "%s", s_kline);
                ++s_kqh;
                ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &s_kev);
            }
            s_klen = 0;
            s_kdrop = false;
        }
        else if ( s_klen >= 239 ) { s_kdrop = true; }
        else { s_kline[s_klen++] = c; }
    }
}

static int kaccess(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn; (void)attr; (void)arg;
    if ( (BLE_GATT_ACCESS_OP_WRITE_CHR == ctxt->op) && (0 == ble_uuid_cmp(ctxt->chr->uuid, &U_KRX.u)) )
    {
        uint8_t b[256];
        uint16_t n = 0;
        if ( 0 != ble_hs_mbuf_to_flat(ctxt->om, b, sizeof(b), &n) ) { return BLE_ATT_ERR_UNLIKELY; }
        if ( s_dot ) { krx(b, n); }
        return 0;
    }
    return BLE_ATT_ERR_READ_NOT_PERMITTED;
}

static const struct ble_gatt_chr_def KCHRS[] = {
    { .uuid = &U_KRX.u, .access_cb = kaccess, .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE_ENC },
    { .uuid = &U_KTX.u, .access_cb = kaccess, .flags = BLE_GATT_CHR_F_NOTIFY, .val_handle = &h_ktx },
    { .uuid = &U_KMIR.u, .access_cb = kaccess, .flags = BLE_GATT_CHR_F_NOTIFY, .val_handle = &h_kmir },
    { 0 },
};
static const struct ble_gatt_svc_def KSVCS[] = {
    { .type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = &U_KSVC.u, .characteristics = KCHRS },
    { 0 },
};

void ble_dot_set_power(int pct, bool charging, bool vbus)
{
    s_bpct = pct;
    s_bchg = charging;
    s_bvbus = vbus;
}

bool ble_dot_mode_get(void) { return s_dot; }

void ble_dot_set_state(bool wifi_up, const char *ssid, const char *ip, int bright, bool sound_on)
{
    s_wup = wifi_up;
    (void)snprintf(s_ssid, sizeof(s_ssid), "%s", ssid ? ssid : "");
    (void)snprintf(s_ip, sizeof(s_ip), "%s", ip ? ip : "");
    s_bright = bright;
    s_snd = sound_on;
}

void ble_dot_set_apps(const char *const *names, int n)
{
    s_napps = (n > DOT_APPS) ? DOT_APPS : n;
    for ( int i = 0; i < s_napps; ++i ) { s_apps[i] = names[i]; }
}

void ble_dot_set_store(const char (*ids)[24], const char (*names)[24], int n)
{
    if ( n > 16 ) { n = 16; }
    for ( int i = 0; i < n; ++i )
    {
        (void)snprintf(s_store_id[i], sizeof(s_store_id[0]), "%s", ids[i]);
        (void)snprintf(s_store_name[i], sizeof(s_store_name[0]), "%s", names[i]);
    }
    s_nstore = n;
}

int ble_dot_serial_raw(const uint8_t *d, int n)
{
    if ( (0U == s_raw_left) || !s_raw_ser || (NULL == s_kmx) ) { return 0; }
    /* bytes lost on the way: after 3 s of silence give up, so the next command is read as one */
    static int64_t last;
    int64_t const now = esp_timer_get_time();
    if ( s_raw_got && last && ((now - last) > 3000000LL) )
    {
        ESP_LOGW(TAG, "dot: install stalled at %lu of %lu bytes", (unsigned long)s_raw_got, (unsigned long)(s_raw_got + s_raw_left));
        s_raw_left = 0;
        last = 0;
        return 0;
    }
    last = now;
    /* the line end of the install command can be CR LF: an image starts with 0xE9, never LF */
    if ( (0U == s_raw_got) && (('\n' == d[0]) || ('\r' == d[0])) ) { return 1; }
    (void)xSemaphoreTake(s_kmx, portMAX_DELAY);
    int const k = kraw(d, n, true);
    (void)xSemaphoreGive(s_kmx);
    return k;
}

void ble_dot_status(char *serial, int scap, unsigned *cmds, char *last, int lcap, bool *listening)
{
    (void)snprintf(serial, (size_t)scap, "%s", s_serial);
    (void)snprintf(last, (size_t)lcap, "%s", s_klast);
    *cmds = s_kcmds;
    *listening = s_ksub && (BLE_HS_CONN_HANDLE_NONE != s_conn);
}

static bool s_running;

void ble_dot_mode(bool on)
{
    if ( NULL == s_kmx ) { s_kmx = xSemaphoreCreateMutex(); }
    if ( 0 == s_mac[0] + s_mac[1] + s_mac[2] ) { dot_serial(); }
    s_dot = on;
    if ( !s_running ) { return; }
    (void)ble_svc_gap_device_name_set(on ? s_serial : "Kode Watch");
    if ( ble_gap_adv_active() ) { (void)ble_gap_adv_stop(); }
    adv();
}

static void adv(void)
{
    if ( BLE_HS_CONN_HANDLE_NONE != s_conn ) { return; }
    if ( ble_gap_adv_active() ) { return; }
    struct ble_hs_adv_fields f;
    memset(&f, 0, sizeof(f));
    f.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    if ( s_dot )
    {
        /* a Kode Dot's advert: flags, its console's UUID, TX power; the serial in the scan response */
        f.uuids128 = &U_KSVC;
        f.num_uuids128 = 1;
        f.uuids128_is_complete = 1;
        f.tx_pwr_lvl_is_present = 1;
        f.tx_pwr_lvl = BLE_HS_ADV_TX_PWR_LVL_AUTO;
    }
    else
    {
        f.appearance = 0x00C1;   /* sports watch */
        f.appearance_is_present = 1;
        f.sol_uuids128 = &s_sol;
        f.sol_num_uuids128 = 1;
    }
    int rc = ble_gap_adv_set_fields(&f);
    if ( rc ) { ESP_LOGW(TAG, "adv fields %d", rc); }
    struct ble_hs_adv_fields r;
    memset(&r, 0, sizeof(r));
    const char *nm = ble_svc_gap_device_name();
    r.name = (const uint8_t *)nm;
    r.name_len = (uint8_t)strlen(nm);
    r.name_is_complete = 1;
    (void)ble_gap_adv_rsp_set_fields(&r);
    struct ble_gap_adv_params p;
    memset(&p, 0, sizeof(p));
    p.conn_mode = BLE_GAP_CONN_MODE_UND;
    p.disc_mode = BLE_GAP_DISC_MODE_GEN;
    /* paired: the iPhone finds a slow advert; unpaired: quicker to show up in Settings */
    bool bonded;
    LOCK();
    bonded = s_st.bonded_any;
    UNLOCK();
    p.itvl_min = (bonded && !s_dot) ? 1600 : 400;   /* 1 s : 250 ms; a Dot is quick to find */
    p.itvl_max = (bonded && !s_dot) ? 1760 : 480;
    rc = ble_gap_adv_start(s_own, NULL, BLE_HS_FOREVER, &p, gap_event, NULL);
    if ( rc ) { ESP_LOGW(TAG, "adv start %d", rc); }
}

static void on_sync(void)
{
    (void)ble_hs_util_ensure_addr(0);
    (void)ble_hs_id_infer_auto(0, &s_own);
    count_bonds();
    LOCK();
    s_st.ready = true;
    UNLOCK();
    adv();
    ESP_LOGI(TAG, "up, internal free %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
}

static void on_reset(int reason)
{
    ESP_LOGW(TAG, "reset %d", reason);
    LOCK();
    s_st.ready = false;
    UNLOCK();
}

static void host_task(void *arg)
{
    (void)arg;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

#include "fhn.inc"   /* Google Find Hub beacon (kode-findhub) */

/* ---- the OS's calls ---- */

void ble_pair_answer(bool yes)
{
    uint16_t const c = s_pk_conn;
    bool was;
    LOCK();
    was = s_st.numcmp_pending;
    s_st.numcmp_pending = false;
    s_st.passkey_show = false;
    UNLOCK();
    if ( !was || (BLE_HS_CONN_HANDLE_NONE == c) ) { return; }
    struct ble_sm_io io = { .action = BLE_SM_IOACT_NUMCMP, .numcmp_accept = yes ? 1 : 0 };
    (void)ble_sm_inject_io(c, &io);
}

void ble_music(int cmd)
{
    uint8_t const b = (uint8_t)cmd;
    op_push(OP_WRITE, h_rc, &b, 1);
}

void ble_notif_action(uint32_t uid, bool positive)
{
    uint8_t const q[6] = { 2, (uint8_t)uid, (uint8_t)(uid >> 8), (uint8_t)(uid >> 16), (uint8_t)(uid >> 24), positive ? 0 : 1 };
    op_push(OP_WRITE, h_cp, q, sizeof(q));
}

void ble_forget(void)
{
    if ( BLE_HS_CONN_HANDLE_NONE != s_conn ) { (void)ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM); }
    (void)ble_store_clear();
    count_bonds();
}

void ble_stop(void)
{
    if ( !s_running ) { return; }
    s_running = false;
    fhn_deinit();
    if ( 0 == nimble_port_stop() ) { (void)nimble_port_deinit(); }
    ESP_LOGI(TAG, "stopped, internal free %u", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
}

void ble_init(void)
{
    s_mu = xSemaphoreCreateMutex();
    s_st.playing = -1;
    (void)ble_uuid_from_str(&U_ANCS, "7905f431-b5ce-4e99-a40f-4b1e122d00d0");
    (void)ble_uuid_from_str(&U_NS, "9fbf120d-6301-42d9-8c58-25e699a21dbd");
    (void)ble_uuid_from_str(&U_CP, "69d1d8f3-45e1-49a8-9821-9bbdfdaad9d9");
    (void)ble_uuid_from_str(&U_DS, "22eac6e9-24d6-4bb5-be44-b36ace7c7bfb");
    (void)ble_uuid_from_str(&U_AMS, "89d3502b-0f36-433a-8ef4-c502ad55f8dc");
    (void)ble_uuid_from_str(&U_RC, "9b3c81d8-57b1-4a8a-b8df-0e56f7ca51c2");
    (void)ble_uuid_from_str(&U_EU, "2f7cabce-808d-411f-9a0c-bb92ba96c102");
    s_sol = U_ANCS.u128;

    esp_err_t const e = nimble_port_init();
    (void)esp_coex_preference_set(ESP_COEX_PREFER_WIFI);
    if ( ESP_OK != e ) { ESP_LOGE(TAG, "nimble init %d", e); return; }
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_DISPLAY_YESNO;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

    ble_svc_gap_init();
    ble_svc_gatt_init();
    if ( 0 == s_mac[0] + s_mac[1] + s_mac[2] ) { dot_serial(); }
    if ( (0 != ble_gatts_count_cfg(KSVCS)) || (0 != ble_gatts_add_svcs(KSVCS)) ) { ESP_LOGE(TAG, "dot console service"); }
    ble_npl_event_init(&s_kev, kev, NULL);
    (void)ble_svc_gap_device_name_set(s_dot ? s_serial : "Kode Watch");
    (void)ble_svc_gap_device_appearance_set(0x00C1);
    if ( 0 != peer_init(1, 48, 160, 200) ) { ESP_LOGE(TAG, "peer pools"); }
    ble_store_config_init();
    ble_npl_event_init(&s_kick, kick, NULL);
    fhn_init();
    nimble_port_freertos_init(host_task);
    s_running = true;
}

#endif /* CONFIG_BT_ENABLED */


/* ---- the same console over the cable (USB serial), as a Dot answers on its own USB port ---- */

bool ble_dot_serial_line(const char *line)
{
    static const char *const VERBS[] = {
        "ping", "info", "help", "bat_info", "btn_read", "btn", "time", "temp", "config",
        "wifi_info", "wifi_scan", "app_list", "app_run", "appdata_ls", "variable_list",
        "function_list", "nvs_list", "install", "file_put", "file_get", "screenshot", "write",
    };
    if ( !s_dot || (NULL == line) ) { return false; }
    size_t w = strcspn(line, " ");
    bool known = (0 == strncmp(line, "ident_", 6)) || (0 == strncmp(line, "mirror", 6));
    for ( size_t i = 0; !known && (i < sizeof(VERBS) / sizeof(VERBS[0])); ++i )
    {
        known = (strlen(VERBS[i]) == w) && (0 == strncmp(line, VERBS[i], w));
    }
    if ( !known ) { return false; }
    if ( NULL == s_kmx ) { s_kmx = xSemaphoreCreateMutex(); }
    if ( NULL == s_kmx ) { return false; }
    (void)xSemaphoreTake(s_kmx, portMAX_DELAY);
    ESP_LOGI(TAG, "dot << (cable) %s", line);
    s_kser = true;
    kcmd(line);
    s_kser = false;
    (void)xSemaphoreGive(s_kmx);
    return true;
}
