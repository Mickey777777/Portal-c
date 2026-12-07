/*
 * game.c - deterministic fixed-step first-person simulation (60 ticks/s).
 *
 * The player is a circle (radius PLAYER_R) sliding through a tile grid with
 * axis-separated collision.  A wall face that carries a linked rift does not
 * block: once the player's centre crosses that face it is carried to the
 * partner rift, and its position, velocity and view direction are rotated by
 * the angle between the two faces - so momentum is conserved ("fling").
 *
 * Rifts on floors and ceilings: over a linked one the floor (ceiling) does not
 * hold the player, who sinks (rises) into it, is drawn to its middle and goes
 * through once the eye crosses it.  The turn from one rift to the other is
 * then one in three dimensions, so the speed of a fall becomes the speed of
 * a flight out of a wall.  Out of a wall, such a flight leaves a little
 * upwards (LIFT): walls are low, and without it a fall could only ever carry
 * you a few cells, however fast it was.
 *
 * Nothing here depends on time or randomness: the same level + the same
 * per-tick input always gives the same run (replays rely on this).
 */
#include "game.h"

#include <math.h>
#include <string.h>

#define DT        (1.0f / TICK_HZ)
#define WALK      3.8f
#define SPRINT    1.6f
#define ACCEL     48.0f
#define FRICTION  26.0f
#define AIR_ACCEL 5.0f
#define TURN      3.2f
#define LOOK      1.8f
#define GRAV      11.0f
#define JUMP_V    4.4f
#define PAD_V     5.0f
#define PAD_H     10.0f
#define PAD_UP_V  12.0f  /* the pad that throws you straight up */
#define VZ_MAX    18.0f  /* falling never gets faster than this */
#define Z_MAX     (WALL_H - 0.8f)
#define HOLD_DIST 0.6f
#define RIFT_CATCH 0.34f /* a floor / ceiling rift takes you when your centre is this close to its middle */
#define FUNNEL    0.05f  /* ... and draws you to its middle by this much per tick */
#define LIFT_C    0.940f /* out of a wall after a floor / ceiling rift: the flight */
#define LIFT_S    0.342f /* leaves 20 degrees upwards                               */

/* ---- tiles ------------------------------------------------------------- */

int game_tile(const Game *g, int x, int y)
{
    if (x < 0 || y < 0 || x >= g->lv.w || y >= g->lv.h)
        return T_METAL;
    return g->t[y][x];
}

bool game_blocks_view(const Game *g, int t)
{
    int d = tile_door(t);
    return t == T_WALL || t == T_METAL || t == T_EXIT || (d >= 0 && !g->open[d]);
}

bool game_solid(const Game *g, int x, int y)
{
    int t = game_tile(g, x, y);
    return t == T_MESH || game_blocks_view(g, t);
}

int game_door_mask(const Game *g)
{
    int m = 0;
    for (int c = 0; c < NCHAN; c++)
        m |= g->open[c] ? 1 << c : 0;
    return m;
}

/* ---- rift geometry ------------------------------------------------------ */

bool game_linked(const Game *g, int k)
{
    return g->p[k].on && g->p[k ^ 1].on;
}

bool game_any_link(const Game *g)
{
    return game_linked(g, 0) || game_linked(g, 2);
}

int game_portal_face(const Game *g, int x, int y, int nx, int ny)
{
    for (int k = 0; k < MAX_PORTALS; k++) {
        const Portal *p = &g->p[k];
        if (p->on && !p->cube && p->x == x && p->y == y && p->nx == nx && p->ny == ny)
            return k;
    }
    return -1;
}

/* the perspective cube a rift is on, or NULL */
static const Cube *rift_cube(const Game *g, const Portal *p)
{
    return p->cube > 0 && p->cube <= g->ncube ? &g->cube[p->cube - 1] : NULL;
}

void game_face_center(const Portal *p, float *cx, float *cy)
{
    *cx = (float)p->x + 0.5f + 0.5f * (float)p->nx;
    *cy = (float)p->y + 0.5f + 0.5f * (float)p->ny;
}

/* Signed distance from the face and distance along its horizontal axis. */
static void portal_local(const Portal *p, float x, float y, float *s, float *u)
{
    float fx, fy;
    game_face_center(p, &fx, &fy);
    *s = (x - fx) * (float)p->nx + (y - fy) * (float)p->ny;
    *u = (x - fx) * (float)-p->ny + (y - fy) * (float)p->nx;
}

/* rotation that maps "into rift `from`" (-n_from) onto "out of the other" (+n_to) */
static void portal_rot(const Game *g, int from, float *c, float *s)
{
    const Portal *a = &g->p[from], *b = &g->p[from ^ 1];
    float ax = (float)-a->nx, ay = (float)-a->ny;
    *c = ax * (float)b->nx + ay * (float)b->ny;
    *s = ax * (float)b->ny - ay * (float)b->nx;
}

float game_portal_angle(const Game *g, int from)
{
    float c, s;
    portal_rot(g, from, &c, &s);
    return atan2f(s, c);
}

void game_portal_xform(const Game *g, int from, float *x, float *y, float *dx, float *dy)
{
    float c, s, ax, ay, bx, by;
    portal_rot(g, from, &c, &s);
    game_face_center(&g->p[from], &ax, &ay);
    game_face_center(&g->p[from ^ 1], &bx, &by);
    float rx = *x - ax, ry = *y - ay;
    *x = bx + c * rx - s * ry;
    *y = by + s * rx + c * ry;
    if (dx && dy) {
        float vx = *dx, vy = *dy;
        *dx = c * vx - s * vy;
        *dy = s * vx + c * vy;
    }
}

void game_rift_frame(const Game *g, const Portal *p, float c[3], float n[3], float up[3], float right[3])
{
    const Cube *q = rift_cube(g, p);
    if (q) { /* on a side of a cube: in the middle of that side, wherever the cube is right now */
        float r = game_cube_r(q), co = cosf(q->rot), si = sinf(q->rot);
        n[0] = (float)p->nx * co - (float)p->ny * si;
        n[1] = (float)p->nx * si + (float)p->ny * co;
        n[2] = 0.0f;
        c[0] = q->x + n[0] * r;
        c[1] = q->y + n[1] * r;
        c[2] = q->z + r;
        up[0] = up[1] = 0.0f;
    } else if (p->nz) { /* lies on the floor (nz = 1) or the ceiling (nz = -1) of its cell */
        c[0] = (float)p->x + 0.5f;
        c[1] = (float)p->y + 0.5f;
        c[2] = p->nz > 0 ? 0.0f : WALL_H;
        n[0] = n[1] = 0.0f;
        n[2] = (float)p->nz;
        up[0] = (float)p->ux;
        up[1] = (float)p->uy;
    } else {
        game_face_center(p, &c[0], &c[1]);
        c[2] = RIFT_ZC;
        n[0] = (float)p->nx;
        n[1] = (float)p->ny;
        n[2] = 0.0f;
        up[0] = up[1] = 0.0f;
    }
    up[2] = p->nz ? 0.0f : 1.0f;
    right[0] = up[1] * n[2] - up[2] * n[1];
    right[1] = up[2] * n[0] - up[0] * n[2];
    right[2] = up[0] * n[1] - up[1] * n[0];
}

/* Into one rift, out of the other: what goes in along -n comes out along +n,
 * the tops are matched, and left and right swap like in a mirror turned
 * round (a rotation: nothing is ever mirrored). */
static void rift_map(const float na[3], const float ua[3], const float ra[3], const float nb[3], const float ub[3],
                     const float rb[3], float v[3])
{
    float ln = v[0] * na[0] + v[1] * na[1] + v[2] * na[2];
    float lu = v[0] * ua[0] + v[1] * ua[1] + v[2] * ua[2];
    float lr = v[0] * ra[0] + v[1] * ra[1] + v[2] * ra[2];
    for (int i = 0; i < 3; i++)
        v[i] = -ln * nb[i] + lu * ub[i] - lr * rb[i];
}

void game_portal_xform3(const Game *g, int from, float p[3], float d[3])
{
    float ca[3], na[3], ua[3], ra[3], cb[3], nb[3], ub[3], rb[3];
    game_rift_frame(g, &g->p[from], ca, na, ua, ra);
    game_rift_frame(g, &g->p[from ^ 1], cb, nb, ub, rb);
    if (p) {
        float q[3] = { p[0] - ca[0], p[1] - ca[1], p[2] - ca[2] };
        rift_map(na, ua, ra, nb, ub, rb, q);
        for (int i = 0; i < 3; i++)
            p[i] = cb[i] + q[i];
    }
    if (d)
        rift_map(na, ua, ra, nb, ub, rb, d);
}

/* Can a circle at (x,y) move into wall cell (cx,cy) because a linked rift on
 * the face it is standing in front of opens it? */
static bool portal_passable(const Game *g, int cx, int cy, float x, float y, float r)
{
    for (int k = 0; k < MAX_PORTALS; k++) {
        const Portal *p = &g->p[k];
        if (!game_linked(g, k) || p->nz || p->x != cx || p->y != cy)
            continue;
        float s, u;
        portal_local(p, x, y, &s, &u);
        if (s > -0.05f && fabsf(u) < 0.5f - r + 0.02f)
            return true;
    }
    return false;
}

/* The linked floor (nz = 1) or ceiling (nz = -1) rift whose middle a centre
 * at (x,y) is close enough to to be taken by it, or -1. */
static int flat_rift(const Game *g, float x, float y, int nz)
{
    int cx = (int)floorf(x), cy = (int)floorf(y);
    for (int k = 0; k < MAX_PORTALS; k++) {
        const Portal *p = &g->p[k];
        if (p->nz != nz || p->x != cx || p->y != cy || !game_linked(g, k))
            continue;
        float dx = x - ((float)cx + 0.5f), dy = y - ((float)cy + 0.5f);
        if (dx * dx + dy * dy < RIFT_CATCH * RIFT_CATCH)
            return k;
    }
    return -1;
}

/* ---- collision ---------------------------------------------------------- */

/* A crate is a circle to everything that bumps into it.  A perspective cube
 * can be as wide as a room, so it is the square it looks like: how far (x,y)
 * is from that square, 0 = under it. */
float game_cube_dist(const Cube *c, float x, float y)
{
    float r = game_cube_r(c), co = cosf(c->rot), si = sinf(c->rot), dx = x - c->x, dy = y - c->y;
    float lx = fabsf(dx * co + dy * si) - r, ly = fabsf(-dx * si + dy * co) - r;
    if (lx < 0.0f)
        lx = 0.0f;
    if (ly < 0.0f)
        ly = 0.0f;
    return sqrtf(lx * lx + ly * ly);
}

/* The linked rift on a side of a cube that a player at (x,y), feet at z, stands
 * in front of (inside: has just stepped through), or -1.  The player has to
 * be between the two edges of that side and level with the rift. */
static int cube_rift_at(const Game *g, float x, float y, float z, bool inside)
{
    for (int k = 0; k < MAX_PORTALS; k++) {
        const Portal *p = &g->p[k];
        const Cube *q = rift_cube(g, p);
        if (!q || !game_linked(g, k) || !q->alive)
            continue;
        float c[3], n[3], up[3], r[3], half = game_cube_r(q);
        game_rift_frame(g, p, c, n, up, r);
        float s = (x - c[0]) * n[0] + (y - c[1]) * n[1], u = (x - c[0]) * r[0] + (y - c[1]) * r[1];
        if (fabsf(u) > half - PLAYER_R + 0.02f || fabsf(z + EYE_H - c[2]) > RIFT_CUBE_ZR * half + 0.25f)
            continue;
        if (inside ? s < 0.0f && s > -fminf(half, 0.45f) : s > -0.05f && s < PLAYER_R + 0.05f)
            return k;
    }
    return -1;
}

/* Does a circle at (x,y) overlap something solid?  *bx,*by = blocking cell
 * (or -1 when a cube blocks).  Rifts are only passable for the player. */
static bool circle_hits(const Game *g, float x, float y, float r, int self_cube, bool player, int *bx, int *by)
{
    int x0 = (int)floorf(x - r), x1 = (int)floorf(x + r);
    int y0 = (int)floorf(y - r), y1 = (int)floorf(y + r);
    for (int cy = y0; cy <= y1; cy++)
        for (int cx = x0; cx <= x1; cx++) {
            if (!game_solid(g, cx, cy))
                continue;
            if (player && portal_passable(g, cx, cy, x, y, r))
                continue;
            if (bx) {
                *bx = cx;
                *by = cy;
            }
            return true;
        }
    for (int i = 0; i < g->ncube; i++) {
        const Cube *c = &g->cube[i];
        if (i == self_cube || !c->alive || c->held || c->sunk)
            continue;
        if (c->persp && player) { /* one that hangs over your head or under your feet is not in your way; */
            if (c->z > g->pz + 0.95f || c->z + 2.0f * game_cube_r(c) < g->pz)
                continue;
            int k = cube_rift_at(g, x, y, g->pz, false); /* nor is the side with a rift you are walking into */
            if (k >= 0 && g->p[k].cube == i + 1)
                continue;
        }
        float dx = c->x - x, dy = c->y - y, rr = r + CUBE_R;
        if (c->persp ? game_cube_dist(c, x, y) < r : dx * dx + dy * dy < rr * rr) {
            if (bx)
                *bx = *by = -1;
            return true;
        }
    }
    return false;
}

static void win(Game *g)
{
    if (g->coop) { /* the chamber is only cleared once both players stand here */
        g->at_exit = true;
        return;
    }
    game_finish(g, 0);
}

/* Through rift `from` when one of its ends lies flat: the eye, the velocity
 * and the view all turn in three dimensions. */
static void teleport3(Game *g, int from)
{
    const Portal *b = &g->p[from ^ 1];
    float cy = cosf(g->yaw), sy = sinf(g->yaw), cp = cosf(g->pitch), sp = sinf(g->pitch);
    float e[3] = { g->px, g->py, g->pz + EYE_H }, v[3] = { g->vx, g->vy, g->vz };
    float f[3] = { cy * cp, sy * cp, sp }, u[3] = { -cy * sp, -sy * sp, cp }; /* where you look, the top of your view */
    game_portal_xform3(g, from, e, v);
    game_portal_xform3(g, from, NULL, f);
    game_portal_xform3(g, from, NULL, u);
    float c[3], n[3], up[3], r[3];
    game_rift_frame(g, b, c, n, up, r);
    bool fell = g->p[from].nz != 0; /* in through a floor or a ceiling */
    if (b->nz) { /* out of a floor or a ceiling: just clear of it, inside its rim */
        float ox = e[0] - c[0], oy = e[1] - c[1], o = sqrtf(ox * ox + oy * oy), lim = RIFT_R - PLAYER_R;
        if (o > lim) {
            e[0] = c[0] + ox * lim / o;
            e[1] = c[1] + oy * lim / o;
        }
        e[2] = c[2] + n[2] * 0.01f;
        /* the view turns with you, and then stands upright again: keep the
         * way it looks and the side that was the top of the screen */
        float hx = f[0] * u[2] - u[0] * f[2], hy = f[1] * u[2] - u[1] * f[2];
        if (hx * hx + hy * hy > 1e-6f)
            g->yaw = atan2f(hy, hx);
        g->pitch = fminf(fmaxf(asinf(fminf(fmaxf(f[2], -1.0f), 1.0f)), -PITCH_MAX), PITCH_MAX);
    } else { /* out of a wall, or out of a side of a cube - which may hang in the air */
        const Cube *q = rift_cube(g, b);
        float w = (e[0] - c[0]) * r[0] + (e[1] - c[1]) * r[1], lim = fmaxf((q ? game_cube_r(q) : 0.5f) - PLAYER_R - 0.03f, 0.0f);
        w = fminf(fmaxf(w, -lim), lim);
        e[0] = c[0] + n[0] * 0.01f + r[0] * w;
        e[1] = c[1] + n[1] * 0.01f + r[1] * w;
        e[2] = fminf(fmaxf(e[2], EYE_H), Z_MAX + EYE_H);
        float out = v[0] * n[0] + v[1] * n[1];
        if (fell && out > 0.0f) { /* LIFT */
            for (int i = 0; i < 2; i++)
                v[i] += (LIFT_C - 1.0f) * out * n[i];
            v[2] += LIFT_S * out;
        }
        if (fell) { /* upright again, facing the way you fly */
            g->yaw = atan2f(n[1], n[0]);
            g->pitch = 0.0f;
        } else if (f[0] * f[0] + f[1] * f[1] > 1e-6f) { /* walked in, walk out: the view turned with you, round the vertical */
            g->yaw = atan2f(f[1], f[0]);
        }
    }
    g->px = e[0];
    g->py = e[1];
    g->pz = e[2] - EYE_H;
    g->vx = v[0];
    g->vy = v[1];
    g->vz = fminf(fmaxf(v[2], -VZ_MAX), VZ_MAX);
    g->ground = false;
    g->beam = 0;
    g->fx |= FX_TELEPORT;
}

/* Centre crossed a rift face: carry the player to the partner rift.
 * 0 = no rift here, 1 = turned round the vertical, 2 = in three dimensions. */
static int try_teleport(Game *g)
{
    int in = cube_rift_at(g, g->px, g->py, g->pz, true);
    if (in >= 0) { /* stepped through a rift on a cube */
        teleport3(g, in);
        return 2;
    }
    int cx = (int)floorf(g->px), cy = (int)floorf(g->py);
    if (!game_solid(g, cx, cy))
        return 0;
    int best = -1;
    float best_s = -1e9f;
    for (int k = 0; k < MAX_PORTALS; k++) {
        const Portal *p = &g->p[k];
        if (!game_linked(g, k) || p->nz || p->x != cx || p->y != cy)
            continue;
        float s, u;
        portal_local(p, g->px, g->py, &s, &u);
        if (s < 0 && s > best_s && fabsf(u) < 0.5f) {
            best = k;
            best_s = s;
        }
    }
    if (best < 0)
        return 0;
    if (rift_free(&g->p[best ^ 1])) {
        teleport3(g, best);
        return 2;
    }
    game_portal_xform(g, best, &g->px, &g->py, &g->vx, &g->vy);
    g->yaw += game_portal_angle(g, best);
    g->yaw = atan2f(sinf(g->yaw), cosf(g->yaw));
    g->fx |= FX_TELEPORT;
    return 1;
}

/* Pull the player towards the middle of a rift it is brushing against. */
static void portal_magnet(Game *g, int cx, int cy)
{
    for (int k = 0; k < MAX_PORTALS; k++) {
        const Portal *p = &g->p[k];
        if (!game_linked(g, k) || p->nz || p->x != cx || p->y != cy)
            continue;
        float s, u;
        portal_local(p, g->px, g->py, &s, &u);
        if (s < 0 || s > 0.5f || fabsf(u) > 0.5f)
            continue;
        float step = fminf(fabsf(u), 0.04f) * (u > 0 ? -1.0f : 1.0f);
        float nx = g->px + step * (float)-p->ny, ny = g->py + step * (float)p->nx;
        if (!circle_hits(g, nx, ny, PLAYER_R, -1, true, NULL, NULL)) {
            g->px = nx;
            g->py = ny;
        }
    }
}

static void move_player(Game *g)
{
    float mx = g->vx * DT, my = g->vy * DT;
    int steps = (int)ceilf(fmaxf(fabsf(mx), fabsf(my)) / 0.08f);
    if (steps < 1)
        steps = 1;
    float sx = mx / (float)steps, sy = my / (float)steps;
    float step_len = sqrtf(sx * sx + sy * sy);
    for (int i = 0; i < steps; i++) {
        int bx, by;
        if (sx != 0.0f) {
            float nx = g->px + sx;
            if (!circle_hits(g, nx, g->py, PLAYER_R, -1, true, &bx, &by)) {
                g->px = nx;
            } else {
                if (bx >= 0 && game_tile(g, bx, by) == T_EXIT)
                    win(g);
                if (bx >= 0)
                    portal_magnet(g, bx, by);
                if (bx >= 0) {
                    float c = sx > 0 ? floorf(nx + PLAYER_R) - PLAYER_R - 0.001f
                                     : ceilf(nx - PLAYER_R) + PLAYER_R + 0.001f;
                    if ((sx > 0 ? c > g->px : c < g->px) &&
                        !circle_hits(g, c, g->py, PLAYER_R, -1, true, NULL, NULL))
                        g->px = c;
                }
                g->vx = 0;
                sx = 0;
            }
        }
        if (sy != 0.0f) {
            float ny = g->py + sy;
            if (!circle_hits(g, g->px, ny, PLAYER_R, -1, true, &bx, &by)) {
                g->py = ny;
            } else {
                if (bx >= 0 && game_tile(g, bx, by) == T_EXIT)
                    win(g);
                if (bx >= 0)
                    portal_magnet(g, bx, by);
                if (bx >= 0) {
                    float c = sy > 0 ? floorf(ny + PLAYER_R) - PLAYER_R - 0.001f
                                     : ceilf(ny - PLAYER_R) + PLAYER_R + 0.001f;
                    if ((sy > 0 ? c > g->py : c < g->py) &&
                        !circle_hits(g, g->px, c, PLAYER_R, -1, true, NULL, NULL))
                        g->py = c;
                }
                g->vy = 0;
                sy = 0;
            }
        }
        int tele = try_teleport(g);
        if (tele == 2)
            break; /* out of a floor or a ceiling: the rest of the move is not along it */
        if (tele) {
            /* the rest of this tick's motion continues in the rotated frame */
            float spd = sqrtf(g->vx * g->vx + g->vy * g->vy);
            if (spd > 0.0001f) {
                sx = g->vx / spd * step_len;
                sy = g->vy / spd * step_len;
            }
        }
    }
}

/* If something (a closing rift, a moved rift) left the player inside a wall,
 * push it back out to the nearest free spot. */
static void unstick(Game *g)
{
    if (!circle_hits(g, g->px, g->py, PLAYER_R, -1, true, NULL, NULL))
        return;
    static const float dirs[8][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 },
                                      { .7f, .7f }, { -.7f, .7f }, { .7f, -.7f }, { -.7f, -.7f } };
    bool wide = false; /* a perspective cube that came down on you can be much wider than a wall is thick */
    for (int i = 0; i < g->ncube; i++)
        wide |= g->cube[i].persp && g->cube[i].alive && !g->cube[i].held && !g->cube[i].sunk;
    for (float d = 0.05f; d < (wide ? 3.2f : 0.8f); d += 0.05f)
        for (int i = 0; i < 8; i++) {
            float x = g->px + dirs[i][0] * d, y = g->py + dirs[i][1] * d;
            if (!circle_hits(g, x, y, PLAYER_R, -1, true, NULL, NULL)) {
                g->px = x;
                g->py = y;
                return;
            }
        }
}

/* ---- buttons, doors, cubes ---------------------------------------------- */

bool game_button_down(const Game *g, int x, int y)
{
    bool heavy = game_tile(g, x, y) == T_HEAVY; /* nobody is heavy enough for that one, and no crate */
    if (!heavy && !g->dead && g->pz < 0.05f && (int)floorf(g->px) == x && (int)floorf(g->py) == y)
        return true;
    const Peer *q = &g->peer;
    if (!heavy && q->on && !q->dead && q->z < 0.05f && (int)floorf(q->x) == x && (int)floorf(q->y) == y)
        return true;
    for (int i = 0; i < g->ncube; i++) {
        const Cube *c = &g->cube[i];
        if (!c->alive || c->held || c->sunk || c->z >= 0.05f)
            continue;
        if (c->persp ? game_cube_dist(c, (float)x + 0.5f, (float)y + 0.5f) <= 0.0f && (!heavy || c->size >= HEAVY_SIZE)
                     : !heavy && (int)floorf(c->x) == x && (int)floorf(c->y) == y)
            return true; /* a perspective cube presses whatever button has its middle under it */
    }
    return false;
}

static bool overlaps_door(const Game *g, int ch, float x, float y, float r)
{
    int x0 = (int)floorf(x - r), x1 = (int)floorf(x + r);
    int y0 = (int)floorf(y - r), y1 = (int)floorf(y + r);
    for (int cy = y0; cy <= y1; cy++)
        for (int cx = x0; cx <= x1; cx++)
            if (tile_door(game_tile(g, cx, cy)) == ch)
                return true;
    return false;
}

/* The doors of a colour are open while every button of that colour is down. */
static void update_doors(Game *g)
{
    for (int ch = 0; ch < NCHAN; ch++) {
        int n = 0, down = 0;
        for (int k = 0; k < g->nbtn; k++) {
            if (g->btn_ch[k] != ch)
                continue;
            n++;
            if (game_button_down(g, g->btn_x[k], g->btn_y[k]))
                down++;
        }
        bool open = n > 0 && down == n;
        if (!open && g->open[ch]) { /* never close a door on something */
            if (overlaps_door(g, ch, g->px, g->py, PLAYER_R))
                open = true;
            if (g->peer.on && !g->peer.dead && overlaps_door(g, ch, g->peer.x, g->peer.y, PLAYER_R))
                open = true;
            for (int i = 0; i < g->ncube && !open; i++)
                if (g->cube[i].alive && !g->cube[i].held && !g->cube[i].sunk &&
                    overlaps_door(g, ch, g->cube[i].x, g->cube[i].y, game_cube_r(&g->cube[i])))
                    open = true;
        }
        if (open != g->open[ch]) {
            g->open[ch] = open;
            g->fx |= FX_DOOR;
        }
    }
    bool light = false; /* a cube on a heavy button that it is too small for: worth a word, once */
    for (int k = 0; k < g->nbtn && !light; k++) {
        if (game_tile(g, g->btn_x[k], g->btn_y[k]) != T_HEAVY)
            continue;
        for (int i = 0; i < g->ncube; i++) {
            const Cube *c = &g->cube[i];
            light |= c->persp && c->alive && !c->held && !c->sunk && c->z < 0.05f && c->size < HEAVY_SIZE &&
                     game_cube_dist(c, (float)g->btn_x[k] + 0.5f, (float)g->btn_y[k] + 0.5f) <= 0.0f;
        }
    }
    if (light && !g->light)
        g->fx |= FX_LIGHT;
    g->light = light;
}

/* ---- the squeezed window: clamp plates and bridges ----------------------------
 * A bridge is a straight run of bridge cells over acid.  Its two halves rest
 * in the banks and slide out towards each other; g->bridge says how far (1 =
 * they meet in the middle).  What moves them is the width of a terminal
 * window: the player standing on a clamp plate pushes the halves together by
 * making their own window narrower (g->squeeze, measured by the game loop).
 * Nobody can hold a bridge and walk on it - that takes two.
 *
 * Like the doors, the bridge is not sent over the network: both sides work
 * it out from the same bodies and from the squeeze each player reports.
 *
 * An eye plate closes the bridges too, with a look instead of a window: see
 * the eye plates further down.
 */
#define BRIDGE_TRAVEL 40 /* ticks the halves take from apart to joined */

static bool on_clamp(const Game *g, float x, float y, float z)
{
    return z < 0.05f && game_tile(g, (int)floorf(x), (int)floorf(y)) == T_CLAMP;
}

int game_on_clamp(const Game *g)
{
    const Peer *q = &g->peer;
    return (!g->dead && on_clamp(g, g->px, g->py, g->pz) ? 1 : 0) |
           (q->on && !q->dead && on_clamp(g, q->x, q->y, q->z) ? 2 : 0);
}

float game_clamp_squeeze(const Game *g, int x, int y)
{
    int who = game_on_clamp(g);
    float s = -1.0f;
    if ((who & 1) && (int)floorf(g->px) == x && (int)floorf(g->py) == y)
        s = g->squeeze;
    if ((who & 2) && (int)floorf(g->peer.x) == x && (int)floorf(g->peer.y) == y && g->peer.squeeze > s)
        s = g->peer.squeeze;
    return s;
}

static int peer_eye(const Game *g);

static void update_bridge(Game *g)
{
    int who = game_on_clamp(g);
    float want = 0.0f, step = 1.0f / BRIDGE_TRAVEL, was = g->bridge;
    if (who & 1)
        want = g->squeeze;
    if ((who & 2) && g->peer.squeeze > want)
        want = g->peer.squeeze;
    if (g->sight || (g->peer.sight && peer_eye(g) >= 0))
        want = 1.0f; /* a picture held in view from an eye plate (see below) */
    want = fminf(fmaxf(want, 0.0f), 1.0f);
    g->bridge = g->bridge < want ? fminf(g->bridge + step, want) : fmaxf(g->bridge - step, want);
    if ((was >= 1.0f) != (g->bridge >= 1.0f))
        g->fx |= FX_BRIDGE;
}

/* bridge cells in a row from (x,y), not counting it, in direction (dx,dy) */
static int bridge_run(const Game *g, int x, int y, int dx, int dy)
{
    int n = 0;
    while (game_tile(g, x + (n + 1) * dx, y + (n + 1) * dy) == T_BRIDGE)
        n++;
    return n;
}

/* A cell belongs to the longer of the two straight runs of bridge cells
 * through it (west-east if they are alike), so a bridge may be several cells
 * wide.  Each half covers reach = bridge * length / 2 cells from its bank. */
float game_bridge_depth(const Game *g, float x, float y, bool *west_east)
{
    int cx = (int)floorf(x), cy = (int)floorf(y);
    int w = bridge_run(g, cx, cy, -1, 0), e = bridge_run(g, cx, cy, 1, 0);
    int n = bridge_run(g, cx, cy, 0, -1), s = bridge_run(g, cx, cy, 0, 1);
    bool we = w + e >= n + s;
    float len = (float)(we ? w + e + 1 : n + s + 1), u = we ? (float)w + x - (float)cx : (float)n + y - (float)cy;
    if (west_east)
        *west_east = we;
    return g->bridge * len * 0.5f - fminf(u, len - u);
}

bool game_bridge_deck(const Game *g, float x, float y)
{
    return game_tile(g, (int)floorf(x), (int)floorf(y)) == T_BRIDGE && game_bridge_depth(g, x, y, NULL) >= 0.0f;
}

/* acid, or the gap between the halves of a bridge */
static bool deadly_floor(const Game *g, float x, float y)
{
    int t = game_tile(g, (int)floorf(x), (int)floorf(y));
    return t == T_ACID || t == T_PIT || (t == T_BRIDGE && game_bridge_depth(g, x, y, NULL) < 0.0f);
}

/* ---- eye plates: a picture that is whole from one spot only -------------------
 * The paint of an eye plate was put on as if by a projector standing on the
 * plate, at eye height, pointing at the middle of the bridges: every wall and
 * ceiling its light reaches first carries a piece of the picture.  So from the
 * middle of the plate the pieces - on a pillar close by, on the far wall, drawn
 * out along a ceiling - are one flat drawing of a bridge; from anywhere else
 * they are scattered streaks, because near pieces shift more than far ones.
 *
 * While a player stands in the middle of a plate and keeps that drawing in
 * view, the bridges close, as under a clamp plate - and open again the moment
 * the view turns away.  Nobody can hold a bridge with their eyes and walk on it.
 *
 * Nothing here depends on the window or on time: where you stand and where
 * you look is all there is to it, so replays and solo levels can have plates.
 * In co-op each player works out its own view and says so in its snapshot.
 */
#define EYE_R    0.15f  /* how close to the middle of the plate the eye has to be */
#define EYE_PULL 0.012f /* a plate draws whoever stands still on it to its middle: this far a tick */
#define EYE_YAW  0.22f  /* in view: looking no further than this past the middle of the picture ... */
#define EYE_LOW  -0.10f /* ... and not further down or up than this (the picture hangs above eye level) */
#define EYE_HIGH 0.48f
#define EYE_NEAR 0.35f  /* no paint closer to the plate than this */

/* An arch bridge: a deck across the whole width, an arch standing on it and
 * four hangers between the two.  Everything is above the line of sight, so
 * the paint lands on walls and ceilings and never on a floor. */
bool game_eye_figure(float u, float w)
{
    float au = fabsf(u);
    if (au > 0.55f || w < 0.02f || w > 0.42f)
        return false;
    if (w < 0.075f)
        return true; /* the deck */
    float ex = u / 0.50f, ez = (w - 0.075f) / 0.33f, e = ex * ex + ez * ez;
    if (e > 1.0f)
        return false;
    if (e > 0.64f)
        return true; /* the arch */
    return fabsf(au - 0.15f) < 0.022f || fabsf(au - 0.31f) < 0.022f; /* the hangers */
}

int game_eye_at(const Game *g, int x, int y)
{
    for (int k = 0; k < g->neye; k++)
        if (g->eye[k].x == x && g->eye[k].y == y)
            return k;
    return -1;
}

static int eye_under(const Game *g, float x, float y, float z)
{
    return z < 0.05f ? game_eye_at(g, (int)floorf(x), (int)floorf(y)) : -1;
}

/* the partner's word that it sees a picture only counts while it stands on a plate */
static int peer_eye(const Game *g)
{
    const Peer *q = &g->peer;
    return q->on && !q->dead ? eye_under(g, q->x, q->y, q->z) : -1;
}

int game_on_eye(const Game *g)
{
    return (!g->dead && eye_under(g, g->px, g->py, g->pz) >= 0 ? 1 : 0) | (peer_eye(g) >= 0 ? 2 : 0);
}

bool game_eye_held(const Game *g, int k)
{
    return (g->sight && eye_under(g, g->px, g->py, g->pz) == k) || (g->peer.sight && peer_eye(g) == k);
}

/* nothing solid between two points (the cell of the first one does not count) */
static bool clear_line(const Game *g, float ax, float ay, float bx, float by)
{
    int cx = (int)floorf(ax), cy = (int)floorf(ay);
    float dx = bx - ax, dy = by - ay;
    int stx = dx > 0 ? 1 : -1, sty = dy > 0 ? 1 : -1;
    float tdx = fabsf(dx) < 1e-6f ? 1e30f : fabsf(1.0f / dx), tdy = fabsf(dy) < 1e-6f ? 1e30f : fabsf(1.0f / dy);
    float tmx = fabsf(dx) < 1e-6f ? 1e30f : (dx > 0 ? ((float)cx + 1.0f - ax) : (ax - (float)cx)) * tdx;
    float tmy = fabsf(dy) < 1e-6f ? 1e30f : (dy > 0 ? ((float)cy + 1.0f - ay) : (ay - (float)cy)) * tdy;
    for (int n = 0; n < LV_MAX_W + LV_MAX_H; n++) {
        if (fminf(tmx, tmy) >= 1.0f)
            return true; /* the next cell border lies beyond the second point */
        if (tmx < tmy) {
            cx += stx;
            tmx += tdx;
        } else {
            cy += sty;
            tmy += tdy;
        }
        if (game_blocks_view(g, game_tile(g, cx, cy)))
            return false;
    }
    return true;
}

int game_eye_paint(const Game *g, int first, float x, float y, float z, float nx, float ny)
{
    for (int i = first >= 0 ? -1 : 0; i < g->neye; i++) {
        int k = i < 0 ? first : i;
        if (i >= 0 && k == first)
            continue;
        const Eye *e = &g->eye[k];
        float ex = (float)e->x + 0.5f, ey = (float)e->y + 0.5f, vx = x - ex, vy = y - ey;
        float depth = vx * e->dx + vy * e->dy;
        if (depth < EYE_NEAR || !game_eye_figure((vx * -e->dy + vy * e->dx) / depth, (z - EYE_H) / depth))
            continue;
        if (clear_line(g, ex, ey, x + nx * 0.02f, y + ny * 0.02f))
            return k;
    }
    return -1;
}

/* Your own view: are you in the middle of a plate, with its picture in front
 * of you?  A plate also draws you to its middle while you are not walking, so
 * that nobody has to place their feet to a hand's breadth with a keyboard. */
static void update_eye(Game *g, const TickInput *in)
{
    g->sight = false;
    int k = g->ground ? eye_under(g, g->px, g->py, g->pz) : -1;
    if (k < 0)
        return;
    const Eye *e = &g->eye[k];
    float dx = (float)e->x + 0.5f - g->px, dy = (float)e->y + 0.5f - g->py, d = sqrtf(dx * dx + dy * dy);
    if (!(in->btn & (IN_FWD | IN_BACK | IN_LEFT | IN_RIGHT)) && d > 1e-4f) {
        float step = fminf(d, EYE_PULL), px = g->px + dx / d * step, py = g->py + dy / d * step;
        if (!circle_hits(g, px, py, PLAYER_R, -1, true, NULL, NULL)) {
            g->px = px;
            g->py = py;
            d -= step;
        }
    }
    float turn = g->yaw - atan2f(e->dy, e->dx);
    turn = atan2f(sinf(turn), cosf(turn));
    g->sight = d < EYE_R && fabsf(turn) < EYE_YAW && g->pitch > EYE_LOW && g->pitch < EYE_HIGH;
}

/* Every plate looks at the middle of all bridge cells (east, if there are none). */
static void find_eyes(Game *g)
{
    float bx = 0.0f, by = 0.0f;
    int nb = 0;
    for (int y = 0; y < g->lv.h; y++)
        for (int x = 0; x < g->lv.w; x++) {
            if (g->lv.t[y][x] == T_BRIDGE) {
                bx += (float)x + 0.5f;
                by += (float)y + 0.5f;
                nb++;
            } else if (g->lv.t[y][x] == T_EYE && g->neye < MAX_EYES) {
                g->eye[g->neye++] = (Eye){ x, y, 1.0f, 0.0f };
            }
        }
    for (int k = 0; k < g->neye && nb; k++) {
        Eye *e = &g->eye[k];
        float dx = bx / (float)nb - ((float)e->x + 0.5f), dy = by / (float)nb - ((float)e->y + 0.5f);
        float d = sqrtf(dx * dx + dy * dy);
        if (d > 0.01f) {
            e->dx = dx / d;
            e->dy = dy / d;
        }
    }
}

void game_held_pos(const Game *g, float *x, float *y)
{
    float hx = g->px + cosf(g->yaw) * HOLD_DIST, hy = g->py + sinf(g->yaw) * HOLD_DIST;
    if (game_solid(g, (int)floorf(hx), (int)floorf(hy))) {
        hx = g->px + cosf(g->yaw) * 0.25f;
        hy = g->py + sinf(g->yaw) * 0.25f;
    }
    *x = hx;
    *y = hy;
}

/* ---- perspective cubes ------------------------------------------------------------
 * A perspective cube is carried by the eye, not by the hands.  The moment it
 * is picked up, the size it has on the screen is noted (look = its half-width
 * per unit of depth), and from then on it keeps that size on the screen: it
 * sits on the line of sight, as far out as it can go before it touches a
 * wall, the floor or the ceiling, and is as big as that distance makes it.
 * To its carrier nothing ever changes - the cube is always in the middle of
 * the view and always looks the same.  Everybody else sees it race across
 * the room and swell or shrink.
 *
 * So: pick it up from afar (it looks small) and set it down at your feet, and
 * it is small.  Pick it up close by (it looks big) and set it down across the
 * room, and it is huge.  It can be picked up from any distance, by looking at
 * it - but not through a grate, which no cube passes.
 *
 * The view is the sheared one the picture is drawn with (view.c): depth is
 * measured along the floor, and looking up or down slants the line of sight
 * by tan(pitch) per unit of depth.
 */
#define LOOK_MIN  0.02f
#define LOOK_MAX  0.60f /* bigger than that and it would be all you see */
#define HOLD_NEAR 0.30f /* a carried cube keeps this depth at least ... */
#define HOLD_FAR  40.0f /* ... and this at most                           */
#define HOLD_STEP 0.04f
#define HOLD_GAP  0.012f /* it stops this far from what it would touch */

/* does a square (half-width r, turned by co / si) at (x,y) reach into cell (cx,cy)? */
static bool square_in_cell(float x, float y, float r, float co, float si, int cx, int cy)
{
    float dx = (float)cx + 0.5f - x, dy = (float)cy + 0.5f - y, k = fabsf(co) + fabsf(si);
    if (fabsf(dx) >= 0.5f + r * k || fabsf(dy) >= 0.5f + r * k)
        return false;
    return fabsf(dx * co + dy * si) < r + 0.5f * k && fabsf(-dx * si + dy * co) < r + 0.5f * k;
}

/* Is there room for cube i with half-width r at (x,y)?  Walls, grates, closed
 * doors and the other cubes are in its way.  Players are not: one who has
 * just come out of a rift on the cube stands right in front of it, and must
 * not push it away - it only cannot be set down on anybody (use_action). */
static bool cube_fits(const Game *g, int i, float x, float y, float r, float rot)
{
    float co = cosf(rot), si = sinf(rot), reach = (r + HOLD_GAP) * 1.4143f;
    for (int cy = (int)floorf(y - reach); cy <= (int)floorf(y + reach); cy++)
        for (int cx = (int)floorf(x - reach); cx <= (int)floorf(x + reach); cx++)
            if (game_solid(g, cx, cy) && square_in_cell(x, y, r + HOLD_GAP, co, si, cx, cy))
                return false;
    Cube me = { .x = x, .y = y, .persp = true, .size = (r + HOLD_GAP) / CUBE_R, .rot = rot };
    for (int j = 0; j < g->ncube; j++) {
        const Cube *o = &g->cube[j];
        if (j != i && o->alive && !o->held && !o->sunk && game_cube_dist(&me, o->x, o->y) < game_cube_r(o))
            return false;
    }
    return true;
}

/* would the cube, set down where it is, stand on somebody whose feet are at z? */
static bool cube_on_body(const Cube *c, float x, float y, float z)
{
    return game_cube_dist(c, x, y) < PLAYER_R + 0.02f && c->z < z + 0.95f && c->z + 2.0f * game_cube_r(c) > z;
}

/* The cube you carry: out along your line of sight until something stops it. */
static void hold_persp(Game *g, int i)
{
    Cube *c = &g->cube[i];
    float cy = cosf(g->yaw), sy = sinf(g->yaw), m = tanf(g->pitch), ez = g->pz + EYE_H, a = c->look;
    float far = fminf(HOLD_FAR, CUBE_R * CUBE_SIZE_MAX / a), near = HOLD_NEAR;
    if (a - m > 1e-4f) /* its underside comes down on the floor */
        far = fminf(far, ez / (a - m));
    if (a + m > 1e-4f) /* its top meets the ceiling */
        far = fminf(far, (WALL_H - ez) / (a + m));
    float t = fminf(near, far);
    if (cube_fits(g, i, g->px + cy * t, g->py + sy * t, a * t, g->yaw)) {
        while (t + HOLD_STEP <= far && cube_fits(g, i, g->px + cy * (t + HOLD_STEP), g->py + sy * (t + HOLD_STEP),
                                                 a * (t + HOLD_STEP), g->yaw))
            t += HOLD_STEP;
        float lo = t, hi = fminf(t + HOLD_STEP, far); /* and the last bit of the way */
        for (int n = 0; n < 6; n++) {
            float mid = 0.5f * (lo + hi);
            if (cube_fits(g, i, g->px + cy * mid, g->py + sy * mid, a * mid, g->yaw))
                lo = mid;
            else
                hi = mid;
        }
        t = lo;
    } else { /* you stand right in front of something: it comes closer, and gets smaller with it */
        while (t > 0.06f && !cube_fits(g, i, g->px + cy * t, g->py + sy * t, a * t, g->yaw))
            t -= HOLD_STEP;
        if (t < 0.06f)
            t = 0.06f;
    }
    float r = a * t;
    if (r < CUBE_R * CUBE_SIZE_MIN) { /* as small as it gets: from here on this is how big it looks */
        r = CUBE_R * CUBE_SIZE_MIN;
        c->look = fminf(r / t, LOOK_MAX);
    }
    c->x = g->px + cy * t;
    c->y = g->py + sy * t;
    c->z = fminf(fmaxf(ez + m * t - r, 0.0f), WALL_H - 2.0f * r);
    if (c->z < 0.03f)
        c->z = 0.0f; /* as good as on the floor: on it (it does not fall any more, so nothing else would put it there) */
    c->vz = 0.0f;
    c->size = r / CUBE_R;
    c->rot = g->yaw;
}

/* nothing solid for a cube between two points (the cell of the first one does not count) */
static bool cube_way(const Game *g, float ax, float ay, float bx, float by)
{
    int cx = (int)floorf(ax), cy = (int)floorf(ay);
    float dx = bx - ax, dy = by - ay;
    int stx = dx > 0 ? 1 : -1, sty = dy > 0 ? 1 : -1;
    float tdx = fabsf(dx) < 1e-6f ? 1e30f : fabsf(1.0f / dx), tdy = fabsf(dy) < 1e-6f ? 1e30f : fabsf(1.0f / dy);
    float tmx = fabsf(dx) < 1e-6f ? 1e30f : (dx > 0 ? ((float)cx + 1.0f - ax) : (ax - (float)cx)) * tdx;
    float tmy = fabsf(dy) < 1e-6f ? 1e30f : (dy > 0 ? ((float)cy + 1.0f - ay) : (ay - (float)cy)) * tdy;
    for (int n = 0; n < LV_MAX_W + LV_MAX_H; n++) {
        if (fminf(tmx, tmy) >= 1.0f)
            return true;
        if (tmx < tmy) {
            cx += stx;
            tmx += tdx;
        } else {
            cy += sty;
            tmy += tdy;
        }
        if (game_solid(g, cx, cy))
            return false;
    }
    return true;
}

/* The perspective cube your line of sight meets first, or -1.  Any distance
 * will do, as long as nothing a cube cannot pass is in between. */
static int persp_under_view(const Game *g)
{
    float o[3] = { g->px, g->py, g->pz + EYE_H }, d[3] = { cosf(g->yaw), sinf(g->yaw), tanf(g->pitch) };
    int best = -1;
    float best_t = HOLD_FAR;
    for (int i = 0; i < g->ncube; i++) {
        const Cube *c = &g->cube[i];
        if (!c->persp || !c->alive || c->held)
            continue;
        float r = game_cube_r(c), co = cosf(c->rot), si = sinf(c->rot), rx = o[0] - c->x, ry = o[1] - c->y;
        float h[3] = { r, r, r }; /* half sizes; one that fills a gap is the square of floor it has become */
        if (c->sunk)
            h[0] = h[1] = 0.5f, h[2] = 0.02f;
        float l[3] = { rx * co + ry * si, -rx * si + ry * co, o[2] - (c->sunk ? -0.02f : c->z + r) };
        float ld[3] = { d[0] * co + d[1] * si, -d[0] * si + d[1] * co, d[2] };
        float tin = -1e30f, tout = 1e30f;
        bool miss = false;
        for (int k = 0; k < 3 && !miss; k++) {
            if (fabsf(ld[k]) < 1e-7f) {
                miss = fabsf(l[k]) > h[k];
                continue;
            }
            float t1 = (-h[k] - l[k]) / ld[k], t2 = (h[k] - l[k]) / ld[k];
            tin = fmaxf(tin, fminf(t1, t2));
            tout = fminf(tout, fmaxf(t1, t2));
        }
        if (miss || tout <= tin || tout <= 0.0f || tin >= best_t)
            continue;
        if (tin > 0.0f && !cube_way(g, o[0], o[1], o[0] + d[0] * tin, o[1] + d[1] * tin))
            continue;
        best = i;
        best_t = tin;
    }
    return best;
}

static void use_action(Game *g)
{
    if (g->held >= 0 && g->cube[g->held].persp) { /* it stays where it is, as big as it is - and falls, if in the air */
        Cube *c = &g->cube[g->held];
        const Peer *q = &g->peer;
        if (cube_on_body(c, g->px, g->py, g->pz) || (q->on && !q->dead && cube_on_body(c, q->x, q->y, q->z))) {
            g->fx |= FX_NO_ROOM; /* it would stand on your feet, or on your partner's */
            return;
        }
        c->held = false;
        g->held = -1;
        g->fx |= FX_DROP;
        return;
    }
    if (g->held >= 0) { /* drop in front of the player */
        Cube *c = &g->cube[g->held];
        float dx = g->px + cosf(g->yaw) * HOLD_DIST, dy = g->py + sinf(g->yaw) * HOLD_DIST;
        if (circle_hits(g, dx, dy, CUBE_R, g->held, false, NULL, NULL))
            return; /* no room */
        c->x = dx;
        c->y = dy;
        c->z = g->pz + 0.2f;
        c->vz = 0;
        c->held = false;
        g->held = -1;
        g->fx |= FX_DROP;
        return;
    }
    int best = persp_under_view(g); /* a perspective cube you look at, however far away - or else what is at hand */
    float best_d = 1.15f;
    float fx = cosf(g->yaw), fy = sinf(g->yaw);
    for (int i = 0; i < g->ncube && (best < 0 || best_d < 1.15f); i++) {
        const Cube *c = &g->cube[i];
        if (!c->alive || c->held || c->sunk) /* held: the partner has it; in a gap: only a look gets it out */
            continue;
        float dx = c->x - g->px, dy = c->y - g->py, d = sqrtf(dx * dx + dy * dy);
        float reach = c->persp ? fmaxf(d - game_cube_r(c) + CUBE_R, 0.01f) : d; /* a wide one is at hand when its side is */
        if (reach < best_d && (reach < 0.5f || (dx * fx + dy * fy) / d > 0.55f)) {
            best = i;
            best_d = reach;
        }
    }
    if (best >= 0) {
        Cube *c = &g->cube[best];
        if (c->persp) { /* how big it looks right now is how big it will go on looking */
            float depth = (c->x - g->px) * fx + (c->y - g->py) * fy;
            c->look = fminf(fmaxf(game_cube_r(c) / fmaxf(depth, 0.25f), LOOK_MIN), LOOK_MAX);
        }
        g->held = best;
        c->held = true;
        c->sunk = false;   /* out of its gap, which is a gap again */
        c->remote = false; /* ours to move from now on */
        c->ver++;
        g->fx |= FX_PICK;
    }
}

static void lose_cube(Game *g, int i)
{
    Cube *c = &g->cube[i];
    if (g->held == i)
        g->held = -1;
    c->held = false;
    c->alive = false;
    c->respawn = 60;
    g->fx |= FX_CUBE_LOST;
}

/* has a wide cube floor under at least one of its sides or corners? */
static bool cube_on_ground(const Game *g, const Cube *c)
{
    float r = game_cube_r(c), co = cosf(c->rot), si = sinf(c->rot);
    for (int k = 0; k < 9; k++) {
        float lx = (float)(k % 3 - 1) * r, ly = (float)(k / 3 - 1) * r;
        float x = c->x + lx * co - ly * si, y = c->y + lx * si + ly * co;
        if (!deadly_floor(g, x, y) && !game_solid(g, (int)floorf(x), (int)floorf(y)))
            return true;
    }
    return false;
}

static void update_cubes(Game *g)
{
    for (int i = 0; i < g->ncube; i++) {
        Cube *c = &g->cube[i];
        if (c->remote)
            continue; /* the partner simulates it and tells us where it is */
        if (!c->alive) {
            if (c->respawn > 0 && --c->respawn == 0) {
                c->x = (float)c->sx + 0.5f;
                c->y = (float)c->sy + 0.5f;
                c->z = c->persp ? 0.0f : 0.6f;
                c->vz = 0;
                c->size = 1.0f; /* a new perspective cube is as big as the first one was */
                c->rot = 0.0f;
                c->sunk = false;
                c->alive = true;
                float dx = c->x - g->px, dy = c->y - g->py;
                float qx = c->x - g->peer.x, qy = c->y - g->peer.y;
                if (circle_hits(g, c->x, c->y, CUBE_R, i, false, NULL, NULL) || dx * dx + dy * dy < 0.25f ||
                    (g->peer.on && qx * qx + qy * qy < 0.25f)) {
                    c->alive = false;
                    c->respawn = 20;
                }
            }
            continue;
        }
        if (c->sunk)
            continue; /* it is the floor of that cell now */
        if (c->held && c->persp) {
            hold_persp(g, i);
            continue;
        }
        if (c->held) {
            game_held_pos(g, &c->x, &c->y);
            c->z = g->pz + 0.25f;
            continue;
        }
        if (!c->persp && (c->z > 0.0f || c->vz > 0.0f)) { /* a crate falls; a perspective cube stays where it was left */
            c->vz -= GRAV * DT;
            c->z += c->vz * DT;
            if (c->z <= 0.0f) {
                c->z = 0.0f;
                c->vz = 0.0f;
            }
        }
        if (c->z <= 0.0f && c->persp && game_tile(g, (int)floorf(c->x), (int)floorf(c->y)) == T_PIT) {
            /* Over a gap in the floor.  A cube that just fits drops in and fills it; a
             * smaller one falls through; a bigger one stays on top, if it has ground
             * under one of its sides. */
            if (game_cube_plugs(c)) {
                c->sunk = true;
                c->x = floorf(c->x) + 0.5f;
                c->y = floorf(c->y) + 0.5f;
                c->rot = 0.0f;
                g->fx |= FX_PLUG;
            } else if (game_cube_r(c) < PLUG_MIN || !cube_on_ground(g, c)) {
                lose_cube(g, i);
                g->fx |= FX_FELL;
            }
            continue;
        }
        if (c->z <= 0.0f && deadly_floor(g, c->x, c->y)) {
            if (game_tile(g, (int)floorf(c->x), (int)floorf(c->y)) == T_PIT)
                g->fx |= FX_FELL;
            lose_cube(g, i);
        }
    }
}

/* The gaps that have a cube in them are floor - for both players, each of
 * whom works that out from the cubes (the partner's come with its snapshots).
 * A rift on such a floor closes when the cube is taken out again. */
static void update_plugs(Game *g)
{
    for (int y = 0; y < g->lv.h; y++)
        for (int x = 0; x < g->lv.w; x++)
            if (g->t[y][x] == T_PLUG)
                g->t[y][x] = T_PIT;
    for (int i = 0; i < g->ncube; i++) {
        const Cube *c = &g->cube[i];
        int x = (int)floorf(c->x), y = (int)floorf(c->y);
        if (c->alive && c->sunk && !c->held && x >= 0 && y >= 0 && x < g->lv.w && y < g->lv.h && g->t[y][x] == T_PIT)
            g->t[y][x] = T_PLUG;
    }
    for (int k = 0; k < MAX_PORTALS; k++) {
        Portal *p = &g->p[k];
        const Cube *q = rift_cube(g, p);
        if (p->on && p->nz > 0 && !tile_white_floor(game_tile(g, p->x, p->y)))
            p->on = false;
        /* a rift on a cube goes with the cube - and closes when the cube is lost or made too small for it */
        if (p->on && p->cube && (!q || !q->alive || q->sunk || game_cube_r(q) < RIFT_CUBE_MIN - 0.01f))
            p->on = false;
    }
}

/* ---- shooting ------------------------------------------------------------ */

/* the rift on the floor (nz = 1) or the ceiling (nz = -1) of a cell, or -1 */
static int flat_at(const Game *g, int x, int y, int nz)
{
    for (int k = 0; k < MAX_PORTALS; k++) {
        const Portal *p = &g->p[k];
        if (p->on && p->nz == nz && p->x == x && p->y == y)
            return k;
    }
    return -1;
}

/* A shot that went into rift k at (px,py,pz) flies on from the other end:
 * its new start and way. */
static void shot_through(const Game *g, int k, float px, float py, float pz, float *ox, float *oy, float *oz, float *dx,
                         float *dy, float *slope)
{
    float p[3] = { px, py, pz }, d[3] = { *dx, *dy, *slope }, c[3], n[3], up[3], r[3];
    game_portal_xform3(g, k, p, d);
    game_rift_frame(g, &g->p[k ^ 1], c, n, up, r);
    *ox = p[0] + n[0] * 0.001f;
    *oy = p[1] + n[1] * 0.001f;
    *oz = p[2] + n[2] * 0.001f;
    float hl = sqrtf(d[0] * d[0] + d[1] * d[1]);
    if (hl < 1e-4f) { /* straight up or down: the floor or ceiling of this very cell */
        *dx = 1.0f;
        *dy = 0.0f;
        *slope = d[2] > 0.0f ? 1e4f : -1e4f;
        return;
    }
    *dx = d[0] / hl;
    *dy = d[1] / hl;
    *slope = fminf(fmaxf(d[2] / hl, -1e4f), 1e4f);
}

/* The perspective cube a ray meets first within tmax, or -1.  The ray starts
 * at o and runs along d (d[0], d[1]: a unit vector along the floor, d[2]: the
 * slope); *t is how far along the floor it gets, face the normal of the side
 * it meets in the cube's own frame - (0,0) for the top or the underside. */
static int cube_on_ray(const Game *g, const float o[3], const float d[3], float tmax, float *t, int face[2])
{
    int best = -1;
    for (int i = 0; i < g->ncube; i++) {
        const Cube *c = &g->cube[i];
        if (!c->persp || !c->alive || c->sunk)
            continue;
        float r = game_cube_r(c), co = cosf(c->rot), si = sinf(c->rot), rx = o[0] - c->x, ry = o[1] - c->y;
        float l[3] = { rx * co + ry * si, -rx * si + ry * co, o[2] - (c->z + r) };
        float ld[3] = { d[0] * co + d[1] * si, -d[0] * si + d[1] * co, d[2] };
        float tin = -1e30f, tout = 1e30f;
        int axis = 0;
        bool miss = false;
        for (int k = 0; k < 3 && !miss; k++) {
            if (fabsf(ld[k]) < 1e-7f) {
                miss = fabsf(l[k]) > r;
                continue;
            }
            float t1 = (-r - l[k]) / ld[k], t2 = (r - l[k]) / ld[k];
            if (fminf(t1, t2) > tin) {
                tin = fminf(t1, t2);
                axis = k;
            }
            tout = fminf(tout, fmaxf(t1, t2));
        }
        if (miss || tout <= tin || tin < 1e-4f || tin >= tmax)
            continue;
        tmax = *t = tin;
        best = i;
        face[0] = axis == 0 ? (ld[0] < 0.0f ? 1 : -1) : 0;
        face[1] = axis == 1 ? (ld[1] < 0.0f ? 1 : -1) : 0;
    }
    return best;
}

/* Ray through the grid; it passes mesh and linked rifts.  The vertical
 * angle decides whether the shot reaches a wall or lands on the floor /
 * ceiling first; those only take a rift where they are white panels.  A
 * perspective cube in the way takes one on its side, if it is big enough.
 * Returns true if the hit face can take a rift. */
bool game_trace_shot(const Game *g, float ox, float oy, float oz, float yaw, float pitch, ShotHit *h)
{
    float dx = cosf(yaw), dy = sinf(yaw), slope = tanf(pitch);
    memset(h, 0, sizeof *h);
    h->x = h->y = -1;
    h->ix = ox;
    h->iy = oy;
    h->iz = oz;
    for (int depth = 0; depth < 4; depth++) {
        /* distance (horizontal) until the floor or the ceiling is hit */
        float tv = slope < -1e-4f ? oz / -slope : slope > 1e-4f ? (WALL_H - oz) / slope : 1e30f;
        int cx = (int)floorf(ox), cy = (int)floorf(oy);
        int stx = dx > 0 ? 1 : -1, sty = dy > 0 ? 1 : -1;
        float tdx = fabsf(dx) < 1e-6f ? 1e30f : fabsf(1.0f / dx);
        float tdy = fabsf(dy) < 1e-6f ? 1e30f : fabsf(1.0f / dy);
        float tmx = fabsf(dx) < 1e-6f ? 1e30f : (dx > 0 ? ((float)cx + 1.0f - ox) : (ox - (float)cx)) * tdx;
        float tmy = fabsf(dy) < 1e-6f ? 1e30f : (dy > 0 ? ((float)cy + 1.0f - oy) : (oy - (float)cy)) * tdy;
        float t = 0;
        int side = 0, tile = T_EMPTY;
        bool hit = false;
        for (int n = 0; n < 256; n++) {
            if (tmx < tmy) {
                cx += stx;
                t = tmx;
                tmx += tdx;
                side = 0;
            } else {
                cy += sty;
                t = tmy;
                tmy += tdy;
                side = 1;
            }
            if (t > tv)
                break;
            tile = game_tile(g, cx, cy);
            if (game_blocks_view(g, tile)) {
                hit = true;
                break;
            }
        }
        float o[3] = { ox, oy, oz }, d[3] = { dx, dy, slope }, tc = 0.0f;
        int side_of[2] = { 0, 0 }, ci = cube_on_ray(g, o, d, hit ? t : tv, &tc, side_of);
        if (ci >= 0) { /* a perspective cube, before the wall or the floor */
            float px = ox + dx * tc, py = oy + dy * tc, pz = oz + slope * tc;
            h->ix = px;
            h->iy = py;
            h->iz = pz;
            if (!side_of[0] && !side_of[1])
                return false; /* its top or its underside: nothing sticks there */
            int k = 0;
            while (k < MAX_PORTALS && !(g->p[k].on && g->p[k].cube == ci + 1 && g->p[k].nx == side_of[0] && g->p[k].ny == side_of[1]))
                k++;
            if (k < MAX_PORTALS && game_linked(g, k)) { /* an open rift on that side: through it, if the shot is inside */
                float c[3], n[3], up[3], r[3], half = game_cube_r(&g->cube[ci]);
                game_rift_frame(g, &g->p[k], c, n, up, r);
                float eu = ((px - c[0]) * r[0] + (py - c[1]) * r[1]) / (RIFT_CUBE_A * half), ez = (pz - c[2]) / (RIFT_CUBE_ZR * half);
                if (eu * eu + ez * ez < 1.0f) {
                    shot_through(g, k, px, py, pz, &ox, &oy, &oz, &dx, &dy, &slope);
                    continue;
                }
            }
            h->x = h->y = RIFT_NO_CELL;
            h->nx = side_of[0];
            h->ny = side_of[1];
            h->cube = ci + 1;
            return game_cube_r(&g->cube[ci]) >= RIFT_CUBE_MIN;
        }
        if (!hit) { /* on the floor or the ceiling */
            float tt = tv < 200.0f ? tv : 0.0f;
            float px = ox + dx * tt, py = oy + dy * tt, pz = oz + slope * tt;
            h->ix = px;
            h->iy = py;
            h->iz = pz;
            if (tv >= 200.0f)
                return false;
            int fx = (int)floorf(px), fy = (int)floorf(py), fz = slope < 0.0f ? 1 : -1;
            int k = flat_at(g, fx, fy, fz);
            float ex = px - ((float)fx + 0.5f), ey = py - ((float)fy + 0.5f);
            if (k >= 0 && game_linked(g, k) && ex * ex + ey * ey < RIFT_R * RIFT_R) {
                shot_through(g, k, px, py, pz, &ox, &oy, &oz, &dx, &dy, &slope);
                continue;
            }
            int tile = game_tile(g, fx, fy);
            if (!(fz > 0 ? tile_white_floor(tile) : tile_white_ceil(tile)))
                return false; /* splashed */
            h->x = fx;
            h->y = fy;
            h->nz = fz;
            if (fabsf(dx) >= fabsf(dy))
                h->ux = dx > 0.0f ? 1 : -1;
            else
                h->uy = dy > 0.0f ? 1 : -1;
            return true;
        }
        int fnx = side == 0 ? -stx : 0, fny = side == 1 ? -sty : 0;
        float px = ox + dx * t, py = oy + dy * t, pz = oz + slope * t;
        h->x = cx;
        h->y = cy;
        h->nx = fnx;
        h->ny = fny;
        h->ix = px;
        h->iy = py;
        h->iz = pz;
        int k = game_portal_face(g, cx, cy, fnx, fny);
        if (k >= 0 && game_linked(g, k) && rift_free(&g->p[k ^ 1])) {
            shot_through(g, k, px, py, pz, &ox, &oy, &oz, &dx, &dy, &slope);
            continue;
        }
        if (k >= 0 && game_linked(g, k)) { /* shots fly through rifts too */
            game_portal_xform(g, k, &px, &py, &dx, &dy);
            const Portal *o = &g->p[k ^ 1];
            ox = px + (float)o->nx * 0.001f;
            oy = py + (float)o->ny * 0.001f;
            oz = pz;
            continue;
        }
        int fx = cx + fnx, fy = cy + fny;
        return tile == T_WALL && !game_solid(g, fx, fy) && fx >= 0 && fy >= 0 && fx < g->lv.w && fy < g->lv.h;
    }
    return false;
}

static void fire(Game *g, int which)
{
    ShotHit h;
    bool ok = game_trace_shot(g, g->px, g->py, g->pz + EYE_H, g->yaw, g->pitch, &h);
    for (int k = 0; ok && k < MAX_PORTALS; k++) { /* one rift per face, whoever it belongs to */
        const Portal *o = &g->p[k];
        if (k != which && o->on && o->x == h.x && o->y == h.y && o->nx == h.nx && o->ny == h.ny && o->nz == h.nz &&
            o->cube == h.cube)
            ok = false;
    }
    g->shots++;
    g->shot_x = h.ix;
    g->shot_y = h.iy;
    g->shot_z = h.iz;
    g->shot_life = 14;
    g->shot_who = which;
    g->shot_ok = ok;
    const Portal *other = &g->p[which ^ 1];
    if (ok && h.nz && other->on && other->nz) { /* two flat ends point the same way: falling between them never turns you */
        h.ux = other->ux;
        h.uy = other->uy;
    }
    if (ok) {
        g->p[which] = (Portal){ true, h.x, h.y, h.nx, h.ny, h.nz, h.ux, h.uy, h.cube };
        g->fx |= FX_SHOT_OK;
    } else {
        g->fx |= FX_SHOT_FAIL;
    }
}

/* ---- life cycle ---------------------------------------------------------- */

static float face_yaw(int face)
{
    return (float)face * (float)M_PI_2;
}

static void respawn(Game *g)
{
    bool second = g->who == 1 && g->lv.two;
    g->px = (float)(second ? g->lv.tx : g->lv.sx) + 0.5f;
    g->py = (float)(second ? g->lv.ty : g->lv.sy) + 0.5f;
    g->pz = g->vx = g->vy = g->vz = 0;
    g->yaw = face_yaw(second ? g->lv.tface : g->lv.sface);
    g->pitch = 0;
    g->ground = true;
    g->beam = 0;
    g->jump_buf = 0;
}

static void die(Game *g)
{
    if (g->dead)
        return;
    g->dead = 50;
    g->deaths++;
    g->fx |= FX_DIE;
    if (g->held >= 0)
        lose_cube(g, g->held);
}

void game_init(Game *g, const Level *lv)
{
    game_init_coop(g, lv, -1);
}

/* who: -1 = alone, 0 / 1 = first / second player of a co-op game.  The first
 * player moves the cubes until the other one grabs them. */
void game_init_coop(Game *g, const Level *lv, int who)
{
    memset(g, 0, sizeof *g);
    g->lv = *lv;
    memcpy(g->t, lv->t, sizeof g->t);
    g->held = -1;
    g->coop = who >= 0;
    g->who = who > 0 ? 1 : 0;
    respawn(g);
    for (int i = 0; i < lv->ncube && i < MAX_CUBES; i++) {
        Cube *c = &g->cube[g->ncube++];
        c->sx = lv->cx[i];
        c->sy = lv->cy[i];
        c->x = (float)c->sx + 0.5f;
        c->y = (float)c->sy + 0.5f;
        c->alive = true;
        c->remote = g->who == 1;
        c->persp = lv->ckind[i] == 1;
        c->size = 1.0f;
    }
    for (int y = 0; y < lv->h; y++)
        for (int x = 0; x < lv->w; x++) {
            if (lv->t[y][x] == T_COIN)
                g->coins_total++;
            if (tile_button(lv->t[y][x]) >= 0 && g->nbtn < MAX_BUTTONS) {
                g->btn_x[g->nbtn] = x;
                g->btn_y[g->nbtn] = y;
                g->btn_ch[g->nbtn] = tile_button(lv->t[y][x]);
                g->nbtn++;
            }
        }
    find_eyes(g);
    update_doors(g);
    g->fx = 0;
}

static void pad_dir(int t, float *dx, float *dy)
{
    *dx = t == T_PAD_E ? 1.0f : t == T_PAD_W ? -1.0f : 0.0f;
    *dy = t == T_PAD_S ? 1.0f : t == T_PAD_N ? -1.0f : 0.0f;
}

void game_finish(Game *g, uint32_t ticks)
{
    if (!g->won) {
        g->won = true;
        g->win_tick = ticks ? ticks : g->tick;
        g->fx |= FX_WIN;
    }
}

bool game_take_coin(Game *g, int x, int y)
{
    if (x < 0 || y < 0 || x >= g->lv.w || y >= g->lv.h || g->t[y][x] != T_COIN)
        return false;
    g->t[y][x] = T_EMPTY;
    g->coins++;
    return true;
}

/* ---- tick phases -------------------------------------------------------- */

static void update_look(Game *g, const TickInput *in)
{
    if (in->has_aim) {
        g->yaw = in->aim;
        g->pitch = fminf(fmaxf(in->pitch, -PITCH_MAX), PITCH_MAX);
    }
    if (in->btn & IN_TURN_L)
        g->yaw -= TURN * DT;
    if (in->btn & IN_TURN_R)
        g->yaw += TURN * DT;
    if (in->btn & IN_LOOK_UP)
        g->pitch = fminf(g->pitch + LOOK * DT, PITCH_MAX);
    if (in->btn & IN_LOOK_DOWN)
        g->pitch = fmaxf(g->pitch - LOOK * DT, -PITCH_MAX);
    g->yaw = atan2f(sinf(g->yaw), cosf(g->yaw));
}

static void apply_actions(Game *g, const TickInput *in)
{
    if (in->btn & IN_FIRE_A)
        fire(g, 0);
    if (in->btn & IN_FIRE_B)
        fire(g, 1);
    if (in->btn & IN_USE)
        use_action(g);
    if (in->btn & IN_CLEAR)
        g->p[0].on = g->p[1].on = false;
    if (in->btn & IN_PING) { /* mark the spot you are looking at for your partner */
        ShotHit h;
        Ping *q = &g->ping[0];
        game_trace_shot(g, g->px, g->py, g->pz + EYE_H, g->yaw, g->pitch, &h);
        q->x = h.ix;
        q->y = h.iy;
        q->z = h.iz;
        q->life = PING_LIFE;
        g->fx |= FX_PING;
    }
    if (in->btn & IN_JUMP)
        g->jump_buf = 8;
}

/* Accelerate towards the wished velocity, preserving air momentum. */
static void update_velocity(Game *g, const TickInput *in)
{
    float fx = cosf(g->yaw), fy = sinf(g->yaw);
    float f = (float)(!!(in->btn & IN_FWD) - !!(in->btn & IN_BACK));
    float s = (float)(!!(in->btn & IN_RIGHT) - !!(in->btn & IN_LEFT));
    float wx = fx * f - fy * s, wy = fy * f + fx * s;
    float wl = sqrtf(wx * wx + wy * wy);
    if (wl > 1.0f) {
        wx /= wl;
        wy /= wl;
    }
    float walk = WALK * ((in->btn & IN_SPRINT) ? SPRINT : 1.0f);
    if (g->ground) {
        float dvx = wx * walk - g->vx, dvy = wy * walk - g->vy;
        float dl = sqrtf(dvx * dvx + dvy * dvy);
        float maxdv = (wl > 0 ? ACCEL : FRICTION) * DT;
        if (dl > maxdv) {
            dvx *= maxdv / dl;
            dvy *= maxdv / dl;
        }
        g->vx += dvx;
        g->vy += dvy;
        float spd = sqrtf(g->vx * g->vx + g->vy * g->vy);
        g->walk += spd * DT * 2.2f;
    } else { /* air control: steer, but never speed up past the current speed */
        float before = sqrtf(g->vx * g->vx + g->vy * g->vy);
        g->vx += wx * AIR_ACCEL * DT;
        g->vy += wy * AIR_ACCEL * DT;
        float after = sqrtf(g->vx * g->vx + g->vy * g->vy), cap = fmaxf(before, walk);
        if (after > cap) {
            g->vx *= cap / after;
            g->vy *= cap / after;
        }
    }
}

/* Draw the player towards the middle of cell (cx,cy), at most step a tick,
 * and take its sideways speed: inside a flat rift, over an up pad. */
static void funnel(Game *g, int cx, int cy, float step)
{
    g->vx = g->vy = 0.0f;
    float dx = (float)cx + 0.5f - g->px, dy = (float)cy + 0.5f - g->py, d = sqrtf(dx * dx + dy * dy);
    if (d < 1e-4f)
        return;
    step = fminf(step, d);
    float nx = g->px + dx / d * step, ny = g->py + dy / d * step;
    if (!circle_hits(g, nx, ny, PLAYER_R, -1, true, NULL, NULL)) {
        g->px = nx;
        g->py = ny;
    }
}

static void update_vertical(Game *g)
{
    if (g->jump_buf > 0) {
        g->jump_buf--;
        if (g->ground) {
            g->vz = JUMP_V;
            g->ground = false;
            g->jump_buf = 0;
            g->fx |= FX_JUMP;
        }
    }
    if (g->ground && flat_rift(g, g->px, g->py, 1) >= 0)
        g->ground = false; /* a rift opened under you, or you stepped onto one */
    if (!g->ground) {
        g->vz -= GRAV * DT;
        if (g->vz < -VZ_MAX)
            g->vz = -VZ_MAX;
        g->pz += g->vz * DT;
        int down = flat_rift(g, g->px, g->py, 1), up = flat_rift(g, g->px, g->py, -1);
        if (g->pz > Z_MAX && up < 0) {
            g->pz = Z_MAX;
            if (g->vz > 0)
                g->vz = 0;
        }
        if (g->pz <= 0.0f && down < 0) { /* also: the rift you were sinking into closed */
            g->pz = 0.0f;
            g->vz = 0.0f;
            g->ground = true;
        }
        int cx = (int)floorf(g->px), cy = (int)floorf(g->py);
        if (g->beam > 0 && g->vz > 0.0f && game_tile(g, cx, cy) == T_PAD_UP) {
            g->beam--;
            funnel(g, cx, cy, 0.08f); /* the pad throws you straight up into the middle of its ceiling */
        } else {
            g->beam = 0;
        }
        if ((down >= 0 && g->pz < 0.0f) || (up >= 0 && g->pz > Z_MAX))
            funnel(g, cx, cy, FUNNEL);
        if (down >= 0 && g->pz + EYE_H < 0.0f)
            teleport3(g, down);
        else if (up >= 0 && g->pz + EYE_H > WALL_H)
            teleport3(g, up);
    }
}

/* Floor hazards, launch pads, coins and nearby exits, after movement. */
static void update_floor(Game *g)
{
    int cx = (int)floorf(g->px), cy = (int)floorf(g->py);
    int tile = game_tile(g, cx, cy);
    if (g->ground) {
        if (deadly_floor(g, g->px, g->py))
            die(g);
        else if (tile >= T_PAD_N && tile <= T_PAD_W) {
            float dx, dy;
            pad_dir(tile, &dx, &dy);
            g->vx = dx * PAD_H;
            g->vy = dy * PAD_H;
            g->vz = PAD_V;
            g->ground = false;
            g->fx |= FX_PAD;
        } else if (tile == T_PAD_UP) {
            g->vx = g->vy = 0.0f;
            g->vz = PAD_UP_V;
            g->ground = false;
            g->beam = 20;
            g->fx |= FX_PAD;
        }
    }
    if (tile == T_COIN && g->pz < 1.0f) {
        float dx = g->px - ((float)cx + 0.5f), dy = g->py - ((float)cy + 0.5f);
        if (dx * dx + dy * dy < 0.2f) {
            game_take_coin(g, cx, cy);
            g->coin_x = cx;
            g->coin_y = cy;
            g->fx |= FX_COIN;
        }
    }
    /* touching an exit door from any side (co-op: waiting next to it is enough) */
    float reach = PLAYER_R + (g->coop ? 0.30f : 0.04f);
    for (int oy = -1; oy <= 1; oy++)
        for (int ox = -1; ox <= 1; ox++) {
            if (game_tile(g, cx + ox, cy + oy) != T_EXIT)
                continue;
            float nx = fmaxf((float)(cx + ox), fminf(g->px, (float)(cx + ox + 1)));
            float ny = fmaxf((float)(cy + oy), fminf(g->py, (float)(cy + oy + 1)));
            float dx = g->px - nx, dy = g->py - ny;
            if (dx * dx + dy * dy < reach * reach)
                win(g);
        }
    if (g->dead)
        g->at_exit = false;
    if (g->coop && g->at_exit && g->peer.on && g->peer.at_exit && !g->peer.dead)
        game_finish(g, 0);
}

/* Cubes settle before buttons and bridges respond to this tick's world. */
static void update_world(Game *g)
{
    update_cubes(g);
    update_plugs(g);
    update_doors(g);
    update_bridge(g);
}

void game_tick(Game *g, const TickInput *in)
{
    g->fx = 0;
    g->tick++;
    if (g->shot_life > 0)
        g->shot_life--;
    for (int k = 0; k < 2; k++)
        if (g->ping[k].life > 0)
            g->ping[k].life--;
    if (g->won)
        return;
    g->at_exit = false;

    if (g->dead > 0) {
        g->sight = false;
        if (--g->dead == 0)
            respawn(g);
        update_world(g);
        return;
    }

    update_look(g, in);
    apply_actions(g, in);
    update_velocity(g, in);
    update_vertical(g);
    unstick(g);
    move_player(g);
    update_floor(g);
    update_eye(g, in);
    update_world(g);
}
