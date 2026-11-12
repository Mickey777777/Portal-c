/* Deterministic input-state regressions. No terminal, sleeps or real clock. */
#include "keys.h"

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

static void key(Keys *keys, int code, int act, uint64_t time_ms, bool gamepad)
{
    Event event = { .type = EV_KEY, .key = code, .act = act,
                    .time_ms = time_ms, .gamepad = gamepad };
    CHECK(keys_event(keys, &event), "movement key %d was not recognized", code);
}

/* Check every millisecond of an input timeline, reporting the first gap. */
static void continuous(Keys *keys, uint64_t from, uint64_t until, uint16_t wanted, const char *why)
{
    for (uint64_t now = from; now < until; now++) {
        uint16_t actual = keys_buttons(keys, now);
        if ((actual & wanted) != wanted) {
            CHECK(false, "%s: buttons %u at %llu ms, expected %u", why,
                  actual, (unsigned long long)now, wanted);
            break;
        }
    }
}

static void test_first_repeat(void)
{
    Keys keys;
    keys_reset(&keys);
    CHECK(keys_buttons(&keys, 0) == 0, "reset should leave no buttons held");
    key(&keys, 'w', 0, 0, false);
    continuous(&keys, 0, 500, IN_FWD, "initial movement must bridge the OS repeat delay");
    key(&keys, 'w', 0, 500, false);
    continuous(&keys, 500, 580, IN_FWD, "the first repeat must keep movement continuous");
    CHECK(keys_buttons(&keys, 681) == 0, "after repetition starts, silence must stop within 180 ms");

    keys_reset(&keys);
    key(&keys, 'w', 0, 1000, false);
    CHECK(keys_buttons(&keys, 1800) == 0, "a lone press must eventually expire without repeats");
    key(&keys, 'j', 0, 2000, false);
    CHECK(keys_buttons(&keys, 2000) & IN_TURN_L, "turn taps should start immediately");
    CHECK(keys_buttons(&keys, 2101) == 0, "look keys must retain their short pulse instead of a long turn");

    Event event = { .type = EV_KEY, .key = ' ', .time_ms = 2200 };
    CHECK(!keys_event(&keys, &event), "jump is a tap action, not a held movement key");
    event.type = EV_MOUSE;
    event.key = 'w';
    CHECK(!keys_event(&keys, &event), "mouse events must not become keyboard movement");

    /* A longer observed repeat delay should also be bridged on the next press. */
    keys_reset(&keys);
    key(&keys, 'w', 0, 0, false);
    continuous(&keys, 0, 700, IN_FWD, "a slow first repeat must remain continuous");
    key(&keys, 'w', 0, 700, false);
    CHECK(keys_buttons(&keys, 900) == 0, "slow initial delay must not lengthen the release lease");
    key(&keys, 'w', 0, 1000, false);
    continuous(&keys, 1000, 1775, IN_FWD, "observed slow delay must bridge beyond the default startup grace");
    key(&keys, 'w', 0, 1775, false);
    CHECK(keys_buttons(&keys, 1976) == 0, "learned startup delay must still stop after repeat silence");
}

/* A repeat slower than the initial guess is only observable once it arrives.
 * Its timing must survive expiry so subsequent presses use the learned grace. */
static void test_late_initial_repeat(void)
{
    Keys keys;
    keys_reset(&keys);
    key(&keys, 'w', 0, 0, false);
    CHECK(keys_buttons(&keys, 800) == 0,
          "the first unknown slow delay may outlast the default grace");
    key(&keys, 'w', 0, 900, false);
    uint64_t last = 900;
    for (unsigned repeat = 0; repeat < 8; repeat++) {
        continuous(&keys, last, last + 33, IN_FWD,
                   "late first repeat must lead into regular movement");
        last += 33;
        key(&keys, 'w', 0, last, false);
    }
    CHECK(keys_buttons(&keys, last + 181) == 0,
          "observing a long startup delay must not extend the release lease");
    key(&keys, 'w', 0, 2000, false);
    continuous(&keys, 2000, 2900, IN_FWD,
               "the next press must bridge a learned 900 ms startup delay");
    key(&keys, 'w', 0, 2900, false);
    continuous(&keys, 2900, 2933, IN_FWD,
               "the next delayed repeat must join movement without a gap");
    key(&keys, 'w', 0, 2933, false);
    CHECK(keys_buttons(&keys, 3114) == 0,
          "the learned slow delay must not leave movement stuck");
}

static void test_repeats(unsigned gap)
{
    Keys keys;
    keys_reset(&keys);
    key(&keys, 'w', 0, 1000, false);
    continuous(&keys, 1000, 1500, IN_FWD, "walking before the first repeat");
    uint64_t last = 1500;
    key(&keys, 'w', 0, last, false);
    for (unsigned repeat = 0; repeat < 40; repeat++) {
        continuous(&keys, last, last + gap, IN_FWD, "walking between repeats");
        last += gap;
        key(&keys, 'w', 0, last, false);
    }
    continuous(&keys, last, last + gap, IN_FWD, "walking through the next repeat interval");
    CHECK(keys_buttons(&keys, last + 181) == 0,
          "%u ms repeats must stop within 180 ms after silence", gap);
}

static void test_bursts(void)
{
    Keys keys;
    for (unsigned spacing = 0; spacing <= 1; spacing++) {
        for (unsigned count = 10; count <= 50; count += 10) {
            keys_reset(&keys);
            key(&keys, 'w', 0, 0, false);
            key(&keys, 'w', 0, 500, false);
            uint64_t last = 500;
            for (unsigned n = 0; n < 12; n++) {
                last += 80;
                key(&keys, 'w', 0, last, false);
            }
            for (unsigned n = 0; n < count; n++) {
                last += spacing;
                key(&keys, 'w', 0, last, false);
            }
            for (unsigned repeat = 0; repeat < 8; repeat++) {
                continuous(&keys, last, last + 80, IN_FWD,
                           "SSH burst must not shrink a learned 80 ms cadence");
                last += 80;
                key(&keys, 'w', 0, last, false);
            }
            CHECK(keys_buttons(&keys, last + 181) == 0,
                  "bursts must not leave movement stuck");
        }
    }

    keys_reset(&keys);
    for (unsigned n = 0; n < 50; n++)
        key(&keys, 'w', 0, 1000 + n, false);
    continuous(&keys, 1049, 1500, IN_FWD,
               "an initial batch must not be mistaken for the start of auto-repeat");
    CHECK(keys_buttons(&keys, 3000) == 0, "an initial batch must eventually expire");

    /* Buffered old input must expire by its receipt timestamp, even if the
     * render loop only consumes it much later. */
    keys_reset(&keys);
    key(&keys, 'w', 0, 1000, false);
    CHECK(keys_buttons(&keys, 5000) == 0, "stale queued input must not start a fresh walk");
}

static void test_diagonal(unsigned gap)
{
    Keys keys;
    keys_reset(&keys);
    key(&keys, 'w', 0, 0, false);
    continuous(&keys, 0, 100, IN_FWD, "before a second movement key");
    key(&keys, 'd', 0, 100, false);
    const uint16_t diagonal = IN_FWD | IN_RIGHT;
    continuous(&keys, 100, 600, diagonal, "both axes must bridge the newest key's repeat delay");
    uint64_t last = 600;
    key(&keys, 'd', 0, last, false);
    for (unsigned repeat = 0; repeat < 100; repeat++) {
        continuous(&keys, last, last + gap, diagonal,
                   "the newest key alone must keep the entire diagonal moving");
        last += gap;
        key(&keys, 'd', 0, last, false);
    }
    CHECK(keys_buttons(&keys, last + 181) == 0,
          "repeat silence must release the whole diagonal together");
}

static void test_directions(void)
{
    Keys keys;
    keys_reset(&keys);
    key(&keys, 'w', 0, 0, false);
    key(&keys, 'w', 0, 500, false);
    key(&keys, 'w', 0, 533, false);
    key(&keys, 'd', 0, 550, false);
    continuous(&keys, 550, 1050, IN_FWD | IN_RIGHT,
               "adding a direction while already walking must restart the repeat grace");
    key(&keys, 'd', 0, 1050, false);
    key(&keys, 's', 0, 1080, false);
    uint16_t buttons = keys_buttons(&keys, 1080);
    CHECK(!(buttons & IN_FWD) && (buttons & IN_BACK) && (buttons & IN_RIGHT),
          "opposite input must replace only its own axis (buttons %u)", buttons);

    keys_reset(&keys);
    key(&keys, 'w', 0, 0, false);
    key(&keys, 'd', 0, 100, false);
    key(&keys, 'd', 0, 600, false);
    key(&keys, 'w', 0, 630, false);
    CHECK(keys_buttons(&keys, 630) == IN_FWD,
          "reselecting an older chord direction must drop the other axis");

    key(&keys, 'j', 0, 700, false);
    key(&keys, K_RIGHT, 0, 710, false);
    buttons = keys_buttons(&keys, 710);
    CHECK(!(buttons & IN_TURN_L) && (buttons & IN_TURN_R),
          "opposite aliases must switch turning direction immediately");
    key(&keys, 'i', 0, 720, false);
    key(&keys, K_DOWN, 0, 730, false);
    buttons = keys_buttons(&keys, 730);
    CHECK(!(buttons & IN_LOOK_UP) && (buttons & IN_LOOK_DOWN),
          "opposite aliases must switch vertical look immediately");
}

static void test_brake(void)
{
    Keys keys;
    const int brakes[] = { 'b', 'B', K_BS };
    for (unsigned n = 0; n < sizeof brakes / sizeof *brakes; n++) {
        for (int act = 0; act <= 1; act++) {
            keys_reset(&keys);
            key(&keys, 'w', 0, 0, false);
            key(&keys, 'd', 0, 10, false);
            key(&keys, 'i', 0, 20, false);
            key(&keys, brakes[n], act, 30, false);
            CHECK(keys_buttons(&keys, 30) == 0,
                  "brake %d act %d must immediately stop legacy movement and look", brakes[n], act);
            CHECK(keys_buttons(&keys, 500) == 0, "braking must not leave a chord that reappears");
        }
    }
    keys_reset(&keys);
    key(&keys, 'w', 0, 0, false);
    key(&keys, 'b', 3, 10, false);
    CHECK(keys_buttons(&keys, 10) & IN_FWD, "a brake key release must not interrupt movement");

    key(&keys, K_STRAFE_L, 1, 20, true);
    key(&keys, 's', 1, 30, false);
    key(&keys, 'b', 0, 40, false);
    CHECK(keys_buttons(&keys, 40) == (IN_LEFT | IN_BACK),
          "legacy brake must preserve explicit keyboard and gamepad holds");
}

static void test_explicit(void)
{
    Keys keys;
    keys_reset(&keys);
    key(&keys, 'w', 1, 1000, false);
    key(&keys, 'd', 1, 1050, false);
    CHECK((keys_buttons(&keys, 1000000) & (IN_FWD | IN_RIGHT)) == (IN_FWD | IN_RIGHT),
          "explicit held chords must not time out");
    key(&keys, 'w', 3, 1000001, false);
    CHECK((keys_buttons(&keys, 1000001) & (IN_FWD | IN_RIGHT)) == IN_RIGHT,
          "explicit release must immediately release just that key");
    key(&keys, 'd', 3, 1000002, false);
    CHECK(keys_buttons(&keys, 1000002) == 0, "all explicit releases must clear the chord");

    key(&keys, 'w', 2, 1000010, false);
    CHECK(keys_buttons(&keys, 2000000) & IN_FWD,
          "an explicit repeat must recover held state after a reset/missed press");
    keys_reset(&keys);
    CHECK(keys_buttons(&keys, 2000001) == 0, "reset must clear an explicit held key");

    key(&keys, 'j', 1, 2000010, false);
    key(&keys, K_LEFT, 1, 2000020, false);
    key(&keys, 'j', 3, 2000030, false);
    CHECK(keys_buttons(&keys, 2000030) & IN_TURN_L,
          "releasing one alias must preserve another held physical key");
    key(&keys, K_LEFT, 3, 2000040, false);
    CHECK(keys_buttons(&keys, 2000040) == 0, "both aliases released must stop turning");
}

static void test_sprint(void)
{
    Keys keys;
    keys_reset(&keys);
    key(&keys, 'W', 0, 1000, false);
    CHECK((keys_buttons(&keys, 1000) & (IN_FWD | IN_SPRINT)) == (IN_FWD | IN_SPRINT),
          "uppercase legacy movement should sprint");
    key(&keys, 'd', 0, 1010, false);
    CHECK((keys_buttons(&keys, 1010) & (IN_FWD | IN_RIGHT | IN_SPRINT)) == (IN_FWD | IN_RIGHT),
          "latest lowercase movement must remove stale uppercase sprint from the chord");
    key(&keys, 'D', 0, 1510, false);
    CHECK(keys_buttons(&keys, 1510) & IN_SPRINT, "latest shifted repeat should sprint");
    key(&keys, 'd', 0, 1543, false);
    CHECK(!(keys_buttons(&keys, 1543) & IN_SPRINT), "releasing Shift must stop legacy sprinting");
    CHECK(keys_buttons(&keys, 1724) == 0, "sprint must expire with its movement chord");

    key(&keys, 'D', 1, 1800, false);
    CHECK((keys_buttons(&keys, 1000000) & (IN_RIGHT | IN_SPRINT)) == (IN_RIGHT | IN_SPRINT),
          "uppercase explicit movement should keep sprinting until release");
    key(&keys, 'd', 3, 1000001, false);
    CHECK(keys_buttons(&keys, 1000001) == 0,
          "release without Shift must clear the uppercase held movement");
}

static void test_sources(void)
{
    Keys keys;
    keys_reset(&keys);
    key(&keys, K_STRAFE_L, 1, 1000, true);
    key(&keys, 'd', 0, 1010, false);
    CHECK((keys_buttons(&keys, 1010) & (IN_LEFT | IN_RIGHT)) == (IN_LEFT | IN_RIGHT),
          "opposite keyboard input must not erase a gamepad hold");
    CHECK(keys_buttons(&keys, 1800) == IN_LEFT,
          "legacy timeout must preserve a held gamepad direction");
    key(&keys, K_STRAFE_L, 3, 1801, true);
    CHECK(keys_buttons(&keys, 1801) == 0, "gamepad release must clear its direction");

    key(&keys, 'w', 1, 2000, true);
    key(&keys, 'w', 1, 2010, false);
    key(&keys, 'w', 3, 2020, false);
    CHECK(keys_buttons(&keys, 2020) & IN_FWD,
          "keyboard release must not release the gamepad's same direction");
    key(&keys, 'w', 3, 2030, true);
    CHECK(keys_buttons(&keys, 2030) == 0, "both sources released should leave no movement");

    key(&keys, 'w', 1, 3000, false);
    key(&keys, 's', 0, 3010, false);
    CHECK((keys_buttons(&keys, 3010) & (IN_FWD | IN_BACK)) == (IN_FWD | IN_BACK),
          "legacy opposite-axis cleanup must preserve an explicit keyboard hold");
    CHECK(keys_buttons(&keys, 3900) == IN_FWD,
          "legacy timeout must preserve an explicit keyboard hold");
    keys_reset(&keys);
    CHECK(keys_buttons(&keys, 4000) == 0, "reset must clear all input sources");

    /* A keyboard may negotiate precise events while a legacy key is active.
     * Every precise event type must supersede its old legacy pulse. */
    for (int act = 1; act <= 3; act++) {
        keys_reset(&keys);
        key(&keys, 'w', 0, 5000, false);
        key(&keys, 'w', act, 5010, false);
        if (act != 3)
            key(&keys, 'w', 3, 5020, false);
        CHECK(keys_buttons(&keys, 5020) == 0,
              "legacy-to-precise transition via act %d delayed a real release", act);
    }
    keys_reset(&keys);
    key(&keys, 'j', 0, 6000, false);
    key(&keys, K_LEFT, 3, 6010, false);
    CHECK(keys_buttons(&keys, 6010) == 0,
          "precise release must clear a legacy alias of the same action");

    keys_reset(&keys);
    key(&keys, 'w', 0, 7000, false);
    key(&keys, 'w', 1, 7010, true);
    key(&keys, 'w', 3, 7020, true);
    CHECK(keys_buttons(&keys, 7020) & IN_FWD,
          "gamepad events must preserve the keyboard's legacy pulse");
    CHECK(keys_buttons(&keys, 7800) == 0,
          "legacy keyboard pulse must expire after the gamepad release");
}

int main(void)
{
    test_first_repeat();
    test_late_initial_repeat();
    test_repeats(33);
    test_repeats(80);
    test_repeats(150);
    test_repeats(180);
    test_bursts();
    test_diagonal(33);
    test_diagonal(80);
    test_diagonal(150);
    test_diagonal(180);
    test_directions();
    test_brake();
    test_explicit();
    test_sprint();
    test_sources();
    printf("keyboard state: %s (%d failures)\n", failures ? "FAILED" : "ALL PASSED", failures);
    return failures ? 1 : 0;
}
