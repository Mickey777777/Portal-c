/* What a gamepad's reports turn into. No device, no terminal. */
#include "input.h" /* before the kernel's headers: both have an EV_KEY */
#include "pad.h"

#include <linux/input.h>
#include <linux/joystick.h>
#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(test, ...) do { \
    if (!(test)) { \
        fprintf(stderr, "%s:%d: ", __func__, __LINE__); \
        fprintf(stderr, __VA_ARGS__); \
        fputc('\n', stderr); \
        failures++; \
    } \
} while (0)

/* the keys a pad passed on, in order: "+key" pressed, "-key" released */
static struct {
    int key, act;
} g_got[64];
static int g_n;

static void emit(int key, int act)
{
    if (g_n < 64) {
        g_got[g_n].key = key;
        g_got[g_n++].act = act;
    }
}

static const char *got(void)
{
    static char text[512];
    size_t used = 0;
    text[0] = '\0';
    for (int k = 0; k < g_n && used + 32 < sizeof text; k++) {
        int key = g_got[k].key;
        const char *name = key == K_STRAFE_L ? "strafeL" : key == K_STRAFE_R ? "strafeR" : key == K_LEFT ? "left" :
                           key == K_RIGHT ? "right" : key == K_UP ? "up" : key == K_DOWN ? "down" :
                           key == K_ESC ? "esc" : key == K_ENTER ? "enter" : key == ' ' ? "space" : NULL;
        used += (size_t)snprintf(text + used, sizeof text - used, "%s%c", k ? " " : "", g_got[k].act == 1 ? '+' : '-');
        if (name)
            used += (size_t)snprintf(text + used, sizeof text - used, "%s", name);
        else
            used += (size_t)snprintf(text + used, sizeof text - used, "%c", key);
    }
    g_n = 0;
    return text;
}

#define GOT(expected, why) do { \
    const char *actual = got(); \
    CHECK(!strcmp(actual, expected), "%s: got \"%s\", expected \"%s\"", why, actual, expected); \
} while (0)

static void test_buttons(void)
{
    Pad pad = { 0 };
    static const struct {
        int code;
        const char *down, *up;
    } button[] = {
        { BTN_A, "+space", "-space" }, { BTN_B, "+x", "-x" }, { BTN_X, "+z", "-z" }, { BTN_Y, "+e", "-e" },
        { BTN_TL, "+z", "-z" }, { BTN_TR, "+x", "-x" }, { BTN_THUMBR, "+c", "-c" },
        { BTN_SELECT, "+r", "-r" }, { BTN_START, "+esc", "-esc" },
        { BTN_MODE, "+enter", "-enter" },
    };
    for (size_t k = 0; k < sizeof button / sizeof *button; k++) {
        pad_button(&pad, button[k].code, true, emit);
        GOT(button[k].down, "button down");
        pad_button(&pad, button[k].code, true, emit);
        GOT("", "a button that is down already");
        pad_button(&pad, button[k].code, false, emit);
        GOT(button[k].up, "button up");
        pad_button(&pad, button[k].code, false, emit);
        GOT("", "a button that is up already");
    }
    pad_button(&pad, BTN_TL2, true, emit);
    pad_button(&pad, BTN_THUMBL, true, emit);
    pad_button(&pad, BTN_TOUCH, true, emit);
    GOT("", "buttons the game has no use for");
}

static void test_sticks(void)
{
    Pad pad = { 0 };
    pad_axis(&pad, ABS_X, -32767, emit);
    GOT("+strafeL", "left stick to the left");
    pad_axis(&pad, ABS_X, -20000, emit);
    GOT("", "left stick still to the left");
    pad_axis(&pad, ABS_X, 32767, emit);
    GOT("-strafeL +strafeR", "left stick thrown to the right");
    pad_axis(&pad, ABS_X, 9000, emit);
    GOT("-strafeR", "left stick let go: a little off the centre is the centre");
    pad_axis(&pad, ABS_Y, -32767, emit);
    GOT("+w", "left stick up walks forward");
    pad_axis(&pad, ABS_X, 30000, emit);
    GOT("+strafeR", "a diagonal holds both");
    pad_axis(&pad, ABS_Y, 0, emit);
    pad_axis(&pad, ABS_X, 0, emit);
    GOT("-w -strafeR", "both let go");
    pad_axis(&pad, ABS_Y, 32767, emit);
    pad_axis(&pad, ABS_Y, 0, emit);
    GOT("+s -s", "left stick down walks back");

    pad_axis(&pad, ABS_RX, -32767, emit);
    pad_axis(&pad, ABS_RX, 32767, emit);
    pad_axis(&pad, ABS_RX, 0, emit);
    GOT("+left -left +right -right", "right stick turns");
    pad_axis(&pad, ABS_RY, -32767, emit);
    pad_axis(&pad, ABS_RY, 32767, emit);
    pad_axis(&pad, ABS_RY, 0, emit);
    GOT("+up -up +down -down", "right stick looks up and down");

    /* the triggers of an Xbox pad rest at one end of their axis */
    pad_axis(&pad, ABS_Z, -32767, emit);
    pad_axis(&pad, ABS_RZ, -32767, emit);
    pad_axis(&pad, ABS_Z, 32767, emit);
    GOT("", "triggers are not a stick");
}

static void test_direction_pad(void)
{
    Pad pad = { 0 };
    pad_axis(&pad, ABS_HAT0Y, -32767, emit);
    pad_axis(&pad, ABS_HAT0Y, 0, emit);
    pad_axis(&pad, ABS_HAT0X, 32767, emit);
    pad_axis(&pad, ABS_HAT0X, 0, emit);
    GOT("+w -w +strafeR -strafeR", "the direction pad does what the left stick does");
    pad_axis(&pad, ABS_HAT0X, 32767, emit);
    GOT("+strafeR", "direction pad right");
    pad_axis(&pad, ABS_X, -32767, emit);
    GOT("-strafeR +strafeL", "the stick decides while it is pushed");
    pad_axis(&pad, ABS_X, 0, emit);
    GOT("-strafeL +strafeR", "the direction pad is still held when the stick lets go");
    pad_axis(&pad, ABS_HAT0X, 0, emit);
    GOT("-strafeR", "direction pad let go");
}

static void test_release(void)
{
    Pad pad = { 0 };
    pad_axis(&pad, ABS_X, -32767, emit);
    pad_axis(&pad, ABS_RY, 32767, emit);
    pad_button(&pad, BTN_A, true, emit);
    g_n = 0;
    pad_release(&pad, emit);
    GOT("-strafeL -down -space", "a pad that is unplugged lets go of everything");
    pad_release(&pad, emit);
    GOT("", "... once");
    pad_axis(&pad, ABS_X, 32767, emit);
    GOT("+strafeR", "and works again when it is back");
}

static void js(Pad *pad, const PadJsMap *map, int type, int number, int value)
{
    pad_js_event(pad, map, type, number, value, emit);
}

static void test_js_xbox(void)
{
    Pad pad = { 0 };
    PadJsMap map;
    pad_js_default(&map);
    pad_js_axes(&pad, &map);
    js(&pad, &map, JS_EVENT_BUTTON, 0, 1);
    js(&pad, &map, JS_EVENT_BUTTON, 0, 0);
    js(&pad, &map, JS_EVENT_BUTTON, 6, 1);
    js(&pad, &map, JS_EVENT_BUTTON, 7, 1);
    GOT("+space -space +r +esc", "Xbox pad: buttons 0, 6 and 7 are A, Back and Start");
    js(&pad, &map, JS_EVENT_AXIS, 0, -32767);
    js(&pad, &map, JS_EVENT_AXIS, 3, 32767);
    js(&pad, &map, JS_EVENT_AXIS, 4, -32767);
    js(&pad, &map, JS_EVENT_AXIS, 7, -32767);
    GOT("+strafeL +right +up +w", "Xbox pad: axes 0, 3, 4 and 7");
    js(&pad, &map, JS_EVENT_AXIS, 2, 32767);
    js(&pad, &map, JS_EVENT_AXIS, 5, 32767);
    GOT("", "Xbox pad: axes 2 and 5 are the triggers");
    js(&pad, &map, JS_EVENT_BUTTON | JS_EVENT_INIT, 1, 1);
    js(&pad, &map, JS_EVENT_AXIS | JS_EVENT_INIT, 1, 32767);
    GOT("", "what the pad was like when it was opened presses nothing");
    js(&pad, &map, JS_EVENT_BUTTON, 200, 1);
    js(&pad, &map, JS_EVENT_AXIS, -1, 32767);
    js(&pad, &map, JS_EVENT_BUTTON, 40, 1);
    GOT("", "numbers the pad does not have");
}

/* A PlayStation pad numbers its buttons differently: 6 and 7 are the triggers
 * there, which used to restart the chamber and open the menu. */
static void test_js_playstation(void)
{
    static const uint16_t button[] = { BTN_SOUTH, BTN_EAST, BTN_NORTH, BTN_WEST, BTN_TL, BTN_TR, BTN_TL2, BTN_TR2,
                                       BTN_SELECT, BTN_START, BTN_MODE, BTN_THUMBL, BTN_THUMBR };
    Pad pad = { 0 };
    PadJsMap map;
    pad_js_default(&map);
    memset(map.button, 0xFF, sizeof map.button);
    memcpy(map.button, button, sizeof button);
    pad_js_axes(&pad, &map);
    js(&pad, &map, JS_EVENT_BUTTON, 6, 1);
    js(&pad, &map, JS_EVENT_BUTTON, 7, 1);
    GOT("", "PlayStation pad: buttons 6 and 7 are triggers");
    js(&pad, &map, JS_EVENT_BUTTON, 8, 1);
    js(&pad, &map, JS_EVENT_BUTTON, 9, 1);
    js(&pad, &map, JS_EVENT_BUTTON, 0, 1);
    GOT("+r +esc +space", "PlayStation pad: buttons 8, 9 and 0 restart, open the menu and jump");
}

/* A plain pad without ABS_RX / ABS_RY has its right stick on ABS_Z / ABS_RZ. */
static void test_js_right_stick_on_z(void)
{
    static const uint16_t axis[] = { ABS_X, ABS_Y, ABS_Z, ABS_RZ, ABS_HAT0X, ABS_HAT0Y };
    Pad pad = { 0 };
    PadJsMap map;
    pad_js_default(&map);
    memset(map.axis, 0xFF, sizeof map.axis);
    memcpy(map.axis, axis, sizeof axis);
    pad_js_axes(&pad, &map);
    js(&pad, &map, JS_EVENT_AXIS, 2, -32767);
    js(&pad, &map, JS_EVENT_AXIS, 3, 32767);
    js(&pad, &map, JS_EVENT_AXIS, 5, 32767);
    GOT("+left +down +s", "right stick on ABS_Z / ABS_RZ, direction pad on axes 4 and 5");
    pad_release(&pad, emit);
    g_n = 0;
    js(&pad, &map, JS_EVENT_AXIS, 2, 32767);
    GOT("+right", "... also after the pad was gone for a while");
}

/* The kernel lists more as joysticks than there are pads. */
static void test_js_is_pad(void)
{
    static const uint16_t sensor[] = { ABS_X, ABS_Y, ABS_Z };
    static const uint16_t volume[] = { ABS_VOLUME }, keys[] = { KEY_MUTE, KEY_VOLUMEUP, BTN_LEFT };
    static const uint16_t stick[] = { ABS_X, ABS_Y, ABS_THROTTLE }, trigger[] = { BTN_TRIGGER, BTN_THUMB };
    PadJsMap map;
    pad_js_default(&map);
    CHECK(pad_js_is_pad(&map), "an Xbox pad");
    memset(&map, 0xFF, sizeof map);
    memcpy(map.axis, sensor, sizeof sensor);
    CHECK(!pad_js_is_pad(&map), "the motion sensor of a laptop: three axes, no button");
    memset(&map, 0xFF, sizeof map);
    memcpy(map.axis, volume, sizeof volume);
    memcpy(map.button, keys, sizeof keys);
    CHECK(!pad_js_is_pad(&map), "the volume keys of a keyboard");
    memset(&map, 0xFF, sizeof map);
    memcpy(map.axis, stick, sizeof stick);
    memcpy(map.button, trigger, sizeof trigger);
    CHECK(pad_js_is_pad(&map), "a flight stick");
}

/* An event device says how far its axes go; a stick at rest is in the middle. */
static void test_event_device(void)
{
    static PadRange range[PAD_EV_AXES];
    Pad pad = { 0 };
    range[ABS_X] = range[ABS_Y] = range[ABS_RX] = range[ABS_RY] = (PadRange){ -32768, 32767 }; /* Xbox pad */
    range[ABS_HAT0X] = range[ABS_HAT0Y] = (PadRange){ -1, 1 };
    range[ABS_Z] = range[ABS_RZ] = (PadRange){ 0, 255 };
    pad_ev_event(&pad, range, EV_ABS, ABS_X, 0, emit);
    pad_ev_event(&pad, range, EV_ABS, ABS_Z, 0, emit);
    pad_ev_event(&pad, range, EV_ABS, ABS_Z, 255, emit);
    GOT("", "Xbox pad: stick in the middle, trigger pulled");
    pad_ev_event(&pad, range, EV_ABS, ABS_X, -32768, emit);
    pad_ev_event(&pad, range, EV_ABS, ABS_X, 32767, emit);
    pad_ev_event(&pad, range, EV_ABS, ABS_X, 0, emit);
    GOT("+strafeL -strafeL +strafeR -strafeR", "Xbox pad: left stick from end to end");
    pad_ev_event(&pad, range, EV_ABS, ABS_HAT0Y, -1, emit);
    pad_ev_event(&pad, range, EV_ABS, ABS_HAT0Y, 1, emit);
    pad_ev_event(&pad, range, EV_ABS, ABS_HAT0Y, 0, emit);
    GOT("+w -w +s -s", "direction pad: -1, 0, 1");
    pad_ev_event(&pad, range, EV_KEY, BTN_SOUTH, 1, emit);
    pad_ev_event(&pad, range, EV_KEY, BTN_SOUTH, 2, emit);
    pad_ev_event(&pad, range, EV_KEY, BTN_SOUTH, 0, emit);
    GOT("+space -space", "button down, repeating, up");
    pad_ev_event(&pad, range, EV_SYN, 0, 0, emit);
    pad_ev_event(&pad, range, EV_MSC, 4, 589825, emit);
    pad_ev_event(&pad, range, EV_ABS, 0x3f, 1, emit);
    pad_ev_event(&pad, range, EV_ABS, 500, 1, emit);
    GOT("", "reports that are not about buttons or sticks");

    /* a pad whose sticks go from 0 to 255 and rest at 128 */
    range[ABS_X] = range[ABS_Y] = range[ABS_RX] = range[ABS_RY] = (PadRange){ 0, 255 };
    pad_ev_event(&pad, range, EV_ABS, ABS_RX, 128, emit);
    pad_ev_event(&pad, range, EV_ABS, ABS_RY, 127, emit);
    GOT("", "0 .. 255: at rest in the middle");
    pad_ev_event(&pad, range, EV_ABS, ABS_RX, 0, emit);
    pad_ev_event(&pad, range, EV_ABS, ABS_RX, 255, emit);
    pad_ev_event(&pad, range, EV_ABS, ABS_RX, 128, emit);
    GOT("+left -left +right -right", "0 .. 255: right stick from end to end");

    /* a device that does not say: sticks are taken as they are, the direction pad as -1, 0, 1 */
    memset(range, 0, sizeof range);
    pad_ev_event(&pad, range, EV_ABS, ABS_Y, -32768, emit);
    pad_ev_event(&pad, range, EV_ABS, ABS_Y, 0, emit);
    pad_ev_event(&pad, range, EV_ABS, ABS_HAT0X, 1, emit);
    pad_ev_event(&pad, range, EV_ABS, ABS_HAT0X, 0, emit);
    GOT("+w -w +strafeR -strafeR", "range not known");
}

/* The pad as Windows reports it: XInput's button word, sticks with up positive. */
static void test_windows(void)
{
    static const struct {
        const char *line, *expected;
    } step[] = {
        { "P 4096 0 0 0 0 0 0", "+space" },       { "P 0 0 0 0 0 0 0", "-space" },
        { "P 8192 0 0 0 0 0 0", "+x" },           { "P 16384 0 0 0 0 0 0", "-x +z" },
        { "P 32768 0 0 0 0 0 0", "-z +e" },       { "P 256 0 0 0 0 0 0", "-e +z" },
        { "P 512 0 0 0 0 0 0", "-z +x" },         { "P 32 0 0 0 0 0 0", "-x +r" },
        { "P 16 0 0 0 0 0 0", "-r +esc" },        { "P 0 0 0 0 0 0 0", "-esc" },
        { "P 1 0 0 0 0 0 0", "+w" },              { "P 2 0 0 0 0 0 0", "-w +s" },
        { "P 4 0 0 0 0 0 0", "+strafeL -s" },     { "P 8 0 0 0 0 0 0", "-strafeL +strafeR" },
        { "P 0 0 0 0 0 0 0", "-strafeR" },        { "P 0 255 255 0 0 0 0", "" },
        { "P 0 0 0 0 32767 0 0", "+w" },          { "P 0 0 0 0 -32768 0 0", "-w +s" },
        { "P 0 0 0 -32768 0 0 0", "+strafeL -s" }, { "P 0 0 0 32767 0 0 0", "-strafeL +strafeR" },
        { "P 0 0 0 0 0 32767 0", "-strafeR +right" }, { "P 0 0 0 0 0 -32768 0", "-right +left" },
        { "P 0 0 0 0 0 0 32767", "-left +up" },   { "P 0 0 0 0 0 0 -32768", "-up +down" },
        { "P 0 0 0 0 0 0 0", "-down" },           { "P 0 0 0 9000 -9000 9000 -9000", "" },
    };
    PadWin win;
    memset(&win, 0, sizeof win);
    CHECK(pad_win_line(&win, "N", emit) && !win.on, "no pad in Windows");
    CHECK(pad_win_line(&win, "P 0 0 0 0 0 0 0\r", emit) && win.on, "a line that ends the way Windows ends lines");
    GOT("", "a pad at rest");
    for (size_t k = 0; k < sizeof step / sizeof *step; k++) {
        CHECK(pad_win_line(&win, step[k].line, emit), "line \"%s\" not understood", step[k].line);
        GOT(step[k].expected, step[k].line);
    }
    pad_win_line(&win, "P 4104 0 0 0 32767 0 0", emit);
    g_n = 0;
    CHECK(pad_win_line(&win, "N\r", emit) && !win.on, "the pad was switched off");
    GOT("-strafeR -w -space", "a pad that is switched off lets go of everything");
    CHECK(pad_win_line(&win, "\xEF\xBB\xBFP 4096 0 0 0 0 0 0", emit) && win.on, "a byte order mark in front");
    GOT("+space", "the pad is back");
    CHECK(!pad_win_line(&win, "", emit), "an empty line");
    CHECK(!pad_win_line(&win, "could not open input", emit), "a diagnostic from the bridge");
    CHECK(!pad_win_line(&win, "Nothing", emit), "a word that starts like \"no pad\"");
    CHECK(!pad_win_line(&win, "P 1 2 3", emit), "a line that is cut short");
    CHECK(!pad_win_line(&win, "P 0 0 0 0 0 0 0 0", emit), "a line with too much on it");
    GOT("", "lines that are not the bridge's change nothing");
    CHECK(win.on, "... nor whether there is a pad");
}

int main(void)
{
    test_buttons();
    test_sticks();
    test_direction_pad();
    test_release();
    test_js_xbox();
    test_js_playstation();
    test_js_right_stick_on_z();
    test_js_is_pad();
    test_event_device();
    test_windows();
    if (failures)
        printf("gamepad: %d FAILED\n", failures);
    else
        printf("gamepad: ALL PASSED (0 failures)\n");
    return failures != 0;
}
