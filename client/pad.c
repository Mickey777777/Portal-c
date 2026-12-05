/*
 * pad.c - the gamepad.
 *
 * A pad is read from the kernel's joystick device, /dev/input/jsN.  What it
 * reports is put in the kernel's own names first (BTN_SOUTH, ABS_RX ...), so
 * that one table says what every pad does in the game, whatever the order in
 * which a pad happens to number its buttons.
 *
 * Everything here runs on the input thread, except pad_name().
 *
 * System calls: open, read, close, stat, ioctl(JSIOCGNAME, JSIOCGAXES,
 *               JSIOCGBUTTONS, JSIOCGAXMAP, JSIOCGBTNMAP)
 */
#include "pad.h"
#include "input.h" /* before the kernel's headers: both have an EV_KEY, with the same value */

#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/joystick.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- what a pad does in the game ---------------------------------------- */

enum { LX, LY, RX, RY, HX, HY };
enum { LEAN = 16000 }; /* a stick pushed about half way counts as pushed */

/* A direction is a held key: sticks report press and release, so nothing
 * has to repeat.  The direction pad does what the left stick does. */
static const struct {
    int stick, hat, negative, positive;
} DIRECTION[4] = {
    { LX, HX, K_STRAFE_L, K_STRAFE_R },
    { LY, HY, 'w', 's' }, /* forward / back (menus: up / down) */
    { RX, -1, K_LEFT, K_RIGHT },
    { RY, -1, K_UP, K_DOWN },
};

/* The kernel calls the four face buttons by where the letters of an Xbox pad
 * are: BTN_X is that pad's X, BTN_Y its Y. */
static const struct {
    int code, key;
} BUTTON[] = {
    { BTN_A, ' ' },       /* jump (menus: choose) */
    { BTN_B, 'x' },       /* orange rift */
    { BTN_X, 'z' },       /* blue rift */
    { BTN_Y, 'e' },       /* grab / drop */
    { BTN_TL, 'c' },      /* LB: clear rifts */
    { BTN_TR, 'z' },      /* RB: blue rift */
    { BTN_SELECT, 'r' },  /* Back: restart */
    { BTN_START, K_ESC }, /* Start: menu */
    { BTN_MODE, K_ENTER } /* the button in the middle */
};

static void directions(Pad *p, PadEmit emit)
{
    for (int k = 0; k < 4; k++) {
        int d = p->lean[DIRECTION[k].stick];
        if (!d && DIRECTION[k].hat >= 0)
            d = p->lean[DIRECTION[k].hat];
        if (d == p->held[k])
            continue;
        if (p->held[k])
            emit(p->held[k] < 0 ? DIRECTION[k].negative : DIRECTION[k].positive, 3);
        if (d)
            emit(d < 0 ? DIRECTION[k].negative : DIRECTION[k].positive, 1);
        p->held[k] = (int8_t)d;
    }
}

void pad_axis(Pad *p, int code, int value, PadEmit emit)
{
    int a;
    switch (code) {
    case ABS_X: a = LX; break;
    case ABS_Y: a = LY; break;
    case ABS_RX: a = RX; break;
    case ABS_RY: a = RY; break;
    case ABS_HAT0X: a = HX; break;
    case ABS_HAT0Y: a = HY; break;
    case ABS_Z: /* a trigger, unless the pad has its right stick here */
    case ABS_RZ:
        if (!p->right_on_z)
            return;
        a = code == ABS_Z ? RX : RY;
        break;
    default: return;
    }
    p->lean[a] = (int8_t)(value < -LEAN ? -1 : value > LEAN ? 1 : 0);
    directions(p, emit);
}

void pad_button(Pad *p, int code, bool down, PadEmit emit)
{
    for (size_t k = 0; k < sizeof BUTTON / sizeof *BUTTON; k++) {
        if (BUTTON[k].code != code)
            continue;
        uint32_t bit = 1u << k;
        if (((p->down & bit) != 0) == down)
            return; /* nothing new: a device repeating itself */
        p->down ^= bit;
        emit(BUTTON[k].key, down ? 1 : 3);
        return;
    }
}

void pad_release(Pad *p, PadEmit emit)
{
    bool right_on_z = p->right_on_z;
    memset(p->lean, 0, sizeof p->lean);
    directions(p, emit);
    for (size_t k = 0; k < sizeof BUTTON / sizeof *BUTTON; k++)
        if (p->down & (1u << k))
            emit(BUTTON[k].key, 3);
    memset(p, 0, sizeof *p);
    p->right_on_z = right_on_z;
}

/* ---- joystick device: struct js_event ----------------------------------- */

void pad_js_default(PadJsMap *m)
{
    static const uint16_t axis[] = { ABS_X, ABS_Y, ABS_Z, ABS_RX, ABS_RY, ABS_RZ, ABS_HAT0X, ABS_HAT0Y };
    static const uint16_t button[] = { BTN_A, BTN_B, BTN_X, BTN_Y, BTN_TL, BTN_TR, BTN_SELECT, BTN_START,
                                       BTN_MODE, BTN_THUMBL, BTN_THUMBR };
    memset(m, 0xFF, sizeof *m);
    memcpy(m->axis, axis, sizeof axis);
    memcpy(m->button, button, sizeof button);
}

void pad_js_axes(Pad *p, const PadJsMap *m)
{
    bool rx = false, z = false;
    for (int k = 0; k < PAD_JS_MAX; k++) {
        rx = rx || m->axis[k] == ABS_RX;
        z = z || m->axis[k] == ABS_Z;
    }
    p->right_on_z = z && !rx;
}

void pad_js_event(Pad *p, const PadJsMap *m, int type, int number, int value, PadEmit emit)
{
    if (number < 0 || number >= PAD_JS_MAX || (type & JS_EVENT_INIT))
        return; /* (what the pad was like when it was opened: nothing was pressed by the player) */
    if (type == JS_EVENT_BUTTON)
        pad_button(p, m->button[number], value != 0, emit);
    else if (type == JS_EVENT_AXIS)
        pad_axis(p, m->axis[number], value, emit);
}

/* ---- the devices --------------------------------------------------------- */

static PadEmit g_emit;
static int js_fd = -1;
static uint64_t js_next_try;
static Pad js_pad;
static PadJsMap js_map;
static char js_name[64];
static volatile bool js_on;

const char *pad_name(void)
{
    return js_on ? js_name : NULL;
}

/* Ask the device which axis and button each of its numbers is. */
static void js_ask_map(int fd, PadJsMap *m)
{
    uint8_t axes = 0, buttons = 0, axmap[ABS_CNT];
    uint16_t btnmap[KEY_MAX - BTN_MISC + 1];
    pad_js_default(m);
    if (ioctl(fd, JSIOCGAXES, &axes) < 0 || ioctl(fd, JSIOCGBUTTONS, &buttons) < 0 ||
        ioctl(fd, JSIOCGAXMAP, axmap) < 0 || ioctl(fd, JSIOCGBTNMAP, btnmap) < 0)
        return;
    memset(m, 0xFF, sizeof *m);
    for (int k = 0; k < axes && k < PAD_JS_MAX && k < ABS_CNT; k++)
        m->axis[k] = axmap[k];
    for (int k = 0; k < buttons && k < PAD_JS_MAX; k++)
        m->button[k] = btnmap[k];
}

static void js_try_open(void)
{
    uint64_t t = mono_ms();
    if (js_fd >= 0 || t < js_next_try)
        return;
    js_next_try = t + 2000; /* hot-plug: retry every 2 s */
    const char *dev = getenv("PORTAL_C_JOYSTICK");
    if (!dev)
        dev = "/dev/input/js0";
    struct stat st;
    if (stat(dev, &st) < 0 || !S_ISCHR(st.st_mode))
        return;
    int fd = open(dev, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return;
    char name[64] = "gamepad";
    if (ioctl(fd, JSIOCGNAME(sizeof name), name) < 0)
        snprintf(name, sizeof name, "gamepad");
    name[sizeof name - 1] = '\0';
    memcpy(js_name, name, sizeof js_name);
    memset(&js_pad, 0, sizeof js_pad);
    js_ask_map(fd, &js_map);
    pad_js_axes(&js_pad, &js_map);
    js_fd = fd;
    js_on = true;
}

static void js_read(void)
{
    struct js_event e;
    for (;;) {
        ssize_t k = read(js_fd, &e, sizeof e);
        if (k != (ssize_t)sizeof e) {
            if (k < 0 && (errno == EAGAIN || errno == EINTR))
                return;
            close(js_fd); /* unplugged */
            js_fd = -1;
            js_on = false;
            pad_release(&js_pad, g_emit);
            return;
        }
        pad_js_event(&js_pad, &js_map, e.type, e.number, e.value, g_emit);
    }
}

void pad_start(PadEmit emit)
{
    g_emit = emit;
}

int pad_pollfds(struct pollfd *pfd)
{
    if (js_fd < 0)
        return 0;
    pfd[0] = (struct pollfd){ .fd = js_fd, .events = POLLIN };
    return 1;
}

void pad_service(const struct pollfd *pfd, int n)
{
    if (n > 0 && js_fd >= 0 && (pfd[0].revents & (POLLIN | POLLERR | POLLHUP)))
        js_read();
    js_try_open();
}

void pad_stop(void)
{
    if (js_fd >= 0)
        close(js_fd);
    js_fd = -1;
    js_on = false;
}
