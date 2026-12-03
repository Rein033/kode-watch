/* SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * @file kody.c
 * @brief Kody's player: see kody.h and tools/kodyframes.py for the blob.
 */
#include "esp_attr.h"
#include "kody.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kk.h"

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "miniz.h"
/* The inflater's state is ~11 KB: kept here, never on a task's stack. */
static tinfl_decompressor s_inf;   /* internal: inflated every frame, PSRAM is too slow */
static size_t inflate_to(void *out, size_t cap, const void *src, size_t len)
{
    size_t in_len = len, out_len = cap;
    tinfl_init(&s_inf);
    tinfl_status const st = tinfl_decompress(&s_inf, (const mz_uint8 *)src, &in_len, (mz_uint8 *)out, (mz_uint8 *)out,
                                             &out_len, TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    return (TINFL_STATUS_DONE == st) ? out_len : 0;
}
#define BIG_ALLOC(n) heap_caps_malloc((n), MALLOC_CAP_SPIRAM)
#define KLOG(...) ESP_LOGW("kody", __VA_ARGS__)
#else
#define KLOG(...) ((void)0)
#include <zlib.h>
static size_t inflate_to(void *out, size_t cap, const void *src, size_t len)
{
    uLongf n = cap;
    return (Z_OK == uncompress(out, &n, src, len)) ? n : 0;
}
#define BIG_ALLOC(n) malloc(n)
#endif

typedef struct {
    uint16_t n, fps;
    uint32_t first;
} scene_t;

#define NSCENES 6               /* per world, in kody_scene_t's order */
#define MAXWORLDS 12
static const uint8_t *s_blob;
static const uint32_t *s_offs;
static scene_t s_sc[NSCENES * MAXWORLDS];
static char s_wname[MAXWORLDS][17];
static int s_nworlds, s_world;
static uint16_t *s_pic;        /* Kody's picture, kept between frames: rows may repeat */
static uint8_t *s_raw;         /* one frame, inflated */
#define RAW_CAP (KODY_H * (2 + 4 * 64) + 64 * 1024)
static kody_scene_t s_cur = KODY_LOOP;
static int s_frame = -1;
static uint32_t s_t0;
static bool s_ok;
static const char *s_why = "not started";
static int s_fail_count;
/* one animation from the card (the mascots' library, mlib.h): a KODZ file with one scene, in PSRAM */
static uint8_t *s_xbuf;
static size_t s_xcap;
static const uint8_t *s_xoffs;     /* its offsets table (read with rd32: may be unaligned) */
static scene_t s_xsc;
static bool s_xon, s_xloop;
const char *kody_status(void) { return (s_ok && (0 == s_fail_count)) ? "ok" : (s_ok ? "inflate failed" : s_why); }

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24)); }

bool kody_init(const uint8_t *blob)
{
#ifdef ESP_PLATFORM
    if ( NULL == blob )
    {
        const esp_partition_t *const part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x42, "kody");
        const void *map = NULL;
        esp_partition_mmap_handle_t h;
        if ( NULL == part ) { KLOG("no kody partition"); s_why = "no partition"; }
        else
        {
            esp_err_t const e = esp_partition_mmap(part, 0, part->size, ESP_PARTITION_MMAP_DATA, &map, &h);
            KLOG("partition at 0x%lx, %lu bytes, mmap %s", (unsigned long)part->address, (unsigned long)part->size, esp_err_to_name(e));
            if ( ESP_OK == e ) { blob = map; }
            else { s_why = "mmap failed"; }
        }
    }
#else
    if ( (NULL == blob) && getenv("KODY_BLOB") )
    {
        /* the host render: the blob from a file */
        FILE *const f = fopen(getenv("KODY_BLOB"), "rb");
        if ( f )
        {
            (void)fseek(f, 0, SEEK_END);
            long const n = ftell(f);
            (void)fseek(f, 0, SEEK_SET);
            uint8_t *const m = malloc((size_t)n);
            if ( m && (fread(m, 1, (size_t)n, f) == (size_t)n) ) { blob = m; }
            (void)fclose(f);
        }
    }
#endif
    if ( NULL == blob ) { return false; }
    uint16_t const nsc = (0 == memcmp(blob, "KODZ", 4)) ? rd16(blob + 4) : 0;
    if ( (nsc < NSCENES) || (0 != (nsc % NSCENES)) || (nsc > NSCENES * MAXWORLDS) )
    {
        KLOG("no Kody frames in the partition (starts %02x %02x %02x %02x)", blob[0], blob[1], blob[2], blob[3]);
        s_why = "partition empty";
        return false;
    }
    const uint8_t *p = blob + 6;
    s_nworlds = nsc / NSCENES;
    for ( int i = 0; i < nsc; ++i, p += 24 )
    {
        if ( 0 == (i % NSCENES) ) { memcpy(s_wname[i / NSCENES], p, 16); s_wname[i / NSCENES][16] = '\0'; }
        s_sc[i].n = rd16(p + 16);
        s_sc[i].fps = rd16(p + 18);
        s_sc[i].first = rd32(p + 20);
    }
    s_offs = (const uint32_t *)(p + 4);
    s_blob = blob;
    s_pic = BIG_ALLOC((size_t)KODY_W * KODY_H * 2);
    s_raw = BIG_ALLOC(RAW_CAP);
    s_ok = (NULL != s_pic) && (NULL != s_raw);
    if ( !s_ok ) { s_why = "no memory"; }
    KLOG("ready: %s, %d worlds, loop %u frames at %u fps", s_ok ? "yes" : "no memory", s_nworlds, s_sc[0].n, s_sc[0].fps);
    if ( s_ok ) { memset(s_pic, 0, (size_t)KODY_W * KODY_H * 2); }
    return s_ok;
}

bool kody_ready(void) { return s_ok; }

int kody_worlds(void) { return s_nworlds; }
const char *kody_world(void) { return s_ok ? s_wname[s_world] : "-"; }

static int world_index(const char *name)
{
    for ( int i = 0; i < s_nworlds; ++i ) { if ( 0 == strcmp(s_wname[i], name) ) { return i; } }
    return -1;
}

static bool s_hammie;          /* the mascot is Hammie */
static int s_last_hour = -1;

bool kody_has_hammie(void) { return s_ok && (world_index("hammie") >= 0); }

static void enter_world(int next)
{
    if ( (next != s_world) && s_xon ) { s_world = next; return; }   /* a file plays: keep it */
    if ( next != s_world )
    {
        s_world = next;
        s_cur = KODY_WAKE;      /* a new world comes in with its own wake-up */
        s_frame = -1;
        s_t0 = kk_ms();
    }
}

void kody_set_mascot(bool hammie)
{
    if ( hammie == s_hammie ) { return; }
    s_hammie = hammie;
    s_last_hour = -1;           /* pick again at the next tick */
    if ( !s_ok ) { return; }
    int const hw = world_index("hammie");
    if ( hammie && (hw >= 0) ) { enter_world(hw); }
    else if ( !hammie && (s_world == hw) ) { enter_world(0); }
}

void kody_set_hour(int h)
{
    /* kodeOS's scenes of the hour (kgui_ao.c): one at random among those this
     * blob has, the same until the hour turns; the first world otherwise.
     * Hammie has one world of his own, whatever the hour. */
    if ( !s_ok || (h == s_last_hour) ) { return; }
    if ( s_hammie && (world_index("hammie") >= 0) )
    {
        s_last_hour = h;
        enter_world(world_index("hammie"));
        return;
    }
    if ( h < 0 ) { return; }
    s_last_hour = h;
    static const char *const MORNING[] = { "desayuno", "tren", "parque" };
    static const char *const MIDDAY[] = { "tren", "parque" };
    static const char *const AFTERNOON[] = { "taller", "parque", "tren" };
    static const char *const EVENING[] = { "playa", "azotea", "camping" };
    static const char *const NIGHT[] = { "madrugada", "camping", "azotea" };
    const char *const *list = NIGHT;
    int n = 3;
    if ( (h >= 7) && (h < 10) ) { list = MORNING; }
    else if ( (h >= 10) && (h < 16) ) { list = MIDDAY; n = 2; }
    else if ( (h >= 16) && (h < 20) ) { list = AFTERNOON; }
    else if ( (h >= 20) && (h < 22) ) { list = EVENING; }
    int pool[3], k = 0;
    for ( int i = 0; i < n; ++i )
    {
        int const w = world_index(list[i]);
        if ( w >= 0 ) { pool[k++] = w; }
    }
    int const next = (k > 0) ? pool[kk_rand(k)] : 0;
    enter_world(next);
}

void kody_play(kody_scene_t s)
{
    if ( !s_ok ) { return; }
    if ( s_xon ) { s_xon = false; s_cur = (kody_scene_t)-1; }
    if ( s == s_cur ) { return; }
    s_cur = s;
    s_frame = -1;
    s_t0 = kk_ms();
}


static void decode_from(const uint8_t *blob, uint32_t a, uint32_t b, uint32_t idx);

static void decode(uint32_t idx) { decode_from(s_blob, s_offs[idx], s_offs[idx + 1], idx); }

static void decode_from(const uint8_t *blob, uint32_t a, uint32_t b, uint32_t idx)
{
    size_t const n = inflate_to(s_raw, RAW_CAP, blob + a, b - a);
    if ( 0 == n )
    {
        if ( s_fail_count++ < 3 ) { KLOG("frame %lu does not inflate (%lu bytes at 0x%lx)", (unsigned long)idx, (unsigned long)(b - a), (unsigned long)a); }
        return;
    }
    const uint8_t *p = s_raw, *const end = s_raw + n;
    for ( int y = 0; (y < KODY_H) && (p + 2 <= end); ++y )
    {
        uint16_t const runs = rd16(p);
        p += 2;
        if ( 0xFFFF == runs ) { continue; }
        uint16_t *row = &s_pic[y * KODY_W];
        int x = 0;
        for ( uint16_t r = 0; (r < runs) && (p + 4 <= end); ++r, p += 4 )
        {
            int cnt = rd16(p);
            uint16_t const c = rd16(p + 2);
            if ( x + cnt > KODY_W ) { cnt = KODY_W - x; }
            for ( int k = 0; k < cnt; ++k ) { row[x + k] = c; }
            x += cnt;
        }
    }
}

/* Bring the picture up to @p now (shared by the full and the half-size draw). */
static void advance(uint32_t now)
{
    if ( s_xon )
    {
        if ( s_frame < 0 ) { s_t0 = now; }
        int f = (int)(((now - s_t0) * s_xsc.fps) / 1000U);
        if ( f >= s_xsc.n )
        {
            if ( s_xloop ) { f %= s_xsc.n; }
            else
            {
                s_xon = false;            /* done: back to the mascot's own loop */
                s_cur = KODY_LOOP;
                s_frame = -1;
            }
        }
        if ( s_xon )
        {
            int from = (s_frame < 0 || f < s_frame) ? 0 : s_frame + 1;
            for ( int i = from; i <= f; ++i )
            {
                uint32_t const k = s_xsc.first + (uint32_t)i;
                decode_from(s_xbuf, rd32(s_xoffs + 4 * k), rd32(s_xoffs + 4 * (k + 1)), k);
            }
            s_frame = f;
            return;
        }
    }
    if ( s_frame < 0 ) { s_t0 = now; }
    scene_t const *sc = &s_sc[s_world * NSCENES + s_cur];
    int f = (int)(((now - s_t0) * sc->fps) / 1000U);
    if ( f >= sc->n )
    {
        if ( KODY_LOOP == s_cur ) { f %= sc->n; }
        else
        {
            s_cur = KODY_LOOP;
            s_t0 = now;
            s_frame = -1;
            f = 0;
            sc = &s_sc[s_world * NSCENES + KODY_LOOP];
        }
    }
    /* Frames build on the ones before: walk from the last one shown (or the scene's start). */
    int from = (s_frame < 0 || f < s_frame) ? 0 : s_frame + 1;
    for ( int i = from; i <= f; ++i ) { decode(sc->first + (uint32_t)i); }
    s_frame = f;
}

void kody_draw(uint16_t *fb, int y0, uint32_t now)
{
    if ( !s_ok ) { return; }
    advance(now);
    for ( int y = 0; y < KODY_H; ++y )
    {
        int const yy = y0 + y;
        if ( (yy < 0) || (yy >= KK_H) ) { continue; }
        memcpy(&fb[yy * KK_W], &s_pic[y * KODY_W], KODY_W * 2);
    }
}

void kody_draw_half(uint16_t *fb, int x0, int y0, uint32_t now)
{
    if ( !s_ok ) { return; }
    advance(now);
    /* 2 x 2 average, in RGB565 channels; black stays black so it sits on the page */
    for ( int y = 0; y < KODY_H / 2; ++y )
    {
        int const yy = y0 + y;
        if ( (yy < 0) || (yy >= KK_H) ) { continue; }
        const uint16_t *a = &s_pic[(2 * y) * KODY_W], *b = a + KODY_W;
        uint16_t *o = &fb[yy * KK_W];
        for ( int x = 0; x < KODY_W / 2; ++x )
        {
            int const xx = x0 + x;
            if ( (xx < 0) || (xx >= KK_W) ) { continue; }
            uint16_t const p0 = a[2 * x], p1 = a[2 * x + 1], p2 = b[2 * x], p3 = b[2 * x + 1];
            unsigned const r = ((p0 >> 11) + (p1 >> 11) + (p2 >> 11) + (p3 >> 11)) >> 2;
            unsigned const g = (((p0 >> 5) & 63) + ((p1 >> 5) & 63) + ((p2 >> 5) & 63) + ((p3 >> 5) & 63)) >> 2;
            unsigned const bl = ((p0 & 31) + (p1 & 31) + (p2 & 31) + (p3 & 31)) >> 2;
            o[xx] = (uint16_t)((r << 11) | (g << 5) | bl);
        }
    }
}

bool kody_play_file(const char *path, bool loop)
{
    if ( !s_ok ) { return false; }
    FILE *const f = fopen(path, "rb");
    if ( NULL == f ) { return false; }
    (void)fseek(f, 0, SEEK_END);
    long const n = ftell(f);
    (void)fseek(f, 0, SEEK_SET);
    bool ok = (n > 40) && (n < 4L * 1024L * 1024L);
    if ( ok && ((size_t)n > s_xcap) )
    {
        s_xon = false;
        free(s_xbuf);
        s_xbuf = BIG_ALLOC((size_t)n);
        s_xcap = s_xbuf ? (size_t)n : 0;
        ok = (NULL != s_xbuf);
    }
    if ( ok ) { s_xon = false; ok = (fread(s_xbuf, 1, (size_t)n, f) == (size_t)n); }
    (void)fclose(f);
    if ( !ok ) { KLOG("file %s: cannot load", path); return false; }
    uint16_t const nsc = (0 == memcmp(s_xbuf, "KODZ", 4)) ? rd16(s_xbuf + 4) : 0;
    if ( nsc < 1 ) { KLOG("file %s: not KODZ", path); return false; }
    const uint8_t *p = s_xbuf + 6;
    s_xsc.n = rd16(p + 16);
    s_xsc.fps = rd16(p + 18);
    s_xsc.first = rd32(p + 20);
    s_xoffs = s_xbuf + 6 + 24 * nsc + 4;
    if ( (0 == s_xsc.n) || (0 == s_xsc.fps) ) { return false; }
    s_xon = true;
    s_xloop = loop;
    s_frame = -1;
    s_t0 = kk_ms();
    return true;
}

void kody_stop_file(void)
{
    if ( !s_xon ) { return; }
    s_xon = false;
    s_cur = KODY_LOOP;
    s_frame = -1;
}

bool kody_file_playing(void) { return s_xon; }
