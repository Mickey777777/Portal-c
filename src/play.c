/*
 * play.c - the game loop, HUD and overlays.
 *
 * Loop: poll(2) on a 60 Hz timerfd; each expiration advances the
 * deterministic simulation one tick, and a frame is drawn for every new
 * state the terminal is ready for (flow control: term.c).  The picture comes
 * from view.c.
 *
 * The game adapts to the link once a second: when the terminal cannot
 * take 60 full frames per second, the picture gets less detailed first (only
 * while the view turns fast, then always), and after that the frame rate is
 * halved to a steady 30 - an even rhythm looks smoother than frames arriving
 * whenever there is room.  Every frame that is sent is complete and exact.
 *
 * Co-op (PM_COOP): the same loop, plus the partner.  Once per iteration the
 * newest snapshot and the events that arrived are taken from the network
 * thread; every tick the partner's figure, rifts and cubes are moved towards
 * that snapshot (coop.c), and every other tick our own snapshot goes out.
 * The chamber never pauses - a menu only stops your own input.
 *
 * The squeezed window: in a co-op chamber the width of the terminal window is
 * an input of its own (SIGWINCH + ioctl(TIOCGWINSZ), term.c).  From a clamp
 * plate, a window made narrower pushes the halves of a bridge together.
 *
 * System calls: timerfd_create, timerfd_settime, poll, read, close,
 *               clock_gettime, open, flock, ftruncate (+ write via term.c)
 */
#include "play.h"
#include "coop.h"
#include "level.h"
#include "keys.h"
#include "look.h"
#include "records.h"
#include "ui.h"
#include "view.h"

#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

typedef struct { /* what the HUD and the overlays show about a co-op game */
    char name[24];
    bool host, lost;
    int rtt_ms;
} CoopHud;

enum { ST_COUNT, ST_PLAY, ST_WON };

#define LINK_TIMEOUT_MS 8000 /* silence for this long: the partner is gone */

/* picture settings of terminal mode */
static bool g_qauto = true; /* adapt detail and frame rate to the link          */
static int g_div = 1;       /* a frame every g_div ticks: 1 = 60 fps, 2 = 30 fps */
static Look g_look = { .mode = LOOK_MOVE, .sens = LOOK_SENS_DEF }; /* mouse look (look.c) */

/*
 * What to give up when the terminal cannot display 60 full frames a second,
 * from "nothing" to "a lot".  Every frame is always sent complete and exact -
 * nothing is ever left over from an earlier frame.  Detail hardly changes how
 * a still picture looks but a moving one needs fewer bytes; the frame rate
 * goes last, and then to an even 30 rather than to whatever happens to fit.
 */
typedef struct {
    int div, detail;
    bool motion; /* flat shading only while the view turns fast */
    float cost;  /* measured bytes per second relative to level 0, turning at full speed */
} Load;
static const Load LOAD[] = {
    { 1, 0, false, 1.00f }, { 1, 0, true, 0.76f }, { 1, 2, false, 0.72f },
    { 2, 0, true, 0.38f },  { 2, 2, false, 0.34f }, { 3, 2, false, 0.24f },
};
#define NLOAD ((int)(sizeof LOAD / sizeof *LOAD))
static int g_load;         /* current level; kept from one chamber to the next */
static uint64_t g_ban_until[NLOAD], g_ban_for[NLOAD]; /* levels that just proved too much are left alone for a while */
static float g_peak;       /* most bytes per second this level needed lately */
static int g_good_secs;

static void set_load(int level) /* -1: leave the fixed settings of PORTAL_C_QUALITY alone */
{
    if (level < 0) {
        g_div = 1;
        g_view_motion = false;
        g_view_still = false;
        return;
    }
    g_load = level;
    g_view_still = level > 0; /* a link that is the limit: the view and the caster stop bobbing as you walk */
    g_div = LOAD[level].div;
    g_view_detail = LOAD[level].detail;
    g_view_motion = LOAD[level].motion;
    g_view_hd = false;
}

/* One line per second while playing goes to ~/.portal-c/perf.log (or to the
 * file named by PORTAL_C_LOG): what the link is like and how the game adapted. */
static FILE *perf_log(void)
{
    static FILE *lg;
    static bool tried;
    if (!tried) {
        /* Two games may run under one account - both players of a co-op game on
         * the same machine.  The log is held with a lock: the first game writes
         * perf.log, the next one perf-2.log, instead of both into one file. */
        const char *env = getenv("PORTAL_C_LOG");
        tried = true;
        for (int k = 1; k <= 4 && !lg; k++) {
            char path[PATH_CAP + 24];
            if (env)
                snprintf(path, sizeof path, "%s", env);
            else if (k == 1)
                snprintf(path, sizeof path, "%s/perf.log", data_dir());
            else
                snprintf(path, sizeof path, "%s/perf-%d.log", data_dir(), k);
            int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
            if (fd < 0)
                break;
            if (flock(fd, LOCK_EX | LOCK_NB) < 0 || ftruncate(fd, 0) < 0 || !(lg = fdopen(fd, "w"))) {
                close(fd);
                if (env)
                    break;
            }
        }
        if (lg)
            fprintf(lg, "# %s  terminal %dx%d  TERM=%s\n# fps/target  bytes-per-s  capacity-per-s  round-trip-ms  window  level\n",
                    APP_NAME " " APP_VERSION, scr_w, scr_h, getenv("TERM") ? getenv("TERM") : "?");
    }
    return lg;
}

/*
 * Once a second while playing.  Going down is decided by what happened: frames
 * were held back, and the round-trip fit says it was the link's speed (not its
 * delay).  How far down, and when to come back up, is decided by figures: what
 * the link delivered while it was the limit, against what a level needs.
 */
static void adapt_picture(int fps, int bytes, uint64_t now, bool adapt)
{
    static float held;                /* bytes per second the link delivered when it last was the limit */
    static uint64_t held_at;
    int target = TICK_HZ / g_div;
    int est = term_link_capacity(); /* from the round-trip fit; 0 = the link's speed is not what limits us */
    int got = term_link_delivery(); /* measured over the backlogged part of this second */
    if (got <= 0 && est > 0 && term_flow_window() <= 1)
        got = est; /* so slow that only one frame at a time is under way: no backlog to measure, the fit has to do */
    /* Short of frames because the link is too slow for this level?  Then it
     * delivered less than the level wanted.  After a stall (a lost packet) the
     * backlog comes through much faster than that: not the link's speed. */
    bool limited = est > 0 && got > 0 && fps > 0 && fps < target - 3 &&
                   (float)got < (float)bytes * (float)target / (float)fps * 1.15f;
    if (limited) {
        held = held > 0.0f && now - held_at < 3000 ? 0.5f * held + 0.5f * (float)got : (float)got;
        held_at = now;
    }
    FILE *lg = perf_log();
    if (lg) {
        /* input: Esc keys, escape codes that came in pieces, pieces dropped, focus lost/gained */
        fprintf(lg, "%d/%d  %d  %d  %d  %d  %s%d  %s key-up=%s clicks L%d M%d R%d ctrl%d  esc%d split%d drop%d focus%d/%d\n",
                fps, target, bytes, limited ? got : est, term_link_rtt(), term_flow_window(), g_qauto ? "L" : "fixed Q",
                g_qauto ? g_load : g_view_detail + 1, term_caps(), g_kitty_ok ? "yes" : g_win32_ok ? "win32" : "no", g_clicks[0], g_clicks[1],
                g_clicks[2], g_clicks[3], g_input_stat[IS_ESC], g_input_stat[IS_SPLIT], g_input_stat[IS_DROP],
                g_input_stat[IS_FOCUS_OUT], g_input_stat[IS_FOCUS_IN]);
        fflush(lg);
    }
    if (!adapt)
        return;
    g_peak = (float)bytes > g_peak * 0.95f ? (float)bytes : g_peak * 0.95f;
    if (limited) {
        g_good_secs = 0;
        if (g_load >= NLOAD - 1)
            return;
        /* this level got fps/target of its frames through: go to one that needs no more than that */
        float fits = LOAD[g_load].cost * (float)fps / (float)target * 0.97f;
        int to = g_load + 1;
        while (to < NLOAD - 1 && LOAD[to].cost > fits)
            to++;
        /* every failure doubles the time before this level is tried again */
        g_ban_for[g_load] = g_ban_for[g_load] ? (g_ban_for[g_load] < 240000 ? g_ban_for[g_load] * 2 : 480000) : 30000;
        g_ban_until[g_load] = now + g_ban_for[g_load];
        g_peak *= LOAD[to].cost / LOAD[g_load].cost;
        set_load(to);
        return;
    }
    if (fps < target - 2) { /* short of frames, but not because of the link's speed (a stall, a far link warming up) */
        g_good_secs = 0;
        return;
    }
    g_good_secs++;
    if (g_load == 0) {
        if (g_good_secs > 90)
            memset(g_ban_for, 0, sizeof g_ban_for); /* a long time without trouble: forget old failures */
        return;
    }
    /* Running smoothly.  One step back up when it is not barred and - as long as
     * the link's capacity is known from a recent limit - should fit into it. */
    int to = g_load - 1;
    if (g_good_secs < 4 || now < g_ban_until[to])
        return;
    if (held > 0.0f && now - held_at < 45000 && g_peak * LOAD[to].cost / LOAD[g_load].cost > held * 0.92f)
        return;
    g_peak *= LOAD[to].cost / LOAD[g_load].cost;
    set_load(to);
    g_good_secs = 0;
}

/* ---- HUD and text overlays ------------------------------------------------------ */

static int g_hud_fps;
static bool g_told_keys;

static void hud_hint(const Game *g, int room)
{
    const char *hint = g->lv.hint[0] ? g->lv.hint : "Find the green exit door.";
    int len = utf8_len(hint);
    int start = 1;
    if (room < 4)
        return;
    if (!g_kitty_ok && !g_win32_ok && room >= 20) {
        start += scr_text(start, scr_h - 1, "B stop | ", C_GOLD, C_PANEL, AT_BOLD);
        room -= start - 1;
    }
    if (len <= room) {
        scr_text(start, scr_h - 1, hint, C_DIM, C_PANEL, 0);
    } else {
        int span = len + 8, off = (int)((g->tick / 8) % (uint32_t)span);
        for (int i = 0; i < room; i++) {
            int k = (off + i) % span;
            scr_put(start + i, scr_h - 1, k < len ? (uint32_t)(unsigned char)hint[k] : ' ', C_DIM, C_PANEL, 0);
        }
    }
}

static void draw_hud(const Game *g, const PlayOpts *o, const CoopHud *ch, int speed)
{
    scr_fill(0, 0, scr_w, 1, ' ', C_TEXT, C_PANEL);
    int x = 0;
    x += scr_text(x, 0, " Portal-c ", 231, C_BLUE, AT_BOLD);
    x += scr_text(x, 0, " ", 0, C_ORANGE, 0);
    x++;
    scr_text(x, 0, g->lv.name, 231, C_PANEL, AT_BOLD);
    char tbuf[16], line[160];
    fmt_time(g->won ? g->win_tick : g->tick, tbuf, sizeof tbuf);
    char perf[32] = "";
    if (g_hud_fps > 0) {
        char q[4] = { 'Q', (char)('1' + g_view_detail), 0, 0 };
        snprintf(perf, sizeof perf, "%s%s %dfps  ", g_view_hd ? "HD" : q, g_qauto ? "" : "!", g_hud_fps);
    }
    /* co-op: the two of you share the count.  A window that was made narrow
     * (the squeezed window) keeps the chamber's name and drops figures instead. */
    int deaths = g->deaths + (ch ? g->peer.deaths : 0), shots = g->shots + (ch ? g->peer.shots : 0);
    int room = scr_w - 9 - x - utf8_len(g->lv.name) - 2;
    snprintf(line, sizeof line, "%s%s  deaths %d  shots %d  coins %d/%d", perf, tbuf, deaths, shots, g->coins, g->coins_total);
    if (utf8_len(line) > room)
        snprintf(line, sizeof line, "%s  deaths %d  shots %d", tbuf, deaths, shots);
    if (utf8_len(line) > room)
        snprintf(line, sizeof line, "%s", tbuf);
    if (utf8_len(line) <= room)
        scr_text(scr_w - utf8_len(line) - 9, 0, line, C_TEXT, C_PANEL, 0);
    scr_text(scr_w - 8, 0, " Z ", 231, g->p[0].on ? C_BLUE : 240, AT_BOLD);
    scr_text(scr_w - 4, 0, " X ", 231, g->p[1].on ? C_ORANGE : 240, AT_BOLD);

    scr_fill(0, scr_h - 1, scr_w, 1, ' ', C_DIM, C_PANEL);
    if (o->mode == PM_REPLAY) {
        snprintf(line, sizeof line, " REPLAY  %s  x%d   Space pause   +/- speed   R restart   Esc exit",
                 o->replay->hdr->player, speed);
        scr_text(0, scr_h - 1, line, C_GOLD, C_PANEL, AT_BOLD);
    } else if (ch) { /* the hint on the left, your partner on the right */
        const char *what = ch->lost ? "connection lost" : !g->peer.on ? "connecting..." : g->peer.dead ? "dissolved"
                           : g->peer.at_exit ? "waiting at the exit" : "in the chamber";
        char ms[16] = "";
        if (ch->rtt_ms >= 0 && !ch->lost)
            snprintf(ms, sizeof ms, "  %d ms", ch->rtt_ms);
        snprintf(line, sizeof line, " %d/%d  with %s: %s%s ", o->index + 1, o->total, ch->name, what, ms);
        int w = utf8_len(line);
        scr_text(scr_w - w, scr_h - 1, line, ch->lost ? C_BAD : g->peer.at_exit ? C_GOOD : 177, C_PANEL, AT_BOLD);
        hud_hint(g, scr_w - w - 2);
    } else {
        hud_hint(g, scr_w - 2);
    }
}

static const char *BIG[5][5] = {
    { " # ", "## ", " # ", " # ", "###" },
    { "###", "  #", "###", "#  ", "###" },
    { "###", "  #", "###", "  #", "###" },
    { "###", "#  ", "# #", "# #", "###" },
    { "###", "# #", "# #", "# #", "###" },
};

static void draw_big(int which, int x, int y, uint32_t col)
{
    for (int r = 0; r < 5; r++)
        for (int c = 0; c < 3; c++)
            if (BIG[which][r][c] == '#') {
                scr_put(x + c * 2, y + r, ' ', 0, col, 0);
                scr_put(x + c * 2 + 1, y + r, ' ', 0, col, 0);
            }
}

static void overlay_lines(const char *title, const char *const *lines, int n, uint32_t border)
{
    int w = 24;
    for (int i = 0; i < n; i++)
        if (utf8_len(lines[i]) + 6 > w)
            w = utf8_len(lines[i]) + 6;
    if (w > scr_w - 2)
        w = scr_w - 2;
    int h = n + 4, x = (scr_w - w) / 2, y = (scr_h - h) / 2;
    ui_panel(x, y, w, h, title, border);
    for (int i = 0; i < n; i++) {
        uint32_t fg = C_TEXT;
        uint8_t at = 0;
        const char *s = lines[i];
        if (s[0] == '!') {
            fg = C_GOLD;
            at = AT_BOLD;
            s++;
        } else if (s[0] == '~') {
            fg = C_DIM;
            s++;
        }
        scr_text(x + 3, y + 2 + i, s, fg, C_PANEL, at);
    }
}

static const char *HELP_LINES[] = {
    "!Move           W A S D",
    "~No key releases: combine WASD; B / Backspace stops immediately.",
    "!Look           arrow keys  or  J L (turn) I K (up/down)",
    "!Mouse          move it to look; near the edges of the window the view keeps turning",
    "~               [ ] sensitivity    T joystick mode (pointer offset from centre = turn)",
    "!Run / jump     hold Shift (W A S D in capitals)  /  Space",
    "!Fire blue      Z  or  left click       Fire orange   X  or  right click",
    "!Grab / drop    E  (or F, middle click)  Clear rifts   C",
    "!Restart        R      Minimap  M      Pause  Esc",
    "!Co-op          Q marks the spot you look at for your partner",
    "~Gamepad: left stick walk/strafe, right stick turn, X/B fire, Y grab.",
    "",
    "Rifts stick to WHITE panels only - dark metal makes them fizzle.",
    "Look through a rift to see where it leads. Walk in to go there.",
    "Speed is kept: a launch pad into a rift flings you out the other.",
    "Shots fly through grates and through rifts.",
    "Cubes and players press buttons. A door opens while EVERY button",
    "of its colour is down: red - orange door, cyan - cyan, yellow - yellow.",
    "Co-op: your partner is purple, its rifts violet and pink - walk through",
    "them like your own. You leave together: both at the green exit.",
    "Clamp plate (white, co-op): stand on it and make your terminal window",
    "narrower, or its font bigger - the halves of the bridge slide together.",
};

void play_help(void)
{
    int anim = 0;
    input_flush();
    for (;;) {
        ui_background(anim++);
        overlay_lines("HOW TO PLAY", HELP_LINES, (int)(sizeof HELP_LINES / sizeof *HELP_LINES), C_BLUE2);
        scr_flush();
        Event ev;
        if (ui_get(&ev, 60) && (ev.type == EV_KEY || (ev.type == EV_MOUSE && ev.down && !ev.motion)))
            return;
    }
}

static void draw_menu(const char *title, const char *const *items, int n, int sel)
{
    int w = utf8_len(title) + 8 > 30 ? utf8_len(title) + 8 : 30, h = n + 4;
    int x = (scr_w - w) / 2, y = (scr_h - h) / 2;
    ui_panel(x, y, w, h, title, C_ORANGE2);
    for (int i = 0; i < n; i++) {
        uint32_t bg = i == sel ? C_SEL : C_PANEL;
        scr_fill(x + 1, y + 2 + i, w - 2, 1, ' ', C_TEXT, bg);
        if (i == sel)
            scr_put(x + 2, y + 2 + i, glyph(0x25B6, '>'), C_ORANGE2, bg, AT_BOLD);
        scr_text(x + 4, y + 2 + i, items[i], i == sel ? 231 : C_TEXT, bg, i == sel ? AT_BOLD : 0);
    }
}

/* ---- the squeezed window ------------------------------------------------------------
 * squeeze = how much narrower the window is now than it was at its widest in
 * this chamber, 0..1.  Only the number of columns counts, so a bigger font
 * squeezes just as well as dragging the edge of the window does - and every
 * terminal reports its size.
 */
#define SQUEEZE_SPAN 0.40f /* a window this much narrower than at its widest joins the bridge */
#define SQUEEZE_COLS 20    /* term.c never reports fewer columns than this */

static float squeeze_of(int cols, int widest)
{
    float span = (float)widest * SQUEEZE_SPAN, room = (float)(widest - SQUEEZE_COLS);
    if (span > room)
        span = room; /* a small window cannot give up more than it has */
    if (span < 1.0f)
        return 0.0f;
    float s = (float)(widest - cols) / span;
    return s < 0.0f ? 0.0f : s > 1.0f ? 1.0f : s;
}

/* The clamp gauge, for both players while somebody stands on a plate: the two
 * halves of the bridge as bars that grow towards each other.  It has to fit
 * into a window that was just made narrow. */
static void draw_clamp(const Game *g, const CoopHud *ch)
{
    int who = game_on_clamp(g);
    if (!who || scr_h < 8)
        return;
    bool joined = g->bridge >= 1.0f;
    char cap[64], num[8];
    if (who & 1)
        snprintf(cap, sizeof cap, "%s", joined ? "joined - keep this window narrow" : "make this window narrower");
    else
        snprintf(cap, sizeof cap, joined ? "%.20s holds the bridge - cross" : g->bridge > 0.0f ? "%.20s is squeezing the bridge"
                                                                                               : "%.20s is on the clamp plate",
                 ch->name);
    snprintf(num, sizeof num, " %3d%% ", (int)(g->bridge * 100.0f + 0.5f));
    int bar = scr_w - 10 < 24 ? (scr_w - 10) & ~1 : 24;
    int w = 1 + bar + (int)strlen(num), capw = utf8_len(cap) + 1;
    bool room = w + capw <= scr_w;
    if (room)
        w += capw;
    int x = (scr_w - w) / 2, y = 3, out = (int)(g->bridge * (float)(bar / 2) + 0.5f);
    scr_fill(x, y, w, 1, ' ', C_TEXT, C_PANEL);
    for (int i = 0; i < bar; i++) /* deck white (green once it is whole), the gap acid green */
        scr_put(x + 1 + i, y, ' ', 0, i < out || i >= bar - out ? (joined ? C_GOOD : 255u) : 22u, 0);
    scr_text(x + 1 + bar, y, num, joined ? C_GOOD : 231, C_PANEL, AT_BOLD);
    if (room)
        scr_text(x + 1 + bar + (int)strlen(num), y, cap, C_TEXT, C_PANEL, 0);
}

/* ---- input ----------------------------------------------------------------------- */

static uint16_t tap_bits(int k)
{
    if (k >= 'A' && k <= 'Z')
        k += 32;
    switch (k) {
    case ' ': return IN_JUMP;
    case 'z': return IN_FIRE_A;
    case 'x': return IN_FIRE_B;
    case 'e': case 'f': return IN_USE;
    case 'c': return IN_CLEAR;
    case 'q': return IN_PING; /* co-op only */
    }
    return 0;
}

/* ---- autopilot (testing) -----------------------------------------------------------
 * PORTAL_C_AUTOPILOT holds a script in the language of tests/simtest.c that
 * plays instead of the keyboard, so that two real game processes can be run
 * through the co-op chambers over a real connection.  One script per chamber,
 * separated by '|'.  Besides simtest's words (g t f w A B e J):
 *   d MASK   wait until the doors of these colours are open (1 orange, 2 cyan, 4 yellow)
 *   p        wait until the partner's rifts are linked
 *   n X Y    wait until the partner is near (X,Y)        x   ... is at the exit
 *   q        ping                                        R   restart the chamber (once)
 *   s PCT    wait until this window is squeezed PCT percent: a script cannot drag the
 *            edge of a window, so it asks for that with a line "squeeze CHAMBER PCT"
 *            in the log, and whoever runs it resizes the terminal (tests/coop_e2e.py)
 *   b        wait until the halves of the bridge have met
 * PORTAL_C_AUTOLOG names a file that gets a line per cleared chamber.
 */
typedef struct {
    bool active, first, fresh, restarted;
    char buf[1536], *save;
    char op;
    float a, b;
    int left, won_ticks, chamber;
} Autopilot;

static void auto_begin(Autopilot *ap, int chamber)
{
    const char *s = getenv("PORTAL_C_AUTOPILOT");
    ap->active = false;
    for (int i = 0; s && i < chamber; i++) {
        s = strchr(s, '|');
        s = s ? s + 1 : NULL;
    }
    if (!s)
        return;
    size_t n = strcspn(s, "|");
    if (n >= sizeof ap->buf)
        n = sizeof ap->buf - 1;
    memcpy(ap->buf, s, n);
    ap->buf[n] = '\0';
    ap->save = NULL;
    ap->first = ap->active = true;
    ap->op = 0;
    ap->won_ticks = 0;
    ap->chamber = chamber;
}

static void auto_log(const char *fmt, ...)
{
    const char *path = getenv("PORTAL_C_AUTOLOG");
    FILE *f = path ? fopen(path, "a") : NULL;
    if (!f)
        return;
    va_list va;
    va_start(va, fmt);
    vfprintf(f, fmt, va);
    va_end(va);
    fclose(f);
}

/* the input of one tick; *restart is set when the script asks for a restart */
static void auto_step(Autopilot *ap, const Game *g, TickInput *in, bool *restart)
{
    for (int guard = 0; guard < 6; guard++) { /* words that take no time lead straight on to the next */
        if (!ap->op) {
            char *w = strtok_r(ap->first ? ap->buf : NULL, " ", &ap->save), *x = NULL, *y = NULL;
            ap->first = false;
            if (!w) {
                ap->op = '.';
                return;
            }
            ap->op = w[0];
            if (strchr("gJn", ap->op)) {
                x = strtok_r(NULL, " ", &ap->save);
                y = strtok_r(NULL, " ", &ap->save);
            } else if (strchr("tfwds", ap->op)) {
                x = strtok_r(NULL, " ", &ap->save);
            }
            ap->a = x ? (float)atof(x) : 0.0f;
            ap->b = y ? (float)atof(y) : 0.0f;
            ap->left = ap->op == 'f' || ap->op == 'w' ? (int)ap->a : 900;
            ap->fresh = true;
        }
        float dx = ap->a - g->px, dy = ap->b - g->py, qx = ap->a - g->peer.x, qy = ap->b - g->peer.y;
        bool next = false;
        switch (ap->op) {
        case '.': return;
        case 'g':
        case 'J':
            if (dx * dx + dy * dy < 0.12f * 0.12f || ap->left-- <= 0) {
                next = true;
                break;
            }
            in->btn = (uint16_t)(IN_FWD | (ap->op == 'J' && ap->fresh ? IN_JUMP : 0));
            in->has_aim = true;
            in->aim = atan2f(dy, dx);
            ap->fresh = false;
            return;
        case 't':
            in->has_aim = true;
            in->aim = ap->a * (float)M_PI / 180.0f;
            ap->op = 0;
            return;
        case 'f':
        case 'w':
            if (ap->left-- <= 0) {
                next = true;
                break;
            }
            in->btn = ap->op == 'f' ? IN_FWD : 0;
            return;
        case 'A': in->btn = IN_FIRE_A; ap->op = 0; return;
        case 'B': in->btn = IN_FIRE_B; ap->op = 0; return;
        case 'e': in->btn = IN_USE; ap->op = 0; return;
        case 'q': in->btn = IN_PING; ap->op = 0; return;
        case 'd': next = (game_door_mask(g) & (int)ap->a) == (int)ap->a; break;
        case 'p': next = game_linked(g, 2); break;
        case 'b': next = g->bridge >= 1.0f; break;
        case 's':
            if (ap->fresh)
                auto_log("squeeze %d %d\n", ap->chamber + 1, (int)ap->a);
            ap->fresh = false;
            next = fabsf(g->squeeze * 100.0f - ap->a) < 5.0f;
            break;
        case 'x': next = g->peer.on && g->peer.at_exit; break;
        case 'n': next = g->peer.on && qx * qx + qy * qy < 0.7f * 0.7f; break;
        case 'R':
            ap->op = 0;
            if (!ap->restarted) {
                ap->restarted = true;
                *restart = true;
            }
            return;
        default: next = true; break;
        }
        if (!next)
            return; /* still waiting */
        ap->op = 0;
    }
}

/* ---- results ------------------------------------------------------------------- */

typedef struct {
    bool new_best, have_rec;
    Record rec;
} WinInfo;

static void save_run(const PlayOpts *o, const Game *g, const RpRecorder *rec, WinInfo *wi)
{
    memset(wi, 0, sizeof *wi);
    if (o->mode == PM_COOP && o->level_id) { /* a team result: no replay, one player's input cannot reproduce it */
        RunStats team = { g->win_tick, (uint32_t)(g->shots + g->peer.shots), (uint32_t)(g->deaths + g->peer.deaths),
                          (uint32_t)g->coins };
        if (rec_clear(o->level_id, &team, &wi->new_best, &wi->rec) == 0)
            wi->have_rec = true;
        return;
    }
    if (o->mode != PM_NORMAL || !o->level_id)
        return;
    RunStats rs = { g->win_tick, (uint32_t)g->shots, (uint32_t)g->deaths, (uint32_t)g->coins };
    if (rec_clear(o->level_id, &rs, &wi->new_best, &wi->rec) == 0)
        wi->have_rec = true;
    char path[PATH_CAP + 96], fn[96];
    snprintf(path, sizeof path, "%s/last.rpl", replay_dir());
    rp_save(path, rec, o->level_id, o->lv, g->win_tick, g->deaths, g->shots, g->coins);
    if (wi->new_best) {
        id_to_filename(o->level_id, fn, sizeof fn);
        snprintf(path, sizeof path, "%s/best-%s.rpl", replay_dir(), fn);
        rp_save(path, rec, o->level_id, o->lv, g->win_tick, g->deaths, g->shots, g->coins);
    }
}

static void draw_win(const PlayOpts *o, const Game *g, const WinInfo *wi, bool replay_ended, const CoopHud *ch)
{
    char l[9][96], tb[16], pb[16];
    const char *lines[9];
    int n = 0;
    fmt_time(g->win_tick, tb, sizeof tb);
    fmt_time((uint32_t)g->lv.par * TICK_HZ, pb, sizeof pb);
    if (o->mode == PM_REPLAY && replay_ended) {
        snprintf(l[n++], 96, "The recording ended before the exit.");
    } else {
        bool par = g->win_tick <= (uint32_t)g->lv.par * TICK_HZ;
        snprintf(l[n++], 96, "%sTime     %s   (par %s)%s", par ? "!" : "", tb, pb, par ? "  * under par *" : "");
        if (ch) {
            snprintf(l[n++], 96, "Deaths   you %d   %.20s %d", g->deaths, ch->name, g->peer.deaths);
            snprintf(l[n++], 96, "Shots    you %d   %.20s %d", g->shots, ch->name, g->peer.shots);
        } else {
            snprintf(l[n++], 96, "Deaths   %d", g->deaths);
            snprintf(l[n++], 96, "Shots    %d", g->shots);
        }
        snprintf(l[n++], 96, "Coins    %d / %d", g->coins, g->coins_total);
    }
    if (wi->have_rec) {
        if (wi->new_best) {
            snprintf(l[n++], 96, ch ? "!NEW BEST TIME FOR THE TWO OF YOU!" : "!NEW PERSONAL BEST!");
        } else {
            char bb[16];
            fmt_time(wi->rec.best_ticks, bb, sizeof bb);
            snprintf(l[n++], 96, "~Best %s by %s", bb, wi->rec.player);
        }
    }
    snprintf(l[n++], 96, " ");
    if (ch && ch->lost)
        snprintf(l[n++], 96, "~%.20s has left.   [Enter] back to the menu", ch->name);
    else if (ch && ch->host)
        snprintf(l[n++], 96, "~[Enter] %s   [R] play it again   [Esc] leave", o->has_next ? "next chamber" : "finish");
    else if (ch)
        snprintf(l[n++], 96, "~%.20s decides what comes next ...   [R] play it again   [Esc] leave", ch->name);
    else if (o->mode == PM_NORMAL)
        snprintf(l[n++], 96, "~[Enter] %s  [R] retry  [V] watch replay  [Esc] menu", o->has_next ? "next level" : "menu");
    else
        snprintf(l[n++], 96, "~[Enter] continue   [R] %s", o->mode == PM_REPLAY ? "watch again" : "play again");
    for (int i = 0; i < n; i++)
        lines[i] = l[i];
    overlay_lines(o->mode == PM_REPLAY ? "REPLAY" : ch && !o->has_next ? "YOU ESCAPED TOGETHER" : "CHAMBER CLEAR", lines, n,
                  C_GOOD);
}

static void start_game(Game *g, const PlayOpts *o)
{
    if (o->mode == PM_COOP)
        game_init_coop(g, o->lv, o->net->is_host ? 0 : 1);
    else
        game_init(g, o->lv);
}

/* ---- mouse look settings (~/.portal-c/mouse: "mode sensitivity") ------------------------ */

static void look_settings(bool save)
{
    static bool loaded;
    char path[PATH_CAP + 16];
    snprintf(path, sizeof path, "%s/mouse", data_dir());
    if (save) {
        char line[32];
        int k = snprintf(line, sizeof line, "%d %d\n", g_look.mode, g_look.sens);
        atomic_write_file(path, line, (size_t)k);
        return;
    }
    if (loaded)
        return;
    loaded = true;
    size_t len;
    char *txt = read_file(path, &len);
    int mode, sens;
    if (txt && sscanf(txt, "%d %d", &mode, &sens) == 2) {
        g_look.mode = mode == LOOK_STICK ? LOOK_STICK : LOOK_MOVE;
        g_look.sens = sens < 0 ? 0 : sens >= LOOK_SENS_N ? LOOK_SENS_N - 1 : sens;
    }
    free(txt);
}

/* The pointer is not being followed for a while (a menu, another window, a
 * fresh start): whatever it did so far is over, and its next report only
 * says where it is. */
static void look_away(void)
{
    look_reset(&g_look);
    g_view_steer = g_view_tilt = 0.0f;
}

static void restart_run(Game *g, const PlayOpts *o, RpRecorder *rec)
{
    look_away();
    start_game(g, o);
    rp_rec_reset(rec);
    if (o->mode != PM_REPLAY && o->mode != PM_TEST && o->level_id)
        rec_attempt(o->level_id);
}

/* ---- the loop ---------------------------------------------------------------------- */

PlayResult play_level(const PlayOpts *o)
{
    Game *g = malloc(sizeof *g);
    if (!g)
        return PR_MENU;
    start_game(g, o);
    RpRecorder rec = { 0 };
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    if (tfd < 0) {
        free(g);
        return PR_MENU;
    }
    struct itimerspec its = { { 0, 1000000000L / TICK_HZ }, { 0, 1000000000L / TICK_HZ } };
    timerfd_settime(tfd, 0, &its, NULL);
    term_key_reports(true);

    const bool coop = o->mode == PM_COOP;
    int st = coop ? ST_COUNT : ST_PLAY;
    int countdown = 2 * TICK_HZ, go_flash = 0;
    bool paused = false, help = false, replay_ended = false, done = false, focused = true;
    int psel = 0, speed = 1, toast_t = 0;
    look_settings(false);
    look_away();
    int frames_sec = 0, shown_fps = 0, bytes_sec = 0;
    uint32_t last_anim_drawn = UINT32_MAX;
    uint64_t fps_start = mono_ms();
    const char *qenv = getenv("PORTAL_C_QUALITY"); /* 1..3 = fixed detail, hd = 24-bit */
    if (qenv && (atoi(qenv) >= 1 || !strcmp(qenv, "hd"))) {
        g_view_hd = !strcmp(qenv, "hd");
        g_view_detail = g_view_hd ? 0 : atoi(qenv) > VIEW_LEVELS ? VIEW_LEVELS - 1 : atoi(qenv) - 1;
        g_qauto = false;
    }
    const char *lenv = getenv("PORTAL_C_LEVEL"); /* testing: stay on one automatic level */
    bool pinned = lenv && g_qauto && atoi(lenv) >= 0 && atoi(lenv) < NLOAD;
    set_load(pinned ? atoi(lenv) : g_qauto ? g_load : -1);
    uint32_t anim = 0;
    char toast[96] = "";
    uint16_t pend = 0;
    Keys keys;
    keys_reset(&keys);
    size_t ri = 0;
    /* co-op: the round this chamber is in (a restart begins a new one), the
     * partner's newest snapshot of that round, and what we already told the player */
    uint8_t round = coop ? *o->round : 0;
    CoopSnap peer_snap;
    bool have_snap = false, said_wait = false, said_partner = false;
    const bool squeezes = coop || o->mode == PM_TEST; /* not where a run is recorded: a replay knows nothing of windows */
    int widest = scr_w, on_plate = 0;
    uint64_t last_echo = 0;
    bool pending_restart = false;
    CoopHud ch;
    NetView *nv = coop ? malloc(sizeof *nv) : NULL;
    memset(&ch, 0, sizeof ch);
    ch.rtt_ms = -1;
    if (coop) {
        ch.host = o->net->is_host;
        if (!nv) {
            close(tfd);
            free(g);
            return PR_MENU;
        }
    }
    Autopilot ap;
    memset(&ap, 0, sizeof ap);
    if (o->mode == PM_COOP || o->mode == PM_NORMAL)
        auto_begin(&ap, coop ? o->index : 0);
    WinInfo wi;
    memset(&wi, 0, sizeof wi);
    PlayResult result = PR_MENU;
    uint64_t last_draw = 0;
    int frame_ms = 8; /* at most one frame per new 60 Hz state; flow control slows it when needed */
    const char *fps_env = getenv("PORTAL_C_FPS");
    if (fps_env && atoi(fps_env) > 0)
        frame_ms = 1000 / atoi(fps_env);
    input_flush();
    if ((o->mode == PM_NORMAL || coop) && o->level_id)
        rec_attempt(o->level_id);
    FILE *trace = getenv("PORTAL_C_TRACE") ? fopen(getenv("PORTAL_C_TRACE"), "w") : NULL;
    if (trace)
        setvbuf(trace, NULL, _IOLBF, 0);

    const char *menu_n[] = { "Resume", "Restart level", "How to play", "Quit to menu" };
    const char *menu_c[] = { "Resume", "Restart chamber (both of you)", "How to play", "Leave the game" };
    const char *const *menu = coop ? menu_c : menu_n;
    int menu_len = 4;

    while (!done) {
        /* wake on the 60 Hz tick, or as soon as the terminal acknowledges a
         * frame (eventfd from the input thread) so the next one goes out at once */
        struct pollfd pfd[2] = { { .fd = tfd, .events = POLLIN }, { .fd = term_ack_fd(), .events = POLLIN } };
        uint64_t exp = 0, acks;
        if (poll(pfd, pfd[1].fd >= 0 ? 2 : 1, 100) > 0) {
            if ((pfd[0].revents & POLLIN) && read(tfd, &exp, sizeof exp) != (ssize_t)sizeof exp)
                exp = 0;
            if ((pfd[1].revents & POLLIN) && read(pfd[1].fd, &acks, sizeof acks) < 0)
                acks = 0;
        }
        /* ---------- co-op: what the network thread received ---------- */
        bool coop_restart = pending_restart; /* set by the menu, R on the result screen, or the partner */
        pending_restart = false;
        if (coop) {
            uint64_t now = mono_ms();
            net_view(o->net, nv);
            snprintf(ch.name, sizeof ch.name, "%s", nv->name);
            ch.rtt_ms = nv->rtt_ms;
            if (!ch.lost && (!nv->connected || now - nv->last_rx > LINK_TIMEOUT_MS)) {
                ch.lost = true;
                paused = help = false;
            }
            if (now - last_echo >= 1000 && !ch.lost) {
                net_send_echo(o->net);
                last_echo = now;
            }
            if (nv->level_ready && !ch.host) { /* the host moved on to the next chamber */
                result = PR_NEXT;
                break;
            }
            for (int i = 0; i < nv->nev; i++) {
                const NetEvent *e = &nv->ev[i];
                if (e->type == NE_RESTART) {
                    if (e->round != round) {
                        round = e->round;
                        coop_restart = true;
                        snprintf(toast, sizeof toast, "%s restarted the chamber.", ch.name);
                        toast_t = 150;
                    }
                    continue;
                }
                if (e->round != round)
                    continue; /* left over from before a restart */
                if (e->type == NE_COIN) {
                    game_take_coin(g, e->a, e->b);
                } else if (e->type == NE_PING) {
                    g->ping[1] = (Ping){ e->x, e->y, e->z, PING_LIFE };
                    snprintf(toast, sizeof toast, "%s marked a spot - look for the pink ring.", ch.name);
                    toast_t = 120;
                } else if (e->type == NE_FINISH) {
                    if (!g->won)
                        game_finish(g, ch.host ? 0 : e->ticks);
                    else if (!ch.host)
                        g->win_tick = e->ticks; /* the first player's clock is the official one */
                }
            }
            if (nv->has_snap && nv->snap_round == round) {
                peer_snap = nv->snap;
                have_snap = true;
            }
        }

        /* ---------- events ---------- */
        Event ev;
        while (!done && ui_get_raw(&ev, 0)) {
            bool release = ev.type == EV_KEY && ev.act == 3;
            if (ev.type == EV_KEY && (ev.key == K_FOCUS_OUT || ev.key == K_FOCUS_IN)) {
                focused = ev.key == K_FOCUS_IN;
                keys_reset(&keys);
                pend = 0;
                look_away(); /* the window lost the focus or got it back */
                continue;
            }
            if (ev.type == EV_MOUSE && (st != ST_PLAY || paused || help || ch.lost || o->mode == PM_REPLAY))
                look_away(); /* the pointer is busy with something else than looking */
            if (!focused) {
                /* Only the window that has the keyboard can send a key press: a
                 * "focus gained" report that went missing on the way must not
                 * leave the game frozen and deaf. */
                if (ev.type != EV_KEY || ev.gamepad || release)
                    continue;
                focused = true;
            }
            /* Menus consume their own keys. Only play can start a held input;
             * releases may always clear one, including after a pause. */
            if (ev.type == EV_KEY && (release || (st == ST_PLAY && !paused && !help && !ch.lost && o->mode != PM_REPLAY)))
                if (keys_event(&keys, &ev))
                    continue;
            if (release || (ev.type == EV_KEY && ev.act == 2 && tap_bits(ev.key)))
                continue;
            if (ch.lost) { /* nothing left to do here without a partner */
                if (ev.type == EV_KEY && (ev.key == K_ENTER || ev.key == K_ESC))
                    done = true;
                continue;
            }
            if (help) {
                if (ev.type == EV_KEY || (ev.type == EV_MOUSE && ev.down && !ev.motion))
                    help = false;
                continue;
            }
            if (paused && o->mode != PM_REPLAY) {
                if (ev.type != EV_KEY)
                    continue;
                if (ev.key == K_UP || ev.key == 'w')
                    psel = (psel + menu_len - 1) % menu_len;
                else if (ev.key == K_DOWN || ev.key == 's')
                    psel = (psel + 1) % menu_len;
                else if (ev.key == K_ESC || ev.key == 'p')
                    paused = false;
                else if (ev.key == K_ENTER || ev.key == ' ') {
                    const char *it = menu[psel];
                    paused = false;
                    if (strcmp(it, "Restart level") == 0) {
                        restart_run(g, o, &rec);
                        st = ST_PLAY;
                    } else if (strncmp(it, "Restart chamber", 15) == 0) {
                        round++;
                        net_send_restart(o->net, round);
                        coop_restart = true;
                    } else if (strcmp(it, "How to play") == 0) {
                        help = true;
                        paused = true;
                    } else if (strcmp(it, "Quit to menu") == 0 || strcmp(it, "Leave the game") == 0) {
                        done = true;
                    }
                }
                continue;
            }
            if (o->mode == PM_REPLAY) {
                if (ev.type != EV_KEY)
                    continue;
                if (ev.key == K_ESC || ev.key == 'q' || (st == ST_WON && ev.key == K_ENTER))
                    done = true;
                else if (ev.key == ' ')
                    paused = !paused;
                else if (ev.key == '+' || ev.key == '=')
                    speed = speed < 8 ? speed * 2 : 8;
                else if (ev.key == '-')
                    speed = speed > 1 ? speed / 2 : 1;
                else if (ev.key == 'm' || ev.key == 'M')
                    g_view_minimap = !g_view_minimap;
                else if (ev.key == 'r' || ev.key == 'R') {
                    game_init(g, o->lv);
                    ri = 0;
                    st = ST_PLAY;
                    replay_ended = false;
                }
                continue;
            }
            if (st == ST_WON) {
                if (ev.type != EV_KEY)
                    continue;
                int k = ev.key;
                if (coop) {
                    if (k == 'r' || k == 'R') {
                        round++;
                        net_send_restart(o->net, round);
                        coop_restart = true;
                    } else if ((k == K_ENTER || k == 'n' || k == 'N') && ch.host) {
                        result = o->has_next ? PR_NEXT : PR_MENU;
                        done = true;
                    } else if (k == K_ESC) {
                        done = true;
                    }
                    continue;
                }
                if (k == 'r' || k == 'R') {
                    restart_run(g, o, &rec);
                    keys_reset(&keys);
                    pend = 0;
                    st = ST_PLAY;
                } else if ((k == 'v' || k == 'V') && o->mode == PM_NORMAL) {
                    char path[PATH_CAP + 32];
                    snprintf(path, sizeof path, "%s/last.rpl", replay_dir());
                    Replay rp;
                    if (rp_open(path, &rp) == 0) {
                        PlayOpts ro = { .lv = o->lv, .mode = PM_REPLAY, .replay = &rp };
                        play_level(&ro);
                        rp_close(&rp);
                        input_flush();
                    }
                } else if (k == K_ENTER || k == 'n' || k == 'N') {
                    result = o->has_next && o->mode == PM_NORMAL ? PR_NEXT : PR_MENU;
                    done = true;
                } else if (k == K_ESC) {
                    done = true;
                }
                continue;
            }
            /* ST_PLAY / ST_COUNT */
            if (ev.type == EV_KEY) {
                int k = ev.key;
                if (k == K_ESC || k == 'p' || k == 'P') {
                    paused = true;
                    psel = 0;
                    look_away();
                    keys_reset(&keys);
                    pend = 0;
                } else if ((k == 'r' || k == 'R') && !coop) { /* co-op: from the pause menu, it restarts both */
                    restart_run(g, o, &rec);
                    keys_reset(&keys);
                    pend = 0;
                } else if (k == K_F1 || k == '?' || k == 'h' || k == 'H') {
                    help = true;
                    look_away();
                    keys_reset(&keys);
                    pend = 0;
                } else if (k == 'm' || k == 'M') {
                    g_view_minimap = !g_view_minimap;
                } else if (k == 't' || k == 'T') {
                    g_look.mode = g_look.mode == LOOK_MOVE ? LOOK_STICK : LOOK_MOVE;
                    look_away();
                    look_settings(true);
                    snprintf(toast, sizeof toast, "%s",
                             g_look.mode == LOOK_STICK ? "mouse: joystick - pointer left/right of the centre turns"
                                                       : "mouse: move it to look - the edges of the window keep turning");
                    toast_t = 150;
                } else if (k == '[' || k == ']') {
                    int sens = g_look.sens + (k == ']' ? 1 : -1);
                    g_look.sens = sens < 0 ? 0 : sens >= LOOK_SENS_N ? LOOK_SENS_N - 1 : sens;
                    look_settings(true);
                    snprintf(toast, sizeof toast, "mouse sensitivity %d of %d - the window's width turns you %.0f degrees",
                             g_look.sens + 1, LOOK_SENS_N, look_sens(&g_look) * 180.0 / M_PI);
                    toast_t = 150;
                } else if (st == ST_PLAY) {
                    pend |= tap_bits(k) & (coop ? 0xFFFF : ~IN_PING);
                }
            } else if (ev.type == EV_MOUSE && st == ST_PLAY) {
                look_pointer(&g_look, ev.mx, ev.my, scr_w, scr_h); /* presses and releases say where it is, too */
                if (ev.down && !ev.motion) {
                    if (ev.mb == MB_LEFT)
                        pend |= IN_FIRE_A;
                    else if (ev.mb == MB_RIGHT)
                        pend |= IN_FIRE_B;
                    else if (ev.mb == MB_MIDDLE)
                        pend |= IN_USE;
                }
            }
        }
        if (done)
            break;
        if (coop_restart) { /* both sides begin the same round from the start */
            restart_run(g, o, &rec);
            keys_reset(&keys);
            pend = 0;
            st = ST_PLAY;
            have_snap = said_wait = said_partner = false;
            widest = scr_w;
            on_plate = 0;
            memset(&wi, 0, sizeof wi);
            if (ap.active) {
                auto_begin(&ap, o->index);
                auto_log("restart %d round %d\n", o->index + 1, round);
            }
        }
        if (ap.active && (ch.lost || (st == ST_WON && (!coop || ch.host) && ++ap.won_ticks > 40))) {
            result = st == ST_WON && o->has_next ? PR_NEXT : PR_MENU; /* the script's player would press Enter */
            break;
        }
        if (coop && st == ST_PLAY && g->won) { /* the partner reported it first */
            st = ST_WON;
            net_send_finish(o->net, round, g->win_tick);
            save_run(o, g, &rec, &wi);
            auto_log("clear %d ticks %u deaths %d (told by the partner)\n", o->index + 1, g->win_tick,
                     g->deaths + g->peer.deaths);
        }

        if (o->mode != PM_REPLAY && !g_kitty_ok && !g_win32_ok && anim >= 90 && !g_told_keys) {
            snprintf(toast, sizeof toast, "Keyboard: hold/combine WASD to move; B stops immediately (no key releases).");
            toast_t = 300;
            g_told_keys = true;
        }

        /* ---------- simulation ---------- */
        if (st != ST_PLAY || paused || help || ch.lost || !focused) {
            keys_reset(&keys);
            pend = 0;
        }
        if (squeezes) { /* the window itself is an input: it goes on counting behind a menu, too */
            if (scr_w > widest)
                widest = scr_w;
            g->squeeze = squeeze_of(scr_w, widest);
        }
        uint64_t key_now = mono_ms();
        int nt = exp > 5 ? 5 : (int)exp;
        for (int k = 0; k < nt; k++) {
            anim++;
            if (toast_t > 0)
                toast_t--;
            if (go_flash > 0)
                go_flash--;
            if (coop && !ch.lost) {
                if (anim % 2 == 0) { /* 30 snapshots a second, also while counting down or waiting */
                    CoopSnap mine;
                    coop_snap(g, &mine);
                    net_send_snap(o->net, round, &mine);
                }
                if (have_snap && coop_apply(g, &peer_snap, ch.host, 0.5f)) {
                    snprintf(toast, sizeof toast, "Your partner's rift is on that panel - yours closed.");
                    toast_t = 120;
                }
            }
            if (st == ST_COUNT) {
                if (--countdown <= 0) {
                    st = ST_PLAY;
                    go_flash = 45;
                }
                continue;
            }
            bool hands_off = help || paused || ch.lost || !focused; /* co-op: the chamber runs on, you stand still */
            if (st != ST_PLAY || (hands_off && !coop)) {
                pend = 0;
                continue;
            }
            int reps = o->mode == PM_REPLAY ? speed : 1;
            for (int r = 0; r < reps && st == ST_PLAY; r++) {
                TickInput in;
                memset(&in, 0, sizeof in);
                if (o->mode == PM_REPLAY) {
                    const RpHeader *h = o->replay->hdr;
                    const RpEvent *E = o->replay->ev;
                    while (ri < h->nevents && E[ri].tick < g->tick)
                        ri++;
                    if (ri < h->nevents && E[ri].tick == g->tick) {
                        in.btn = E[ri].btn;
                        in.has_aim = E[ri].has_aim != 0;
                        in.aim = E[ri].aim;
                        in.pitch = E[ri].pitch;
                        ri++;
                    }
                    if (g->tick > h->total_ticks + 120) {
                        st = ST_WON;
                        replay_ended = true;
                        break;
                    }
                } else if (hands_off) {
                    pend = 0;
                    look_away();
                } else if (ap.active) {
                    bool again = false;
                    auto_step(&ap, g, &in, &again);
                    if (again && coop) {
                        round++;
                        net_send_restart(o->net, round);
                        pending_restart = true;
                    }
                    pend = 0;
                } else {
                    in.btn = pend;
                    in.btn |= keys_buttons(&keys, key_now);
                    bool tired = g_look.tired;
                    look_tick(&g_look, g->yaw, g->pitch, &in);
                    g_view_steer = g_look.steer;
                    g_view_tilt = g_look.tilt;
                    if (g_look.tired && !tired) {
                        snprintf(toast, sizeof toast, "Move the mouse to go on turning.");
                        toast_t = 120;
                    }
                    pend = 0;
                    if (!coop)
                        rp_rec_push(&rec, g->tick, &in);
                }
                game_tick(g, &in);
                if (coop) {
                    if (g->fx & FX_COIN)
                        net_send_coin(o->net, round, g->coin_x, g->coin_y);
                    if (g->fx & FX_PING)
                        net_send_ping(o->net, round, g->ping[0].x, g->ping[0].y, g->ping[0].z);
                    if (g->at_exit && !g->peer.at_exit && !said_wait) {
                        snprintf(toast, sizeof toast, "Wait here for %s - you leave together.", ch.name);
                        toast_t = 150;
                    } else if (g->peer.at_exit && !g->at_exit && !said_partner) {
                        snprintf(toast, sizeof toast, "%s is waiting at the exit.", ch.name);
                        toast_t = 150;
                    }
                    said_wait = g->at_exit;
                    said_partner = g->peer.at_exit;
                }
                if (squeezes) {
                    int on = game_on_clamp(g);
                    if ((on & 1) && !(on_plate & 1)) {
                        snprintf(toast, sizeof toast, "Clamp plate - narrow this window (or enlarge its font): the bridge halves close.");
                        toast_t = 240;
                    }
                    on_plate = on;
                    if ((g->fx & FX_BRIDGE) && g->bridge < 1.0f) {
                        snprintf(toast, sizeof toast, "The bridge has come apart.");
                        toast_t = 120;
                    } else if ((g->fx & FX_BRIDGE) && !(on & 1)) {
                        snprintf(toast, sizeof toast, "The bridge is whole - cross while it is held.");
                        toast_t = 150;
                    }
                }
                if (trace)
                    fprintf(trace, "%u %.3f %.3f %.3f %u\n", g->tick, hypotf(g->vx, g->vy), g->yaw, g->pitch, in.btn);
                if (g->fx & FX_DIE) {
                    snprintf(toast, sizeof toast, "Dissolved! Back to the start...");
                    toast_t = 80;
                }
                if (g->fx & FX_CUBE_LOST) {
                    snprintf(toast, sizeof toast, "A cube dissolved - a new one is on its way.");
                    toast_t = 90;
                }
                if (g->won) {
                    if (coop) {
                        net_send_finish(o->net, round, g->win_tick);
                        st = ST_WON;
                        save_run(o, g, &rec, &wi);
                        auto_log("clear %d ticks %u deaths %d\n", o->index + 1, g->win_tick, g->deaths + g->peer.deaths);
                    } else if (o->mode != PM_REPLAY) {
                        st = ST_WON;
                        save_run(o, g, &rec, &wi);
                    } else {
                        st = ST_WON;
                    }
                }
            }
        }

        /* ---------- render: one frame per new state the terminal is ready for ---------- */
        uint64_t now = mono_ms();
        bool resized = term_check_resize();
        if (!resized && (anim == last_anim_drawn || now - last_draw < (uint64_t)frame_ms))
            continue; /* nothing new since the last frame */
        if (!resized && g_div > 1 && anim - last_anim_drawn < (uint32_t)g_div)
            continue; /* slow link: a steady 30 (or 20) frames per second */
        if (!resized && !term_frame_ready())
            continue; /* the terminal is still busy with earlier frames */
        last_draw = now;
        last_anim_drawn = anim;
        frames_sec++;
        if (now - fps_start >= 1000) { /* once a second: adapt the picture to the link */
            shown_fps = (int)(((uint64_t)frames_sec * 1000u + (now - fps_start) / 2) / (now - fps_start));
            if (shown_fps > TICK_HZ / g_div)
                shown_fps = TICK_HZ / g_div; /* the one-second span is not aligned with the ticks */
            frames_sec = 0;
            fps_start = now;
            if (st == ST_PLAY && !paused)
                adapt_picture(shown_fps, bytes_sec, now, g_qauto && !pinned);
            bytes_sec = 0;
        }
        view_render(g, (int)anim);
        g_hud_fps = shown_fps;
        draw_hud(g, o, coop ? &ch : NULL, speed);
        if (toast_t > 0 && toast[0]) {
            int len = utf8_len(toast) + 4, tx = len < scr_w ? (scr_w - len) / 2 : 0; /* a narrow window keeps its beginning */
            scr_fill(tx, 2, len, 1, ' ', 231, 52);
            scr_text(tx + 2, 2, toast, 231, 52, AT_BOLD);
        }
        if (squeezes)
            draw_clamp(g, &ch);
        if (st == ST_COUNT) {
            int digit = (countdown + TICK_HZ - 1) / TICK_HZ;
            draw_big((digit < 1 ? 1 : digit > 3 ? 3 : digit) - 1, scr_w / 2 - 3, scr_h / 2 - 3, C_ORANGE);
            char who[96];
            snprintf(who, sizeof who, "  Chamber %d of %d  -  you and %s  ", o->index + 1, o->total, ch.name);
            scr_textc(scr_h / 2 + 4, who, 231, C_SEL, AT_BOLD);
        } else if (go_flash > 0) {
            draw_big(3, scr_w / 2 - 7, scr_h / 2 - 3, C_GOOD);
            draw_big(4, scr_w / 2 + 1, scr_h / 2 - 3, C_GOOD);
        }
        if (o->mode == PM_REPLAY && paused)
            scr_textc(scr_h / 2, "  PAUSED - Space to resume  ", 231, C_SEL, AT_BOLD);
        if (st == ST_WON)
            draw_win(o, g, &wi, replay_ended, coop ? &ch : NULL);
        if (ch.lost && st != ST_WON) {
            char who[96];
            snprintf(who, sizeof who, "!%s is gone - the connection ended.", ch.name);
            const char *gone[] = { who, "Nobody escapes alone.", " ", "~[Enter] back to the menu" };
            overlay_lines("PARTNER LOST", gone, 4, C_BAD);
        }
        if (paused && o->mode != PM_REPLAY && !help)
            draw_menu(coop ? "MENU (the chamber keeps running)" : "PAUSED", menu, menu_len, psel);
        if (help)
            overlay_lines("HOW TO PLAY", HELP_LINES, (int)(sizeof HELP_LINES / sizeof *HELP_LINES), C_BLUE2);
        scr_flush();
        bytes_sec += term_frame_bytes();
    }

    int bench_n, vw, vh;
    double bench_ms = view_bench_ms(&bench_n);
    if (getenv("PORTAL_C_BENCH") && bench_n) {
        FILE *bf = fopen(getenv("PORTAL_C_BENCH"), "w");
        if (bf) {
            view_size(&vw, &vh);
            fprintf(bf, "render %.2f ms/frame over %d frames (%dx%d sub-pixels, Q%d, window %d)\n", bench_ms, bench_n, vw, vh,
                    g_view_detail + 1, term_flow_window());
            fclose(bf);
        }
    }
    if (trace)
        fclose(trace);
    term_key_reports(false);
    close(tfd);
    rp_rec_free(&rec);
    if (coop)
        *o->round = round; /* the next chamber must start a later round than any restart here */
    free(nv);
    free(g);
    input_flush();
    return result;
}
