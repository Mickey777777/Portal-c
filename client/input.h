/*
 * input.h - keyboard / mouse / gamepad input, gathered by a dedicated thread.
 */
#ifndef RIFT_INPUT_H
#define RIFT_INPUT_H

#include "common.h"
#include <stdatomic.h>

enum {
    K_TAB = 9,
    K_ENTER = 13,
    K_ESC = 27,
    K_BS = 127,
    K_UP = 0x110000,
    K_DOWN,
    K_LEFT,
    K_RIGHT,
    K_HOME,
    K_END,
    K_PGUP,
    K_PGDN,
    K_INS,
    K_DEL,
    K_F1,
    K_BTAB,
    K_STRAFE_L, /* gamepad left stick */
    K_STRAFE_R,
    K_FOCUS_IN, /* terminal window gained / lost focus */
    K_FOCUS_OUT
};

enum { EV_KEY = 1, EV_MOUSE, EV_AIM };
enum { MB_LEFT = 0, MB_MIDDLE = 1, MB_RIGHT = 2, MB_NONE = 3, MB_WUP = 64, MB_WDOWN = 65 };

typedef struct {
    int type;
    int key;        /* EV_KEY: unicode or K_* */
    int mx, my, mb; /* EV_MOUSE: 0-based cell + button */
    float fx, fy;   /* EV_MOUSE: the same place in cells with fractions - to the pixel where the terminal says */
    bool down;      /* EV_MOUSE: press (true) / release */
    bool motion;    /* EV_MOUSE: pointer moved */
    float aim;      /* EV_AIM: analog stick angle (radians) */
    int act;        /* 0 legacy (no key-up info), 1 press, 2 repeat, 3 release */
    bool gamepad;   /* EV_KEY: the joystick, independent of the keyboard */
    uint64_t time_ms; /* EV_KEY: CLOCK_MONOTONIC time at receipt, before queueing */
} Event;

int         input_start(void);
void        input_stop(void);
bool        input_get(Event *ev, int timeout_ms); /* 0 = poll, <0 = wait */
bool        input_flush(void); /* discard queued events and return focus at that point */
bool        input_using_gamepad(void); /* last active controls, queried by the UI thread */
const char *input_joystick(void); /* name of connected pad or NULL */
extern atomic_bool g_kitty_ok;   /* key releases are reported: kitty keyboard protocol */
extern atomic_bool g_win32_ok;   /* ... or win32-input-mode (Windows Terminal) */
typedef enum { KEY_RELEASE_PENDING, KEY_RELEASE_DETECTED, KEY_RELEASE_UNCONFIRMED } KeyReleaseStatus;
KeyReleaseStatus input_key_release_status(void);
extern volatile int g_clicks[4];   /* mouse presses received: left, middle, right, Ctrl+left */
/* For the performance log: Esc key presses; escape codes that arrived in pieces
 * and were put together; pieces dropped because the rest never came; focus
 * lost / gained reports. */
enum { IS_ESC, IS_SPLIT, IS_DROP, IS_FOCUS_OUT, IS_FOCUS_IN, IS_N };
extern volatile int g_input_stat[IS_N];

#endif
