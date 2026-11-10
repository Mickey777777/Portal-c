/*
 * input.c - input thread.
 *
 * A pthread multiplexes stdin, an optional Linux joystick device and a
 * shutdown pipe with poll(2).  Raw bytes are decoded into key / mouse
 * events (xterm SGR mouse protocol) and pushed into a ring buffer guarded by
 * a mutex + condition variable, which the game and menu loops consume.
 *
 * System calls: poll, read, pipe, open, close, stat, ioctl(JSIOCGNAME),
 *               clock_gettime, write
 */
#include "input.h"
#include "term.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/joystick.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define QCAP 512

static Event g_q[QCAP];
static int g_qh, g_qt;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static pthread_t g_th;
static int g_stop_pipe[2] = { -1, -1 };
static bool g_running;

/* joystick state (only touched by the input thread, except js_name) */
static int js_fd = -1;
static uint64_t js_next_try;
static int js_hdir, js_vdir, js_tdir, js_ldir;
static int js_axis[8];
static char js_name[64];
static volatile bool js_on;
volatile bool g_kitty_ok; /* terminal answered the kitty protocol query */
volatile int g_clicks[4]; /* mouse presses received: left, middle, right, Ctrl+left */

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void push(const Event *e)
{
    pthread_mutex_lock(&g_mu);
    /* coalesce consecutive pointer-motion / stick events to avoid flooding */
    if (g_qt != g_qh) {
        Event *last = &g_q[(g_qt + QCAP - 1) % QCAP];
        if ((e->type == EV_MOUSE && e->motion && last->type == EV_MOUSE && last->motion) ||
            (e->type == EV_AIM && last->type == EV_AIM)) {
            *last = *e;
            pthread_mutex_unlock(&g_mu);
            return;
        }
    }
    int nt = (g_qt + 1) % QCAP;
    if (nt != g_qh) {
        g_q[g_qt] = *e;
        g_qt = nt;
    }
    pthread_cond_signal(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

static void push_key_act(int k, int act)
{
    Event e;
    memset(&e, 0, sizeof e);
    e.type = EV_KEY;
    e.key = k;
    e.act = act;
    push(&e);
}

static void push_key(int k)
{
    push_key_act(k, 0);
}

bool input_get(Event *ev, int timeout_ms)
{
    pthread_mutex_lock(&g_mu);
    if (g_qh == g_qt && timeout_ms != 0) {
        if (timeout_ms < 0) {
            while (g_qh == g_qt)
                pthread_cond_wait(&g_cv, &g_mu);
        } else {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += timeout_ms / 1000;
            ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000L;
            }
            while (g_qh == g_qt)
                if (pthread_cond_timedwait(&g_cv, &g_mu, &ts) == ETIMEDOUT)
                    break;
        }
    }
    bool ok = false;
    if (g_qh != g_qt) {
        *ev = g_q[g_qh];
        g_qh = (g_qh + 1) % QCAP;
        ok = true;
    }
    pthread_mutex_unlock(&g_mu);
    return ok;
}

void input_flush(void)
{
    pthread_mutex_lock(&g_mu);
    g_qh = g_qt;
    pthread_mutex_unlock(&g_mu);
}

const char *input_joystick(void)
{
    return js_on ? js_name : NULL;
}

/* ---- escape sequence decoding ----------------------------------------- */

/* b starts with ESC '['.  Returns bytes consumed, or 0 with *more = true. */
static size_t parse_csi(const unsigned char *b, size_t n, bool *more)
{
    size_t i = 2;
    while (i < n && !(b[i] >= 0x40 && b[i] <= 0x7E))
        i++;
    if (i >= n) {
        *more = true;
        return 0;
    }
    unsigned char fin = b[i];
    size_t used = i + 1;

    if (n > 2 && b[2] == '?' && fin == 'u') { /* kitty keyboard protocol: the flags now in effect */
        int flags = 0;
        for (size_t j = 3; j < i && b[j] >= '0' && b[j] <= '9'; j++)
            flags = flags * 10 + (b[j] - '0');
        /* Only "report event types" (2) tells us when a key goes up.  A terminal
         * that took just part of the request must be treated like one without
         * the protocol, or a held key would never be let go. */
        g_kitty_ok = (flags & 2) != 0;
        return used;
    }
    if (n > 2 && b[2] == '?' && fin == 'y') { /* ESC [ ? mode ; value $ y: is that mode known */
        int v[2] = { 0, 0 }, k = 0;
        for (size_t j = 3; j < i; j++) {
            if (b[j] == ';')
                k = 1;
            else if (b[j] >= '0' && b[j] <= '9')
                v[k] = v[k] * 10 + (b[j] - '0');
        }
        term_mode_report(v[0], v[1]);
        return used;
    }
    if (n > 2 && b[2] == '<') { /* SGR mouse: ESC [ < b ; x ; y M|m */
        int p[3] = { 0, 0, 0 }, k = 0;
        for (size_t j = 3; j < i; j++) {
            if (b[j] == ';') {
                if (k < 2)
                    k++;
            } else if (b[j] >= '0' && b[j] <= '9') {
                p[k] = p[k] * 10 + (b[j] - '0');
            }
        }
        Event e;
        memset(&e, 0, sizeof e);
        e.type = EV_MOUSE;
        e.mx = p[1] - 1;
        e.my = p[2] - 1;
        e.motion = (p[0] & 32) != 0;
        e.mb = (p[0] & 64) ? ((p[0] & 1) ? MB_WDOWN : MB_WUP) : (p[0] & 3);
        e.down = fin == 'M';
        /* Ctrl-click is the Mac's "secondary click"; terminals that pass it on
         * report it as the left button with the Ctrl bit: treat it as the right one */
        bool ctrl_left = !(p[0] & 64) && (p[0] & 3) == MB_LEFT && (p[0] & 16);
        if (ctrl_left)
            e.mb = MB_RIGHT;
        if (e.down && !e.motion && !(p[0] & 64)) /* what arrived, for the performance log */
            g_clicks[ctrl_left ? 3 : (p[0] & 3) == MB_LEFT ? 0 : (p[0] & 3) == MB_MIDDLE ? 1 : 2]++;
        push(&e);
        return used;
    }

    /* params: a[;b[:event]] ...  (kitty protocol adds event types and CSI u) */
    int prm[3][3] = { { 0 } };
    int np = 0, ns = 0;
    bool has_evt = false;
    for (size_t j = 2; j < i; j++) {
        unsigned char ch = b[j];
        if (ch >= '0' && ch <= '9') {
            prm[np][ns] = prm[np][ns] * 10 + (ch - '0');
        } else if (ch == ';') {
            if (np < 2)
                np++;
            ns = 0;
        } else if (ch == ':') {
            if (ns < 2)
                ns++;
            if (np == 1 && ns == 1)
                has_evt = true;
        }
    }
    int num = prm[0][0];
    int mods = prm[1][0] ? prm[1][0] - 1 : 0;
    int act = has_evt ? (prm[1][1] ? prm[1][1] : 1) : 0;
    if (fin == 'u' && !has_evt && np >= 0)
        act = g_kitty_ok ? 1 : 0; /* CSI u without event type = press - if releases will follow */
    int key = 0;
    switch (fin) {
    case 'A': key = K_UP; break;
    case 'B': key = K_DOWN; break;
    case 'C': key = K_RIGHT; break;
    case 'D': key = K_LEFT; break;
    case 'H': key = K_HOME; break;
    case 'F': key = K_END; break;
    case 'Z': key = K_BTAB; break;
    case 'P': key = K_F1; break;
    case 'I': key = K_FOCUS_IN; break;
    case 'O': key = K_FOCUS_OUT; break;
    case 'n': /* status report answer: the terminal has shown a frame */
        if (num == 0)
            term_frame_ack();
        return used;
    case 'R': /* cursor position report: the answer to term.c's capability probe */
        term_cursor_report(num, prm[1][0]);
        return used;
    case '~':
        switch (num) {
        case 1: case 7: key = K_HOME; break;
        case 4: case 8: key = K_END; break;
        case 2: key = K_INS; break;
        case 3: key = K_DEL; break;
        case 5: key = K_PGUP; break;
        case 6: key = K_PGDN; break;
        case 11: key = K_F1; break;
        }
        break;
    case 'u':
        if (num == 13)
            key = K_ENTER;
        else if (num == 9)
            key = K_TAB;
        else if (num == 127 || num == 8)
            key = K_BS;
        else if (num == 27)
            key = K_ESC;
        else if (num >= 32 && num < 0xE000) {
            key = num;
            if ((mods & 4) && key >= 'a' && key <= 'z')
                key = key - 'a' + 1; /* Ctrl-letter -> control code */
            else if ((mods & 1) && key >= 'a' && key <= 'z')
                key = key - 'a' + 'A';
        }
        break;
    }
    if (key)
        push_key_act(key, act);
    return used;
}

static void parse(unsigned char *b, size_t *n, bool final)
{
    size_t i = 0;
    while (i < *n) {
        unsigned char c = b[i];
        size_t rem = *n - i;
        if (c == 0x1b) {
            if (rem == 1) {
                if (!final)
                    break;
                push_key(K_ESC);
                i++;
                continue;
            }
            if (b[i + 1] == '[') {
                bool more = false;
                size_t used = parse_csi(b + i, rem, &more);
                if (more) {
                    if (!final)
                        break;
                    push_key(K_ESC);
                    i++;
                    continue;
                }
                i += used;
                continue;
            }
            if (b[i + 1] == 'O') {
                if (rem < 3) {
                    if (!final)
                        break;
                    push_key(K_ESC);
                    i++;
                    continue;
                }
                int key = 0;
                switch (b[i + 2]) {
                case 'A': key = K_UP; break;
                case 'B': key = K_DOWN; break;
                case 'C': key = K_RIGHT; break;
                case 'D': key = K_LEFT; break;
                case 'H': key = K_HOME; break;
                case 'F': key = K_END; break;
                case 'P': key = K_F1; break;
                }
                if (key)
                    push_key(key);
                i += 3;
                continue;
            }
            push_key(K_ESC);
            i++;
            continue;
        }
        if (c == '\r' || c == '\n') {
            push_key(K_ENTER);
            i++;
            continue;
        }
        if (c == 127 || c == 8) {
            push_key(K_BS);
            i++;
            continue;
        }
        if (c < 0x80) {
            push_key(c);
            i++;
            continue;
        }
        size_t len = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
        if (len > rem) {
            if (final)
                i = *n;
            break;
        }
        uint32_t cp = len == 2 ? (c & 0x1Fu) : len == 3 ? (c & 0x0Fu) : (c & 0x07u);
        for (size_t k = 1; k < len; k++)
            cp = (cp << 6) | (b[i + k] & 0x3Fu);
        push_key(len == 1 ? '?' : (int)cp);
        i += len;
    }
    memmove(b, b + i, *n - i);
    *n -= i;
}

/* ---- Linux joystick API (/dev/input/jsN) ------------------------------ */

static void js_try_open(void)
{
    uint64_t t = now_ms();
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
    js_hdir = js_vdir = js_tdir = 0;
    js_on = true;
}

static int axis_dir(int v)
{
    return v < -16000 ? -1 : v > 16000 ? 1 : 0;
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
            js_hdir = js_vdir = js_tdir = 0;
            return;
        }
        if (e.type & JS_EVENT_INIT)
            continue;
        if (e.type == JS_EVENT_BUTTON) {
            /* A=jump  B=orange  X=blue  Y=grab  LB=clear  RB=blue  Back=restart  Start=menu */
            static const int map[] = { ' ', 'x', 'z', 'e', 'c', 'z', 'r', K_ESC, K_ENTER };
            if (e.number < sizeof map / sizeof *map)
                push_key_act(map[e.number], e.value ? 1 : 3);
        } else if (e.type == JS_EVENT_AXIS) {
            int v = e.value;
            if (e.number < 8)
                js_axis[e.number] = v;
            int d = axis_dir(v);
            if (e.number == 0 || e.number == 6) { /* strafe */
                if (d != js_hdir) {
                    if (js_hdir)
                        push_key_act(js_hdir < 0 ? K_STRAFE_L : K_STRAFE_R, 3);
                    if (d)
                        push_key_act(d < 0 ? K_STRAFE_L : K_STRAFE_R, 1);
                    js_hdir = d;
                }
            } else if (e.number == 1 || e.number == 7) { /* forward / back (menus: up / down) */
                if (d != js_vdir) {
                    if (js_vdir)
                        push_key_act(js_vdir < 0 ? 'w' : 's', 3);
                    if (d)
                        push_key_act(d < 0 ? 'w' : 's', 1);
                    js_vdir = d;
                }
            } else if (e.number == 4) { /* right stick vertical: look up / down */
                if (d != js_ldir) {
                    if (js_ldir)
                        push_key_act(js_ldir < 0 ? K_UP : K_DOWN, 3);
                    if (d)
                        push_key_act(d < 0 ? K_UP : K_DOWN, 1);
                    js_ldir = d;
                }
            } else if (e.number == 3) { /* right stick: turn */
                if (d != js_tdir) {
                    if (js_tdir)
                        push_key_act(js_tdir < 0 ? K_LEFT : K_RIGHT, 3);
                    if (d)
                        push_key_act(d < 0 ? K_LEFT : K_RIGHT, 1);
                    js_tdir = d;
                }
            }
        }
    }
}

/* Hot-plug check; sticks report press/release so no auto-repeat is needed. */
static void js_tick(void)
{
    js_try_open();
}

/* ---- the thread -------------------------------------------------------- */

static void *input_thread(void *arg)
{
    (void)arg;
    unsigned char buf[1024];
    size_t have = 0;
    for (;;) {
        struct pollfd pfd[3];
        int n = 0, jsi = -1;
        pfd[n++] = (struct pollfd){ .fd = STDIN_FILENO, .events = POLLIN };
        pfd[n++] = (struct pollfd){ .fd = g_stop_pipe[0], .events = POLLIN };
        if (js_fd >= 0) {
            jsi = n;
            pfd[n++] = (struct pollfd){ .fd = js_fd, .events = POLLIN };
        }
        int timeout = have ? 30 : 500;
        int r = poll(pfd, (nfds_t)n, timeout);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (pfd[1].revents)
            break;
        if (r == 0 && have)
            parse(buf, &have, true); /* lone ESC: no follow-up bytes arrived */
        if (pfd[0].revents & POLLIN) {
            if (have == sizeof buf)
                parse(buf, &have, true);
            ssize_t k = read(STDIN_FILENO, buf + have, sizeof buf - have);
            if (k > 0) {
                have += (size_t)k;
                parse(buf, &have, false);
            }
        } else if (pfd[0].revents & (POLLHUP | POLLERR)) {
            push_key(3); /* terminal went away: behave like Ctrl-C */
            break;
        }
        if (jsi >= 0 && (pfd[jsi].revents & (POLLIN | POLLERR | POLLHUP)))
            js_read();
        js_tick();
    }
    return NULL;
}

int input_start(void)
{
    if (g_running)
        return 0;
    if (pipe(g_stop_pipe) < 0)
        return -1;
    if (pthread_create(&g_th, NULL, input_thread, NULL) != 0)
        return -1;
    g_running = true;
    return 0;
}

void input_stop(void)
{
    if (!g_running)
        return;
    ssize_t r = write(g_stop_pipe[1], "q", 1);
    (void)r;
    pthread_join(g_th, NULL);
    close(g_stop_pipe[0]);
    close(g_stop_pipe[1]);
    if (js_fd >= 0)
        close(js_fd);
    js_fd = -1;
    g_running = false;
}
