/*
 * term.c - raw terminal control and a diffing screen renderer.
 *
 * The screen is kept in two cell buffers.  Drawing code only touches the
 * back buffer; scr_flush() compares it with what is already on the terminal
 * (front buffer), builds one escape-sequence stream for the changed cells and
 * pushes it out with a single write(2).
 *
 * System calls: tcgetattr/tcsetattr (ioctl TCGETS/TCSETS), ioctl(TIOCGWINSZ),
 *               sigaction, kill, write, isatty
 */
#include "term.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/eventfd.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

int scr_w = 80, scr_h = 24;
int term_cols = 80, term_rows = 24;
bool g_ascii = false;
bool g_mouse = true;
bool g_truecolor = true;

static struct termios g_orig;
static volatile sig_atomic_t g_raw = 0;
static volatile sig_atomic_t g_winch = 0;
static Cell *g_back, *g_front;
static int g_cap_cells;
static bool g_full_redraw;
static char *g_out;
static size_t g_outlen, g_outcap;

/* alt screen, hide cursor, disable autowrap */
/* alt screen, hide cursor, no autowrap, xterm: hide the mouse pointer while in the window */
static const char SEQ_ENTER[] = "\x1b[?1049h\x1b[?25l\x1b[?7l\x1b[>3p";
/* click + any-motion tracking, SGR extended coordinates */
static const char SEQ_MOUSE_ON[] = "\x1b[?1000h\x1b[?1003h\x1b[?1006h\x1b[?1004h"; /* + focus events */
/* ... and key reports off (see term_key_reports): left on, they would turn every
 * key typed at the shell into an escape code */
static const char SEQ_LEAVE[] =
    "\x1b[>1p\x1b[<u\x1b[<u\x1b[?9001l\x1b[?1004l\x1b[?1000l\x1b[?1003l\x1b[?1016l\x1b[?1006l\x1b[0m\x1b[?7h"
    "\x1b[?25h\x1b[?1049l";

/* Does the terminal know REP (CSI n b, "repeat the last character")?  It
 * turns a run of equal cells into a handful of bytes, but a terminal that
 * ignores it would lose those cells - so ask: write one character, repeat it
 * three times and request the cursor position.  Column 5 means REP works.
 *
 * One answer is not enough.  macOS Terminal and tmux 3.4 repeat a single-byte
 * character but do nothing after a multi-byte one, and most runs in the
 * picture are block glyphs: every cell after such a run then lands too far
 * left.  So ask twice, with a blank in row 1 and with a full block in row 2;
 * the row of the answer says which question it belongs to. */
static volatile sig_atomic_t g_rep;       /* single-byte characters: 0 not known (do not use), 1 yes, -1 no */
static volatile sig_atomic_t g_rep_glyph; /* multi-byte characters (block glyphs): likewise */
static const char SEQ_REP_BLANK[] = "\x1b[1;1H \x1b[3b\x1b[6n";
static const char SEQ_REP_GLYPH[] = "\x1b[2;1H\xe2\x96\x88\x1b[3b\x1b[6n\r\x1b[2K"; /* ... and wipe the blocks again */
static volatile sig_atomic_t g_sync; /* synchronized output (mode 2026): 0 not known, 1 yes, -1 no */

/* Mouse reports to the pixel (SGR-Pixels, mode 1016: xterm, kitty, foot,
 * WezTerm, Ghostty, iTerm2, ...).  A cell is 8 - 10 pixels wide, so a slow
 * mouse moves the view in small even steps instead of a cell at a time.
 * Such a report looks exactly like one in cells, so nothing is guessed: the
 * mode is switched on only once the terminal said it knows it and the size of
 * a cell is known (answer to CSI 16 t, else the window's pixel size), and the
 * reports are read as pixels only once it said the mode is on.  The request
 * and that question go out together, so no report can come in between.
 *
 * A terminal that was asked for pixels and then does not say "on" (or says
 * nothing) may have switched all the same: it is told to go back to cells
 * (PX_UNDO).  And whatever the reason, a report that is read as cells and lies
 * beyond the window is no place in it: it is dropped and the terminal told
 * again - pixels read as cells put the pointer at the far edge for good, and
 * the middle of the window somewhere near its top left corner. */
enum { PX_ASK, PX_NO, PX_KNOWN, PX_ASKED, PX_ON, PX_UNDO };
static const char SEQ_PX_ASK[] = "\x1b[?1016$p\x1b[16t";  /* known?  and how big is a cell? */
static const char SEQ_PX_ON[] = "\x1b[?1016h\x1b[?1016$p"; /* on - and is it on now?          */
static const char SEQ_PX_OFF[] = "\x1b[?1016l\x1b[?1006h"; /* cells again, in the same notation as before */
#define PX_WAIT_MS 1000 /* how long the answer to "is it on now?" may take */
static volatile sig_atomic_t g_px = PX_ASK;
static volatile sig_atomic_t g_px_said[2] = { -1, -1 }; /* the answers to the two questions (-1: none) */
static volatile sig_atomic_t g_px_stray;                /* a report beyond the window came while cells are read */
static uint64_t g_px_at;                                /* when the last request went out (main thread) */
static volatile sig_atomic_t g_cell_w, g_cell_h; /* pixels per cell, from CSI 16 t (0 = no answer)  */
static volatile sig_atomic_t g_ws_cw, g_ws_ch;   /* ... from the window size in pixels (TIOCGWINSZ) */
static volatile sig_atomic_t g_far_x, g_far_y;   /* the largest coordinates a report carried, as they came */
static pthread_mutex_t g_out_mu = PTHREAD_MUTEX_INITIALIZER; /* held while a frame is written: nothing may land inside it */

/* Key presses AND releases, which a terminal does not tell by itself.  Two
 * protocols do; a terminal that knows neither ignores both requests.
 *   - kitty keyboard protocol: push flags 1|2|8 (disambiguate, press / repeat /
 *     release events, all keys as escape codes), then ask which flags are in
 *     effect now (kitty, Ghostty, iTerm2, foot, WezTerm, ...).
 *   - win32-input-mode (mode 9001): every key arrives as a Windows key event,
 *     down or up (Windows Terminal, also through OpenSSH for Windows); then ask
 *     whether that mode is on. */
static const char SEQ_KEYS_ON[] = "\x1b[>11u\x1b[?u\x1b[?9001h\x1b[?9001$p";
static const char SEQ_KEYS_OFF[] = "\x1b[<u\x1b[?9001l";
static bool g_key_reports;

void term_mode_report(int mode, int value) /* answer to "is mode N known?" (input thread) */
{
    if (mode == 2026)
        g_sync = value == 1 || value == 2 || value == 3 ? 1 : -1;
    if (mode == 1016 && g_px == PX_ASK) { /* 1 / 2 set / reset, 3 / 4 permanently so, 0 unknown */
        g_px_said[0] = value;
        /* "Permanently reset" is no invitation to switch it on.  iTerm2 says so
         * for this mode whatever its state (its table lists it as 10016) and
         * switches all the same: it could never tell us that it did. */
        g_px = value >= 1 && value <= 3 ? PX_KNOWN : PX_NO;
    } else if (mode == 1016 && g_px == PX_ASKED) {
        g_px_said[1] = value;
        g_px = value == 1 || value == 3 ? PX_ON : PX_UNDO;
    }
}

void term_cell_report(int h, int w) /* answer to CSI 16 t (input thread) */
{
    if (w > 0 && h > 0 && w < 1000 && h < 1000) {
        g_cell_w = w;
        g_cell_h = h;
    }
}

bool term_mouse_pos(int x, int y, float *fx, float *fy)
{
    if (x > g_far_x)
        g_far_x = x;
    if (y > g_far_y)
        g_far_y = y;
    int cw = g_cell_w ? g_cell_w : g_ws_cw, ch = g_cell_h ? g_cell_h : g_ws_ch;
    if (g_px == PX_ON && cw > 0 && ch > 0) {
        *fx = ((float)x - 0.5f) / (float)cw;
        *fy = ((float)y - 0.5f) / (float)ch;
    } else if (x > scr_w + 1 || y > scr_h + 1) { /* cells are 1 .. width: this is something else */
        g_px_stray = 1;
        return false;
    } else { /* the middle of the cell */
        *fx = (float)x - 0.5f;
        *fy = (float)y - 0.5f;
    }
    *fx = *fx < 0.0f ? 0.0f : *fx;
    *fy = *fy < 0.0f ? 0.0f : *fy;
    return true;
}

/* Once per frame (main thread): the next step towards mouse reports in pixels -
 * or back to cells, when the terminal does not go along (see above). */
static void pixels_poll(void)
{
    if (!g_mouse)
        return;
    const char *seq = NULL;
    uint64_t now = mono_ms();
    if (g_px == PX_KNOWN && (g_cell_w || g_ws_cw)) { /* it knows the mode, and the size of a cell is known */
        g_px = PX_ASKED;
        g_px_at = now;
        seq = SEQ_PX_ON;
    } else if (g_px == PX_UNDO || (g_px == PX_ASKED && now - g_px_at > PX_WAIT_MS)) {
        g_px = PX_NO;
        g_px_at = now;
        seq = SEQ_PX_OFF;
    } else if (g_px_stray && g_px != PX_ON && g_px != PX_ASKED && now - g_px_at > PX_WAIT_MS) {
        g_px_at = now; /* (not more often than that: the reports on their way are still pixels) */
        seq = SEQ_PX_OFF;
    }
    if (g_px != PX_ASKED)
        g_px_stray = 0;
    if (!seq)
        return;
    pthread_mutex_lock(&g_out_mu);
    write_all(STDOUT_FILENO, seq, strlen(seq));
    pthread_mutex_unlock(&g_out_mu);
}

/* what the terminal turned out to support: for the performance log */
const char *term_caps(void)
{
    static char buf[96];
    /* "ascii": blanks are repeated, block glyphs are written out one by one.
     * mouse: how reports are read; 1016=A/B: what the terminal answered to "do
     * you know mode 1016" and, after it was switched on, to "is it on" (- = no
     * answer, or not asked); far: the largest column x row a report carried,
     * as it came - more than the window has while mouse=cells is a terminal
     * that sends pixels all the same. */
    const char *rep = g_rep > 0 ? (g_rep_glyph > 0 ? "yes" : "ascii") : g_rep < 0 ? "no" : "unknown";
    char said[2][8] = { "-", "-" };
    for (int i = 0; i < 2; i++)
        if (g_px_said[i] >= 0)
            snprintf(said[i], sizeof said[i], "%d", (int)g_px_said[i]);
    snprintf(buf, sizeof buf, "repeat=%s sync=%s mouse=%s 1016=%s/%s far=%dx%d", rep,
             g_sync > 0 ? "yes" : g_sync < 0 ? "no" : "unknown", g_px == PX_ON ? "pixels" : "cells", said[0], said[1],
             (int)g_far_x, (int)g_far_y);
    return buf;
}

void term_cursor_report(int row, int col) /* called from the input thread */
{
    if (g_rep == 0 && row == 1 && (col == 5 || col == 2))
        g_rep = col == 5 ? 1 : -1;
    if (g_rep_glyph == 0 && row == 2) /* anything but "one block and three more": write glyphs out */
        g_rep_glyph = col == 5 ? 1 : -1;
}

static void raw_on(void)
{
    struct termios t = g_orig;
    t.c_iflag &= ~(tcflag_t)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    t.c_oflag &= ~(tcflag_t)OPOST;
    t.c_cflag |= CS8;
    t.c_lflag &= ~(tcflag_t)(ECHO | ICANON | IEXTEN | ISIG);
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &t);
    write_all(STDOUT_FILENO, SEQ_ENTER, sizeof SEQ_ENTER - 1);
    if (g_mouse) {
        write_all(STDOUT_FILENO, SEQ_MOUSE_ON, sizeof SEQ_MOUSE_ON - 1);
        g_px = PX_ASK; /* (again after Ctrl-Z: the terminal was left with the mode off) */
        g_px_said[0] = g_px_said[1] = -1;
        write_all(STDOUT_FILENO, SEQ_PX_ASK, sizeof SEQ_PX_ASK - 1);
    }
    if (g_rep == 0 && !getenv("PORTAL_C_NOREP"))
        write_all(STDOUT_FILENO, SEQ_REP_BLANK, sizeof SEQ_REP_BLANK - 1);
    if (g_rep_glyph == 0 && !g_ascii && !getenv("PORTAL_C_NOREP"))
        write_all(STDOUT_FILENO, SEQ_REP_GLYPH, sizeof SEQ_REP_GLYPH - 1);
    write_all(STDOUT_FILENO, "\x1b[?2026$p", 9); /* does it know synchronized output? */
    if (g_key_reports) /* back from Ctrl-Z in the middle of a game */
        write_all(STDOUT_FILENO, SEQ_KEYS_ON, sizeof SEQ_KEYS_ON - 1);
    g_raw = 1;
    g_full_redraw = true;
}

void term_restore(void)
{
    if (!g_raw)
        return;
    g_raw = 0;
    write_all(STDOUT_FILENO, SEQ_LEAVE, sizeof SEQ_LEAVE - 1);
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_orig);
}

static void on_winch(int sig)
{
    (void)sig;
    g_winch = 1;
}

/* Async-signal-safe: put the terminal back before dying. */
static void on_fatal(int sig)
{
    if (g_raw) {
        ssize_t r = write(STDOUT_FILENO, SEQ_LEAVE, sizeof SEQ_LEAVE - 1);
        (void)r;
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_orig);
        g_raw = 0;
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

static bool query_size(void)
{
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) < 0)
        return false;
    bool changed = term_cols != ws.ws_col || term_rows != ws.ws_row;
    term_cols = ws.ws_col;
    term_rows = ws.ws_row;
    g_ws_cw = term_cols ? ws.ws_xpixel / term_cols : 0;
    g_ws_ch = term_rows ? ws.ws_ypixel / term_rows : 0;
    scr_w = term_cols < 1 ? 1 : term_cols > 500 ? 500 : term_cols;
    scr_h = term_rows < 1 ? 1 : term_rows > 200 ? 200 : term_rows;
    return changed;
}

void scr_invalidate(void)
{
    for (int i = 0; i < scr_w * scr_h; i++) {
        g_front[i].ch = 0xFFFFFFFFu;
        g_back[i] = (Cell){ ' ', 7, 0, 0 };
    }
    g_full_redraw = true;
}

static void alloc_buffers(void)
{
    int need = scr_w * scr_h;
    if (need > g_cap_cells) {
        free(g_back);
        free(g_front);
        g_back = calloc((size_t)need, sizeof(Cell));
        g_front = calloc((size_t)need, sizeof(Cell));
        if (!g_back || !g_front) {
            term_restore();
            fprintf(stderr, "portal-c: out of memory\n");
            exit(1);
        }
        g_cap_cells = need;
    }
    scr_invalidate();
}

int term_init(void)
{
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fprintf(stderr, "portal-c: stdin/stdout must be a terminal\n");
        return -1;
    }
    if (tcgetattr(STDIN_FILENO, &g_orig) < 0) {
        perror("tcgetattr");
        return -1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = on_winch;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGWINCH, &sa, NULL);

    sa.sa_handler = on_fatal;
    sa.sa_flags = 0;
    const int fatal[] = { SIGTERM, SIGHUP, SIGINT, SIGQUIT, SIGSEGV, SIGBUS, SIGFPE, SIGABRT };
    for (size_t i = 0; i < sizeof fatal / sizeof *fatal; i++)
        sigaction(fatal[i], &sa, NULL);

    sa.sa_handler = SIG_IGN; /* broken sockets must not kill the game */
    sigaction(SIGPIPE, &sa, NULL);

    /* 24-bit colour by default: COLORTERM is usually not forwarded over SSH,
     * yet nearly every modern terminal supports it.  --256 turns it off. */
    g_truecolor = !getenv("PORTAL_C_256");
    atexit(term_restore);
    query_size();
    alloc_buffers();
    raw_on();
    return 0;
}

/* Ctrl-Z: give the terminal back, stop ourselves, re-enter raw mode on SIGCONT. */
void term_suspend(void)
{
    term_restore();
    kill(getpid(), SIGSTOP);
    raw_on();
    g_winch = 1;
}

bool term_check_resize(void)
{
    /* Some PTY hosts change the window size without delivering SIGWINCH. */
    static uint64_t next_check;
    uint64_t now = mono_ms();
    bool signaled = g_winch;
    if (!signaled && now < next_check)
        return false;
    g_winch = 0;
    next_check = now + 250;
    if (!query_size() && !signaled)
        return false;
    alloc_buffers();
    if (g_px == PX_ON || g_px == PX_ASKED) { /* a bigger font has bigger cells */
        pthread_mutex_lock(&g_out_mu);
        write_all(STDOUT_FILENO, "\x1b[16t", 5);
        pthread_mutex_unlock(&g_out_mu);
    }
    return true;
}

uint32_t glyph(uint32_t uni, uint32_t ascii)
{
    return g_ascii ? ascii : uni;
}

void scr_clear(uint32_t bg)
{
    for (int i = 0; i < scr_w * scr_h; i++)
        g_back[i] = (Cell){ ' ', 7, bg, 0 };
}

void scr_put(int x, int y, uint32_t ch, uint32_t fg, uint32_t bg, uint8_t at)
{
    if (x < 0 || y < 0 || x >= scr_w || y >= scr_h)
        return;
    g_back[y * scr_w + x] = (Cell){ ch, fg, bg, at };
}

void scr_setbg(int x, int y, uint32_t bg)
{
    if (x < 0 || y < 0 || x >= scr_w || y >= scr_h)
        return;
    g_back[y * scr_w + x].bg = bg;
}

uint32_t scr_getbg(int x, int y)
{
    if (x < 0 || y < 0 || x >= scr_w || y >= scr_h)
        return 0;
    return g_back[y * scr_w + x].bg;
}

static uint32_t utf8_next(const char **ps)
{
    const unsigned char *s = (const unsigned char *)*ps;
    uint32_t c = s[0];
    int n;
    if (c < 0x80)
        n = 0;
    else if ((c & 0xE0) == 0xC0) {
        c &= 0x1F;
        n = 1;
    } else if ((c & 0xF0) == 0xE0) {
        c &= 0x0F;
        n = 2;
    } else if ((c & 0xF8) == 0xF0) {
        c &= 0x07;
        n = 3;
    } else {
        *ps += 1;
        return '?';
    }
    for (int i = 1; i <= n; i++) {
        if ((s[i] & 0xC0) != 0x80) {
            *ps += i;
            return '?';
        }
        c = (c << 6) | (s[i] & 0x3F);
    }
    *ps += n + 1;
    return c;
}

int utf8_len(const char *s)
{
    int n = 0;
    while (*s) {
        utf8_next(&s);
        n++;
    }
    return n;
}

int scr_text(int x, int y, const char *s, uint32_t fg, uint32_t bg, uint8_t at)
{
    int n = 0;
    while (*s) {
        uint32_t c = utf8_next(&s);
        if (g_ascii && c > 126)
            c = '?';
        scr_put(x + n, y, c, fg, bg, at);
        n++;
    }
    return n;
}

int scr_textc(int y, const char *s, uint32_t fg, uint32_t bg, uint8_t at)
{
    int len = utf8_len(s);
    int x = (scr_w - len) / 2;
    scr_text(x, y, s, fg, bg, at);
    return x;
}

void scr_fill(int x, int y, int w, int h, uint32_t ch, uint32_t fg, uint32_t bg)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            scr_put(x + i, y + j, ch, fg, bg, 0);
}

void scr_box(int x, int y, int w, int h, uint32_t fg, uint32_t bg)
{
    uint32_t hz = glyph(0x2500, '-'), vt = glyph(0x2502, '|');
    scr_fill(x, y, w, h, ' ', fg, bg);
    for (int i = 1; i < w - 1; i++) {
        scr_put(x + i, y, hz, fg, bg, 0);
        scr_put(x + i, y + h - 1, hz, fg, bg, 0);
    }
    for (int j = 1; j < h - 1; j++) {
        scr_put(x, y + j, vt, fg, bg, 0);
        scr_put(x + w - 1, y + j, vt, fg, bg, 0);
    }
    scr_put(x, y, glyph(0x256D, '+'), fg, bg, 0);
    scr_put(x + w - 1, y, glyph(0x256E, '+'), fg, bg, 0);
    scr_put(x, y + h - 1, glyph(0x2570, '+'), fg, bg, 0);
    scr_put(x + w - 1, y + h - 1, glyph(0x256F, '+'), fg, bg, 0);
}

/* ---- output stream ---------------------------------------------------- */

static void out_raw(const char *s, size_t n)
{
    if (g_outlen + n > g_outcap) {
        size_t cap = (g_outlen + n) * 2 + 4096;
        char *p = realloc(g_out, cap);
        if (!p)
            return;
        g_out = p;
        g_outcap = cap;
    }
    memcpy(g_out + g_outlen, s, n);
    g_outlen += n;
}

static void out_str(const char *s)
{
    out_raw(s, strlen(s));
}

static void out_num(int v)
{
    char tmp[12];
    int k = 0;
    if (v <= 0) {
        out_raw("0", 1);
        return;
    }
    while (v > 0) {
        tmp[k++] = (char)('0' + v % 10);
        v /= 10;
    }
    char buf[12];
    for (int i = 0; i < k; i++)
        buf[i] = tmp[k - 1 - i];
    out_raw(buf, (size_t)k);
}

static void out_utf8(uint32_t c)
{
    char b[4];
    if (c < 32 || c == 127)
        c = ' ';
    if (c < 0x80) {
        b[0] = (char)c;
        out_raw(b, 1);
    } else if (c < 0x800) {
        b[0] = (char)(0xC0 | (c >> 6));
        b[1] = (char)(0x80 | (c & 0x3F));
        out_raw(b, 2);
    } else if (c < 0x10000) {
        b[0] = (char)(0xE0 | (c >> 12));
        b[1] = (char)(0x80 | ((c >> 6) & 0x3F));
        b[2] = (char)(0x80 | (c & 0x3F));
        out_raw(b, 3);
    } else {
        b[0] = (char)(0xF0 | (c >> 18));
        b[1] = (char)(0x80 | ((c >> 12) & 0x3F));
        b[2] = (char)(0x80 | ((c >> 6) & 0x3F));
        b[3] = (char)(0x80 | (c & 0x3F));
        out_raw(b, 4);
    }
}

/* nearest xterm-256 colour for terminals without 24-bit support */
int term_rgb256(uint32_t c)
{
    int r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
    int mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
    int mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
    if (mx - mn < 12) { /* grey ramp */
        int v = (r + g + b) / 3;
        if (v < 8)
            return 16;
        if (v > 238)
            return 231;
        return 232 + (v - 8) / 10;
    }
    int q[3] = { r, g, b };
    for (int i = 0; i < 3; i++)
        q[i] = q[i] < 48 ? 0 : q[i] < 115 ? 1 : (q[i] - 35) / 40;
    return 16 + 36 * q[0] + 6 * q[1] + q[2];
}

static void out_color(bool fg, uint32_t c)
{
    out_str(fg ? "38;" : "48;");
    if (c & RGB_FLAG) {
        if (g_truecolor) {
            out_str("2;");
            out_num((int)((c >> 16) & 255));
            out_raw(";", 1);
            out_num((int)((c >> 8) & 255));
            out_raw(";", 1);
            out_num((int)(c & 255));
            return;
        }
        c = (uint32_t)term_rgb256(c);
    }
    out_str("5;");
    out_num((int)(c & 255));
}

/* ---- block glyphs and the palette -----------------------------------------
 * The 3D view draws 2x2 sub-pixels per cell with the sixteen quadrant block
 * glyphs.  Mask bits: 1 = upper left, 2 = upper right, 4 = lower left,
 * 8 = lower right; a set bit shows the foreground colour.
 */
static const uint16_t BLOCK[16] = { ' ',    0x2598, 0x259D, 0x2580, 0x2596, 0x258C, 0x259E, 0x259B,
                                    0x2597, 0x259A, 0x2590, 0x259C, 0x2584, 0x2599, 0x259F, 0x2588 };

uint32_t term_block_glyph(int mask)
{
    return BLOCK[mask & 15];
}

int term_block_mask(uint32_t ch)
{
    if (ch == ' ')
        return 0;
    if (ch < 0x2580 || ch > 0x259F)
        return -1;
    for (int m = 1; m < 16; m++)
        if (BLOCK[m] == ch)
            return m;
    return -1;
}

uint32_t term_pal_rgb(int c)
{
    static const uint32_t base[16] = { 0x000000, 0xCD0000, 0x00CD00, 0xCDCD00, 0x0000EE, 0xCD00CD, 0x00CDCD, 0xE5E5E5,
                                       0x7F7F7F, 0xFF0000, 0x00FF00, 0xFFFF00, 0x5C5CFF, 0xFF00FF, 0x00FFFF, 0xFFFFFF };
    static const uint32_t lv[6] = { 0, 95, 135, 175, 215, 255 };
    c &= 255;
    if (c < 16)
        return base[c];
    if (c >= 232) {
        uint32_t v = 8 + (uint32_t)(c - 232) * 10;
        return (v << 16) | (v << 8) | v;
    }
    c -= 16;
    return (lv[c / 36] << 16) | (lv[(c / 6) % 6] << 8) | lv[c % 6];
}

/* ---- flow control ----------------------------------------------------------
 * Every frame ends with a Device Status Report request (ESC [ 5 n).  The
 * terminal answers ESC [ 0 n only after it has processed - i.e. displayed -
 * everything sent before it, so the answers tell us how many frames are still
 * "in the pipe" (kernel tty queue + sshd + network + terminal) and how long
 * each one took (its round trip).
 *
 * A window limits the frames in flight.  Its right size depends on why frames
 * are in flight: a link with 60 ms of round trip has four of them under way
 * at 60 fps although nothing is wrong, while on a link that is merely slow
 * every extra frame in flight is input lag.  A long round trip alone says
 * nothing - Wi-Fi delays wander by tens of milliseconds on their own.  What
 * does tell the two apart is whether the round trip depends on how much was
 * sent:
 *
 *      round trip  =  a  +  b * (bytes not yet answered when the frame left)
 *
 * a and b are fitted continuously (least squares over the last ~100 frames).
 * On a fast link b is ~0 however much the delay jitters; on a slow one, 1/b is
 * its capacity in bytes per millisecond.  From that follows
 *   - the window: as many frames as fit into the link's own delay plus a
 *     small allowance, 1 + (a + 25 ms) / (b * frame size);
 *   - the capacity reported to the game loop, which sends lighter pictures or
 *     fewer frames per second when 60 full frames do not fit.
 */
#define FWIN_MAX 16
#define RING 32      /* frames remembered while they are in flight */
#define LAG_MS 25.0f /* queueing we accept on top of the link's own delay */
static int g_inflight, g_acks;
static uint64_t g_sent_ring[RING];
static int g_size_ring[RING];  /* bytes of each frame in flight */
static int g_load_ring[RING];  /* bytes unanswered when it left, itself included */
static int g_ring_head, g_ring_tail;
static int g_unacked;          /* bytes sent and not yet answered */
static uint64_t g_sent_ms, g_first_ms;
static int g_fwin = 3;         /* frames allowed in flight */
static int g_frame_bytes;
/* the fit; written by the input thread only */
static double g_fn, g_fx, g_fy, g_fxx, g_fxy;
static float g_fit_a = 30.0f; /* ms: round trip of an empty frame */
static float g_fit_b;         /* ms per byte; 0 = no dependence seen */
static float g_peak_bytes;    /* size of a heavy frame lately */
static float g_rtt_ms;        /* smoothed round trip, for the log */
static uint64_t g_last_ack;   /* when the previous answer came */
static int g_busy_ms, g_busy_bytes; /* time the pipe was working through a backlog, and what it delivered then */

static int g_ack_fd = -1; /* eventfd: lets the game loop wake up on an ack */

int term_ack_fd(void)
{
    if (g_ack_fd < 0)
        g_ack_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    return g_ack_fd;
}

void term_frame_ack(void) /* called from the input thread */
{
    if (g_ack_fd >= 0) {
        uint64_t one = 1;
        ssize_t r = write(g_ack_fd, &one, sizeof one);
        (void)r;
    }
    __atomic_fetch_add(&g_acks, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&g_inflight, __ATOMIC_SEQ_CST) > 0)
        __atomic_fetch_sub(&g_inflight, 1, __ATOMIC_SEQ_CST);
    int tail = __atomic_load_n(&g_ring_tail, __ATOMIC_SEQ_CST);
    if (tail == __atomic_load_n(&g_ring_head, __ATOMIC_SEQ_CST))
        return;
    uint64_t now = mono_ms();
    float rtt = (float)(now - g_sent_ring[tail]);
    double x = (double)g_load_ring[tail];
    /* This frame reached the terminal before it was done with the one before
     * (it left at least one link round trip ahead of that frame's answer): the
     * time between the two answers is then what the pipe needed for it. */
    float took = (float)(now - g_last_ack); /* far longer than the fit expects: a stall, not the link's pace */
    if (g_last_ack && g_sent_ring[tail] + (uint64_t)g_fit_a <= g_last_ack &&
        took < 3.0f * g_fit_b * (float)g_size_ring[tail] + 50.0f) {
        __atomic_fetch_add(&g_busy_ms, (int)(now - g_last_ack), __ATOMIC_SEQ_CST);
        __atomic_fetch_add(&g_busy_bytes, g_size_ring[tail], __ATOMIC_SEQ_CST);
    }
    g_last_ack = now;
    __atomic_fetch_sub(&g_unacked, g_size_ring[tail], __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_ring_tail, (tail + 1) & (RING - 1), __ATOMIC_SEQ_CST);
    g_rtt_ms = g_rtt_ms > 0.0f ? 0.9f * g_rtt_ms + 0.1f * rtt : rtt;
    /* one lost packet stalls everything for a moment: do not let such a spike bend the fit */
    float expect = g_fit_a + g_fit_b * (float)x;
    if (g_fn > 20.0 && rtt > expect + 80.0f)
        rtt = expect + 80.0f;
    const double keep = 0.99; /* weight of older frames: the fit covers about the last hundred */
    g_fn = g_fn * keep + 1.0;
    g_fx = g_fx * keep + x;
    g_fy = g_fy * keep + rtt;
    g_fxx = g_fxx * keep + x * x;
    g_fxy = g_fxy * keep + x * rtt;
    double det = g_fn * g_fxx - g_fx * g_fx;
    if (g_fn > 8.0 && det > g_fn * g_fn * 1500.0 * 1500.0) { /* the loads must differ to say anything */
        double slope = (g_fn * g_fxy - g_fx * g_fy) / det;
        if (slope < 0.0)
            slope = 0.0;
        double icept = (g_fy - slope * g_fx) / g_fn;
        g_fit_b = (float)slope;
        g_fit_a = (float)(icept < 1.0 ? 1.0 : icept);
    } else if (g_fn > 0.0 && g_fit_b == 0.0f) {
        g_fit_a = (float)(g_fy / g_fn);
    }
}

/* bytes per second the terminal can display; 0 = no limit noticed */
int term_link_capacity(void)
{
    float b = g_fit_b;
    return b > 1.0f / 6000.0f ? (int)(1000.0f / b) : 0; /* beyond ~6 MB/s the slope is lost in the noise */
}

/* bytes per second delivered while frames were queueing, since the last call;
 * 0 = there was no backlog worth measuring */
int term_link_delivery(void)
{
    int ms = __atomic_exchange_n(&g_busy_ms, 0, __ATOMIC_SEQ_CST);
    int bytes = __atomic_exchange_n(&g_busy_bytes, 0, __ATOMIC_SEQ_CST);
    return ms >= 250 ? (int)((int64_t)bytes * 1000 / ms) : 0;
}

int term_link_rtt(void)
{
    return (int)g_rtt_ms;
}

int term_flow_window(void)
{
    return g_fwin;
}

int term_frame_bytes(void)
{
    return g_frame_bytes;
}

bool term_frame_ready(void)
{
    uint64_t now = mono_ms();
    int queued = 0; /* bytes still sitting in the kernel's tty output queue */
    if (ioctl(STDOUT_FILENO, TIOCOUTQ, &queued) == 0 && queued > 16384)
        return false;
    /* frames that fit into the link's delay plus the allowance - and never more
     * than the delay itself explains at 60 fps (covers the moments before the
     * fit has caught up with a link that just got slower) */
    float a = g_fit_a, serve = g_fit_b * (g_peak_bytes > 2000.0f ? g_peak_bytes : 2000.0f);
    int cap = (int)(a / (1000.0f / TICK_HZ)) + 3;
    int win = serve < 0.5f ? FWIN_MAX : 1 + (int)((a + LAG_MS) / serve);
    if (win > cap)
        win = cap;
    g_fwin = win < 1 ? 1 : win > FWIN_MAX ? FWIN_MAX : win;
    if (__atomic_load_n(&g_inflight, __ATOMIC_SEQ_CST) < g_fwin)
        return true;
    if (__atomic_load_n(&g_acks, __ATOMIC_SEQ_CST) == 0 && g_first_ms && now - g_first_ms > 2000)
        return true; /* terminal never answers status reports: TIOCOUTQ pacing only */
    if (now - g_sent_ms > 800) { /* answers got lost - do not stall forever, and start counting afresh */
        __atomic_store_n(&g_inflight, 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&g_unacked, 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&g_ring_tail, __atomic_load_n(&g_ring_head, __ATOMIC_SEQ_CST), __ATOMIC_SEQ_CST);
        return true;
    }
    return false;
}

static inline bool cell_same(const Cell *a, const Cell *b)
{
    return a->ch == b->ch && a->fg == b->fg && a->bg == b->bg && a->at == b->at;
}

#define NOCOL 0xFFFFFFFFu

/* bytes needed to write cell c with the colours fg/bg already selected and no
 * attributes; -1 if it would need a colour change */
static int plain_cost(const Cell *c, uint32_t cfg, uint32_t cbg)
{
    if (c->at & 7)
        return -1;
    int m = term_block_mask(c->ch);
    if (m == 0 || m == 15) {
        uint32_t one = m ? c->fg : c->bg;
        return one == cbg ? 1 : one == cfg ? 3 : -1;
    }
    if (m > 0)
        return (c->fg == cfg && c->bg == cbg) || (c->fg == cbg && c->bg == cfg) ? 3 : -1;
    if (c->fg != cfg || c->bg != cbg)
        return -1;
    return c->ch < 0x80 ? 1 : c->ch < 0x800 ? 2 : 3;
}

/* n more copies of the character just written: REP when that is shorter */
static void out_run(uint32_t ch, int n)
{
    if (n <= 0)
        return;
    int each = ch < 0x80 ? 1 : ch < 0x800 ? 2 : ch < 0x10000 ? 3 : 4;
    if (n * each > (n < 10 ? 4 : n < 100 ? 5 : 6)) {
        out_str("\x1b[");
        out_num(n);
        out_raw("b", 1);
    } else {
        while (n-- > 0)
            out_utf8(ch);
    }
}

void scr_flush(void)
{
    pixels_poll();
    g_outlen = 0;
    /* synchronized output (DEC mode 2026): the terminal shows the frame only
     * when it is complete - no tearing.  Terminals without it ignore this. */
    out_str("\x1b[?2026h");
    size_t header = g_outlen;
    if (g_full_redraw) {
        out_str("\x1b[0m\x1b[2J");
        g_full_redraw = false;
    }
    int cat = -1, cx = -1, cy = -1;
    uint32_t cfg = NOCOL, cbg = NOCOL; /* the two colours the terminal has selected right now */
    bool rev = false;                  /* ... shown the other way round (reverse video)       */
    uint32_t run_ch = 0;               /* last character written, and how often it repeats */
    int run_n = 0;
    bool rep = g_rep == 1, rep_glyph = g_rep_glyph == 1;
    int fill_to = -1; /* unchanged cells up to here are rewritten: cheaper than moving the cursor */
    for (int y = 0; y < scr_h; y++) {
        fill_to = -1;
        for (int x = 0; x < scr_w; x++) {
            int i = y * scr_w + x;
            Cell *b = &g_back[i], *f = &g_front[i];
            if (cell_same(b, f)) {
                if (x >= fill_to) {
                    /* A short gap before the next changed cell: skipping it costs a
                     * cursor move of 3-4 bytes, rewriting it often only 1-3 (and
                     * lets a repeat run continue straight through). */
                    if (cy != y || cx != x || g_ascii)
                        continue;
                    int cost = 0, k = 0;
                    while (k < 4 && x + k < scr_w && cell_same(b + k, f + k)) {
                        int c = plain_cost(b + k, cfg, cbg);
                        if (c < 0 || cat != 0) {
                            cost = -1;
                            break;
                        }
                        cost += c;
                        k++;
                    }
                    if (cost < 0 || x + k >= scr_w || cell_same(b + k, f + k) || cost > (k > 1 ? 4 : 3))
                        continue;
                    fill_to = x + k;
                }
            }
            /* The terminal keeps two selected colours (fg, bg).  Block glyphs can
             * be written in two visually identical ways - any pattern or its
             * inverse with the colours swapped, a blank in the bg colour or a full
             * block in the fg colour - so pick the one that needs the fewest colour
             * changes.  Alternating between two colours then costs no escape codes
             * at all, however often the picture switches between them. */
            int sat = b->at & 7;
            uint32_t ch = b->ch, fg = b->fg, bg = b->bg;
            bool need_fg = true, need_bg = true;
            int m = (sat == 0 && !g_ascii) ? term_block_mask(ch) : -1;
            if (m == 0 || m == 15) { /* one colour */
                uint32_t one = m ? fg : bg;
                bool as_fg = false;
                if (cat == 0 && one != cbg) {
                    if (one == cfg) {
                        as_fg = true;
                    } else {
                        /* neither is selected: replace the one that the cells to
                         * come need later (or not at all) */
                        for (int k = 1, seen = 0; k <= 24 && seen < 8 && x + k < scr_w; k++) {
                            const Cell *n = b + k;
                            if (cell_same(n, f + k))
                                continue;
                            int nm = (n->at & 7) == 0 ? term_block_mask(n->ch) : -1;
                            if (nm < 0)
                                break;
                            seen++;
                            uint32_t n1 = nm == 0 ? n->bg : n->fg, n2 = nm == 15 ? n->fg : n->bg;
                            bool want_bg = n1 == cbg || n2 == cbg, want_fg = n1 == cfg || n2 == cfg;
                            if (want_bg == want_fg)
                                continue;
                            as_fg = want_bg;
                            break;
                        }
                    }
                }
                if (as_fg) {
                    ch = 0x2588;
                    fg = one;
                    need_bg = false;
                } else {
                    ch = ' ';
                    bg = one;
                    need_fg = false;
                }
            } else if (m > 0) { /* two colours: as given, or inverted */
                if (cat == 0 && (fg != cfg) + (bg != cbg) > (bg != cfg) + (fg != cbg)) {
                    ch = BLOCK[15 - m];
                    fg = b->bg;
                    bg = b->fg;
                }
            } else if (ch == ' ') {
                need_fg = false; /* a space never shows its fg */
            }
            bool fgc = need_fg && fg != cfg, bgc = need_bg && bg != cbg;
            if (g_ascii && ch > 126)
                ch = '?';
            /* the same character again, right next to the last one, in the same
             * colours: count it and send one "repeat" for the whole run */
            if ((ch < 0x80 ? rep : rep_glyph) && run_ch == ch && cy == y && cx == x && sat == cat && !fgc && !bgc) {
                run_n++;
                *f = *b;
                cx = x + 1;
                continue;
            }
            out_run(run_ch, run_n);
            run_n = 0;
            if (cy == y && x > cx) { /* same row: short relative move (CUF) */
                out_str("\x1b[");
                if (x - cx > 1)
                    out_num(x - cx);
                out_raw("C", 1);
            } else if (cy != y || cx != x) {
                out_str("\x1b[");
                out_num(y + 1);
                out_raw(";", 1);
                out_num(x + 1);
                out_raw("H", 1);
            }
            if (sat == cat && fgc && bgc && fg == cbg && bg == cfg) {
                /* the same two colours the other way round (a glyph that has no
                 * inverse, like the quarter blocks): reverse video swaps them in
                 * 4 bytes where selecting both anew takes about 20 */
                rev = !rev;
                out_str(rev ? "\x1b[7m" : "\x1b[27m");
                cfg = fg;
                cbg = bg;
                fgc = bgc = false;
            }
            if (sat != cat) { /* attribute change: reset and set everything */
                rev = false;
                out_str("\x1b[0");
                if (sat & AT_BOLD)
                    out_str(";1");
                if (sat & AT_DIM)
                    out_str(";2");
                if (sat & AT_UL)
                    out_str(";4");
                out_raw(";", 1);
                out_color(true, fg);
                out_raw(";", 1);
                out_color(false, bg);
                out_raw("m", 1);
                cfg = fg;
                cbg = bg;
            } else if (fgc || bgc) { /* only send what changed */
                out_str("\x1b[");
                if (fgc) /* reversed, what shows as foreground is the terminal's background colour */
                    out_color(!rev, fg);
                if (fgc && bgc)
                    out_raw(";", 1);
                if (bgc)
                    out_color(rev, bg);
                out_raw("m", 1);
                if (fgc)
                    cfg = fg;
                if (bgc)
                    cbg = bg;
            }
            cat = sat;
            out_utf8(ch);
            run_ch = ch;
            *f = *b;
            cx = x + 1;
            cy = y;
        }
    }
    out_run(run_ch, run_n);
    if (rev)
        out_str("\x1b[27m");
    if (g_outlen == header)
        g_outlen = 0; /* nothing changed: send nothing */
    g_frame_bytes = (int)g_outlen;
    if (g_outlen) {
        out_str("\x1b[?2026l\x1b[?25l\x1b[5n"); /* end of frame; keep cursor hidden; ask for an ack */
        int head = g_ring_head;
        g_sent_ms = mono_ms();
        g_sent_ring[head] = g_sent_ms;
        g_size_ring[head] = (int)g_outlen;
        g_load_ring[head] = __atomic_add_fetch(&g_unacked, (int)g_outlen, __ATOMIC_SEQ_CST);
        g_peak_bytes = (float)g_outlen > g_peak_bytes * 0.99f ? (float)g_outlen : g_peak_bytes * 0.99f;
        if (!g_first_ms)
            g_first_ms = g_sent_ms;
        __atomic_fetch_add(&g_inflight, 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&g_ring_head, (head + 1) & (RING - 1), __ATOMIC_SEQ_CST);
        pthread_mutex_lock(&g_out_mu);
        write_all(STDOUT_FILENO, g_out, g_outlen); /* everything is noted before the answer can arrive */
        pthread_mutex_unlock(&g_out_mu);
    }
}

/* Called by the input thread when all it holds is one ESC byte: the Esc key,
 * or the start of an escape code whose rest is still under way.  The bytes of
 * a terminal arrive in the order it sent them, so make it send something now
 * (its device attributes, which every terminal answers): if that answer comes
 * right behind the ESC, nothing belonged to it and it was the key.  While a
 * frame is being written there is no need - the status report that ends every
 * frame is answered behind the ESC just the same. */
void term_ask_after_esc(void)
{
    if (!g_raw || pthread_mutex_trylock(&g_out_mu) != 0)
        return;
    ssize_t r = write(STDOUT_FILENO, "\x1b[c", 3);
    (void)r;
    pthread_mutex_unlock(&g_out_mu);
}

void term_key_reports(bool on)
{
    g_key_reports = on;
    if (on)
        write_all(STDOUT_FILENO, SEQ_KEYS_ON, sizeof SEQ_KEYS_ON - 1);
    else
        write_all(STDOUT_FILENO, SEQ_KEYS_OFF, sizeof SEQ_KEYS_OFF - 1);
}
