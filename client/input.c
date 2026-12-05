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
volatile bool g_win32_ok; /* win32-input-mode is on, or one of its key reports arrived */
volatile int g_clicks[4]; /* mouse presses received: left, middle, right, Ctrl+left */
volatile int g_input_stat[IS_N];

/* An escape code is sent in one go, but the network may deliver it in pieces
 * that lie far apart: a lost packet comes again after 200 ms or more, and some
 * SSH clients (OpenSSH for Windows) pass a terminal's bytes on in several
 * writes.  So time says little about where a code ends:
 *   - "ESC [ ..." without its last byte is a code whose rest is under way.  It
 *     is kept until the rest arrives.  Its pieces are never key presses -
 *     that turned every late mouse report into the Esc key (the pause menu)
 *     followed by "[", "<", digits and "M".
 *   - a lone ESC is the Esc key if nothing belongs to it.  The next byte
 *     decides, and term_ask_after_esc() makes sure there is one soon.
 * The times below only end the wait when a terminal stays silent. */
enum { ESC_ALONE_MS = 500, CODE_STALE_MS = 1500 };

/* Input that is being taken apart (input thread only). */
typedef struct {
    unsigned char b[1024];
    size_t n;
    uint64_t last_rx; /* when its newest byte arrived */
    bool waited;      /* what is pending has been waiting for more bytes */
    bool wire;        /* straight from the terminal: a lone ESC can be the Esc key */
} Stream;
static Stream g_wire = { .wire = true };
static Stream g_text; /* characters that arrived inside win32 key reports: see text_char() */

static void parse(Stream *s, uint64_t idle);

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

static void push_key_source(int k, int act, bool gamepad)
{
    Event e;
    memset(&e, 0, sizeof e);
    e.type = EV_KEY;
    e.key = k;
    e.act = act;
    e.gamepad = gamepad;
    e.time_ms = mono_ms();
    push(&e);
}

static void push_key_act(int k, int act)
{
    push_key_source(k, act, false);
}

static void push_gamepad_act(int k, int act)
{
    push_key_source(k, act, true);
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

static int cursor_key(unsigned char fin)
{
    switch (fin) {
    case 'A': return K_UP;
    case 'B': return K_DOWN;
    case 'C': return K_RIGHT;
    case 'D': return K_LEFT;
    case 'H': return K_HOME;
    case 'F': return K_END;
    case 'P': return K_F1;
    }
    return 0;
}

/* ---- win32-input-mode --------------------------------------------------
 * Windows Terminal (mode 9001, see term_key_reports) sends every key as the
 * Windows key event it was:
 *     ESC [ Vk ; Sc ; Uc ; Kd ; Cs ; Rc _
 * virtual key code, scan code, character (UTF-16 unit), down (1) or up (0),
 * modifier state, repeat count; a value left out is 0.  A held key is a row of
 * "down" reports and one "up" - which is all the game needs to know. */

enum { W32_ALT = 0x01 | 0x02, W32_CTRL = 0x04 | 0x08, W32_SHIFT = 0x10, W32_REPEAT_MS = 1500 };
enum { VK_BACK = 0x08, VK_TAB, VK_RETURN = 0x0D, VK_MENU = 0x12, VK_ESCAPE = 0x1B, VK_PRIOR = 0x21, VK_NEXT,
       VK_END, VK_HOME, VK_LEFT, VK_UP, VK_RIGHT, VK_DOWN, VK_INSERT = 0x2D, VK_DELETE, VK_F1 = 0x70,
       VK_PACKET = 0xE7 };

/* What the press of each key was passed on as, so that its release names the
 * same key (a release often carries no character), and when it last reported
 * "down": the keyboard's own repeats follow each other within a second. */
static struct {
    int key;
    uint64_t at;
} g_vk[256];

/* A character that came in a key report but is not a key press: pasted or
 * composed text, and - from older Windows console hosts - the terminal's own
 * answers and mouse reports, handed over one character per report.  It is
 * read like bytes from the terminal, which puts such an escape code together
 * again. */
static void text_char(uint32_t unit)
{
    static uint32_t high; /* first half of a UTF-16 pair */
    Stream *s = &g_text;
    uint32_t cp = unit;
    if (unit >= 0xD800 && unit <= 0xDBFF) {
        high = unit;
        return;
    }
    if (unit >= 0xDC00 && unit <= 0xDFFF) {
        if (!high)
            return;
        cp = 0x10000 + ((high - 0xD800) << 10) + (unit - 0xDC00);
    }
    high = 0;
    if (cp > 0x10FFFF)
        return;
    if (s->n + 4 > sizeof s->b)
        parse(s, CODE_STALE_MS); /* a "code" that fills the buffer is none */
    if (cp < 0x80) {
        s->b[s->n++] = (unsigned char)cp;
    } else if (cp < 0x800) {
        s->b[s->n++] = (unsigned char)(0xC0 | (cp >> 6));
        s->b[s->n++] = (unsigned char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        s->b[s->n++] = (unsigned char)(0xE0 | (cp >> 12));
        s->b[s->n++] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
        s->b[s->n++] = (unsigned char)(0x80 | (cp & 0x3F));
    } else {
        s->b[s->n++] = (unsigned char)(0xF0 | (cp >> 18));
        s->b[s->n++] = (unsigned char)(0x80 | ((cp >> 12) & 0x3F));
        s->b[s->n++] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
        s->b[s->n++] = (unsigned char)(0x80 | (cp & 0x3F));
    }
    s->last_rx = mono_ms();
    parse(s, 0);
}

static int win32_named(int vk, bool shift)
{
    switch (vk) {
    case VK_BACK: return K_BS;
    case VK_TAB: return shift ? K_BTAB : K_TAB;
    case VK_RETURN: return K_ENTER;
    case VK_ESCAPE: return K_ESC;
    case VK_PRIOR: return K_PGUP;
    case VK_NEXT: return K_PGDN;
    case VK_END: return K_END;
    case VK_HOME: return K_HOME;
    case VK_LEFT: return K_LEFT;
    case VK_UP: return K_UP;
    case VK_RIGHT: return K_RIGHT;
    case VK_DOWN: return K_DOWN;
    case VK_INSERT: return K_INS;
    case VK_DELETE: return K_DEL;
    case VK_F1: return K_F1;
    }
    return 0;
}

static void win32_key(int vk, uint32_t uc, bool down, int state)
{
    g_win32_ok = true;
    if (vk < 0 || vk > 255)
        return;
    /* Text, not a key: a character without a key (also the form in which ESC
     * starts a packed escape code - the Esc key has a key code), whatever
     * follows while such a code is incomplete, and the character Windows
     * attaches to the release of Alt after Alt+digits. */
    if (uc && (down ? vk == 0 || vk == VK_PACKET || g_text.n : vk == VK_MENU)) {
        text_char(uc);
        return;
    }
    if (!down) {
        if (g_vk[vk].key)
            push_key_act(g_vk[vk].key, 3);
        g_vk[vk].key = 0;
        return;
    }
    bool shift = (state & W32_SHIFT) != 0;
    int key = win32_named(vk, shift);
    if (!key && vk >= 'A' && vk <= 'Z') {
        /* by key, not by character: the same keys move in every keyboard layout */
        if ((state & W32_CTRL) && !(state & W32_ALT))
            key = vk - 'A' + 1; /* Ctrl-letter -> control code */
        else
            key = shift ? vk : vk - 'A' + 'a';
    } else if (!key && !(uc >= 0xD800 && uc <= 0xDFFF)) {
        key = (int)uc; /* 0 for Shift, Ctrl, Alt ... on their own: no key of the game */
    }
    if (key == 8)
        key = K_BS; /* as the bytes of a terminal are read */
    else if (key == '\n')
        key = K_ENTER;
    if (!key)
        return;
    uint64_t now = mono_ms();
    /* A second "down" is the keyboard repeating a held key - unless the first
     * one is old: then its "up" went missing (the window lost the keyboard). */
    bool repeat = g_vk[vk].key && now - g_vk[vk].at < W32_REPEAT_MS;
    g_vk[vk].key = key;
    g_vk[vk].at = now;
    push_key_act(key, repeat ? 2 : 1);
}

/* kitty keyboard protocol: the flags now in effect */
static void parse_csi_kitty(const unsigned char *b, size_t end)
{
    int flags = 0;
    for (size_t j = 3; j < end && b[j] >= '0' && b[j] <= '9'; j++)
        flags = flags * 10 + (b[j] - '0');
    /* Only "report event types" (2) tells us when a key goes up.  A terminal
     * that took just part of the request must be treated like one without
     * the protocol, or a held key would never be let go. */
    g_kitty_ok = (flags & 2) != 0;
}

/* ESC [ ? mode ; value $ y: is that mode known */
static void parse_csi_mode(const unsigned char *b, size_t end)
{
    int v[2] = { 0, 0 }, k = 0;
    for (size_t j = 3; j < end; j++) {
        if (b[j] == ';')
            k = 1;
        else if (b[j] >= '0' && b[j] <= '9')
            v[k] = v[k] * 10 + (b[j] - '0');
    }
    if (v[0] == 9001) /* win32-input-mode: 1 on, 3 always on */
        g_win32_ok = v[1] == 1 || v[1] == 3;
    else
        term_mode_report(v[0], v[1]);
}

/* window report: ESC [ 6 ; height ; width t is the size of a cell in pixels */
static void parse_csi_winop(const unsigned char *b, size_t end)
{
    int v[3] = { 0, 0, 0 }, k = 0;
    for (size_t j = 2; j < end; j++) {
        if (b[j] == ';')
            k++;
        else if (k < 3 && b[j] >= '0' && b[j] <= '9' && v[k] < 100000)
            v[k] = v[k] * 10 + (b[j] - '0');
    }
    if (k == 2 && v[0] == 6)
        term_cell_report(v[1], v[2]);
}

/* win32-input-mode key report */
static void parse_csi_win32(const unsigned char *b, size_t end, bool wire)
{
    int v[5] = { 0 }, k = 0;
    for (size_t j = 2; j < end; j++) {
        if (b[j] == ';')
            k++;
        else if (k < 5 && b[j] >= '0' && b[j] <= '9' && v[k] < 10000000)
            v[k] = v[k] * 10 + (b[j] - '0');
    }
    if (wire) /* a key report inside the text of key reports is none */
        win32_key(v[0], (uint32_t)v[2], v[3] != 0, v[4]);
}

/* SGR mouse: ESC [ < b ; x ; y M|m  (x, y in cells, or in pixels: see term_mouse_pos) */
static void parse_csi_mouse(const unsigned char *b, size_t end, unsigned char fin)
{
    int p[3] = { 0, 0, 0 }, k = 0;
    for (size_t j = 3; j < end; j++) {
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
    if (!term_mouse_pos(p[1], p[2], &e.fx, &e.fy))
        return;
    e.mx = (int)e.fx;
    e.my = (int)e.fy;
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
}

static void parse_csi_key(const unsigned char *b, size_t end, unsigned char fin)
{
    /* params: a[;b[:event]] ...  (kitty protocol adds event types and CSI u) */
    int prm[3][3] = { { 0 } };
    int np = 0, ns = 0;
    bool has_evt = false;
    for (size_t j = 2; j < end; j++) {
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
    int key = cursor_key(fin);
    switch (fin) {
    case 'Z': key = K_BTAB; break;
    case 'I':
    case 'O': /* keys let go while another window had the keyboard were not reported */
        key = fin == 'I' ? K_FOCUS_IN : K_FOCUS_OUT;
        g_input_stat[fin == 'I' ? IS_FOCUS_IN : IS_FOCUS_OUT]++;
        memset(g_vk, 0, sizeof g_vk);
        break;
    case 'n': /* status report answer: the terminal has shown a frame */
        if (num == 0)
            term_frame_ack();
        return;
    case 'R': /* cursor position report: the answer to term.c's capability probe */
        term_cursor_report(num, prm[1][0]);
        return;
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
    if (key) {
        /* Kitty may omit the default press type on CSI arrows and ~ keys,
         * as well as CSI u. Only latch them when releases were negotiated. */
        if (!has_evt && g_kitty_ok)
            act = 1;
        push_key_act(key, act);
    }
}

/* b starts with ESC '['.  Returns bytes consumed, or 0 with *more = true.
 * wire: the bytes came straight from the terminal (see Stream). */
static size_t parse_csi(const unsigned char *b, size_t n, bool *more, bool wire)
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

    if (n > 2 && b[2] == '?' && fin == 'u')
        parse_csi_kitty(b, i);
    else if (n > 2 && b[2] == '?' && fin == 'y')
        parse_csi_mode(b, i);
    else if (fin == '_')
        parse_csi_win32(b, i, wire);
    else if (n > 2 && b[2] == '<')
        parse_csi_mouse(b, i, fin);
    else if (fin == 't')
        parse_csi_winop(b, i);
    else
        parse_csi_key(b, i, fin);
    return used;
}

/* idle: how long ago the last byte arrived (0 right after a read). */
static void parse(Stream *s, uint64_t idle)
{
    unsigned char *b = s->b;
    size_t i = 0;
    while (i < s->n) {
        unsigned char c = b[i];
        size_t rem = s->n - i;
        if (c == 0x1b) {
            if (rem == 1 && idle < ESC_ALONE_MS)
                break; /* the next byte says whether this is the key */
            if (rem > 1 && (b[i + 1] == '[' || b[i + 1] == 'O')) {
                bool more = false;
                size_t used = 3;
                if (b[i + 1] == '[') {
                    used = parse_csi(b + i, rem, &more, s->wire);
                } else if (rem < 3) {
                    more = true;
                } else {
                    int key = cursor_key(b[i + 2]);
                    if (key)
                        push_key(key);
                }
                if (more) {
                    if (idle < CODE_STALE_MS)
                        break; /* the rest is under way */
                    g_input_stat[IS_DROP]++;
                    i = s->n; /* it never came: forget the piece */
                    continue;
                }
                if (i == 0 && s->waited)
                    g_input_stat[IS_SPLIT]++;
                s->waited = false;
                i += used;
                continue;
            }
            /* Nothing belongs to this ESC.  From the terminal that is the Esc
             * key; among the characters of key reports it is none - there the
             * Esc key has its own report. */
            if (s->wire)
                push_key(K_ESC);
            g_input_stat[s->wire ? IS_ESC : IS_DROP]++;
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
            if (idle >= CODE_STALE_MS)
                i = s->n;
            break;
        }
        uint32_t cp = len == 2 ? (c & 0x1Fu) : len == 3 ? (c & 0x0Fu) : (c & 0x07u);
        for (size_t k = 1; k < len; k++)
            cp = (cp << 6) | (b[i + k] & 0x3Fu);
        push_key(len == 1 ? '?' : (int)cp);
        i += len;
    }
    memmove(b, b + i, s->n - i);
    s->n -= i;
    if (!s->n)
        s->waited = false;
}

/* ---- Linux joystick API (/dev/input/jsN) ------------------------------ */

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

static void js_direction(int *previous, int d, int negative, int positive)
{
    if (d == *previous)
        return;
    if (*previous)
        push_gamepad_act(*previous < 0 ? negative : positive, 3);
    if (d)
        push_gamepad_act(d < 0 ? negative : positive, 1);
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
                push_gamepad_act(map[e.number], e.value ? 1 : 3);
        } else if (e.type == JS_EVENT_AXIS) {
            int v = e.value;
            if (e.number < 8)
                js_axis[e.number] = v;
            int d = axis_dir(v);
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

/* Hot-plug check; sticks report press/release so no auto-repeat is needed. */
static void js_tick(void)
{
    js_try_open();
}

/* ---- the thread -------------------------------------------------------- */

static void *input_thread(void *arg)
{
    (void)arg;
    Stream *in = &g_wire;
    bool asked = false; /* the terminal was asked to say something after the pending ESC */
    for (;;) {
        struct pollfd pfd[3];
        int n = 0, jsi = -1;
        pfd[n++] = (struct pollfd){ .fd = STDIN_FILENO, .events = POLLIN };
        pfd[n++] = (struct pollfd){ .fd = g_stop_pipe[0], .events = POLLIN };
        if (js_fd >= 0) {
            jsi = n;
            pfd[n++] = (struct pollfd){ .fd = js_fd, .events = POLLIN };
        }
        int timeout = in->n || g_text.n ? 30 : 500;
        int r = poll(pfd, (nfds_t)n, timeout);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (pfd[1].revents)
            break;
        if (r == 0) { /* no follow-up bytes yet */
            Stream *pending[] = { in, &g_text };
            for (int k = 0; k < 2; k++) {
                if (!pending[k]->n)
                    continue;
                pending[k]->waited = true;
                parse(pending[k], mono_ms() - pending[k]->last_rx);
            }
        }
        if (pfd[0].revents & POLLIN) {
            if (in->n == sizeof in->b)
                parse(in, CODE_STALE_MS); /* a "code" that fills the buffer is none */
            ssize_t k = read(STDIN_FILENO, in->b + in->n, sizeof in->b - in->n);
            if (k > 0) {
                in->n += (size_t)k;
                in->last_rx = mono_ms();
                parse(in, 0);
            }
        } else if (pfd[0].revents & (POLLHUP | POLLERR)) {
            push_key(3); /* terminal went away: behave like Ctrl-C */
            break;
        }
        if (in->n == 1 && in->b[0] == 0x1b) {
            if (!asked)
                term_ask_after_esc();
            asked = true;
        } else {
            asked = false;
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
