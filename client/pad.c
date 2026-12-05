/*
 * pad.c - the gamepad.
 *
 * A pad is a device of this machine:
 *   - the kernel's joystick device, /dev/input/jsN - a pad plugged into this
 *     machine or handed to a virtual machine;
 *   - or an event device, /dev/input/eventN.  That is all there is under WSL,
 *     whose kernel is built without joystick devices: a pad handed over with
 *     usbipd shows up there (an Xbox pad through xboxdrv).
 * What they report is put in the kernel's own names first (BTN_SOUTH, ABS_RX
 * ...), so that one table says what every pad does in the game, whatever the
 * order in which a pad happens to number its buttons.
 *
 * Everything here runs on the input thread, except pad_name().
 *
 * System calls: open, read, close, stat, ioctl(JSIOCGNAME, JSIOCGAXES,
 *               JSIOCGBUTTONS, JSIOCGAXMAP, JSIOCGBTNMAP, EVIOCGNAME,
 *               EVIOCGBIT, EVIOCGABS)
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

/* ---- event device: struct input_event ------------------------------------ */

static int ev_scaled(const PadRange *r, int code, int value)
{
    int64_t v = value;
    if (r->max > r->min)
        v = (v - r->min) * 65534 / ((int64_t)r->max - r->min) - 32767;
    else if (code == ABS_HAT0X || code == ABS_HAT0Y)
        v *= 32767; /* not told: a direction pad says -1, 0, 1; the rest is taken as it is */
    return v < -32767 ? -32767 : v > 32767 ? 32767 : (int)v;
}

void pad_ev_event(Pad *p, const PadRange *range, int type, int code, int value, PadEmit emit)
{
    if (type == EV_KEY && value != 2) /* 2: the key repeats */
        pad_button(p, code, value != 0, emit);
    else if (type == EV_ABS && code >= 0 && code < PAD_EV_AXES)
        pad_axis(p, code, ev_scaled(&range[code], code, value), emit);
}

/* ---- the devices --------------------------------------------------------- */

static PadEmit g_emit;

/* the pad that is a device of this machine */
static struct {
    int fd;      /* -1: none */
    bool evdev;  /* an event device, not a joystick device */
    Pad pad;
    PadJsMap map;                /* joystick device */
    PadRange range[PAD_EV_AXES]; /* event device */
    char name[64];
    uint64_t next_try;
} g_dev = { .fd = -1 };
static volatile bool g_dev_on;

const char *pad_name(void)
{
    return g_dev_on ? g_dev.name : NULL;
}

/* Ask a joystick device which axis and button each of its numbers is. */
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

#define BITS(count)   (((count) + 8 * sizeof(unsigned long) - 1) / (8 * sizeof(unsigned long)))
#define BIT(set, bit) (((set)[(bit) / (8 * sizeof(unsigned long))] >> ((bit) % (8 * sizeof(unsigned long)))) & 1)

/* Ask an event device what it has.  Keyboards, mice and touch pads are event
 * devices too: a pad is one with two axes of a stick and a pad's buttons. */
static bool ev_ask(int fd, Pad *p, PadRange *range)
{
    unsigned long key[BITS(KEY_CNT)], abs[BITS(ABS_CNT)];
    memset(key, 0, sizeof key);
    memset(abs, 0, sizeof abs);
    memset(range, 0, PAD_EV_AXES * sizeof *range);
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof key), key) < 0 || ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs), abs) < 0)
        return false;
    for (int code = 0; code < PAD_EV_AXES && code < ABS_CNT; code++) {
        struct input_absinfo info;
        if (BIT(abs, code) && ioctl(fd, EVIOCGABS(code), &info) == 0)
            range[code] = (PadRange){ info.minimum, info.maximum };
    }
    p->right_on_z = BIT(abs, ABS_Z) && !BIT(abs, ABS_RX);
    return BIT(abs, ABS_X) && BIT(abs, ABS_Y) && (BIT(key, BTN_GAMEPAD) || BIT(key, BTN_JOYSTICK));
}

/* chosen: named by the player, who may also name a pipe that carries the
 * reports of a pad.  Then the device is not asked whether it is one. */
static bool dev_open(const char *path, bool evdev, bool chosen)
{
    struct stat st;
    if (stat(path, &st) < 0 || !(S_ISCHR(st.st_mode) || (chosen && S_ISFIFO(st.st_mode))))
        return false;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return false;
    char name[sizeof g_dev.name] = "";
    memset(&g_dev.pad, 0, sizeof g_dev.pad);
    if (evdev) {
        if (!ev_ask(fd, &g_dev.pad, g_dev.range) && !chosen) {
            close(fd);
            return false;
        }
        if (ioctl(fd, EVIOCGNAME(sizeof name), name) < 0)
            name[0] = '\0';
    } else {
        js_ask_map(fd, &g_dev.map);
        pad_js_axes(&g_dev.pad, &g_dev.map);
        if (ioctl(fd, JSIOCGNAME(sizeof name), name) < 0)
            name[0] = '\0';
    }
    name[sizeof name - 1] = '\0';
    snprintf(g_dev.name, sizeof g_dev.name, "%s", name[0] ? name : "gamepad");
    g_dev.evdev = evdev;
    g_dev.fd = fd;
    g_dev_on = true;
    return true;
}

/* Hot-plug: every 2 s while there is none. */
static void dev_find(void)
{
    uint64_t t = mono_ms();
    if (g_dev.fd >= 0 || t < g_dev.next_try)
        return;
    g_dev.next_try = t + 2000;
    const char *chosen = getenv("PORTAL_C_JOYSTICK");
    if (chosen) {
        const char *base = strrchr(chosen, '/');
        base = base ? base + 1 : chosen;
        dev_open(chosen, !strncmp(base, "event", 5), true);
        return;
    }
    char path[32];
    for (int k = 0; k < 16; k++) {
        snprintf(path, sizeof path, "/dev/input/js%d", k);
        if (dev_open(path, false, false))
            return;
    }
    for (int k = 0; k < 32; k++) {
        snprintf(path, sizeof path, "/dev/input/event%d", k);
        if (dev_open(path, true, false))
            return;
    }
}

static void dev_read(void)
{
    union {
        struct js_event js[32];
        struct input_event ev[16];
    } b;
    size_t size = g_dev.evdev ? sizeof b.ev[0] : sizeof b.js[0];
    for (;;) {
        ssize_t k = read(g_dev.fd, &b, g_dev.evdev ? sizeof b.ev : sizeof b.js);
        if (k < 0 && (errno == EAGAIN || errno == EINTR))
            return;
        if (k < (ssize_t)size) { /* unplugged */
            close(g_dev.fd);
            g_dev.fd = -1;
            g_dev_on = false;
            pad_release(&g_dev.pad, g_emit);
            return;
        }
        for (size_t i = 0; i < (size_t)k / size; i++) {
            if (g_dev.evdev)
                pad_ev_event(&g_dev.pad, g_dev.range, b.ev[i].type, b.ev[i].code, b.ev[i].value, g_emit);
            else
                pad_js_event(&g_dev.pad, &g_dev.map, b.js[i].type, b.js[i].number, b.js[i].value, g_emit);
        }
    }
}

void pad_start(PadEmit emit)
{
    g_emit = emit;
}

int pad_pollfds(struct pollfd *pfd)
{
    if (g_dev.fd < 0)
        return 0;
    pfd[0] = (struct pollfd){ .fd = g_dev.fd, .events = POLLIN };
    return 1;
}

void pad_service(const struct pollfd *pfd, int n)
{
    if (n > 0 && g_dev.fd >= 0 && (pfd[0].revents & (POLLIN | POLLERR | POLLHUP)))
        dev_read();
    dev_find();
}

void pad_stop(void)
{
    if (g_dev.fd >= 0)
        close(g_dev.fd);
    g_dev.fd = -1;
    g_dev_on = false;
}
