#ifndef PORTAL_LIBRARY_H
#define PORTAL_LIBRARY_H

#include "level.h"
#include "ui.h"

typedef enum { LIB_CAMPAIGN, LIB_CUSTOM, LIB_COOP, LIB_REPLAYS, LIB_RECORDS } LibraryKind;

/* Selected item, populated from the game's own level, room, replay or record. */
typedef struct {
    char title[128], status[128], note[PATH_CAP + 160];
    const char *label[2];
    char value[2][96];
    char feature[32];   /* centrepiece when this item has no level diagram */
    const char *caption;
    bool has_map;
    Level level;
} LibraryCard;

typedef struct {
    LibraryKind kind;
    const char *heading, *column, *empty, *empty_note;
    int cleared; /* campaign progress */
    void (*inspect)(LibraryCard *card, int index, const UiList *list, void *data);
    void *data;
} LibraryPage;

int library_select(UiList *list, const LibraryPage *page);
bool library_load_level(LibraryCard *card, const char *path);

#endif
