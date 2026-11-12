/*
 * keys.h - movement held state for keyboards with and without key releases.
 */
#ifndef RIFT_KEYS_H
#define RIFT_KEYS_H

#include "game.h"
#include "input.h"

/* Zero initialization is valid.  The fields belong to keys.c. */
typedef struct {
    struct {
        uint64_t until_ms, last_ms;
        uint32_t interval_ms;
        unsigned actions;
        int leader;
        bool repeating, sprint;
    } walk;
    unsigned startup_ms;
    struct {
        uint64_t until_ms, last_ms;
        uint32_t interval_ms;
        bool seen, sprint;
    } legacy[8];
    uint16_t held[2], shifted[2]; /* explicit keyboard and gamepad bindings */
} Keys;

/* Clear every held key and all repeat history, e.g. when opening a menu,
 * losing focus, or restarting a level. */
void keys_reset(Keys *keys);

/* Consume an EV_KEY movement / look event, returning true for recognized
 * bindings (WASD, IJKL, arrows, gamepad strafe, B/Backspace stop).
 * Other events return false.
 * Event.time_ms is the monotonic reception time, including for queued input.
 *
 * act 1/2/3 tracks explicit press/repeat/release until a matching release;
 * Event.gamepad separates this state from the explicit keyboard state.
 * A precise keyboard event supersedes any legacy state of the same action,
 * so switching protocols cannot delay a real release. Gamepad events do not.
 * Aliases such as J and Left are independently held.  Capital WASD runs.
 *
 * act 0 has no release. WASD forms one chord: its first event and each newly
 * selected direction bridge the initial repeat delay (750 ms by default,
 * raised to at most 1500 ms if a longer delay is observed). Repeating the
 * newest key refreshes the entire chord, including a silent orthogonal key.
 * Once repetition starts, silence for 60..180 ms releases the whole chord.
 * Opposites replace their own axis. Re-selecting an older chord member makes
 * it the sole direction, allowing a diagonal to return to a straight walk.
 * The latest movement event decides Shift/sprint for the chord.
 *
 * IJKL/arrows keep short 100 ms initial pulses. Repeat intervals 10..180 ms
 * learn a 60..180 ms lease; faster arrivals are treated as batched input.
 * B/Backspace immediately clears all legacy movement and look state, keeping
 * explicit keyboard/gamepad holds independent. With no release information,
 * a lone tap may walk through the initial grace, and releasing just one key
 * of a chord cannot be detected. Silence, re-selection or B clears it.
 */
bool keys_event(Keys *keys, const Event *event);

/* Return IN_* movement / look bits and IN_SPRINT at monotonic now_ms.
 * Expired legacy state contributes nothing; its look timing history survives.
 * Explicit holds have no timeout.  No one-shot actions are handled here. */
uint16_t keys_buttons(Keys *keys, uint64_t now_ms);

#endif
