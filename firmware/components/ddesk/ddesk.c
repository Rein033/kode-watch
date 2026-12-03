/* SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * @file ddesk.c
 * @brief Dot Desktop inside Kode-watch OS: the desktop's task, in the role the Dot app's
 *        Active Object plays.
 *
 * Every TICK_MS: take the input that came in (the viewer's mouse and keys from the stream's
 * server, the watch's glass as a touchpad), carry out what the desktop asks (list a folder of
 * the card, save the notes, change size or quality), keep the clock and the status, paint what
 * changed into the shared frame and wake the stream. Blocking is fine here: this is a task of
 * its own, not the OS's loop.
 */
#include "ddesk.h"

#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "kode_log.h"

#include "desk.h"
#include "fbshare.h"
#include "jpeg_enc.h"
#include "stream.h"

#define TAG        "ddesk"
#define TICK_MS    33
#define THUMB_W    390
#define NOTES_PATH "/sdcard/notes.txt"

typedef struct {
    char kind; /* m: viewer's mouse, w: wheel, k: key, r: touchpad move, c: click */
    int  a;
    int  b;
    char key[16];
} in_t;

static QueueHandle_t     s_in;
static TaskHandle_t      s_task;
static volatile bool     s_running;
static SemaphoreHandle_t s_lock;           /* the net and battery fields below */
static bool              s_up;
static char              s_ip[16];
static char              s_ssid[33];
static int               s_rssi;
static int               s_batt = -1;
static bool              s_chg;
static bool              s_served;
static uint32_t          s_retry_at;       /* ms: when to try the server again */
static int               s_res = DESK_RES_800;
static int               s_quality = 60;
static uint16_t         *s_thumb;
static int               s_thumb_h;
static volatile bool     s_thumb_ok;
static char             *s_notes;

/* ---- input, from any task ------------------------------------------------------------ */

static void push(char kind, int a, int b, const char *key)
{
    if ( !s_in )
    {
        return;
    }
    in_t e = { .kind = kind, .a = a, .b = b };
    if ( key )
    {
        snprintf(e.key, sizeof(e.key), "%s", key);
    }
    (void)xQueueSend(s_in, &e, 0);
}

static void from_viewer(char kind, int a, int b, const char *key)
{
    push(kind, a, b, key);
}

void ddesk_move(int dx, int dy)
{
    push('r', dx, dy, NULL);
}

void ddesk_click(void)
{
    push('c', 0, 0, NULL);
}

void ddesk_net(bool up, const char *ip, const char *ssid, int rssi)
{
    if ( !s_lock )
    {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_up = up;
    snprintf(s_ip, sizeof(s_ip), "%s", ip ? ip : "");
    snprintf(s_ssid, sizeof(s_ssid), "%s", ssid ? ssid : "");
    s_rssi = rssi;
    xSemaphoreGive(s_lock);
}

void ddesk_battery(int pct, bool charging)
{
    s_batt = pct;
    s_chg = charging;
}

bool ddesk_running(void)
{
    return s_running;
}

const uint16_t *ddesk_thumb(int *w, int *h)
{
    if ( !s_thumb_ok )
    {
        return NULL;
    }
    *w = THUMB_W;
    *h = s_thumb_h;
    return s_thumb;
}

/* ---- the hub relay ---------------------------------------------------------------- */

#define RELAY_TAG   "DDK1"
#define RELAY_CAP   (512u * 1024u + 32u)

static bool   (*s_link_bin)(const void *data, size_t len);
static void   (*s_link_line)(const char *line);
static uint8_t *s_relay;

/** @brief One stream message to the hub, tagged so the hub knows it is the desktop's. */
static bool relay_send(const void *data, size_t len)
{
    if ( !s_link_bin || !s_relay || (len + 4u > RELAY_CAP) )
    {
        return false;
    }
    memcpy(s_relay, RELAY_TAG, 4);
    memcpy(s_relay + 4, data, len);
    return s_link_bin(s_relay, len + 4u);
}

void ddesk_set_link(bool (*send_bin)(const void *data, size_t len), void (*send_line)(const char *line))
{
    s_link_bin = send_bin;
    s_link_line = send_line;
}

void ddesk_hub_line(const char *line)
{
    if ( !s_running )
    {
        return;
    }
    if ( 0 == strcmp(line, "new") )
    {
        stream_relay(true);
    }
    else if ( 0 == strcmp(line, "none") )
    {
        stream_relay(false);
    }
    else
    {
        stream_input_line(line);
    }
}

void ddesk_stats(int *viewers, int *fps, int *kbps)
{
    *viewers = stream_clients();
    stream_stats(fps, kbps);
}

/* ---- the desktop's requests ---------------------------------------------------------- */

static void list_dir(void)
{
    desk_files_begin(0);
    DIR *dir = opendir(desk_files_path());
    if ( !dir )
    {
        desk_files_end(false, false);
        return;
    }
    char path[DESK_PATH_MAX + DESK_NAME_MAX + 2];
    for ( struct dirent *e = readdir(dir); e; e = readdir(dir) )
    {
        if ( '.' == e->d_name[0] )
        {
            continue;
        }
        struct stat st;
        snprintf(path, sizeof(path), "%s/%s", desk_files_path(), e->d_name);
        const bool ok = (0 == stat(path, &st));
        const bool is_dir = (DT_DIR == e->d_type) || (ok && S_ISDIR(st.st_mode));
        desk_files_entry(e->d_name, ok ? (uint32_t)st.st_size : 0u, is_dir);
    }
    closedir(dir);
    desk_files_end(true, false);
}

static void save_notes(void)
{
    size_t n = 0;
    const char *t = desk_notes(&n);
    FILE *f = fopen(NOTES_PATH, "w");
    bool ok = false;
    if ( f )
    {
        ok = (n == fwrite(t, 1, n, f));
        ok = (0 == fclose(f)) && ok;
    }
    desk_notes_saved(ok);
    if ( ok && (0 == strcmp(desk_files_path(), "/sdcard")) )
    {
        list_dir();
    }
}

static void load_notes(void)
{
    FILE *f = fopen(NOTES_PATH, "r");
    if ( !f )
    {
        return;
    }
    const size_t n = fread(s_notes, 1, DESK_NOTES_MAX, f);
    fclose(f);
    desk_notes_set(s_notes, n);
}

/* ---- the task ---------------------------------------------------------------------- */

static void status(void)
{
    desk_status_t st;
    memset(&st, 0, sizeof(st));
    xSemaphoreTake(s_lock, portMAX_DELAY);
    st.wifi_up = s_up;
    snprintf(st.ip, sizeof(st.ip), "%s", s_ip);
    snprintf(st.ssid, sizeof(st.ssid), "%s", s_ssid);
    st.rssi = s_rssi;
    const uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    const bool start = s_up && !s_served && ((int32_t)(now - s_retry_at) >= 0);
    xSemaphoreGive(s_lock);
    if ( start )
    {
        if ( stream_start() )
        {
            s_served = true;
            KLOG_I(TAG, "open http://%s/", st.ip);
        }
        else
        {
            s_retry_at = now + 10000u; /* not every half second */
        }
    }
    st.batt_known = (0 <= s_batt);
    st.batt_pct = s_batt;
    st.charging = s_chg;
    st.clients = stream_clients();
    stream_stats(&st.fps, &st.kbps);
    st.hw_jpeg = jpg_is_hw();
    st.quality = s_quality;
    st.res = s_res;
    st.uptime_s = (uint32_t)(esp_timer_get_time() / 1000000);
    st.heap_int_kb = (uint32_t)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024u);
    st.heap_psram_kb = (uint32_t)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024u);
    snprintf(st.chip, sizeof(st.chip), "ESP32-S3 (Kode-watch)");
    desk_status(&st);

    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    if ( 2024 <= tm.tm_year + 1900 )
    {
        desk_clock(tm.tm_hour, tm.tm_min, tm.tm_sec);
    }
    else
    {
        desk_clock(-1, 0, 0);
    }
}

static void thumb(void)
{
    const int w = fbs_w();
    const int h = fbs_h();
    s_thumb_h = THUMB_W * h / w;
    const uint16_t *fb = fbs_pixels();
    for ( int y = 0; s_thumb_h > y; y++ )
    {
        const uint16_t *row = fb + (size_t)(y * h / s_thumb_h) * w;
        uint16_t *out = s_thumb + y * THUMB_W;
        for ( int x = 0; THUMB_W > x; x++ )
        {
            out[x] = row[x * w / THUMB_W];
        }
    }
    s_thumb_ok = true;
}

static void desk_task(void *arg)
{
    (void)arg;
    load_notes();
    bool resize = false;
    uint32_t ticks = 0;
    for ( ;; )
    {
        vTaskDelay(pdMS_TO_TICKS(TICK_MS));
        ticks++;
        in_t e;
        while ( pdTRUE == xQueueReceive(s_in, &e, 0) )
        {
            switch ( e.kind )
            {
            case 'm':
                desk_pointer_abs(e.a, e.b & 0xFFFF);
                desk_button(0 != (e.b & 0x10000));
                break;
            case 'w':
                desk_wheel(e.a);
                break;
            case 'k':
                desk_key(e.key);
                break;
            case 'r':
                desk_pointer_rel(e.a, e.b);
                break;
            case 'c':
                desk_button(true);
                desk_button(false);
                break;
            default:
                break;
            }
        }
        if ( 0 == ticks % 15 )
        {
            status();
        }
        desk_act_t a;
        while ( desk_take_action(&a) )
        {
            if ( DESK_ACT_LIST == a.kind )
            {
                list_dir(); /* one call reads the whole folder */
            }
            else if ( DESK_ACT_SAVE_NOTES == a.kind )
            {
                save_notes();
            }
            else if ( (DESK_ACT_RES == a.kind) && (FBS_MAX_W >= desk_res_w(a.value)) && (a.value != s_res) )
            {
                s_res = a.value;
                resize = true;
            }
            else if ( DESK_ACT_QUALITY == a.kind )
            {
                s_quality = a.value;
                stream_set_quality(a.value);
            }
        }
        if ( !resize && !desk_dirty() )
        {
            continue;
        }
        fbs_lock();
        if ( resize )
        {
            (void)fbs_configure(desk_res_w(s_res), desk_res_h(s_res));
            (void)desk_resize(desk_res_w(s_res), desk_res_h(s_res));
            resize = false;
        }
        const bool painted = desk_render(fbs_pixels(), fbs_mark);
        if ( painted && (0 == ticks % 4) )
        {
            thumb();
        }
        fbs_unlock();
        if ( painted )
        {
            fbs_signal();
        }
    }
}

bool ddesk_start(void)
{
    if ( s_running )
    {
        return true;
    }
    s_lock = xSemaphoreCreateMutex();
    s_in = xQueueCreate(32, sizeof(in_t));
    s_thumb = heap_caps_malloc((size_t)THUMB_W * THUMB_W * 2u, MALLOC_CAP_SPIRAM);
    s_notes = heap_caps_calloc(DESK_NOTES_MAX + 1u, 1, MALLOC_CAP_SPIRAM);
    if ( !s_lock || !s_in || !s_thumb || !s_notes || !fbs_init() || !stream_init(from_viewer) )
    {
        KLOG_E(TAG, "out of memory");
        return false;
    }
    const int w = desk_res_w(s_res);
    const int h = desk_res_h(s_res);
    fbs_lock();
    (void)fbs_configure(w, h);
    const bool ok = desk_init(w, h);
    fbs_unlock();
    if ( !ok )
    {
        KLOG_E(TAG, "the desktop would not allocate");
        return false;
    }
    stream_set_quality(s_quality);
    stream_enable(true);
    s_relay = heap_caps_malloc(RELAY_CAP, MALLOC_CAP_SPIRAM);
    if ( s_relay )
    {
        stream_set_relay(relay_send);
    }
    /* The OS leaves a few KB of internal RAM: this stack goes to PSRAM. */
    if ( pdPASS != xTaskCreatePinnedToCoreWithCaps(desk_task, "ddesk", 6144, NULL, 3, &s_task, 1,
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) )
    {
        return false;
    }
    s_running = true;
    KLOG_I(TAG, "started at %dx%d", w, h);
    if ( s_link_line )
    {
        s_link_line("desk up"); /* the hub answers "desk new" when someone watches */
    }
    return true;
}
