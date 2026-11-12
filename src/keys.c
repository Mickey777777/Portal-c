/*
 * keys.c - continuous legacy movement chords and precise held state.
 */
#include "keys.h"

#include <string.h>

enum { HK_FWD, HK_BACK, HK_LEFT, HK_RIGHT, HK_TURN_L, HK_TURN_R, HK_UP, HK_DOWN, HK_N };
enum {
    LEGACY_PULSE_MS = 100, STARTUP_MS = 750, STARTUP_MAX_MS = 1500,
    REPEAT_SAMPLE_MIN_MS = 10, REPEAT_MIN_MS = 60, REPEAT_MAX_MS = 180
};

static const uint16_t HK_BIT[HK_N] = {
    IN_FWD, IN_BACK, IN_LEFT, IN_RIGHT, IN_TURN_L, IN_TURN_R, IN_LOOK_UP, IN_LOOK_DOWN
};

/* A binding is a physical key (ignoring Shift); an action can have aliases. */
static const struct {
    int key, action;
} BINDING[] = {
    { 'w', HK_FWD }, { 's', HK_BACK }, { 'a', HK_LEFT }, { 'd', HK_RIGHT },
    { 'j', HK_TURN_L }, { 'l', HK_TURN_R }, { 'i', HK_UP }, { 'k', HK_DOWN },
    { K_LEFT, HK_TURN_L }, { K_RIGHT, HK_TURN_R }, { K_UP, HK_UP }, { K_DOWN, HK_DOWN },
    { K_STRAFE_L, HK_LEFT }, { K_STRAFE_R, HK_RIGHT }
};

void keys_reset(Keys *keys)
{
    memset(keys, 0, sizeof *keys);
    keys->startup_ms = STARTUP_MS;
}

static unsigned legacy_lease(unsigned interval)
{
    if (!interval)
        return LEGACY_PULSE_MS;
    unsigned lease = interval * 3 / 2 + 20;
    return lease < REPEAT_MIN_MS ? REPEAT_MIN_MS : lease > REPEAT_MAX_MS ? REPEAT_MAX_MS : lease;
}

static void walk_event(Keys *keys, int action, bool sprint, uint64_t now)
{
    unsigned bit = 1u << action;
    if (keys->walk.actions && now < keys->walk.last_ms)
        return;
    /* Observe a late first repeat before expiring the old chord. Otherwise
     * a delay longer than our initial grace would never be learned. */
    if (keys->walk.actions && keys->walk.leader == action && !keys->walk.repeating) {
        uint64_t delay = now - keys->walk.last_ms;
        if (delay > REPEAT_MAX_MS && delay <= STARTUP_MAX_MS) {
            unsigned grace = delay + 100 > STARTUP_MAX_MS ? STARTUP_MAX_MS : (unsigned)delay + 100;
            if (grace > keys->startup_ms)
                keys->startup_ms = grace;
        }
    }
    if (now > keys->walk.until_ms)
        memset(&keys->walk, 0, sizeof keys->walk);

    if (!keys->walk.actions || keys->walk.leader != action) {
        /* A silent member reporting again selects straight movement. A new
         * key adds its axis, replacing only the opposite on that axis. */
        if (keys->walk.actions & bit)
            keys->walk.actions = bit;
        else
            keys->walk.actions = (keys->walk.actions & ~(1u << (action ^ 1))) | bit;
        keys->walk.leader = action;
        keys->walk.repeating = false;
        keys->walk.interval_ms = 0;
    } else {
        uint64_t dt = now - keys->walk.last_ms;
        if (dt >= REPEAT_SAMPLE_MIN_MS) {
            keys->walk.repeating = true;
            if (dt <= REPEAT_MAX_MS) {
                unsigned gap = keys->walk.interval_ms;
                keys->walk.interval_ms = gap ? (gap * 3 + (unsigned)dt) / 4 : (unsigned)dt;
            }
        }
    }
    unsigned initial = keys->startup_ms ? keys->startup_ms : STARTUP_MS;
    /* The first repeat says nothing about cadence yet. Allow the slowest
     * supported interval until the following repeat gives a real sample. */
    unsigned lease = keys->walk.interval_ms ? legacy_lease(keys->walk.interval_ms) : REPEAT_MAX_MS;
    keys->walk.until_ms = now + (keys->walk.repeating ? lease : initial);
    keys->walk.last_ms = now;
    keys->walk.sprint = sprint;
}

bool keys_event(Keys *keys, const Event *event)
{
    if (event->type != EV_KEY)
        return false;
    int key = event->key;
    bool shifted = key >= 'A' && key <= 'Z';
    if (shifted)
        key += 'a' - 'A';
    if (key == 'b' || key == K_BS) {
        if (event->act != 3) {
            memset(&keys->walk, 0, sizeof keys->walk);
            memset(keys->legacy, 0, sizeof keys->legacy);
        }
        return true;
    }
    size_t binding;
    for (binding = 0; binding < sizeof BINDING / sizeof *BINDING; binding++)
        if (BINDING[binding].key == key)
            break;
    if (binding == sizeof BINDING / sizeof *BINDING)
        return false;

    int action = BINDING[binding].action;
    bool sprint = shifted && action <= HK_RIGHT;
    if (event->act >= 1 && event->act <= 3) {
        /* A keyboard can start reporting precise events after a legacy press.
         * Its real release must not leave that earlier pulse running. */
        if (!event->gamepad) {
            memset(&keys->legacy[action], 0, sizeof keys->legacy[0]);
            if (action <= HK_RIGHT)
                keys->walk.actions &= ~(1u << action);
        }
        int source = event->gamepad ? 1 : 0;
        uint16_t bit = (uint16_t)(1u << binding);
        if (event->act == 3) {
            keys->held[source] &= (uint16_t)~bit;
            keys->shifted[source] &= (uint16_t)~bit;
        } else {
            keys->held[source] |= bit;
            if (sprint)
                keys->shifted[source] |= bit;
            else
                keys->shifted[source] &= (uint16_t)~bit;
        }
    } else if (event->act == 0) {
        uint64_t now = event->time_ms;
        if (action <= HK_RIGHT) {
            walk_event(keys, action, sprint, now);
            return true;
        }
        /* Ignore out-of-order legacy input rather than shortening a newer pulse. */
        if (keys->legacy[action].seen && now < keys->legacy[action].last_ms)
            return true;
        uint64_t dt = keys->legacy[action].seen ? now - keys->legacy[action].last_ms : 0;
        if (!keys->legacy[action].seen || dt > REPEAT_MAX_MS)
            keys->legacy[action].interval_ms = 0;
        else if (dt >= REPEAT_SAMPLE_MIN_MS) {
            unsigned interval = keys->legacy[action].interval_ms;
            keys->legacy[action].interval_ms = interval ? (interval * 3 + (unsigned)dt) / 4 : (unsigned)dt;
        }
        /* Opposites are adjacent in the action table.  Only legacy state is
         * replaced: a gamepad or a precise keyboard can still hold its key. */
        memset(&keys->legacy[action ^ 1], 0, sizeof keys->legacy[0]);
        keys->legacy[action].seen = true;
        keys->legacy[action].last_ms = now;
        keys->legacy[action].until_ms = now + legacy_lease(keys->legacy[action].interval_ms);
        keys->legacy[action].sprint = sprint;
    }
    return true;
}

uint16_t keys_buttons(Keys *keys, uint64_t now_ms)
{
    uint16_t buttons = 0;
    if (keys->walk.until_ms > now_ms && keys->walk.actions) {
        for (int action = HK_FWD; action <= HK_RIGHT; action++)
            if (keys->walk.actions & (1u << action))
                buttons |= HK_BIT[action];
        if (keys->walk.sprint)
            buttons |= IN_SPRINT;
    }
    for (int action = 0; action < HK_N; action++) {
        if (keys->legacy[action].until_ms > now_ms) {
            buttons |= HK_BIT[action];
            if (keys->legacy[action].sprint)
                buttons |= IN_SPRINT;
        }
    }
    for (int source = 0; source < 2; source++) {
        for (size_t binding = 0; binding < sizeof BINDING / sizeof *BINDING; binding++) {
            uint16_t bit = (uint16_t)(1u << binding);
            if (keys->held[source] & bit) {
                buttons |= HK_BIT[BINDING[binding].action];
                if (keys->shifted[source] & bit)
                    buttons |= IN_SPRINT;
            }
        }
    }
    return buttons;
}
