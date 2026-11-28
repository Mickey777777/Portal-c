/*
 * game.c - deterministic fixed-step first-person simulation (60 ticks/s).
 *
 * The player is a circle (radius PLAYER_R) sliding through a tile grid with
 * axis-separated collision.  A wall face that carries a linked rift does not
 * block: once the player's centre crosses that face it is carried to the
 * partner rift, and its position, velocity and view direction are rotated by
 * the angle between the two faces - so momentum is conserved ("fling").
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
#define Z_MAX     (WALL_H - 0.8f)
#define HOLD_DIST 0.6f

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
        if (p->on && p->x == x && p->y == y && p->nx == nx && p->ny == ny)
            return k;
    }
    return -1;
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

/* Can a circle at (x,y) move into wall cell (cx,cy) because a linked rift on
 * the face it is standing in front of opens it? */
static bool portal_passable(const Game *g, int cx, int cy, float x, float y, float r)
{
    for (int k = 0; k < MAX_PORTALS; k++) {
        const Portal *p = &g->p[k];
        if (!game_linked(g, k) || p->x != cx || p->y != cy)
            continue;
        float s, u;
        portal_local(p, x, y, &s, &u);
        if (s > -0.05f && fabsf(u) < 0.5f - r + 0.02f)
            return true;
    }
    return false;
}

/* ---- collision ---------------------------------------------------------- */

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
        if (i == self_cube || !c->alive || c->held)
            continue;
        float dx = c->x - x, dy = c->y - y, rr = r + CUBE_R;
        if (dx * dx + dy * dy < rr * rr) {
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

/* Centre crossed a rift face: carry the player to the partner rift. */
static bool try_teleport(Game *g)
{
    int cx = (int)floorf(g->px), cy = (int)floorf(g->py);
    if (!game_solid(g, cx, cy))
        return false;
    int best = -1;
    float best_s = -1e9f;
    for (int k = 0; k < MAX_PORTALS; k++) {
        const Portal *p = &g->p[k];
        if (!game_linked(g, k) || p->x != cx || p->y != cy)
            continue;
        float s, u;
        portal_local(p, g->px, g->py, &s, &u);
        if (s < 0 && s > best_s && fabsf(u) < 0.5f) {
            best = k;
            best_s = s;
        }
    }
    if (best < 0)
        return false;
    game_portal_xform(g, best, &g->px, &g->py, &g->vx, &g->vy);
    g->yaw += game_portal_angle(g, best);
    g->yaw = atan2f(sinf(g->yaw), cosf(g->yaw));
    g->fx |= FX_TELEPORT;
    return true;
}

/* Pull the player towards the middle of a rift it is brushing against. */
static void portal_magnet(Game *g, int cx, int cy)
{
    for (int k = 0; k < MAX_PORTALS; k++) {
        const Portal *p = &g->p[k];
        if (!game_linked(g, k) || p->x != cx || p->y != cy)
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
        if (try_teleport(g)) {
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
    for (float d = 0.05f; d < 0.8f; d += 0.05f)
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
    if (!g->dead && g->pz < 0.05f && (int)floorf(g->px) == x && (int)floorf(g->py) == y)
        return true;
    const Peer *q = &g->peer;
    if (q->on && !q->dead && q->z < 0.05f && (int)floorf(q->x) == x && (int)floorf(q->y) == y)
        return true;
    for (int i = 0; i < g->ncube; i++) {
        const Cube *c = &g->cube[i];
        if (c->alive && !c->held && c->z < 0.05f && (int)floorf(c->x) == x && (int)floorf(c->y) == y)
            return true;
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
                if (g->cube[i].alive && !g->cube[i].held && overlaps_door(g, ch, g->cube[i].x, g->cube[i].y, CUBE_R))
                    open = true;
        }
        if (open != g->open[ch]) {
            g->open[ch] = open;
            g->fx |= FX_DOOR;
        }
    }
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

static void update_bridge(Game *g)
{
    int who = game_on_clamp(g);
    float want = 0.0f, step = 1.0f / BRIDGE_TRAVEL, was = g->bridge;
    if (who & 1)
        want = g->squeeze;
    if ((who & 2) && g->peer.squeeze > want)
        want = g->peer.squeeze;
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
    return t == T_ACID || (t == T_BRIDGE && game_bridge_depth(g, x, y, NULL) < 0.0f);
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

static void use_action(Game *g)
{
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
    int best = -1;
    float best_d = 1.15f;
    float fx = cosf(g->yaw), fy = sinf(g->yaw);
    for (int i = 0; i < g->ncube; i++) {
        const Cube *c = &g->cube[i];
        if (!c->alive || c->held) /* held: the partner has it */
            continue;
        float dx = c->x - g->px, dy = c->y - g->py, d = sqrtf(dx * dx + dy * dy);
        if (d < best_d && (d < 0.5f || (dx * fx + dy * fy) / d > 0.55f)) {
            best = i;
            best_d = d;
        }
    }
    if (best >= 0) {
        g->held = best;
        g->cube[best].held = true;
        g->cube[best].remote = false; /* ours to move from now on */
        g->cube[best].ver++;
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
                c->z = 0.6f;
                c->vz = 0;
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
        if (c->held) {
            game_held_pos(g, &c->x, &c->y);
            c->z = g->pz + 0.25f;
            continue;
        }
        if (c->z > 0.0f || c->vz > 0.0f) {
            c->vz -= GRAV * DT;
            c->z += c->vz * DT;
            if (c->z <= 0.0f) {
                c->z = 0.0f;
                c->vz = 0.0f;
            }
        }
        if (c->z <= 0.0f && deadly_floor(g, c->x, c->y))
            lose_cube(g, i);
    }
}

/* ---- shooting ------------------------------------------------------------ */

/* Ray through the grid; it passes mesh and linked rifts.  The vertical
 * angle decides whether the shot reaches a wall or lands on the floor /
 * ceiling first (those never take a rift).  Returns true if the hit face
 * can take a rift. */
bool game_trace_shot(const Game *g, float ox, float oy, float oz, float yaw, float pitch,
                     int *hx, int *hy, int *nx, int *ny, float *ix, float *iy, float *iz)
{
    float dx = cosf(yaw), dy = sinf(yaw), slope = tanf(pitch);
    *hx = *hy = -1;
    *nx = *ny = 0;
    *ix = ox;
    *iy = oy;
    *iz = oz;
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
        if (!hit) { /* splashed on the floor or ceiling */
            float tt = tv < 200.0f ? tv : 0.0f;
            *ix = ox + dx * tt;
            *iy = oy + dy * tt;
            *iz = oz + slope * tt;
            return false;
        }
        int fnx = side == 0 ? -stx : 0, fny = side == 1 ? -sty : 0;
        float px = ox + dx * t, py = oy + dy * t, pz = oz + slope * t;
        *hx = cx;
        *hy = cy;
        *nx = fnx;
        *ny = fny;
        *ix = px;
        *iy = py;
        *iz = pz;
        int k = game_portal_face(g, cx, cy, fnx, fny);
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
    int hx, hy, nx, ny;
    float ix, iy, iz;
    bool ok = game_trace_shot(g, g->px, g->py, g->pz + EYE_H, g->yaw, g->pitch, &hx, &hy, &nx, &ny, &ix, &iy, &iz);
    for (int k = 0; ok && k < MAX_PORTALS; k++) { /* one rift per face, whoever it belongs to */
        const Portal *o = &g->p[k];
        if (k != which && o->on && o->x == hx && o->y == hy && o->nx == nx && o->ny == ny)
            ok = false;
    }
    g->shots++;
    g->shot_x = ix;
    g->shot_y = iy;
    g->shot_z = iz;
    g->shot_life = 14;
    g->shot_who = which;
    g->shot_ok = ok;
    if (ok) {
        g->p[which] = (Portal){ true, hx, hy, nx, ny };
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
        int hx, hy, nx, ny;
        Ping *q = &g->ping[0];
        game_trace_shot(g, g->px, g->py, g->pz + EYE_H, g->yaw, g->pitch, &hx, &hy, &nx, &ny, &q->x, &q->y, &q->z);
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
    if (!g->ground) {
        g->vz -= GRAV * DT;
        g->pz += g->vz * DT;
        if (g->pz > Z_MAX) {
            g->pz = Z_MAX;
            if (g->vz > 0)
                g->vz = 0;
        }
        if (g->pz <= 0.0f) {
            g->pz = 0.0f;
            g->vz = 0.0f;
            g->ground = true;
        }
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
    update_world(g);
}
