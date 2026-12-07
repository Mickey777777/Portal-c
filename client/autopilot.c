/* ---- autopilot (testing) -----------------------------------------------------------
 * PORTAL_C_AUTOPILOT holds a script in the language of tests/simtest.c that
 * plays instead of the keyboard, so that two real game processes can be run
 * through the co-op chambers over a real connection.  One script per chamber,
 * separated by '|'.  Besides simtest's words (g G t a f w A B e J):
 *   d MASK   wait until the doors of these colours are open (1 orange, 2 cyan, 4 yellow)
 *   p        wait until the partner's rifts are linked
 *   n X Y    wait until the partner is near (X,Y)        x   ... is at the exit
 *   q        ping                                        R   restart the chamber (once)
 *   s PCT    wait until this window is squeezed PCT percent: a script cannot drag the
 *            edge of a window, so it asks for that with a line "squeeze CHAMBER PCT"
 *            in the log, and whoever runs it resizes the terminal (tests/coop_e2e.py)
 *   b        wait until the halves of the bridge have met
 *   v        wait until the partner has the picture of an eye plate in view
 *   c X Y    wait until a cube is near (X,Y), on the floor or in the air, carried by nobody
 * PORTAL_C_AUTOLOG names a file that gets a line per cleared chamber.
 */
#include "autopilot.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void auto_begin(Autopilot *ap, int chamber)
{
    const char *s = getenv("PORTAL_C_AUTOPILOT");
    ap->active = false;
    for (int i = 0; s && i < chamber; i++) {
        s = strchr(s, '|');
        s = s ? s + 1 : NULL;
    }
    if (!s)
        return;
    size_t n = strcspn(s, "|");
    if (n >= sizeof ap->buf)
        n = sizeof ap->buf - 1;
    memcpy(ap->buf, s, n);
    ap->buf[n] = '\0';
    ap->save = NULL;
    ap->first = ap->active = true;
    ap->op = 0;
    ap->pitch = 0.0f;
    ap->won_ticks = 0;
    ap->chamber = chamber;
}

void auto_log(const char *fmt, ...)
{
    const char *path = getenv("PORTAL_C_AUTOLOG");
    FILE *f = path ? fopen(path, "a") : NULL;
    if (!f)
        return;
    va_list va;
    va_start(va, fmt);
    vfprintf(f, fmt, va);
    va_end(va);
    fclose(f);
}

/* the input of one tick; *restart is set when the script asks for a restart */
void auto_step(Autopilot *ap, const Game *g, TickInput *in, bool *restart)
{
    for (int guard = 0; guard < 6; guard++) { /* words that take no time lead straight on to the next */
        if (!ap->op) {
            char *w = strtok_r(ap->first ? ap->buf : NULL, " ", &ap->save), *x = NULL, *y = NULL;
            ap->first = false;
            if (!w) {
                ap->op = '.';
                return;
            }
            ap->op = w[0];
            if (strchr("gGJnac", ap->op)) {
                x = strtok_r(NULL, " ", &ap->save);
                y = strtok_r(NULL, " ", &ap->save);
            } else if (strchr("tfwds", ap->op)) {
                x = strtok_r(NULL, " ", &ap->save);
            }
            ap->a = x ? (float)atof(x) : 0.0f;
            ap->b = y ? (float)atof(y) : 0.0f;
            ap->left = ap->op == 'f' || ap->op == 'w' ? (int)ap->a : 900;
            ap->fresh = true;
        }
        float dx = ap->a - g->px, dy = ap->b - g->py, qx = ap->a - g->peer.x, qy = ap->b - g->peer.y;
        bool next = false;
        switch (ap->op) {
        case '.': return;
        case 'g':
        case 'G':
        case 'J':
            if (dx * dx + dy * dy < 0.12f * 0.12f || ap->left-- <= 0 ||
                (ap->op == 'G' && !ap->fresh && (g->fx & FX_TELEPORT))) { /* G: or a rift took you */
                next = true;
                break;
            }
            in->btn = (uint16_t)(IN_FWD | (ap->op == 'J' && ap->fresh ? IN_JUMP : 0));
            in->has_aim = true;
            in->aim = atan2f(dy, dx);
            in->pitch = ap->pitch;
            ap->fresh = false;
            return;
        case 'a':
            ap->pitch = ap->b * (float)M_PI / 180.0f;
            /* fall through */
        case 't':
            in->has_aim = true;
            in->aim = ap->a * (float)M_PI / 180.0f;
            in->pitch = ap->pitch;
            ap->op = 0;
            return;
        case 'f':
        case 'w':
            if (ap->left-- <= 0) {
                next = true;
                break;
            }
            in->btn = ap->op == 'f' ? IN_FWD : 0;
            return;
        case 'A': in->btn = IN_FIRE_A; ap->op = 0; return;
        case 'B': in->btn = IN_FIRE_B; ap->op = 0; return;
        case 'e': in->btn = IN_USE; ap->op = 0; return;
        case 'q': in->btn = IN_PING; ap->op = 0; return;
        case 'd': next = (game_door_mask(g) & (int)ap->a) == (int)ap->a; break;
        case 'p': next = game_linked(g, 2); break;
        case 'b': next = g->bridge >= 1.0f; break;
        case 'v': next = g->peer.on && g->peer.sight; break;
        case 'c':
            for (int i = 0; i < g->ncube; i++) {
                const Cube *c = &g->cube[i];
                next |= c->alive && !c->held && hypotf(c->x - ap->a, c->y - ap->b) < 1.0f;
            }
            break;
        case 's':
            if (ap->fresh)
                auto_log("squeeze %d %d\n", ap->chamber + 1, (int)ap->a);
            ap->fresh = false;
            next = fabsf(g->squeeze * 100.0f - ap->a) < 5.0f;
            break;
        case 'x': next = g->peer.on && g->peer.at_exit; break;
        case 'n': next = g->peer.on && qx * qx + qy * qy < 0.7f * 0.7f; break;
        case 'R':
            ap->op = 0;
            if (!ap->restarted) {
                ap->restarted = true;
                *restart = true;
            }
            return;
        default: next = true; break;
        }
        if (!next)
            return; /* still waiting */
        ap->op = 0;
    }
}
