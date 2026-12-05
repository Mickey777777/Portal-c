/*
 * pace.c - which picture the link can carry (see pace.h).
 *
 * Going down is decided by what happened: frames were held back, and the
 * round-trip fit says it was the link's speed (not its delay).  How far down,
 * and when to come back up, is decided by figures: what the link delivered
 * while it was the limit, against what a level needs.
 */
#include "pace.h"

#define PROBE_MS  5000  /* a level that fails this soon after it was stepped up to was the step too far */
#define REPEAT_MS 60000 /* a level that fails again this soon after its bar ended is barred for twice as long */
#define HELD_MS   10000 /* how long the link's speed measured at a limit keeps a higher level from being tried */

const PaceLoad PACE_LOAD[PACE_LEVELS] = {
    { 1, 0, false, 1.00f }, { 1, 0, true, 0.76f }, { 1, 2, false, 0.72f },
    { 2, 0, true, 0.38f },  { 2, 2, false, 0.34f }, { 3, 2, false, 0.24f },
};

int pace_second(Pace *p, const PaceSecond *s, bool adapt)
{
    int fps = s->fps, bytes = s->bytes, target = s->target;
    uint64_t now = s->now;
    int est = s->capacity, got = s->delivery;
    if (got <= 0 && est > 0 && s->window <= 1)
        got = est; /* so slow that only one frame at a time is under way: no backlog to measure, the fit has to do */
    /* Short of frames because the link is too slow for this level?  Then it
     * delivered less than the level wanted.  After a stall (a lost packet) the
     * backlog comes through much faster than that: not the link's speed. */
    bool limited = est > 0 && got > 0 && fps > 0 && fps < target - 3 &&
                   (float)got < (float)bytes * (float)target / (float)fps * 1.15f;
    if (limited) {
        p->held = p->held > 0.0f && now - p->held_at < 3000 ? 0.5f * p->held + 0.5f * (float)got : (float)got;
        p->held_at = now;
    }
    int link = limited ? got : est;
    if (!adapt)
        return link;
    p->peak = (float)bytes > p->peak * 0.95f ? (float)bytes : p->peak * 0.95f;
    if (limited) {
        bool again = p->slow_at && now - p->slow_at < 2500;     /* the second before was like this too */
        bool probe = p->rose_at && now - p->rose_at < PROBE_MS; /* this level was only just stepped up to */
        bool passing = p->fell_at && now - p->fell_at < 2500;   /* ... or come down to, a second ago */
        p->slow_at = now;
        p->good_secs = 0;
        if (p->level >= PACE_LEVELS - 1)
            return link;
        /* this level got fps/target of its frames through: go to one that needs no more than that */
        float fits = PACE_LOAD[p->level].cost * (float)fps / (float)target * 0.97f;
        int to = p->level + 1;
        while (to < PACE_LEVELS - 1 && PACE_LOAD[to].cost > fits)
            to++;
        if (!again && !probe) {
            /* One slow second on a level that has been running is as likely a
             * hiccup of the network as the link's speed: it costs detail, and
             * frames only when the next second says the same. */
            while (to > p->level && PACE_LOAD[to].div != PACE_LOAD[p->level].div)
                to--;
            if (to == p->level)
                return link;
        }
        /* A level that fails is left alone for a while, twice as long each time
         * it fails again soon after it was let back in: that is a link too slow
         * for it.  Failures further apart are each the first.  A level passed
         * on the way down has not had its try. */
        if (!passing) {
            bool repeat = p->ban_for[p->level] && now < p->ban_until[p->level] + REPEAT_MS;
            p->ban_for[p->level] = repeat ? (p->ban_for[p->level] < 240000 ? p->ban_for[p->level] * 2 : 480000) : 30000;
            p->ban_until[p->level] = now + p->ban_for[p->level];
        }
        p->peak *= PACE_LOAD[to].cost / PACE_LOAD[p->level].cost;
        p->level = to;
        p->fell_at = now;
        return link;
    }
    if (fps < target - 2) { /* short of frames, but not because of the link's speed (a stall, a far link warming up) */
        p->good_secs = 0;
        return link;
    }
    p->good_secs++;
    if (p->level == 0)
        return link;
    /* Running smoothly.  One step back up when it is not barred and - as long as
     * the link's capacity is known from a recent limit - should fit into it.
     * That figure is not trusted for long: a stall of the network looks like a
     * slow link while it lasts, and is over seconds later. */
    int to = p->level - 1;
    if (p->good_secs < 4 || now < p->ban_until[to])
        return link;
    if (p->held > 0.0f && now - p->held_at < HELD_MS && p->peak * PACE_LOAD[to].cost / PACE_LOAD[p->level].cost > p->held * 0.92f)
        return link;
    p->peak *= PACE_LOAD[to].cost / PACE_LOAD[p->level].cost;
    p->level = to;
    p->rose_at = now;
    p->good_secs = 0;
    return link;
}
