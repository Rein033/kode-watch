/* SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * @file ble.h
 * @brief The iPhone over Bluetooth LE: notifications (ANCS), music (AMS), time (CTS).
 *
 * The watch advertises as "Kode Watch" and solicits ANCS, so iOS lists it under
 * Settings > Bluetooth. Pairing is a numeric comparison: the code shows on both
 * the watch and the iPhone, and the watch asks before it accepts.
 *
 * ble_recv() hands the OS lines in its own words:
 *   bnote <uid> <app>|<title>|<message>   a new notification
 *   bcall <uid> <caller>                  an incoming call
 *   bnrm <uid>                            the notification or call is gone
 *   btime <local-epoch>                   the iPhone's local time
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool ready;            /* the stack is up and advertising or connected */
    bool connected;
    bool secure;           /* encrypted and bonded */
    bool bonded_any;       /* a phone is remembered */
    bool ancs, ams, cts;   /* services found on the phone */
    char peer[32];         /* the phone's name, when read */
    bool numcmp_pending;   /* the watch asks: does this code match the iPhone? */
    bool passkey_show;     /* legacy pairing: type numcmp on the iPhone */
    uint32_t numcmp;
    int playing;           /* -1 unknown, 0 paused, 1 playing */
    char title[48];
    char artist[48];
} ble_status_t;

enum { BLE_MUSIC_PLAY = 0, BLE_MUSIC_PAUSE = 1, BLE_MUSIC_TOGGLE = 2, BLE_MUSIC_NEXT = 3,
       BLE_MUSIC_PREV = 4, BLE_MUSIC_VOL_UP = 5, BLE_MUSIC_VOL_DOWN = 6 };

void ble_init(void);
bool ble_recv(char *buf, int cap);
void ble_status(ble_status_t *st);
void ble_pair_answer(bool yes);
void ble_music(int cmd);
void ble_notif_action(uint32_t uid, bool positive);
void ble_forget(void);
/** @brief Bluetooth off until the next start (frees internal RAM, e.g. for an update's TLS). */
void ble_stop(void);

/* ---- Posing as a Kode Dot -------------------------------------------------
 * On, the watch advertises the way a Kode Dot does (its console service's
 * UUID, a serial "KODE..." as the name) and answers the Dot's BLE console
 * (ping, info, bat_info, ...), so Kode's own phone app finds it and connects.
 * Off, it is the "Kode Watch" the iPhone knows. */
void ble_dot_mode(bool on);
bool ble_dot_mode_get(void);
/** @brief The battery the console reports: percent (-1 unknown), charging, USB power. */
void ble_dot_set_power(int pct, bool charging, bool vbus);
/** @brief What the console has seen: the serial it shows, commands answered, the last one, whether a client listens. */
void ble_dot_status(char *serial, int scap, unsigned *cmds, char *last, int lcap, bool *listening);
/** @brief What the console reports of the watch: Wi-Fi, brightness (10..100), sound on. */
void ble_dot_set_state(bool wifi_up, const char *ssid, const char *ip, int bright, bool sound_on);
/** @brief The watch's apps, for `app_list` (pointers kept: static strings). */
void ble_dot_set_apps(const char *const *names, int n);

/** @brief A line off the USB cable: in Dot mode a Kode console command is answered on the cable.
 *  @return true when it was one (the caller drops it), false for anything else. */
bool ble_dot_serial_line(const char *line);

/** @brief Raw bytes off the cable while an install streams in. @return bytes taken (0: none). */
int ble_dot_serial_raw(const uint8_t *d, int n);

/** @brief The hub Store's watch apps (id, name), so install can put on a Dot app's watch build. */
void ble_dot_set_store(const char (*ids)[24], const char (*names)[24], int n);

/** Google Find Hub beacon: "findhub ..." lines; true when the line was one (answer in out). */
bool fhn_line(const char *line, char *out, size_t cap);
