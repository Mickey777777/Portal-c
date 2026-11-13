/* Picture level regressions: what the game shows on which link, second by
 * second.  No terminal, sleeps or real clock. */
#include "pace.h"

#include <stdio.h>

static int failures;

#define CHECK(test, ...) do { \
    if (!(test)) { \
        fprintf(stderr, "%s:%d: ", __func__, __LINE__); \
        fprintf(stderr, __VA_ARGS__); \
        fputc('\n', stderr); \
        failures++; \
    } \
} while (0)

#define FULL 1000000 /* bytes a second that turning at full detail and 60 fps needs here */
#define FAST 5000000 /* a link that carries that easily */
#define SLOW 300000  /* ... and one that carries the 20 fps level only */
#define STALL 26000  /* what came through in a second in which the network stalled */

static uint64_t g_now = 1000000; /* the pretend clock, ms */

static int target_of(const Pace *p)
{
    return 60 / PACE_LOAD[p->level].div;
}

/* One second of play, as the game measures it. */
static void second(Pace *p, int fps, int bytes, int capacity, int delivery)
{
    g_now += 1000;
    PaceSecond s = { .fps = fps, .target = target_of(p), .bytes = bytes,
                     .capacity = capacity, .delivery = delivery, .window = 4, .now = g_now };
    pace_second(p, &s, true);
}

/* One second of turning at full speed over a link of `link` bytes a second.
 * Returns whether frames were held back. */
static bool turn(Pace *p, int link)
{
    int target = target_of(p);
    int wants = (int)((float)FULL * PACE_LOAD[p->level].cost);
    if (wants <= link) {
        second(p, target, wants, 0, 0);
        return false;
    }
    /* frames queue: the round-trip fit and the backlog both show the link's speed */
    second(p, (int)((int64_t)target * link / wants), link, link, link);
    return true;
}

static void test_fast_link(void)
{
    Pace p = { 0 };
    for (int s = 0; s < 120; s++) {
        turn(&p, FAST);
        CHECK(p.level == 0, "level %d in second %d on a link that carries everything", p.level, s);
    }
}

static void test_slow_link_settles(void)
{
    Pace p = { 0 };
    for (int s = 0; s < 8; s++)
        turn(&p, SLOW);
    CHECK((float)FULL * PACE_LOAD[p.level].cost <= (float)SLOW,
          "level %d after 8 seconds needs more than the link carries", p.level);
    CHECK(p.level == PACE_LEVELS - 1, "level %d, expected the one level that fits", p.level);
}

/* A level that does not fit is tried again, but ever more rarely. */
static void test_slow_link_rarely_probes(void)
{
    Pace p = { 0 };
    int held_back = 0, late = 0;
    for (int s = 0; s < 600; s++) {
        bool bad = turn(&p, SLOW);
        held_back += bad;
        late += bad && s >= 300;
    }
    CHECK(held_back <= 8, "%d seconds with frames held back in ten minutes", held_back);
    CHECK(late <= 2, "%d seconds with frames held back in the second five minutes", late);
}

/* Back up one level at a time, each one tried for a few seconds first. */
static void test_climbs_step_by_step(void)
{
    Pace p = { 0 };
    for (int s = 0; s < 5; s++)
        turn(&p, SLOW);
    int was = p.level, last_step = -100;
    for (int s = 0; s < 120; s++) {
        turn(&p, FAST);
        if (p.level != was) {
            CHECK(p.level == was - 1, "from level %d to %d in one step", was, p.level);
            CHECK(s - last_step >= 4, "two steps up only %d seconds apart", s - last_step);
            last_step = s;
            was = p.level;
        }
    }
    CHECK(p.level == 0, "level %d two minutes after the link became fast", p.level);
}

/* Once the link is fast again a higher level is tried soon. */
static void test_tries_again_soon(void)
{
    Pace p = { 0 };
    for (int s = 0; s < 5; s++)
        turn(&p, SLOW);
    int was = p.level, first = -1;
    for (int s = 1; s <= 120 && first < 0; s++) {
        turn(&p, FAST);
        if (p.level < was)
            first = s;
    }
    CHECK(first >= 0 && first <= 11, "first step up %d seconds after the link became fast", first);
}

/* The network stalls for two seconds on a link that is fine otherwise. */
static void test_short_stall(void)
{
    Pace p = { 0 };
    for (int s = 0; s < 60; s++)
        turn(&p, FAST);
    turn(&p, STALL);
    turn(&p, STALL);
    int smooth = -1, full = -1;
    for (int s = 1; s <= 600; s++) {
        turn(&p, FAST);
        if (smooth < 0 && target_of(&p) == 60)
            smooth = s;
        if (full < 0 && p.level == 0)
            full = s;
    }
    CHECK(smooth >= 0 && smooth <= 20, "60 fps again %d seconds after a two-second stall", smooth);
    CHECK(full >= 0 && full <= 35, "full detail again %d seconds after a two-second stall", full);
}

/* One slow second on a level that has been running costs detail, not frames. */
static void test_one_slow_second(void)
{
    Pace p = { 0 };
    for (int s = 0; s < 60; s++)
        turn(&p, FAST);
    second(&p, 19, 16212, 4500000, 26362); /* a player's log: Wi-Fi stalled while little was being sent */
    CHECK(target_of(&p) == 60, "%d fps after a single slow second", target_of(&p));
}

/* ... and when the next second is slow too, the level follows the link at once. */
static void test_two_slow_seconds(void)
{
    Pace p = { 0 };
    for (int s = 0; s < 60; s++)
        turn(&p, FAST);
    turn(&p, SLOW);
    turn(&p, SLOW);
    CHECK((float)FULL * PACE_LOAD[p.level].cost <= (float)SLOW,
          "level %d after two slow seconds needs more than the link carries", p.level);
}

/* Stalls that come minutes apart are each treated like the first. */
static void test_stalls_minutes_apart(void)
{
    Pace p = { 0 };
    int full = -1;
    for (int round = 0; round < 3; round++) {
        for (int s = 0; s < 100; s++)
            turn(&p, FAST);
        turn(&p, STALL);
        turn(&p, STALL);
    }
    for (int s = 1; s <= 600 && full < 0; s++) {
        turn(&p, FAST);
        if (p.level == 0)
            full = s;
    }
    CHECK(full >= 0 && full <= 35, "full detail again %d seconds after the third stall", full);
}

int main(void)
{
    test_fast_link();
    test_slow_link_settles();
    test_slow_link_rarely_probes();
    test_climbs_step_by_step();
    test_tries_again_soon();
    test_short_stall();
    test_one_slow_second();
    test_two_slow_seconds();
    test_stalls_minutes_apart();
    printf("picture level: %s (%d failures)\n", failures ? "FAILED" : "ALL PASSED", failures);
    return failures ? 1 : 0;
}
