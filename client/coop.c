/*
 * coop.c - snapshots that keep the two worlds of a co-op game alike.
 *
 * Authority is split so that nothing has to wait for the network:
 *   - your body and your two rifts are yours;
 *   - a cube belongs to whoever grabbed it last (the first player to begin
 *     with).  Every grab raises the cube's version; a snapshot with a higher
 *     version takes the cube over, and when both grab in the same instant the
 *     first player keeps it.  A perspective cube comes with its size: how big
 *     it is depends on where its carrier stands and looks;
 *   - buttons, doors and bridges are not sent at all: both sides work them
 *     out from the same bodies and cubes, from how far each player says its
 *     window is squeezed, and from whether it says it has the picture of an
 *     eye plate in view (only the player knows where it is looking).
 *
 * Everything in a snapshot comes from the network, so it is checked before
 * it is allowed into the world.
 */
#include "coop.h"

#include <math.h>
#include <string.h>

void coop_snap(const Game *g, CoopSnap *s)
{
    memset(s, 0, sizeof *s);
    s->x = g->px;
    s->y = g->py;
    s->z = g->pz;
    s->yaw = g->yaw;
    s->flags = (uint8_t)((g->dead ? CS_DEAD : 0) | (g->at_exit ? CS_AT_EXIT : 0) | (g->sight ? CS_SIGHT : 0));
    s->deaths = (uint16_t)g->deaths;
    s->shots = (uint16_t)g->shots;
    s->squeeze = g->squeeze;
    s->p[0] = g->p[0];
    s->p[1] = g->p[1];
    for (int i = 0; i < g->ncube; i++) {
        const Cube *c = &g->cube[i];
        if (c->remote)
            continue;
        s->cube[s->ncube++] = (CoopCube){ (uint8_t)i, (uint8_t)((c->alive ? CC_ALIVE : 0) | (c->held ? CC_HELD : 0) |
                                                                 (c->sunk ? CC_SUNK : 0)),
                                          c->ver, c->x, c->y, c->z, c->size, c->rot };
    }
}

static bool sane(const Game *g, float x, float y, float z)
{
    return isfinite(x) && isfinite(y) && isfinite(z) && x >= 0.0f && y >= 0.0f && x <= (float)g->lv.w &&
           y <= (float)g->lv.h && z >= -1.0f && z <= WALL_H + 1.0f;
}

static bool same_face(const Portal *a, const Portal *b)
{
    return a->x == b->x && a->y == b->y && a->nx == b->nx && a->ny == b->ny && a->nz == b->nz && a->cube == b->cube;
}

bool coop_apply(Game *g, const CoopSnap *s, bool host, float ease)
{
    bool closed = false;
    if (!sane(g, s->x, s->y, s->z) || !isfinite(s->yaw))
        return false;

    /* the partner's body: glide to where it is now, jump when it went through
     * a rift or back to its start */
    Peer *q = &g->peer;
    float dx = s->x - q->x, dy = s->y - q->y;
    float step = 0.0f; /* how far the shown figure moves this time: drives its legs */
    if (!q->on || ease >= 1.0f || dx * dx + dy * dy > 1.0f) {
        q->x = s->x;
        q->y = s->y;
        q->z = s->z;
        q->yaw = s->yaw;
    } else {
        q->x += dx * ease;
        q->y += dy * ease;
        q->z += (s->z - q->z) * ease;
        q->yaw += atan2f(sinf(s->yaw - q->yaw), cosf(s->yaw - q->yaw)) * ease;
        step = sqrtf(dx * dx + dy * dy) * ease;
    }
    q->walk += step * 2.2f; /* the same pace as the player's own head bob (game.c) */
    q->stride += (fminf(step * 20.0f, 1.0f) - q->stride) * 0.15f;
    q->on = true;
    q->dead = (s->flags & CS_DEAD) != 0;
    q->at_exit = (s->flags & CS_AT_EXIT) != 0;
    q->sight = (s->flags & CS_SIGHT) != 0 && !q->dead;
    q->deaths = s->deaths;
    q->shots = s->shots;
    q->squeeze = isfinite(s->squeeze) ? fminf(fmaxf(s->squeeze, 0.0f), 1.0f) : 0.0f;

    /* its rifts.  One face holds one rift: if both players opened one on the
     * same face before they knew of the other's, the first player's stays. */
    for (int k = 0; k < 2; k++) {
        Portal r = s->p[k];
        bool unit = (r.nx == 0) != (r.ny == 0) && r.nx >= -1 && r.nx <= 1 && r.ny >= -1 && r.ny <= 1 && r.nz == 0;
        bool flat = r.nx == 0 && r.ny == 0 && (r.nz == 1 || r.nz == -1) && (r.ux == 0) != (r.uy == 0) &&
                    r.ux >= -1 && r.ux <= 1 && r.uy >= -1 && r.uy <= 1; /* on a floor or a ceiling */
        bool cubic = unit && r.cube > 0 && r.cube <= g->ncube && g->cube[r.cube - 1].persp; /* on a side of a cube */
        if (r.on && (r.cube ? !cubic : (!unit && !flat) || r.x < 0 || r.y < 0 || r.x >= g->lv.w || r.y >= g->lv.h))
            r.on = false;
        if (r.cube)
            r.x = r.y = RIFT_NO_CELL;
        for (int j = 0; r.on && j < 2; j++) {
            if (!g->p[j].on || !same_face(&g->p[j], &r))
                continue;
            if (host) {
                r.on = false;
            } else {
                g->p[j].on = false;
                closed = true;
            }
        }
        g->p[2 + k] = r;
    }

    /* the cubes it has authority over */
    for (int i = 0; i < s->ncube && i < MAX_CUBES; i++) {
        const CoopCube *cc = &s->cube[i];
        if (cc->idx >= g->ncube || !sane(g, cc->x, cc->y, cc->z))
            continue;
        Cube *c = &g->cube[cc->idx];
        if (!(cc->ver > c->ver || (cc->ver == c->ver && (c->remote || !host))))
            continue; /* an old claim: we grabbed it since */
        if (g->held == cc->idx)
            g->held = -1;
        bool alive = (cc->flags & CC_ALIVE) != 0;
        float ex = cc->x - c->x, ey = cc->y - c->y;
        if (c->remote && c->alive && alive && ease < 1.0f && ex * ex + ey * ey < 1.0f) {
            c->x += ex * ease;
            c->y += ey * ease;
            c->z += (cc->z - c->z) * ease;
        } else {
            c->x = cc->x;
            c->y = cc->y;
            c->z = cc->z;
        }
        if (c->persp && isfinite(cc->size) && isfinite(cc->rot)) { /* only its carrier knows how big it looks */
            c->size = fminf(fmaxf(cc->size, CUBE_SIZE_MIN), CUBE_SIZE_MAX);
            c->rot = cc->rot;
        }
        c->vz = 0.0f;
        c->remote = true;
        c->ver = cc->ver;
        c->alive = alive;
        c->held = alive && (cc->flags & CC_HELD) != 0;
        c->sunk = alive && c->persp && !c->held && (cc->flags & CC_SUNK) != 0;
    }
    return closed;
}
