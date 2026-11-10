/*
 * view.h - the first-person picture for terminal mode (software ray caster).
 */
#ifndef RIFT_VIEW_H
#define RIFT_VIEW_H

#include "game.h"

typedef struct { /* the rival in a network race, drawn as a figure */
    bool show;
    float x, y, z, yaw;
} GhostView;

#define VIEW_LEVELS 3 /* detail levels: 0 = everything ... 2 = flat and cheap to send */

extern int   g_view_detail;  /* 0 .. VIEW_LEVELS-1                              */
extern bool  g_view_hd;      /* 24-bit colour with fine shading steps (heavy)   */
extern bool  g_view_motion;  /* drop to the flattest level while the view turns fast */
extern bool  g_view_minimap;
extern float g_view_steer;   /* mouse turning rate, shown as arrows by the crosshair */

/* draws screen rows 1 .. scr_h-2; the caller adds the HUD and flushes */
void   view_render(const Game *g, const GhostView *ghost, int anim);
void   view_size(int *w, int *h);     /* sub-pixel resolution of the last frame */
double view_bench_ms(int *frames);    /* average render time                    */

#endif
