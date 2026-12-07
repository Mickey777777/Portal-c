/*
 * level.h - level files (*.lvl): parse, serialise, load, save, list.
 */
#ifndef RIFT_LEVEL_H
#define RIFT_LEVEL_H

#include "game.h"
#include <time.h>

/* Capacity for a serialized level, including metadata and the terminator. */
#define LEVEL_TEXT_CAP ((size_t)(LV_MAX_W + 2) * LV_MAX_H + 1024)

typedef struct {
    char file[128];
    char path[PATH_CAP];
    char name[64];
    time_t mtime;
    long size;
    bool valid;
    bool two; /* co-op chamber: has a start for the second player */
} LevelEntry;

static inline const char *level_hint(const Level *lv, bool gamepad)
{
    return gamepad && lv->pad_hint[0] ? lv->pad_hint : lv->hint;
}

int    level_parse(const char *text, size_t len, Level *lv, char *err, size_t errcap);
size_t level_serialize(const Level *lv, char *buf, size_t cap);
int    level_load(const char *path, Level *lv, char *err, size_t errcap);
int    level_save(const char *path, const Level *lv);
int    level_list(const char *dir, LevelEntry **out);
void   level_blank(Level *lv, int w, int h);
char   level_tile_char(int t);

#endif
