/*
 * look.c - turning the view with the mouse (see look.h for the idea).
 *
 * No terminal and no clock in here: the game loop passes in the pointer
 * reports and calls look_tick() once per simulation tick, and the tests in
 * tests/simtest.c do the same.
 */
#include "look.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define YAW_SPAN   4.5f /* a window width of mouse travel turns the view this far (about 260 degrees) ... */
#define PITCH_SPAN 2.2f /* ... and a window height tilts it this far, at the middle sensitivity */
#define EDGE_TURN  3.2f /* rad/s in the outermost cell: as fast as the turn keys */
#define EDGE_LOOK  1.8f
#define STICK_TURN 3.4f /* rad/s with the joystick pointer at the side of the window */
#define STICK_DEAD 0.12f
#define COAST_MAX  (3.0f * (float)M_PI) /* a resting pointer turns the view one and a half times round */
#define AWAY_TICKS 15    /* silent this long in the outermost cells: the pointer may have been outside */
#define EASE       0.5f  /* share of the outstanding movement shown per tick */
#define SNAP       0.003f

static const float SENS[LOOK_SENS_N] = { 0.5f, 0.7f, 1.0f, 1.4f, 2.0f };

/* how many cells at each side of the window keep the view turning */
static int band_x(int w)
{
    int b = w / 10;
    return b < 3 ? 3 : b > 28 ? 28 : b;
}

static int band_y(int h)
{
    int b = h / 8;
    return b < 2 ? 2 : b > 8 ? 8 : b;
}

/* How hard place p of 0 .. n-1 pushes towards the nearer end: 0 outside the
 * band, hardly anything where it begins, -1 / +1 in the outermost cell. */
static float edge(int p, int n, int band)
{
    int d = p < n - 1 - p ? p : n - 1 - p;
    if (d >= band)
        return 0.0f;
    float t = 1.0f - (float)d / (float)band;
    t *= sqrtf(t);
    return p * 2 < n ? -t : t;
}

void look_reset(Look *L)
{
    L->known = L->set_pitch = L->tired = false;
    L->dyaw = L->dpitch = L->coast = L->steer = L->tilt = 0.0f;
    L->quiet = 0;
}

float look_sens(const Look *L)
{
    return SENS[L->sens < 0 ? 0 : L->sens >= LOOK_SENS_N ? LOOK_SENS_N - 1 : L->sens] * YAW_SPAN;
}

void look_pointer(Look *L, int x, int y, int w, int h)
{
    if (w < 2 || h < 2)
        return;
    x = x < 0 ? 0 : x >= w ? w - 1 : x;
    y = y < 0 ? 0 : y >= h ? h - 1 : y;
    if (L->known && L->w == w && L->h == h && L->mode == LOOK_MOVE) {
        int dx = x - L->x, dy = y - L->y;
        /* Was the pointer outside the window in between?  It was if it sat in
         * the outermost cells for a while (it left, and is back), or if it
         * skipped a good part of the window from near an edge (it left fast and
         * came back somewhere else).  Then the new place says nothing about
         * how the mouse moved: take it as the new starting point. */
        bool rim = L->x == 0 || L->y == 0 || L->x == w - 1 || L->y == h - 1;
        bool side = edge(L->x, w, band_x(w)) != 0.0f || edge(L->y, h, band_y(h)) != 0.0f;
        if ((rim && L->quiet >= AWAY_TICKS) || (side && (abs(dx) > w / 3 || abs(dy) > h / 2)))
            dx = dy = 0;
        float s = look_sens(L) / YAW_SPAN;
        L->dyaw += (float)dx * s * YAW_SPAN / (float)w;
        L->dpitch -= (float)dy * s * PITCH_SPAN / (float)h;
    }
    if (L->mode == LOOK_STICK)
        L->set_pitch = true;
    L->known = true;
    L->x = x;
    L->y = y;
    L->w = w;
    L->h = h;
    L->quiet = 0;
    L->coast = 0.0f;
    L->tired = false;
}

void look_tick(Look *L, float yaw, float pitch, TickInput *in)
{
    L->steer = L->tilt = 0.0f;
    if (!L->known)
        return;
    if (L->quiet < INT_MAX)
        L->quiet++;

    /* what the place of the pointer does, whether the mouse moves or not */
    if (!L->tired) {
        if (L->mode == LOOK_MOVE) {
            L->steer = edge(L->x, L->w, band_x(L->w));
            L->tilt = -edge(L->y, L->h, band_y(L->h)); /* the top of the window looks up */
        } else {
            float off = ((float)L->x + 0.5f - (float)L->w * 0.5f) / ((float)L->w * 0.5f);
            float far = fminf(fabsf(off), 0.95f);
            if (far > STICK_DEAD)
                L->steer = copysignf(powf((far - STICK_DEAD) / (0.95f - STICK_DEAD), 1.4f), off);
        }
    }
    float turn = L->steer * (L->mode == LOOK_MOVE ? EDGE_TURN : STICK_TURN) / (float)TICK_HZ;
    float look = L->tilt * EDGE_LOOK / (float)TICK_HZ;
    L->coast += fabsf(turn);
    if (L->coast > COAST_MAX) { /* nobody may be holding that mouse: see look.h */
        L->tired = true;
        L->steer = L->tilt = turn = look = 0.0f;
    }

    if (L->set_pitch) { /* joystick: the height of the pointer is where you look */
        float off = ((float)L->y + 0.5f - (float)L->h * 0.5f) / ((float)L->h * 0.42f);
        L->dpitch = fminf(fmaxf(-off, -1.0f), 1.0f) * PITCH_MAX - pitch;
        L->set_pitch = false;
    }

    /* the pointer moves in whole cells: show its movement over a few ticks */
    float ey = fabsf(L->dyaw) < SNAP ? L->dyaw : L->dyaw * EASE;
    float ep = fabsf(L->dpitch) < SNAP ? L->dpitch : L->dpitch * EASE;
    L->dyaw -= ey;
    L->dpitch -= ep;

    float a = ey + turn, p = pitch + ep + look;
    if (p > PITCH_MAX || p < -PITCH_MAX) { /* as far as the view tilts: the rest of that movement is gone */
        p = p > 0.0f ? PITCH_MAX : -PITCH_MAX;
        if ((L->dpitch > 0.0f) == (p > 0.0f))
            L->dpitch = 0.0f;
        L->tilt = 0.0f;
    }
    if (a == 0.0f && p == pitch)
        return;
    in->has_aim = true;
    in->aim = yaw + a;
    in->pitch = p;
}
