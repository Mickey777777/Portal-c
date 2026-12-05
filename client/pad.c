/*
 * pad.c - the gamepad.
 *
 * A pad reaches the game in one of three ways:
 *   - the kernel's joystick device, /dev/input/jsN - a pad plugged into this
 *     machine or handed to a virtual machine;
 *   - an event device, /dev/input/eventN.  That is all the devices there are
 *     under WSL, whose kernel is built without joystick devices: a pad handed
 *     over with usbipd shows up there (an Xbox pad through xboxdrv);
 *   - under WSL without any of that, through Windows itself: the game starts
 *     powershell.exe with a small script that asks XInput for the pad and
 *     writes a line whenever something changed.  Nothing has to be installed.
 * What they report is put in the kernel's own names first (BTN_SOUTH, ABS_RX
 * ...), so that one table says what every pad does in the game, whatever the
 * order in which a pad happens to number its buttons.
 *
 * Everything here runs on the input thread, except pad_name().
 *
 * System calls: open, read, write, close, stat, access, pipe2, fork, dup2,
 *               execv, kill, waitpid, fcntl,
 *               ioctl(JSIOCGNAME, JSIOCGAXES, JSIOCGBUTTONS, JSIOCGAXMAP,
 *               JSIOCGBTNMAP, EVIOCGNAME, EVIOCGBIT, EVIOCGABS)
 */
#include "pad.h"
#include "input.h" /* before the kernel's headers: both have an EV_KEY, with the same value */

#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/joystick.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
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

static bool g_show; /* --pad: print every report */
static void show_button(int code, bool down, bool known);
static void show_axis(int code, int lean);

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
    if (g_show)
        show_axis(code, p->lean[a]);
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
        if (g_show)
            show_button(code, down, true);
        emit(BUTTON[k].key, down ? 1 : 3);
        return;
    }
    if (g_show)
        show_button(code, down, false);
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

/* Not everything the kernel lists as a joystick is one to play with: the
 * motion sensor of a laptop and some keyboards are there too.  A pad has the
 * two axes of a stick and buttons of a pad or a joystick. */
bool pad_js_is_pad(const PadJsMap *m)
{
    bool x = false, y = false, button = false;
    for (int k = 0; k < PAD_JS_MAX; k++) {
        x = x || m->axis[k] == ABS_X;
        y = y || m->axis[k] == ABS_Y;
        button = button || (m->button[k] >= BTN_JOYSTICK && m->button[k] < BTN_DIGI);
    }
    return x && y && button;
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

/* ---- Windows (XInput): the lines of the bridge --------------------------- */

static const struct {
    unsigned bit;
    int code;
} WIN_BUTTON[] = {
    { 0x1000, BTN_A }, { 0x2000, BTN_B }, { 0x4000, BTN_X }, { 0x8000, BTN_Y }, { 0x0100, BTN_TL },
    { 0x0200, BTN_TR }, { 0x0020, BTN_SELECT }, { 0x0010, BTN_START }, { 0x0040, BTN_THUMBL }, { 0x0080, BTN_THUMBR },
};
enum { WIN_UP = 1, WIN_DOWN = 2, WIN_LEFT = 4, WIN_RIGHT = 8 }; /* the direction pad is four more buttons there */

bool pad_win_line(PadWin *w, const char *line, PadEmit emit)
{
    unsigned buttons;
    int lt, rt, lx, ly, rx, ry;
    char end;
    while (*line && (*line <= ' ' || *line > '~'))
        line++; /* (a byte order mark, should Windows put one in front) */
    if (sscanf(line, "N %c", &end) == EOF && line[0] == 'N') {
        if (w->on)
            pad_release(&w->pad, emit);
        w->on = false;
        w->buttons = 0;
        return true;
    }
    if (sscanf(line, "P %u %d %d %d %d %d %d %c", &buttons, &lt, &rt, &lx, &ly, &rx, &ry, &end) != 7)
        return false;
    w->on = true;
    for (size_t k = 0; k < sizeof WIN_BUTTON / sizeof *WIN_BUTTON; k++)
        if ((buttons ^ w->buttons) & WIN_BUTTON[k].bit)
            pad_button(&w->pad, WIN_BUTTON[k].code, (buttons & WIN_BUTTON[k].bit) != 0, emit);
    w->buttons = buttons;
    pad_axis(&w->pad, ABS_HAT0X, 32767 * (!!(buttons & WIN_RIGHT) - !!(buttons & WIN_LEFT)), emit);
    pad_axis(&w->pad, ABS_HAT0Y, 32767 * (!!(buttons & WIN_DOWN) - !!(buttons & WIN_UP)), emit);
    pad_axis(&w->pad, ABS_X, lx, emit);
    pad_axis(&w->pad, ABS_Y, -ly, emit); /* the kernel counts downwards, Windows upwards */
    pad_axis(&w->pad, ABS_RX, rx, emit);
    pad_axis(&w->pad, ABS_RY, -ry, emit);
    return true;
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
    int slot; /* where its descriptor is in the list for poll() */
    uint64_t next_try;
    char path[PATH_CAP];
    int seen[2], denied[2]; /* the last search: joystick / event devices there are, and how many may not be read */
} g_dev = { .fd = -1 };
static volatile bool g_dev_on;

/* the pad that Windows has (WSL) */
static struct {
    pid_t pid;  /* the bridge, 0: not running */
    int fd;     /* what it writes */
    int keep;   /* our end of its input: see WIN_SCRIPT */
    int slot;   /* where its descriptor is in the list for poll() */
    PadWin win;
    char line[160];
    size_t n;
    bool spoke; /* it has written a line: the program is there and the script runs */
    bool off;   /* no bridge here, or it does not work: not tried again */
    bool loud;  /* its complaints go to the terminal (--pad) */
    const char *why; /* ... it is off */
    int short_runs;
    uint64_t started, next_try, next_ping;
} g_win = { .fd = -1, .keep = -1, .off = true };
static volatile bool g_win_on;

const char *pad_name(void)
{
    return g_dev_on ? g_dev.name : g_win_on ? "Xbox pad (Windows)" : NULL;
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
    g_dev.seen[evdev]++;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        g_dev.denied[evdev] += errno == EACCES;
        return false;
    }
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
        if (!pad_js_is_pad(&g_dev.map) && !chosen) {
            close(fd);
            return false;
        }
        pad_js_axes(&g_dev.pad, &g_dev.map);
        if (ioctl(fd, JSIOCGNAME(sizeof name), name) < 0)
            name[0] = '\0';
    }
    name[sizeof name - 1] = '\0';
    snprintf(g_dev.name, sizeof g_dev.name, "%s", name[0] ? name : "gamepad");
    snprintf(g_dev.path, sizeof g_dev.path, "%s", path);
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
    memset(g_dev.seen, 0, sizeof g_dev.seen);
    memset(g_dev.denied, 0, sizeof g_dev.denied);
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

/* ---- Windows (XInput): the bridge ----------------------------------------
 * A program that runs under WSL cannot see a pad that is plugged into Windows,
 * but it can start Windows programs.  This script is handed to powershell.exe
 * (which every Windows has): it compiles the few lines of C# that ask XInput
 * for the first connected pad about 60 times a second, and writes a line for
 * pad_win_line() whenever the answer changed.
 *
 * It must not outlive the game.  Its input is a pipe from the game: when that
 * closes the game is gone, and so that nothing depends on how a closed pipe
 * looks from Windows, the game also writes a byte every second - five seconds
 * of silence end the script as well. */
static const char WIN_SCRIPT[] =
    "$ErrorActionPreference = 'Stop'\n"
    "Add-Type -IgnoreWarnings -TypeDefinition @'\n"
    "using System;\n"
    "using System.Globalization;\n"
    "using System.IO;\n"
    "using System.Runtime.InteropServices;\n"
    "using System.Text;\n"
    "using System.Threading;\n"
    "\n"
    "public static class PortalPad\n"
    "{\n"
    "    [DllImport(\"xinput1_4.dll\")]\n"
    "    static extern int XInputGetState(int index, byte[] state);\n"
    "\n"
    "    static volatile int heard;\n"
    "\n"
    "    static void Listen()\n"
    "    {\n"
    "        try {\n"
    "            Stream input = Console.OpenStandardInput();\n"
    "            byte[] b = new byte[16];\n"
    "            while (input.Read(b, 0, b.Length) > 0)\n"
    "                heard = Environment.TickCount;\n"
    "        } catch (Exception) { }\n"
    "        Environment.Exit(0);\n"
    "    }\n"
    "\n"
    "    static void Say(Stream output, string line)\n"
    "    {\n"
    "        byte[] b = Encoding.ASCII.GetBytes(line);\n"
    "        output.Write(b, 0, b.Length);\n"
    "        output.Flush();\n"
    "    }\n"
    "\n"
    "    public static void Run()\n"
    "    {\n"
    "        heard = Environment.TickCount;\n"
    "        Thread listen = new Thread(new ThreadStart(Listen));\n"
    "        listen.IsBackground = true;\n"
    "        listen.Start();\n"
    "        Stream output = Console.OpenStandardOutput();\n"
    "        byte[] s = new byte[16];\n"
    "        int[] now = new int[7], sent = new int[7];\n"
    "        int slot = -1, said = 0;\n"
    "        while (unchecked(Environment.TickCount - heard) < 5000) {\n"
    "            if (slot >= 0 && XInputGetState(slot, s) != 0)\n"
    "                slot = -1;\n"
    "            for (int i = 0; i < 4 && slot < 0; i++)\n"
    "                if (XInputGetState(i, s) == 0)\n"
    "                    slot = i;\n"
    "            if (slot < 0) {\n"
    "                if (said != 1)\n"
    "                    Say(output, \"N\\n\");\n"
    "                said = 1;\n"
    "                Thread.Sleep(500);\n"
    "                continue;\n"
    "            }\n"
    "            now[0] = BitConverter.ToUInt16(s, 4);\n"
    "            now[1] = s[6];\n"
    "            now[2] = s[7];\n"
    "            for (int i = 0; i < 4; i++)\n"
    "                now[3 + i] = BitConverter.ToInt16(s, 8 + 2 * i);\n"
    "            bool changed = said != 2 || now[0] != sent[0];\n"
    "            for (int i = 1; i < 7; i++)\n"
    "                if (Math.Abs(now[i] - sent[i]) >= (i < 3 ? 8 : 256))\n"
    "                    changed = true;\n"
    "            if (changed) {\n"
    "                Say(output, String.Format(CultureInfo.InvariantCulture, \"P {0} {1} {2} {3} {4} {5} {6}\\n\",\n"
    "                                          now[0], now[1], now[2], now[3], now[4], now[5], now[6]));\n"
    "                Array.Copy(now, sent, 7);\n"
    "                said = 2;\n"
    "            }\n"
    "            Thread.Sleep(4);\n"
    "        }\n"
    "    }\n"
    "}\n"
    "'@\n"
    "[PortalPad]::Run()\n";

/* powershell.exe takes a script as one argument when it is UTF-16 in base64:
 * nothing in it can be mistaken for the quoting of a command line. */
static char *win_encoded(void)
{
    static const char digit[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static char out[(2 * sizeof WIN_SCRIPT + 2) / 3 * 4 + 1];
    size_t bytes = 2 * (sizeof WIN_SCRIPT - 1), o = 0;
    for (size_t i = 0; i < bytes; i += 3) {
        unsigned v = 0;
        for (size_t k = 0; k < 3; k++) /* every character of the script is ASCII: itself, then a zero byte */
            v = v << 8 | (i + k < bytes && (i + k) % 2 == 0 ? (unsigned char)WIN_SCRIPT[(i + k) / 2] : 0);
        out[o++] = digit[v >> 18];
        out[o++] = digit[v >> 12 & 63];
        out[o++] = i + 1 < bytes ? digit[v >> 6 & 63] : '=';
        out[o++] = i + 2 < bytes ? digit[v & 63] : '=';
    }
    out[o] = '\0';
    return out;
}

static bool is_wsl(void)
{
    char release[128] = "";
    FILE *f = fopen("/proc/sys/kernel/osrelease", "r");
    if (f) {
        if (!fgets(release, sizeof release, f))
            release[0] = '\0';
        fclose(f);
    }
    return strcasestr(release, "microsoft") != NULL;
}

/* The program that is the bridge, NULL for none.  PORTAL_C_PAD_BRIDGE names
 * another one than powershell.exe, or switches it off ("off"). */
static const char *win_program(void)
{
    const char *env = getenv("PORTAL_C_PAD_BRIDGE");
    if (env)
        return !*env || !strcmp(env, "off") || !strcmp(env, "0") ? NULL : env;
    if (getenv("PORTAL_C_JOYSTICK"))
        return NULL; /* the player said which pad */
    return is_wsl() ? "powershell.exe" : NULL;
}

/* Where that program is.  WSL can be told not to put the folders of Windows
 * on PATH, so powershell.exe is also looked for where Windows keeps it. */
static bool win_locate(const char *name, char *out, size_t cap)
{
    if (strchr(name, '/')) {
        snprintf(out, cap, "%s", name);
        return access(out, X_OK) == 0;
    }
    for (const char *dir = getenv("PATH"); dir && *dir;) {
        size_t len = strcspn(dir, ":");
        if (len && snprintf(out, cap, "%.*s/%s", (int)len, dir, name) < (int)cap && access(out, X_OK) == 0)
            return true;
        dir += len + (dir[len] == ':');
    }
    snprintf(out, cap, "/mnt/c/Windows/System32/WindowsPowerShell/v1.0/%s", name);
    return access(out, X_OK) == 0;
}

static void win_start(void)
{
    static char path[PATH_CAP];
    uint64_t t = mono_ms();
    if (g_win.off || g_win.pid || t < g_win.next_try)
        return;
    const char *name = win_program();
    if (!name || !win_locate(name, path, sizeof path)) {
        g_win.off = true;
        g_win.why = name ? "powershell.exe was not found" :
                    getenv("PORTAL_C_PAD_BRIDGE") ? "switched off (PORTAL_C_PAD_BRIDGE)" :
                    getenv("PORTAL_C_JOYSTICK") ? "not asked: PORTAL_C_JOYSTICK names the pad" : "this is not WSL";
        return;
    }
    /* -InputFormat None: PowerShell itself leaves the input alone, it is the script's */
    char *argv[] = { path, "-NoLogo", "-NoProfile", "-NonInteractive", "-InputFormat", "None",
                     "-EncodedCommand", win_encoded(), NULL };
    int to[2], from[2];
    if (pipe2(to, O_CLOEXEC) < 0)
        return;
    if (pipe2(from, O_CLOEXEC) < 0) {
        close(to[0]);
        close(to[1]);
        return;
    }
    long fds = sysconf(_SC_OPEN_MAX);
    pid_t pid = fork();
    if (pid == 0) {
        /* Only the three pipes and nothing of the game: not its terminal, whose
         * settings are none of the script's business, and not its sockets. */
        dup2(to[0], STDIN_FILENO);
        dup2(from[1], STDOUT_FILENO);
        if (!g_win.loud) {
            int null = open("/dev/null", O_WRONLY);
            if (null >= 0)
                dup2(null, STDERR_FILENO);
        }
        for (int fd = 3; fd < fds && fd < 4096; fd++)
            close(fd);
        execv(path, argv);
        _exit(127);
    }
    close(to[0]);
    close(from[1]);
    if (pid < 0) {
        close(to[1]);
        close(from[0]);
        g_win.off = true;
        g_win.why = "could not be started";
        return;
    }
    fcntl(to[1], F_SETFL, O_NONBLOCK);
    fcntl(from[0], F_SETFL, O_NONBLOCK);
    g_win.pid = pid;
    g_win.keep = to[1];
    g_win.fd = from[0];
    g_win.n = 0;
    g_win.spoke = false;
    g_win.started = t;
    g_win.next_ping = t + 1000;
}

/* The bridge is gone, or has to go. */
static void win_end(void)
{
    if (!g_win.pid)
        return;
    close(g_win.keep); /* the script ends when its input does */
    close(g_win.fd);
    g_win.keep = g_win.fd = -1;
    kill(g_win.pid, SIGTERM);
    for (int k = 0; k < 50 && waitpid(g_win.pid, NULL, WNOHANG) == 0; k++) {
        if (k == 49) {
            kill(g_win.pid, SIGKILL);
            waitpid(g_win.pid, NULL, 0);
            break;
        }
        usleep(10000);
    }
    g_win.pid = 0;
    g_win_on = false;
    pad_win_line(&g_win.win, "N", g_emit);
}

static void win_read(void)
{
    char b[512];
    for (;;) {
        ssize_t k = read(g_win.fd, b, sizeof b);
        if (k < 0 && (errno == EAGAIN || errno == EINTR))
            return;
        if (k <= 0) {
            /* It ended.  One that never said a word is not going to: there is
             * no such program here, or it may not run the script.  One that
             * worked is started again - unless it keeps ending. */
            uint64_t t = mono_ms();
            g_win.short_runs = t - g_win.started < 30000 ? g_win.short_runs + 1 : 0;
            if (!g_win.spoke || g_win.short_runs >= 5) {
                g_win.off = true;
                g_win.why = g_win.spoke ? "powershell.exe keeps ending" : "powershell.exe ended without a report";
            }
            g_win.next_try = t + 3000;
            win_end();
            return;
        }
        for (ssize_t i = 0; i < k; i++) {
            if (b[i] != '\n') {
                if (g_win.n + 1 < sizeof g_win.line)
                    g_win.line[g_win.n++] = b[i];
                continue;
            }
            g_win.line[g_win.n] = '\0';
            g_win.n = 0;
            if (pad_win_line(&g_win.win, g_win.line, g_emit))
                g_win.spoke = true;
            g_win_on = g_win.win.on;
        }
    }
}

void pad_start(PadEmit emit)
{
    g_emit = emit;
    g_win.off = false;
}

int pad_pollfds(struct pollfd *pfd)
{
    int n = 0;
    g_dev.slot = g_win.slot = -1;
    if (g_dev.fd >= 0) {
        g_dev.slot = n;
        pfd[n++] = (struct pollfd){ .fd = g_dev.fd, .events = POLLIN };
    }
    if (g_win.pid) {
        g_win.slot = n;
        pfd[n++] = (struct pollfd){ .fd = g_win.fd, .events = POLLIN };
    }
    return n;
}

void pad_service(const struct pollfd *pfd, int n)
{
    if (g_dev.fd >= 0 && g_dev.slot >= 0 && g_dev.slot < n && (pfd[g_dev.slot].revents & (POLLIN | POLLERR | POLLHUP)))
        dev_read();
    if (g_win.pid && g_win.slot >= 0 && g_win.slot < n && (pfd[g_win.slot].revents & (POLLIN | POLLERR | POLLHUP)))
        win_read();
    dev_find();
    win_start();
    if (g_win.pid && mono_ms() >= g_win.next_ping) { /* "the game is still here" */
        ssize_t r = write(g_win.keep, ".", 1);
        (void)r;
        g_win.next_ping = mono_ms() + 1000;
    }
}

void pad_stop(void)
{
    if (g_dev.fd >= 0)
        close(g_dev.fd);
    g_dev.fd = -1;
    g_dev_on = false;
    win_end();
    g_win.off = true;
}

/* ---- --pad: what is going on ---------------------------------------------- */

static const char *code_name(int code, bool axis)
{
    static const struct {
        int code;
        const char *name;
    } AXIS[] = { { ABS_X, "left stick, sideways" }, { ABS_Y, "left stick, up / down" },
                 { ABS_RX, "right stick, sideways" }, { ABS_RY, "right stick, up / down" },
                 { ABS_Z, "right stick, sideways (ABS_Z)" }, { ABS_RZ, "right stick, up / down (ABS_RZ)" },
                 { ABS_HAT0X, "direction pad, sideways" }, { ABS_HAT0Y, "direction pad, up / down" } },
      KEY[] = { { BTN_A, "A" }, { BTN_B, "B" }, { BTN_X, "X" }, { BTN_Y, "Y" }, { BTN_TL, "LB" }, { BTN_TR, "RB" },
                { BTN_TL2, "LT" }, { BTN_TR2, "RT" }, { BTN_SELECT, "Back" }, { BTN_START, "Start" },
                { BTN_MODE, "middle button" }, { BTN_THUMBL, "left stick pressed" },
                { BTN_THUMBR, "right stick pressed" } };
    if (axis) {
        for (size_t k = 0; k < sizeof AXIS / sizeof *AXIS; k++)
            if (AXIS[k].code == code)
                return AXIS[k].name;
    } else {
        for (size_t k = 0; k < sizeof KEY / sizeof *KEY; k++)
            if (KEY[k].code == code)
                return KEY[k].name;
    }
    return "?";
}

static void show_button(int code, bool down, bool known)
{
    printf("  button 0x%03x (%s) %s%s\n", code, code_name(code, false), down ? "down" : "up",
           known ? "" : "   - the game has no use for it");
}

static void show_axis(int code, int lean)
{
    static int8_t shown[PAD_EV_AXES];
    if (code < 0 || code >= PAD_EV_AXES || shown[code] == lean)
        return;
    shown[code] = (int8_t)lean;
    printf("  axis 0x%02x (%s) %s\n", code, code_name(code, true), lean < 0 ? "-" : lean > 0 ? "+" : "at rest");
}

static void show_key(int key, int act)
{
    static const struct {
        int key;
        const char *does;
    } KEY[] = { { ' ', "jump (menus: choose)" }, { 'x', "orange rift" }, { 'z', "blue rift" }, { 'e', "grab / drop" },
                { 'c', "clear rifts" }, { 'r', "restart" }, { K_ESC, "menu" }, { K_ENTER, "Enter" },
                { K_STRAFE_L, "strafe left" }, { K_STRAFE_R, "strafe right" }, { 'w', "forward" }, { 's', "back" },
                { K_LEFT, "turn left" }, { K_RIGHT, "turn right" }, { K_UP, "look up" }, { K_DOWN, "look down" } };
    for (size_t k = 0; k < sizeof KEY / sizeof *KEY; k++)
        if (KEY[k].key == key)
            printf("      %s %s\n", act == 1 ? "=>" : "<=", KEY[k].does);
}

/* Where a pad was looked for and what came of it; printed whenever it changed. */
static void show_search(void)
{
    static char last[2 * PATH_CAP + 512];
    char now[sizeof last], device[2][PATH_CAP + 128];
    for (int evdev = 0; evdev < 2; evdev++) {
        if (g_dev.fd >= 0 && g_dev.evdev == evdev)
            snprintf(device[evdev], sizeof device[0], "%s: %s", g_dev.path, g_dev.name);
        else if (!g_dev.seen[evdev])
            snprintf(device[evdev], sizeof device[0], "none");
        else if (g_dev.denied[evdev])
            snprintf(device[evdev], sizeof device[0], "%d, of which %d may not be read - try: sudo chmod a+r /dev/input/%s*",
                     g_dev.seen[evdev], g_dev.denied[evdev], evdev ? "event" : "js");
        else
            snprintf(device[evdev], sizeof device[0], "%d, no gamepad among them", g_dev.seen[evdev]);
    }
    snprintf(now, sizeof now,
             "  joystick devices (/dev/input/js*)    %s\n"
             "  event devices (/dev/input/event*)    %s\n"
             "  Windows, through powershell.exe      %s\n",
             device[0], device[1],
             g_win.off ? g_win.why : !g_win.pid ? "about to start" : !g_win.spoke ? "started, no report yet ..." :
             g_win.win.on ? "an Xbox pad" : "no Xbox pad is connected to Windows");
    if (strcmp(now, last)) {
        const char *pad = pad_name();
        printf("%s%s%s\n\n", now, pad ? "gamepad: " : "no gamepad yet", pad ? pad : "");
        memcpy(last, now, sizeof last);
    }
}

int pad_monitor(void)
{
    signal(SIGPIPE, SIG_IGN); /* the bridge may end while it is being written to */
    g_show = g_win.loud = true;
    pad_start(show_key);
    printf("Looking for a gamepad. Move its sticks and press its buttons; Ctrl-C ends this.\n\n");
    for (;;) {
        struct pollfd pfd[PAD_FDS];
        int n = pad_pollfds(pfd);
        int r = poll(pfd, (nfds_t)n, 200);
        if (r < 0 && errno != EINTR)
            break;
        pad_service(pfd, r > 0 ? n : 0);
        show_search();
        fflush(stdout);
    }
    pad_stop();
    return 1;
}
