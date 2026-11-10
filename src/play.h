/*
 * play.h - the in-game loop (normal play, editor test, replay, co-op).
 */
#ifndef RIFT_PLAY_H
#define RIFT_PLAY_H

#include "game.h"
#include "net.h"
#include "replay.h"

typedef enum { PM_NORMAL, PM_TEST, PM_REPLAY, PM_COOP } PlayMode;
typedef enum { PR_MENU, PR_NEXT } PlayResult; /* co-op: PR_NEXT = on to the next chamber together */

typedef struct {
    const Level *lv;
    const char *level_id; /* records / replay key, NULL = not recorded */
    PlayMode mode;
    Replay *replay;       /* PM_REPLAY */
    Net *net;             /* PM_COOP   */
    uint8_t *round;       /* PM_COOP: in: the round this chamber starts as; out: the last one played */
    int index, total;     /* PM_COOP: chamber index of total */
    bool has_next;
} PlayOpts;

PlayResult play_level(const PlayOpts *o);
void       play_help(void);

#endif
