/*
 * pace.h - which picture the link can carry: detail and frame rate, decided
 *          once a second from what the terminal reported in that second.
 */
#ifndef RIFT_PACE_H
#define RIFT_PACE_H

#include <stdbool.h>
#include <stdint.h>

/*
 * What to give up when the terminal cannot display 60 full frames a second,
 * from "nothing" to "a lot".  Every frame is always sent complete and exact -
 * nothing is ever left over from an earlier frame.  Detail hardly changes how
 * a still picture looks but a moving one needs fewer bytes; the frame rate
 * goes last, and then to an even 30 rather than to whatever happens to fit.
 */
typedef struct {
    int div, detail; /* a frame every div ticks; view detail */
    bool motion;     /* flat shading only while the view turns fast */
    float cost;      /* measured bytes per second relative to level 0, turning at full speed */
} PaceLoad;

#define PACE_LEVELS 6
extern const PaceLoad PACE_LOAD[PACE_LEVELS];

/* Zero initialization is valid.  All fields but level belong to pace.c. */
typedef struct {
    int level;                                   /* index into PACE_LOAD */
    uint64_t ban_until[PACE_LEVELS], ban_for[PACE_LEVELS]; /* levels that just proved too much are left alone for a while */
    float peak;                                  /* most bytes per second this level needed lately */
    int good_secs;
    float held;                                  /* bytes per second the link delivered when it last was the limit */
    uint64_t held_at;
    uint64_t slow_at, rose_at, fell_at;          /* the last second the link was the limit; the last step up, and down */
} Pace;

/* One second of play. */
typedef struct {
    int fps, target; /* frames shown, and how many the level asks for */
    int bytes;       /* what those frames came to */
    int capacity;    /* bytes per second from the round-trip fit; 0 = the link's speed is not what limits us */
    int delivery;    /* bytes per second measured over the backlogged part of the second; 0 = none */
    int window;      /* frames allowed in flight */
    uint64_t now;    /* ms */
} PaceSecond;

/* Takes one second of play and, when adapt is set, picks p->level for the next.
 * Returns the link's bytes per second for the log: what it delivered if its
 * speed held frames back in this second, the capacity given if not. */
int pace_second(Pace *p, const PaceSecond *s, bool adapt);

#endif
