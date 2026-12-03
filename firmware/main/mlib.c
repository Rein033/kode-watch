/* SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * @file mlib.c
 * @brief The mascots' animation library: see mlib.h.
 */
#include "mlib.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "psa/crypto.h"

#include "kk.h"

static const char *TAG = "mlib";
#define BASE "https://hub.example.com/oud/static/mascot/"
#define ROOT "/sdcard/mascot"
#define INDEX_CAP 16384

static char s_m[12];
static volatile bool s_busy;
static volatile int s_done, s_total;
static char s_err[48];

const char *mlib_error(void) { return s_err; }

bool mlib_busy(int *done, int *total)
{
    if ( done ) { *done = s_done; }
    if ( total ) { *total = s_total; }
    return s_busy;
}

static int parse(char *txt, mlib_item_t *out, int max)
{
    int n = 0;
    for ( char *line = strtok(txt, "\n"); line && (n < max); line = strtok(NULL, "\n") )
    {
        char *f[6] = { 0 };
        int k = 0;
        for ( char *p = line; p && (k < 6); ++k )
        {
            f[k] = p;
            p = strchr(p, '|');
            if ( p ) { *p++ = '\0'; }
        }
        if ( (k < 4) || !f[0][0] ) { continue; }
        mlib_item_t *const it = &out[n];
        memset(it, 0, sizeof(*it));
        (void)snprintf(it->name, sizeof(it->name), "%s", f[0]);
        (void)snprintf(it->label, sizeof(it->label), "%s", f[1]);
        it->size = (uint32_t)strtoul(f[2], NULL, 10);
        (void)snprintf(it->sha, sizeof(it->sha), "%.64s", f[3]);
        it->loop = f[4] && ('1' == f[4][0]);
        (void)snprintf(it->cat, sizeof(it->cat), "%s", f[5] ? f[5] : "");
        char *const cr = strchr(it->cat, '\r');
        if ( cr ) { *cr = '\0'; }
        ++n;
    }
    return n;
}

static bool have(const char *m, const mlib_item_t *it)
{
    char p[80], got[65] = "";
    (void)snprintf(p, sizeof(p), ROOT "/%s/%s.sha", m, it->name);
    FILE *const f = fopen(p, "r");
    if ( NULL == f ) { return false; }
    bool const ok = (1 == fscanf(f, "%64s", got)) && (0 == strcmp(got, it->sha));
    (void)fclose(f);
    return ok;
}

int mlib_list(const char *mascot, mlib_item_t *out, int max)
{
    char p[64];
    (void)snprintf(p, sizeof(p), ROOT "/%s/index.txt", mascot);
    FILE *const f = fopen(p, "r");
    if ( NULL == f ) { return 0; }
    char *const txt = heap_caps_malloc(INDEX_CAP, MALLOC_CAP_SPIRAM);
    if ( NULL == txt ) { (void)fclose(f); return 0; }
    size_t const got = fread(txt, 1, INDEX_CAP - 1, f);
    (void)fclose(f);
    txt[got] = '\0';
    int const n = parse(txt, out, max);
    free(txt);
    for ( int i = 0; i < n; ++i ) { out[i].have = have(mascot, &out[i]); }
    return n;
}

bool mlib_path(const char *mascot, const char *name, char *out, size_t cap)
{
    (void)snprintf(out, cap, ROOT "/%s/%s.kz", mascot, name);
    struct stat st;
    return 0 == stat(out, &st);
}

static int http_get(const char *url, char *buf, int cap)
{
    esp_http_client_config_t const http = { .url = url, .crt_bundle_attach = esp_crt_bundle_attach, .timeout_ms = 10000, .buffer_size = 2048 };
    esp_http_client_handle_t c = esp_http_client_init(&http);
    int got = -1;
    if ( c && (ESP_OK == esp_http_client_open(c, 0)) )
    {
        (void)esp_http_client_fetch_headers(c);
        if ( 200 == esp_http_client_get_status_code(c) )
        {
            got = 0;
            int n;
            while ( (got < cap - 1) && ((n = esp_http_client_read(c, buf + got, cap - 1 - got)) > 0) ) { got += n; }
            buf[got] = '\0';
        }
    }
    if ( c ) { (void)esp_http_client_close(c); (void)esp_http_client_cleanup(c); }
    return got;
}

static const char *fetch(const char *m, const mlib_item_t *it)
{
    char url[200], tmp[80], fin[80], shp[80];
    (void)snprintf(url, sizeof(url), BASE "%s/%s.kz?v=%.12s", m, it->name, it->sha);
    (void)snprintf(tmp, sizeof(tmp), ROOT "/%s/%s.tmp", m, it->name);
    (void)snprintf(fin, sizeof(fin), ROOT "/%s/%s.kz", m, it->name);
    (void)snprintf(shp, sizeof(shp), ROOT "/%s/%s.sha", m, it->name);
    esp_http_client_config_t const http = { .url = url, .crt_bundle_attach = esp_crt_bundle_attach, .timeout_ms = 15000, .buffer_size = 4096 };
    esp_http_client_handle_t c = esp_http_client_init(&http);
    const char *why = NULL;
    if ( (NULL == c) || (ESP_OK != esp_http_client_open(c, 0)) ) { why = "download"; }
    else if ( esp_http_client_fetch_headers(c) != (int64_t)it->size ) { why = "size"; }
    FILE *f = NULL;
    if ( (NULL == why) && (NULL == (f = fopen(tmp, "wb"))) ) { why = "card write"; }
    EXT_RAM_BSS_ATTR static uint8_t buf[8192];
    psa_hash_operation_t h = PSA_HASH_OPERATION_INIT;
    (void)psa_crypto_init();
    (void)psa_hash_setup(&h, PSA_ALG_SHA_256);
    uint32_t done = 0;
    while ( (NULL == why) && (done < it->size) )
    {
        int const n = esp_http_client_read(c, (char *)buf, sizeof(buf));
        if ( n <= 0 ) { why = "download"; break; }
        if ( fwrite(buf, 1, (size_t)n, f) != (size_t)n ) { why = "card write"; break; }
        (void)psa_hash_update(&h, buf, (size_t)n);
        done += (uint32_t)n;
    }
    if ( f ) { (void)fclose(f); }
    if ( NULL == why )
    {
        uint8_t d[32];
        size_t dl = 0;
        char hex[65];
        (void)psa_hash_finish(&h, d, sizeof(d), &dl);
        for ( int i = 0; i < 32; ++i ) { (void)snprintf(hex + 2 * i, 3, "%02x", d[i]); }
        if ( 0 != strcmp(hex, it->sha) ) { why = "checksum"; }
    }
    else { (void)psa_hash_abort(&h); }
    if ( c ) { (void)esp_http_client_close(c); (void)esp_http_client_cleanup(c); }
    if ( NULL == why )
    {
        (void)remove(fin);
        if ( 0 != rename(tmp, fin) ) { why = "card write"; }
        FILE *const sf = fopen(shp, "w");
        if ( sf ) { fprintf(sf, "%s\n", it->sha); (void)fclose(sf); }
    }
    if ( why ) { (void)remove(tmp); }
    return why;
}

static void sync_task(void *arg)
{
    (void)arg;
    char m[12];
    (void)snprintf(m, sizeof(m), "%s", s_m);
    s_err[0] = '\0';
    struct stat st;
    char dir[48], url[160], ip[64];
    (void)snprintf(dir, sizeof(dir), ROOT "/%s", m);
    if ( 0 != stat("/sdcard", &st) ) { (void)snprintf(s_err, sizeof(s_err), "no microSD"); goto out; }
    (void)mkdir(ROOT, 0775);
    (void)mkdir(dir, 0775);
    char *const txt = heap_caps_malloc(INDEX_CAP, MALLOC_CAP_SPIRAM);
    mlib_item_t *const items = heap_caps_malloc(sizeof(mlib_item_t) * MLIB_MAX, MALLOC_CAP_SPIRAM);
    if ( (NULL == txt) || (NULL == items) ) { (void)snprintf(s_err, sizeof(s_err), "no memory"); free(txt); free(items); goto out; }
    (void)snprintf(url, sizeof(url), BASE "%s/index.txt?t=%lu", m, (unsigned long)kk_ms());
    int const got = http_get(url, txt, INDEX_CAP);
    if ( got <= 0 ) { (void)snprintf(s_err, sizeof(s_err), "list: no answer"); free(txt); free(items); goto out; }
    (void)snprintf(ip, sizeof(ip), "%s/index.txt", dir);
    FILE *const f = fopen(ip, "w");
    if ( f ) { (void)fwrite(txt, 1, (size_t)got, f); (void)fclose(f); }
    int const n = parse(txt, items, MLIB_MAX);
    s_total = n;
    s_done = 0;
    int bad = 0;
    for ( int i = 0; i < n; ++i )
    {
        if ( !have(m, &items[i]) )
        {
            const char *const why = fetch(m, &items[i]);
            if ( why )
            {
                ++bad;
                (void)snprintf(s_err, sizeof(s_err), "%s: %s", items[i].name, why);
                ESP_LOGW(TAG, "%s %s: %s", m, items[i].name, why);
            }
        }
        s_done = i + 1;
    }
    kk_link_send("mlib %s %d/%d%s%s", m, n - bad, n, bad ? " " : "", bad ? s_err : "");
    free(txt);
    free(items);
out:
    if ( s_err[0] ) { ESP_LOGW(TAG, "%s", s_err); }
    s_busy = false;
    vTaskDelete(NULL);
}

bool mlib_sync(const char *mascot)
{
    if ( s_busy ) { return false; }
    (void)snprintf(s_m, sizeof(s_m), "%s", mascot);
    s_busy = true;
    s_done = s_total = 0;
    if ( pdPASS != xTaskCreate(sync_task, "mlib", 8192, NULL, 3, NULL) ) { s_busy = false; return false; }
    return true;
}
