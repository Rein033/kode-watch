/* SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * @file fhn.inc
 * @brief Google Find Hub beacon on the watch (from github.com/Rein033/kode-findhub).
 *
 * Included by ble.c (it needs s_conn, s_own and adv()). Every 1.70-1.95 s,
 * on the NimBLE host task: the watch's own advert is stopped, a 30 ms
 * non-connectable Find Hub burst goes out from an NRPA derived from the EID,
 * and adv() puts the watch's advert back when the burst completes. While a
 * phone is connected there is no own advert, so the burst just goes out.
 *
 * Lines (USB, or from the hub):
 *   findhub key <40 hex> [utp|noutp]          static: the GoogleFindMyTools key
 *   findhub eik <64 hex> <pair_date> [noutp]  rotating EIDs (kodefind register)
 *   findhub off
 *   findhub info
 *   findmy key <56 hex>                       Apple Find My, OpenHaystack advertisement key
 *   findmy off
 * The clock for rotating mode is UTC from SNTP (started here on first need).
 */
#include "kfind.h"
#include "nvs.h"
#include "esp_sntp.h"

#define FHN_NS        "kfind"
#define FHN_KEY       "cfg"
#define FHN_CFG_BYTES (3U + KFIND_EIK_LEN + 4U + KFIND_EID_LEN)
#define FHN_PERIOD_MS 1700U
#define FHN_JIT_MS    250U
#define FHN_BURST_MS  30
#define FHN_UNIX_OK   1700000000LL
#define FHN_HAY_KEY   "hay"

static struct {
    bool     loaded, inited, on_air, have, sntp;
    uint8_t  mode;                 /* kfind_mode_t */
    bool     utp;
    uint8_t  eik[KFIND_EIK_LEN];
    uint32_t pair_date;
    uint8_t  key[KFIND_EID_LEN];
    uint32_t slot, jitter, beacon_t;
    uint8_t  eid[KFIND_EID_LEN], addr[6], adv[KFIND_ADV_MAX], adv_len;
    uint32_t sent, skipped;
    bool     hay_on, then_apple, rnd_valid;
    uint8_t  hay_key[KFIND_HAYSTACK_KEY_LEN], hay_adv[KFIND_HAYSTACK_ADV_LEN], hay_addr[6], rnd[6];
    uint32_t hay_sent, hay_skipped;
    struct ble_npl_callout co;
} s_fh;

static void fhn_save(void)
{
    uint8_t b[FHN_CFG_BYTES];
    nvs_handle_t h;
    b[0] = 1U;
    b[1] = s_fh.mode;
    b[2] = s_fh.utp ? 1U : 0U;
    memcpy(&b[3], s_fh.eik, KFIND_EIK_LEN);
    b[35] = (uint8_t)(s_fh.pair_date >> 24); b[36] = (uint8_t)(s_fh.pair_date >> 16);
    b[37] = (uint8_t)(s_fh.pair_date >> 8);  b[38] = (uint8_t)s_fh.pair_date;
    memcpy(&b[39], s_fh.key, KFIND_EID_LEN);
    if ( ESP_OK == nvs_open(FHN_NS, NVS_READWRITE, &h) )
    {
        if ( 0U == s_fh.mode ) { (void)nvs_erase_key(h, FHN_KEY); }
        else { (void)nvs_set_blob(h, FHN_KEY, b, sizeof(b)); }
        (void)nvs_commit(h);
        nvs_close(h);
    }
    memset(b, 0, sizeof(b));
}

static void fhn_load(void)
{
    uint8_t b[FHN_CFG_BYTES];
    size_t n = sizeof(b);
    nvs_handle_t h;
    if ( s_fh.loaded ) { return; }
    s_fh.loaded = true;
    s_fh.utp = true;
    if ( ESP_OK != nvs_open(FHN_NS, NVS_READONLY, &h) ) { return; }
    if ( (ESP_OK == nvs_get_blob(h, FHN_KEY, b, &n)) && (sizeof(b) == n) && (1U == b[0]) && (b[1] <= 2U) )
    {
        s_fh.mode = b[1];
        s_fh.utp = (0U != b[2]);
        memcpy(s_fh.eik, &b[3], KFIND_EIK_LEN);
        s_fh.pair_date = ((uint32_t)b[35] << 24) | ((uint32_t)b[36] << 16) | ((uint32_t)b[37] << 8) | b[38];
        memcpy(s_fh.key, &b[39], KFIND_EID_LEN);
    }
    n = KFIND_HAYSTACK_KEY_LEN;
    if ( (ESP_OK == nvs_get_blob(h, FHN_HAY_KEY, s_fh.hay_key, &n)) && (KFIND_HAYSTACK_KEY_LEN == n) )
    {
        (void)kfind_haystack_adv(s_fh.hay_adv, s_fh.hay_key);
        kfind_haystack_addr(s_fh.hay_key, s_fh.hay_addr);
        s_fh.hay_on = true;
    }
    nvs_close(h);
    memset(b, 0, sizeof(b));
}

static void fhn_hay_save(void)
{
    nvs_handle_t h;
    if ( ESP_OK == nvs_open(FHN_NS, NVS_READWRITE, &h) )
    {
        if ( s_fh.hay_on ) { (void)nvs_set_blob(h, FHN_HAY_KEY, s_fh.hay_key, KFIND_HAYSTACK_KEY_LEN); }
        else { (void)nvs_erase_key(h, FHN_HAY_KEY); }
        (void)nvs_commit(h);
        nvs_close(h);
    }
}

static bool fhn_refresh(void)
{
    uint8_t r[KFIND_R_LEN];
    if ( (uint8_t)KFIND_MODE_STATIC == s_fh.mode )
    {
        if ( !s_fh.have )
        {
            memcpy(s_fh.eid, s_fh.key, KFIND_EID_LEN);
            s_fh.adv_len = (uint8_t)kfind_adv(s_fh.adv, s_fh.eid, s_fh.utp, true, 0U);
            kfind_nrpa(s_fh.eid, s_fh.addr);
            s_fh.have = true;
        }
        return true;
    }
    if ( !s_fh.sntp )
    {
        s_fh.sntp = true;
        esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
        esp_sntp_setservername(0, "pool.ntp.org");
        esp_sntp_init();
    }
    time_t const now = time(NULL);
    if ( (int64_t)now < FHN_UNIX_OK ) { return false; }   /* no UTC yet */
    s_fh.beacon_t = kfind_beacon_time((int64_t)now, s_fh.pair_date);
    uint32_t const slot = kfind_slot(s_fh.beacon_t, s_fh.jitter);
    if ( s_fh.have && (slot == s_fh.slot) ) { return true; }
    if ( !kfind_eid(s_fh.eik, slot, s_fh.eid, r) ) { return false; }
    s_fh.adv_len = (uint8_t)kfind_adv(s_fh.adv, s_fh.eid, s_fh.utp, true,
                                      kfind_hashed_flags(r, KFIND_BATT_NONE, s_fh.utp));
    memset(r, 0, sizeof(r));
    if ( s_fh.have ) { s_fh.jitter = 1U + (esp_random() % KFIND_JITTER_MAX_S); }
    s_fh.slot = slot;
    kfind_nrpa(s_fh.eid, s_fh.addr);
    s_fh.have = true;
    ESP_LOGI(TAG, "findhub: slot %u", (unsigned)slot);
    return true;
}

static void fhn_arm(uint32_t ms)
{
    if ( s_fh.inited ) { (void)ble_npl_callout_reset(&s_fh.co, ble_npl_time_ms_to_ticks32(ms)); }
}

static int fhn_gap(struct ble_gap_event *ev, void *arg);

/* One 30 ms non-connectable burst: Google's (apple=false) or Apple's. */
static bool fhn_burst(bool apple)
{
    const uint8_t *addr = apple ? s_fh.hay_addr : s_fh.addr;
    uint8_t own = s_own;
    if ( BLE_OWN_ADDR_PUBLIC == s_own )
    {
        own = BLE_OWN_ADDR_RANDOM;
        if ( !s_fh.rnd_valid || (0 != memcmp(s_fh.rnd, addr, 6)) )
        {
            uint8_t le[6];
            for ( int i = 0; i < 6; ++i ) { le[i] = addr[5 - i]; }
            if ( 0 != ble_hs_id_set_rnd(le) ) { return false; }
            memcpy(s_fh.rnd, addr, 6);
            s_fh.rnd_valid = true;
        }
    }
    else if ( apple ) { return false; }   /* the address carries key bytes: needs our own random one */
    struct ble_gap_adv_params p;
    memset(&p, 0, sizeof(p));
    p.conn_mode = BLE_GAP_CONN_MODE_NON;
    p.disc_mode = BLE_GAP_DISC_MODE_NON;
    p.itvl_min = 32;   /* 20 ms */
    p.itvl_max = 32;
    if ( (0 != ble_gap_adv_set_data(apple ? s_fh.hay_adv : s_fh.adv, apple ? (int)KFIND_HAYSTACK_ADV_LEN : s_fh.adv_len))
         || (0 != ble_gap_adv_start(own, NULL, FHN_BURST_MS, &p, fhn_gap, NULL)) )
    {
        return false;
    }
    s_fh.on_air = true;
    if ( apple ) { ++s_fh.hay_sent; } else { ++s_fh.sent; }
    return true;
}

static int fhn_gap(struct ble_gap_event *ev, void *arg)
{
    (void)arg;
    if ( BLE_GAP_EVENT_ADV_COMPLETE == ev->type )
    {
        s_fh.on_air = false;
        if ( s_fh.then_apple )
        {
            s_fh.then_apple = false;
            if ( fhn_burst(true) ) { return 0; }
            ++s_fh.hay_skipped;
        }
        adv();   /* the watch's own advert back (it skips itself while connected) */
    }
    return 0;
}

static void fhn_tick(struct ble_npl_event *e)
{
    (void)e;
    uint32_t next = FHN_PERIOD_MS + (esp_random() % FHN_JIT_MS);
    fhn_load();
    bool ready;
    LOCK();
    ready = s_st.ready;
    UNLOCK();
    if ( ((0U == s_fh.mode) && !s_fh.hay_on) || !ready || !s_running ) { fhn_arm(next); return; }
    if ( s_fh.on_air ) { fhn_arm(120U); return; }
    bool google = false;
    if ( 0U != s_fh.mode )
    {
        google = fhn_refresh();
        if ( !google ) { ++s_fh.skipped; }
    }
    if ( !google && !s_fh.hay_on ) { fhn_arm(next); return; }
    if ( ble_gap_adv_active() ) { (void)ble_gap_adv_stop(); }
    bool sent = false;
    s_fh.then_apple = false;
    if ( google )
    {
        sent = fhn_burst(false);
        if ( sent ) { s_fh.then_apple = s_fh.hay_on; } else { ++s_fh.skipped; }
    }
    if ( !sent && s_fh.hay_on )
    {
        sent = fhn_burst(true);
        if ( !sent ) { ++s_fh.hay_skipped; }
    }
    if ( !sent )
    {
        adv();
        next = 500U;
    }
    fhn_arm(next);
}

static void fhn_init(void)
{
    memset(&s_fh.co, 0, sizeof(s_fh.co));
    ble_npl_callout_init(&s_fh.co, nimble_port_get_dflt_eventq(), fhn_tick, NULL);
    s_fh.inited = true;
    s_fh.on_air = false;
    s_fh.rnd_valid = false;
    fhn_arm(3000U);
}

static void fhn_deinit(void)
{
    if ( s_fh.inited ) { ble_npl_callout_stop(&s_fh.co); }
    s_fh.inited = false;
    s_fh.on_air = false;
}

static bool fhn_hex(const char *s, size_t len, uint8_t *out, size_t n)
{
    char tmp[2 * KFIND_EIK_LEN + 1];
    if ( (len != 2U * n) || (len >= sizeof(tmp)) ) { return false; }
    memcpy(tmp, s, len);
    tmp[len] = '\0';
    return kfind_hex(tmp, out, n);
}

bool fhn_line(const char *line, char *out, size_t cap)
{
    static const char *const MODE[] = { "off", "static", "rotating" };
    if ( 0 == strncmp(line, "findmy ", 7) )
    {
        const char *a = line + 7;
        fhn_load();
        if ( 0 == strncmp(a, "key ", 4) )
        {
            uint8_t k[KFIND_HAYSTACK_KEY_LEN];
            if ( !fhn_hex(a + 4, strcspn(a + 4, " "), k, sizeof(k)) ) { (void)snprintf(out, cap, "findmy err key"); return true; }
            memcpy(s_fh.hay_key, k, sizeof(k));
            (void)kfind_haystack_adv(s_fh.hay_adv, s_fh.hay_key);
            kfind_haystack_addr(s_fh.hay_key, s_fh.hay_addr);
            s_fh.hay_on = true;
            fhn_hay_save();
            (void)snprintf(out, cap, "findmy ok on");
        }
        else if ( 0 == strncmp(a, "off", 3) )
        {
            s_fh.hay_on = false;
            fhn_hay_save();
            (void)snprintf(out, cap, "findmy ok off");
        }
        else
        {
            (void)snprintf(out, cap, "findmy on=%s addr=%02x:%02x:%02x:%02x:%02x:%02x sent=%u skipped=%u",
                           s_fh.hay_on ? "yes" : "no", s_fh.hay_addr[0], s_fh.hay_addr[1], s_fh.hay_addr[2],
                           s_fh.hay_addr[3], s_fh.hay_addr[4], s_fh.hay_addr[5],
                           (unsigned)s_fh.hay_sent, (unsigned)s_fh.hay_skipped);
        }
        return true;
    }
    if ( 0 != strncmp(line, "findhub", 7) ) { return false; }
    const char *a = line + 7;
    while ( ' ' == *a ) { ++a; }
    fhn_load();
    if ( 0 == strncmp(a, "key ", 4) )
    {
        const char *h = a + 4;
        size_t const n = strcspn(h, " ");
        uint8_t k[KFIND_EID_LEN];
        if ( !fhn_hex(h, n, k, sizeof(k)) ) { (void)snprintf(out, cap, "findhub err key"); return true; }
        memcpy(s_fh.key, k, sizeof(k));
        s_fh.mode = (uint8_t)KFIND_MODE_STATIC;
        s_fh.utp = (NULL == strstr(h + n, "noutp"));
        s_fh.have = false;
        fhn_save();
        (void)snprintf(out, cap, "findhub ok static");
    }
    else if ( 0 == strncmp(a, "eik ", 4) )
    {
        const char *h = a + 4;
        size_t const n = strcspn(h, " ");
        uint8_t k[KFIND_EIK_LEN];
        unsigned long pd = 0;
        if ( !fhn_hex(h, n, k, sizeof(k)) || (1 != sscanf(h + n, " %lu", &pd)) || (0UL == pd) )
        {
            (void)snprintf(out, cap, "findhub err eik/pair_date");
            return true;
        }
        memcpy(s_fh.eik, k, sizeof(k));
        memset(k, 0, sizeof(k));
        s_fh.pair_date = (uint32_t)pd;
        s_fh.mode = (uint8_t)KFIND_MODE_ROTATING;
        s_fh.utp = (NULL == strstr(h + n, "noutp"));
        s_fh.have = false;
        fhn_save();
        (void)snprintf(out, cap, "findhub ok rotating");
    }
    else if ( 0 == strncmp(a, "off", 3) )
    {
        memset(s_fh.eik, 0, sizeof(s_fh.eik));
        memset(s_fh.key, 0, sizeof(s_fh.key));
        s_fh.mode = 0U;
        s_fh.have = false;
        fhn_save();
        (void)snprintf(out, cap, "findhub ok off");
    }
    else
    {
        char e[2 * KFIND_EID_LEN + 1] = "-";
        if ( s_fh.have && (0U != s_fh.mode) )
        {
            for ( unsigned i = 0; i < KFIND_EID_LEN; ++i ) { (void)sprintf(&e[2 * i], "%02x", s_fh.eid[i]); }
        }
        (void)snprintf(out, cap, "findhub mode=%s utp=%s utc=%s t=%u slot=%u eid=%s addr=%02x:%02x:%02x:%02x:%02x:%02x sent=%u skipped=%u",
                       MODE[s_fh.mode % 3U], s_fh.utp ? "on" : "off",
                       ((int64_t)time(NULL) >= FHN_UNIX_OK) ? "yes" : "no",
                       (unsigned)s_fh.beacon_t, (unsigned)s_fh.slot, e,
                       s_fh.addr[0], s_fh.addr[1], s_fh.addr[2], s_fh.addr[3], s_fh.addr[4], s_fh.addr[5],
                       (unsigned)s_fh.sent, (unsigned)s_fh.skipped);
    }
    return true;
}
