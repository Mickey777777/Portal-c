/*
 * pad.h - the gamepad: read by the input thread, passed on as keys of the game.
 */
#ifndef RIFT_PAD_H
#define RIFT_PAD_H

#include "common.h"

#include <poll.h>

/* What the pad does arrives as the press (act 1) or the release (act 3) of a
 * key of the game: a character or K_* of input.h. */
typedef void (*PadEmit)(int key, int act);

/* ---- what a pad does in the game ----------------------------------------
 * Buttons and axes are named the way the kernel names them (BTN_*, ABS_* of
 * <linux/input.h>), which says what a button is whatever the make of the pad:
 *
 *   left stick, direction pad   walk / strafe (menus: up / down)
 *   right stick                 turn, look up / down
 *   A  jump (menus: choose)     B  orange rift     X  blue rift     Y  grab
 *   LB blue rift                RB orange rift    Right stick click  clear rifts
 *   Back  restart               Start  menu
 */
typedef struct {
    int8_t lean[6];  /* left stick x y, right stick x y, direction pad x y: -1, 0, 1 */
    int8_t held[4];  /* strafe, walk, turn, look: the direction passed on as a held key */
    uint32_t down;   /* buttons that are down: one bit per button the game knows */
    bool right_on_z; /* a pad without ABS_RX / ABS_RY: its right stick is ABS_Z / ABS_RZ */
} Pad;

void pad_button(Pad *p, int code, bool down, PadEmit emit); /* BTN_* */
void pad_axis(Pad *p, int code, int value, PadEmit emit);   /* ABS_*, -32767 .. 32767, 0 = at rest */
void pad_release(Pad *p, PadEmit emit);                     /* the pad is gone: let go of all it held */

/* A joystick device (/dev/input/jsN) numbers its axes and buttons.  The codes
 * behind the numbers differ from pad to pad; the device can tell. */
enum { PAD_JS_MAX = 64 };
typedef struct {
    uint16_t axis[PAD_JS_MAX], button[PAD_JS_MAX]; /* ABS_* / BTN_* by number, 0xFFFF = none */
} PadJsMap;

void pad_js_default(PadJsMap *m); /* the numbering of an Xbox pad: for a device that cannot tell */
bool pad_js_is_pad(const PadJsMap *m);       /* a stick and buttons: not a motion sensor, not a keyboard */
void pad_js_axes(Pad *p, const PadJsMap *m); /* which axes the right stick uses */
void pad_js_event(Pad *p, const PadJsMap *m, int type, int number, int value, PadEmit emit); /* a struct js_event */

/* An event device (/dev/input/eventN) names its axes and buttons itself, and
 * says how far each axis goes: from range[code].min to range[code].max.
 * max <= min stands for "not known". */
typedef struct {
    int32_t min, max;
} PadRange;
enum { PAD_EV_AXES = 64 };

void pad_ev_event(Pad *p, const PadRange *range, int type, int code, int value, PadEmit emit); /* a struct input_event */

/* The pad as Windows sees it (XInput), for a game that runs under WSL: the
 * bridge (see pad.c) writes a line whenever something changes,
 *     P buttons left-trigger right-trigger left-x left-y right-x right-y
 * in XInput's own terms (the button word, sticks -32768 .. 32767 with up
 * positive), or  N  when no pad is connected there. */
typedef struct {
    Pad pad;
    bool on;          /* Windows has a pad */
    unsigned buttons; /* the button word of the last line */
} PadWin;

bool pad_win_line(PadWin *w, const char *line, PadEmit emit); /* false: not a line of the bridge */

/* ---- the devices (input thread) ----------------------------------------- */
enum { PAD_FDS = 2 }; /* how many descriptors a pad can ask poll() to watch */

void        pad_start(PadEmit emit);
int         pad_pollfds(struct pollfd *pfd);               /* fills in up to PAD_FDS entries, returns how many */
void        pad_service(const struct pollfd *pfd, int n);  /* after poll(): read what came, look for a pad now and then */
void        pad_stop(void);
const char *pad_name(void); /* the connected pad, or NULL */

/* --pad: instead of the game, show where a pad is looked for, what it reports
 * and what that does in the game, until Ctrl-C. */
int pad_monitor(void);

#endif
