/*
 * play.h - the in-game loop (normal play, editor test, replay, network race).
 */
#ifndef RIFT_PLAY_H
#define RIFT_PLAY_H

#include "game.h"
#include "net.h"
#include "replay.h"

typedef enum { PM_NORMAL, PM_TEST, PM_REPLAY, PM_RACE } PlayMode;
typedef enum { PR_MENU, PR_NEXT } PlayResult;

typedef struct {
    const Level *lv;
    const char *level_id; /* records / replay key, NULL = not recorded */
    PlayMode mode;
    Replay *replay;       /* PM_REPLAY */
    Net *net;             /* PM_RACE   */
    bool has_next;
} PlayOpts;

PlayResult play_level(const PlayOpts *o);
void       play_help(void);

#endif
