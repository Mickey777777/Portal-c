/*
 * coop.h - what two players of a co-op game tell each other about the world.
 *
 * Nobody simulates the other player.  Each side moves its own body, its own
 * two rifts and the cubes it has authority over, and sends a snapshot of
 * those a few dozen times a second; the receiver shows them and lets them
 * act on its world (buttons, doors, rifts to walk through).
 */
#ifndef RIFT_COOP_H
#define RIFT_COOP_H

#include "game.h"

enum { CS_DEAD = 1, CS_AT_EXIT = 2, CS_SIGHT = 4 }; /* SIGHT: has the picture of an eye plate in view */
enum { CC_ALIVE = 1, CC_HELD = 2, CC_SUNK = 4 }; /* SUNK: a perspective cube that fills a gap in the floor */

typedef struct {
    uint8_t idx, flags;
    uint16_t ver;
    float x, y, z;
    float size, rot; /* a perspective cube: how big it is right now, and how it is turned */
} CoopCube;

typedef struct {
    float x, y, z, yaw;
    uint8_t flags;
    uint16_t deaths, shots;
    float squeeze; /* how far the sender has narrowed its window, 0..1 (moves bridges from a clamp plate) */
    Portal p[2];
    int ncube;
    CoopCube cube[MAX_CUBES]; /* only the cubes the sender has authority over */
} CoopSnap;

void coop_snap(const Game *g, CoopSnap *s);
/* host: this side is the first player, who wins when two claims collide.
 * ease: 0..1, how far the shown partner moves towards the reported position
 * (1 = jump there).  Returns true when one of our own rifts had to close
 * because the partner's sits on that face. */
bool coop_apply(Game *g, const CoopSnap *s, bool host, float ease);

#endif
