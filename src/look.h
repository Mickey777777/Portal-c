/*
 * look.h - turning the view with the mouse.
 *
 * A terminal tells a program where the pointer is, in whole character cells,
 * and only while it is inside the window.  It cannot hold the pointer the way
 * a game window does, so sooner or later the pointer reaches the edge of the
 * window - and has to go on working there:
 *
 *   - moving the mouse turns the view by as much (look.c eases the cell steps);
 *   - the outer part of the window, on all four sides and in the corners,
 *     keeps the view turning that way: slowly where the band begins, at full
 *     speed in the outermost cell, where a pointer pushed against the edge of
 *     a full-screen window ends up;
 *   - a pointer that left the window is silent, exactly like one that rests,
 *     so a rest turns the view one and a half times round at most.  Any
 *     movement of the mouse starts that allowance again.
 */
#ifndef RIFT_LOOK_H
#define RIFT_LOOK_H

#include "game.h"

enum {
    LOOK_MOVE, /* look by moving the mouse                                  */
    LOOK_STICK /* joystick: where the pointer is sets how fast the view turns */
};

#define LOOK_SENS_N   5
#define LOOK_SENS_DEF 2

typedef struct {
    int mode, sens;     /* settings: LOOK_*, 0 .. LOOK_SENS_N - 1 */
    bool known;         /* a report said where the pointer is */
    int x, y, w, h;     /* that cell, and the size of the window then */
    float dyaw, dpitch; /* mouse movement the view has not caught up with yet */
    bool set_pitch;     /* joystick: the pointer's height is the pitch, to be taken over */
    int quiet;          /* ticks since the last report */
    float coast;        /* how far the resting pointer has turned the view since then */
    bool tired;         /* ... which was as far as it may: move the mouse to go on */
    float steer, tilt;  /* what the pointer's place does to the view right now, -1 .. 1 (HUD arrows) */
} Look;

void  look_reset(Look *L); /* forget the pointer: it moved about unwatched (pause, other window, restart) */
void  look_pointer(Look *L, int x, int y, int w, int h); /* a report: 0-based cell in a w x h window */
void  look_tick(Look *L, float yaw, float pitch, TickInput *in); /* once per simulation tick */
float look_sens(const Look *L); /* turn of the view for a window width of mouse travel, radians */

#endif
