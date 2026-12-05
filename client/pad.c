/*
 * pad.c - the gamepad: Linux joystick API (/dev/input/jsN).
 *
 * Everything here runs on the input thread, except pad_name().
 *
 * System calls: open, read, close, stat, ioctl(JSIOCGNAME)
 */
#include "pad.h"
#include "input.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/joystick.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

static PadEmit g_emit;
static int js_fd = -1;
static uint64_t js_next_try;
static int js_hdir, js_vdir, js_tdir, js_ldir;
static char js_name[64];
static volatile bool js_on;

const char *pad_name(void)
{
    return js_on ? js_name : NULL;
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
    js_fd = fd;
    js_hdir = js_vdir = js_tdir = js_ldir = 0;
    js_on = true;
}

static int axis_dir(int v)
{
    return v < -16000 ? -1 : v > 16000 ? 1 : 0;
}

/* Sticks report press / release, so no auto-repeat is needed. */
static void js_direction(int *previous, int d, int negative, int positive)
{
    if (d == *previous)
        return;
    if (*previous)
        g_emit(*previous < 0 ? negative : positive, 3);
    if (d)
        g_emit(d < 0 ? negative : positive, 1);
    *previous = d;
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
            js_direction(&js_hdir, 0, K_STRAFE_L, K_STRAFE_R);
            js_direction(&js_vdir, 0, 'w', 's');
            js_direction(&js_tdir, 0, K_LEFT, K_RIGHT);
            js_direction(&js_ldir, 0, K_UP, K_DOWN);
            return;
        }
        if (e.type & JS_EVENT_INIT)
            continue;
        if (e.type == JS_EVENT_BUTTON) {
            /* A=jump  B=orange  X=blue  Y=grab  LB=clear  RB=blue  Back=restart  Start=menu */
            static const int map[] = { ' ', 'x', 'z', 'e', 'c', 'z', 'r', K_ESC, K_ENTER };
            if (e.number < sizeof map / sizeof *map)
                g_emit(map[e.number], e.value ? 1 : 3);
        } else if (e.type == JS_EVENT_AXIS) {
            int d = axis_dir(e.value);
            if (e.number == 0 || e.number == 6) { /* strafe */
                js_direction(&js_hdir, d, K_STRAFE_L, K_STRAFE_R);
            } else if (e.number == 1 || e.number == 7) { /* forward / back (menus: up / down) */
                js_direction(&js_vdir, d, 'w', 's');
            } else if (e.number == 4) { /* right stick vertical: look up / down */
                js_direction(&js_ldir, d, K_UP, K_DOWN);
            } else if (e.number == 3) { /* right stick: turn */
                js_direction(&js_tdir, d, K_LEFT, K_RIGHT);
            }
        }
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
