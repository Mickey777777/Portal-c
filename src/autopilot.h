/* autopilot.h - scripted input for end-to-end game tests. */
#ifndef RIFT_AUTOPILOT_H
#define RIFT_AUTOPILOT_H

#include "game.h"

typedef struct {
    bool active, first, fresh, restarted;
    char buf[1536], *save;
    char op;
    float a, b;
    int left, won_ticks, chamber;
} Autopilot;

void auto_begin(Autopilot *ap, int chamber);
void auto_log(const char *fmt, ...);
void auto_step(Autopilot *ap, const Game *g, TickInput *in, bool *restart);

#endif
