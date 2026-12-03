/* SPDX-License-Identifier: GPL-3.0-or-later */
/**
 * @file mlib.h
 * @brief The mascots' animation library on the microSD: /sdcard/mascot/<m>/<name>.kz, one
 *        KODZ scene a file (tools/mkkz.py), m = "hammie" or "kody". The hub lists them in
 *        <base><m>/index.txt, one a line:  name|label|size|sha256|loop|category
 *        mlib_sync() fetches the list and downloads what the card lacks (sha checked).
 */
#ifndef MLIB_H_
#define MLIB_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MLIB_MAX 96

typedef struct {
    char name[24];
    char label[28];
    char cat[12];
    char sha[65];
    uint32_t size;
    bool loop;
    bool have;      /* on the card and checked */
} mlib_item_t;

/** @brief Fetch @p mascot's list and download what is missing, in the background. */
bool mlib_sync(const char *mascot);
/** @brief true while a sync runs; @p done / @p total files so far. */
bool mlib_busy(int *done, int *total);
/** @brief The last problem, "" when there is none. */
const char *mlib_error(void);
/** @brief @p mascot's library as the card knows it (its copy of index.txt); returns how many. */
int mlib_list(const char *mascot, mlib_item_t *out, int max);
/** @brief Path of @p name's file on the card; false when it is not there. */
bool mlib_path(const char *mascot, const char *name, char *out, size_t cap);

#endif /* MLIB_H_ */
