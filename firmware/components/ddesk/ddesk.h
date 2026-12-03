/* SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * @file ddesk.h
 * @brief Dot Desktop inside Kode-watch OS: the desktop and its Wi-Fi stream as an OS app.
 *
 * The OS calls these from its own loop; the desktop runs on a task of its own (render, files,
 * notes) and the stream on the stream task, as in the Dot app. Once started it runs until the
 * watch restarts.
 */
#ifndef DDESK_H_
#define DDESK_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/** @brief Allocate the desktop (800 x 480) and start its tasks. @return whether it runs. */
bool ddesk_start(void);

/** @brief Whether it runs. */
bool ddesk_running(void);

/** @brief What the OS knows about the network; the server starts at the first address. */
void ddesk_net(bool up, const char *ip, const char *ssid, int rssi);

/** @brief The battery, for the taskbar. */
void ddesk_battery(int pct, bool charging);

/** @brief The watch's glass as a touchpad: move the cursor by (dx, dy). */
void ddesk_move(int dx, int dy);

/** @brief A tap: press and release the mouse button. */
void ddesk_click(void);

/** @brief The desktop scaled down for the watch's glass; NULL until there is one. */
const uint16_t *ddesk_thumb(int *w, int *h);

/**
 * @brief The hub link, for viewers away from the watch's Wi-Fi (hub.example.com/oud/desk).
 * @param send_bin  Sends one binary message to the hub.
 * @param send_line Sends one text line to the hub.
 */
void ddesk_set_link(bool (*send_bin)(const void *data, size_t len), void (*send_line)(const char *line));

/** @brief A "desk ..." line from the hub, without the "desk ": "new", "none" or a viewer's input. */
void ddesk_hub_line(const char *line);

/** @brief Viewers, frames and kilobytes a second. */
void ddesk_stats(int *viewers, int *fps, int *kbps);

#endif /* DDESK_H_ */
