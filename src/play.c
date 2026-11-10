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
 * System calls: timerfd_create, timerfd_settime, poll, read, close,
 *               clock_gettime (+ write via term.c)
 */
#include "play.h"
#include "level.h"
#include "records.h"
#include "ui.h"
#include "view.h"

#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    bool connected, has_pos, pdead, finished, quit;
    float px, py, pz, yaw;
    uint32_t ticks;
    char name[24];
} PeerSnap;

enum { ST_COUNT, ST_PLAY, ST_WON, ST_RACE_WAIT, ST_RACE_DONE };

/* picture settings of terminal mode */
static bool g_qauto = true; /* adapt detail and frame rate to the link          */
static int g_div = 1;       /* a frame every g_div ticks: 1 = 60 fps, 2 = 30 fps */
static int g_mouse_mode;    /* 0 = look by moving the mouse, 1 = joystick       */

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

static void set_load(int level) /* -1: leave the fixed settings chosen with V alone */
{
    if (level < 0) {
        g_div = 1;
        g_view_motion = false;
        return;
    }
    g_load = level;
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
        char path[PATH_CAP + 16];
        tried = true;
        snprintf(path, sizeof path, "%s/perf.log", data_dir());
        lg = fopen(getenv("PORTAL_C_LOG") ? getenv("PORTAL_C_LOG") : path, "w");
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
        fprintf(lg, "%d/%d  %d  %d  %d  %d  %s%d  %s key-up=%s clicks L%d M%d R%d ctrl%d\n", fps, target, bytes,
                limited ? got : est, term_link_rtt(), term_flow_window(), g_qauto ? "L" : "fixed Q",
                g_qauto ? g_load : g_view_detail + 1, term_caps(), g_kitty_ok ? "yes" : "no", g_clicks[0], g_clicks[1],
                g_clicks[2], g_clicks[3]);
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

static void draw_hud(const Game *g, const PlayOpts *o, const PeerSnap *ps, int speed)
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
    snprintf(line, sizeof line, "%s%s  deaths %d  shots %d  coins %d/%d", perf, tbuf, g->deaths, g->shots, g->coins,
             g->coins_total);
    scr_text(scr_w - utf8_len(line) - 9, 0, line, C_TEXT, C_PANEL, 0);
    scr_text(scr_w - 8, 0, " Z ", 231, g->p[0].on ? C_BLUE : 240, AT_BOLD);
    scr_text(scr_w - 4, 0, " X ", 231, g->p[1].on ? C_ORANGE : 240, AT_BOLD);

    scr_fill(0, scr_h - 1, scr_w, 1, ' ', C_DIM, C_PANEL);
    if (o->mode == PM_REPLAY) {
        snprintf(line, sizeof line, " REPLAY  %s  x%d   Space pause   +/- speed   R restart   Esc exit",
                 o->replay->hdr->player, speed);
        scr_text(0, scr_h - 1, line, C_GOLD, C_PANEL, AT_BOLD);
    } else if (o->mode == PM_RACE && ps) {
        char pt[16];
        const char *st = !ps->connected ? "left the race" : ps->finished ? "FINISHED" : ps->pdead ? "dissolved" : "racing";
        if (ps->finished) {
            fmt_time(ps->ticks, pt, sizeof pt);
            snprintf(line, sizeof line, " VS %s: %s in %s", ps->name, st, pt);
        } else {
            snprintf(line, sizeof line, " VS %s: %s", ps->name, st);
        }
        scr_text(0, scr_h - 1, line, 177, C_PANEL, AT_BOLD);
    } else {
        const char *hint = g->lv.hint[0] ? g->lv.hint : "Find the green exit door.";
        int len = utf8_len(hint), room = scr_w - 2;
        if (len <= room) {
            scr_text(1, scr_h - 1, hint, C_DIM, C_PANEL, 0);
        } else {
            int span = len + 8, off = (int)((g->tick / 8) % (uint32_t)span);
            for (int i = 0; i < room; i++) {
                int k = (off + i) % span;
                scr_put(1 + i, scr_h - 1, k < len ? (uint32_t)(unsigned char)hint[k] : ' ', C_DIM, C_PANEL, 0);
            }
        }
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
    "!Look           arrow keys  or  J L (turn) I K (up/down)",
    "!Mouse          move it to look; rest at the left/right edge to keep turning",
    "~               T switches to joystick mode (pointer offset from centre = turn)",
    "!Run            hold Shift (W A S D in capitals)     Picture  V",
    "!Jump           Space",
    "!Fire blue      Z  or  left click       Fire orange   X  or  right click",
    "!Grab / drop    E  (or F, middle click)  Clear rifts   C",
    "!Restart        R      Minimap  M      Pause  Esc",
    "~Gamepad: left stick walk/strafe, right stick turn, X/B fire, Y grab.",
    "",
    "Rifts stick to WHITE panels only - dark metal makes them fizzle.",
    "Look through a rift to see where it leads. Walk in to go there.",
    "Speed is kept: a launch pad into a rift flings you out the other.",
    "Shots fly through grates and through rifts.",
    "Cubes and you press buttons; all buttons down open the doors.",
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

/* ---- input ----------------------------------------------------------------------- */

enum { HK_FWD, HK_BACK, HK_LEFT, HK_RIGHT, HK_TURN_L, HK_TURN_R, HK_UP, HK_DOWN, HK_N };
static const uint16_t HK_BIT[HK_N] = { IN_FWD, IN_BACK, IN_LEFT, IN_RIGHT, IN_TURN_L, IN_TURN_R, IN_LOOK_UP, IN_LOOK_DOWN };

/*
 * Terminals without the kitty protocol never say when a key is released;
 * all we get is the press and then the keyboard's auto-repeat.  We learn the
 * user's repeat timing (delay before repeating, interval between repeats)
 * from the events themselves and keep a key "held" exactly long enough to
 * bridge those gaps - so walking is continuous and stops promptly.
 */
static float g_rep_delay = 28.0f; /* ticks before auto-repeat starts (learned) */
static float g_rep_gap = 5.0f;    /* ticks between repeats (learned)            */

static int hold_key(int k)
{
    if (k >= 'A' && k <= 'Z')
        k += 32;
    switch (k) {
    case 'w': return HK_FWD;
    case 's': return HK_BACK;
    case 'a': case K_STRAFE_L: return HK_LEFT;
    case 'd': case K_STRAFE_R: return HK_RIGHT;
    case 'j': case K_LEFT: return HK_TURN_L;
    case 'l': case K_RIGHT: return HK_TURN_R;
    case 'i': case K_UP: return HK_UP;
    case 'k': case K_DOWN: return HK_DOWN;
    }
    return -1;
}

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
    }
    return 0;
}

static void snap_peer(Net *n, PeerSnap *ps)
{
    pthread_mutex_lock(&n->mu);
    ps->connected = n->connected && !n->peer_quit;
    ps->has_pos = n->has_pos;
    ps->pdead = n->pdead;
    ps->finished = n->peer_finished;
    ps->quit = n->peer_quit;
    ps->px = n->px;
    ps->py = n->py;
    ps->pz = n->pz;
    ps->yaw = n->pyaw;
    ps->ticks = n->peer_ticks;
    snprintf(ps->name, sizeof ps->name, "%s", n->peer_name[0] ? n->peer_name : "opponent");
    pthread_mutex_unlock(&n->mu);
}

/* ---- results ------------------------------------------------------------------- */

typedef struct {
    bool new_best, have_rec;
    Record rec;
} WinInfo;

static void save_run(const PlayOpts *o, const Game *g, const RpRecorder *rec, WinInfo *wi)
{
    memset(wi, 0, sizeof *wi);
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

static void draw_win(const PlayOpts *o, const Game *g, const WinInfo *wi, bool replay_ended)
{
    char l[8][96], tb[16], pb[16];
    const char *lines[8];
    int n = 0;
    fmt_time(g->win_tick, tb, sizeof tb);
    fmt_time((uint32_t)g->lv.par * TICK_HZ, pb, sizeof pb);
    if (o->mode == PM_REPLAY && replay_ended) {
        snprintf(l[n++], 96, "The recording ended before the exit.");
    } else {
        bool par = g->win_tick <= (uint32_t)g->lv.par * TICK_HZ;
        snprintf(l[n++], 96, "%sTime     %s   (par %s)%s", par ? "!" : "", tb, pb, par ? "  * under par *" : "");
        snprintf(l[n++], 96, "Deaths   %d", g->deaths);
        snprintf(l[n++], 96, "Shots    %d", g->shots);
        snprintf(l[n++], 96, "Coins    %d / %d", g->coins, g->coins_total);
    }
    if (wi->have_rec) {
        if (wi->new_best) {
            snprintf(l[n++], 96, "!NEW PERSONAL BEST!");
        } else {
            char bb[16];
            fmt_time(wi->rec.best_ticks, bb, sizeof bb);
            snprintf(l[n++], 96, "~Best %s by %s", bb, wi->rec.player);
        }
    }
    snprintf(l[n++], 96, " ");
    if (o->mode == PM_NORMAL)
        snprintf(l[n++], 96, "~[Enter] %s  [R] retry  [V] watch replay  [Esc] menu", o->has_next ? "next level" : "menu");
    else
        snprintf(l[n++], 96, "~[Enter] continue   [R] %s", o->mode == PM_REPLAY ? "watch again" : "play again");
    for (int i = 0; i < n; i++)
        lines[i] = l[i];
    overlay_lines(o->mode == PM_REPLAY ? "REPLAY" : "CHAMBER CLEAR", lines, n, C_GOOD);
}

static void draw_race_result(const Game *g, const PeerSnap *ps, bool waiting)
{
    char l[6][96], a[16], b[16];
    const char *lines[6];
    int n = 0;
    fmt_time(g->win_tick, a, sizeof a);
    if (waiting) {
        snprintf(l[n++], 96, "You finished in %s.", a);
        snprintf(l[n++], 96, "~Waiting for %s ...", ps->name);
        snprintf(l[n++], 96, "~[Esc] leave now");
    } else {
        fmt_time(ps->ticks, b, sizeof b);
        bool won = !ps->finished || g->win_tick <= ps->ticks;
        snprintf(l[n++], 96, "!%s", won ? "YOU WIN THE RACE!" : "You lost this one.");
        snprintf(l[n++], 96, "You       %s", a);
        if (ps->finished)
            snprintf(l[n++], 96, "%-9.9s %s", ps->name, b);
        else
            snprintf(l[n++], 96, "%s left the race", ps->name);
        snprintf(l[n++], 96, "~[Enter] back to menu");
    }
    for (int i = 0; i < n; i++)
        lines[i] = l[i];
    overlay_lines("RACE", lines, n, 177);
}

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* ---- the loop ---------------------------------------------------------------------- */

PlayResult play_level(const PlayOpts *o)
{
    Game *g = malloc(sizeof *g);
    if (!g)
        return PR_MENU;
    game_init(g, o->lv);
    RpRecorder rec = { 0 };
    int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    if (tfd < 0) {
        free(g);
        return PR_MENU;
    }
    struct itimerspec its = { { 0, 1000000000L / TICK_HZ }, { 0, 1000000000L / TICK_HZ } };
    timerfd_settime(tfd, 0, &its, NULL);
    term_kitty_keys(true);

    int st = o->mode == PM_RACE ? ST_COUNT : ST_PLAY;
    int countdown = 3 * TICK_HZ, go_flash = 0;
    bool paused = false, help = false, replay_ended = false, done = false;
    int psel = 0, speed = 1, toast_t = 0, ptr_x = 0, ptr_y = 0;
    bool ptr_on = false, ptr_moved = false;
    int last_mx = -1, last_my = -1, edge = 0; /* look-by-moving state */
    bool look_on = false;                     /* easing towards look_yaw/pitch */
    float look_yaw = 0, look_pitch = 0;
    uint32_t edge_since = 0;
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
    uint32_t hold_until[HK_N] = { 0 }, last_evt[HK_N] = { 0 }, seq[HK_N] = { 0 };
    bool sprint_key[HK_N] = { false }; /* pressed with Shift (W A S D in capitals) = run */
    size_t ri = 0;
    bool peer_was_done = false, peer_was_gone = false;
    PeerSnap ps;
    memset(&ps, 0, sizeof ps);
    WinInfo wi;
    memset(&wi, 0, sizeof wi);
    PlayResult result = PR_MENU;
    uint64_t last_draw = 0;
    int frame_ms = 8; /* at most one frame per new 60 Hz state; flow control slows it when needed */
    const char *fps_env = getenv("PORTAL_C_FPS");
    if (fps_env && atoi(fps_env) > 0)
        frame_ms = 1000 / atoi(fps_env);
    input_flush();
    if (o->mode == PM_NORMAL && o->level_id)
        rec_attempt(o->level_id);
    FILE *trace = getenv("PORTAL_C_TRACE") ? fopen(getenv("PORTAL_C_TRACE"), "w") : NULL;
    if (trace)
        setvbuf(trace, NULL, _IOLBF, 0);

    const char *menu_n[] = { "Resume", "Restart level", "How to play", "Quit to menu" };
    const char *menu_r[] = { "Resume", "How to play", "Forfeit race" };
    const char *const *menu = o->mode == PM_RACE ? menu_r : menu_n;
    int menu_len = o->mode == PM_RACE ? 3 : 4;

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
        if (o->mode == PM_RACE)
            snap_peer(o->net, &ps);

        /* ---------- events ---------- */
        Event ev;
        while (!done && ui_get_raw(&ev, 0)) {
            bool release = ev.type == EV_KEY && ev.act == 3;
            if (ev.type == EV_KEY && (ev.key == K_FOCUS_OUT || ev.key == K_FOCUS_IN)) {
                ptr_on = false; /* window lost focus or came back: wait for the pointer */
                edge = 0;
                look_on = false;
                last_mx = last_my = -1;
                continue;
            }
            if (ev.type == EV_KEY) { /* movement keys: held state for the simulation */
                int hk = hold_key(ev.key);
                if (hk >= 0) {
                    if (!release && hk <= HK_RIGHT)
                        sprint_key[hk] = ev.key >= 'A' && ev.key <= 'Z';
                    if (release)
                        hold_until[hk] = 0;
                    else if (ev.act)
                        hold_until[hk] = UINT32_MAX; /* terminal reports releases */
                    else { /* legacy terminal: no key-up, bridge the auto-repeat gaps */
                        bool look = hk >= HK_TURN_L;
                        uint32_t dt = anim - last_evt[hk];
                        /* the terminal only auto-repeats the newest key, so a newly pressed
                         * movement key means the others are not repeating any more: drop
                         * them now instead of drifting the old way until they time out */
                        if (!look)
                            for (int h = 0; h <= HK_RIGHT; h++)
                                if (h != hk) {
                                    hold_until[h] = 0;
                                    seq[h] = 0;
                                }
                        if (seq[hk] == 0 || hold_until[hk] + 2 < anim || dt > 70) {
                            seq[hk] = 1; /* a fresh press */
                            /* walking: carry on through the repeat delay; looking: a tap is a nudge */
                            hold_until[hk] = anim + (look ? 5u : (uint32_t)(g_rep_delay + 3.0f));
                        } else {
                            if (seq[hk] == 1) /* first repeat: learn the delay */
                                g_rep_delay = 0.6f * g_rep_delay + 0.4f * (float)dt;
                            else /* later repeats: learn the interval */
                                g_rep_gap = 0.8f * g_rep_gap + 0.2f * (float)dt;
                            seq[hk]++;
                            hold_until[hk] = anim + (uint32_t)(g_rep_gap * 1.4f + 2.0f);
                        }
                        last_evt[hk] = anim;
                    }
                    if (st == ST_PLAY && !paused && !help && o->mode != PM_REPLAY)
                        continue;
                }
            }
            if (release || (ev.type == EV_KEY && ev.act == 2 && tap_bits(ev.key)))
                continue;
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
                        game_init(g, o->lv);
                        rp_rec_reset(&rec);
                        st = ST_PLAY;
                        if (o->mode == PM_NORMAL && o->level_id)
                            rec_attempt(o->level_id);
                    } else if (strcmp(it, "How to play") == 0) {
                        help = true;
                        paused = true;
                    } else if (strcmp(it, "Quit to menu") == 0) {
                        done = true;
                    } else if (strcmp(it, "Forfeit race") == 0) {
                        net_send_bye(o->net);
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
                if (k == 'r' || k == 'R') {
                    game_init(g, o->lv);
                    rp_rec_reset(&rec);
                    st = ST_PLAY;
                    if (o->mode == PM_NORMAL && o->level_id)
                        rec_attempt(o->level_id);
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
            if (st == ST_RACE_WAIT || st == ST_RACE_DONE) {
                if (ev.type == EV_KEY && (ev.key == K_ESC || (st == ST_RACE_DONE && ev.key == K_ENTER))) {
                    if (st == ST_RACE_WAIT)
                        net_send_bye(o->net);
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
                    ptr_on = false;
                    edge = 0;
                    look_on = false;
                    last_mx = last_my = -1;
                } else if ((k == 'r' || k == 'R') && o->mode != PM_RACE) {
                    game_init(g, o->lv);
                    rp_rec_reset(&rec);
                    if (o->mode == PM_NORMAL && o->level_id)
                        rec_attempt(o->level_id);
                } else if (k == K_F1 || k == '?' || k == 'h' || k == 'H') {
                    help = true;
                } else if (k == 'm' || k == 'M') {
                    g_view_minimap = !g_view_minimap;
                } else if (k == 't' || k == 'T') {
                    g_mouse_mode ^= 1;
                    ptr_on = false;
                    edge = 0;
                    look_on = false;
                    last_mx = last_my = -1;
                    snprintf(toast, sizeof toast, "%s", g_mouse_mode ? "mouse: joystick - pointer left/right of the centre turns"
                                                                     : "mouse: look by moving it - rest at an edge to keep turning");
                    toast_t = 150;
                } else if (k == 'v' || k == 'V') { /* auto -> Q1 -> Q2 -> Q3 -> HD -> auto */
                    if (g_qauto) {
                        g_qauto = false;
                        g_view_detail = 0;
                    } else if (!g_view_hd && g_view_detail < VIEW_LEVELS - 1) {
                        g_view_detail++;
                    } else if (!g_view_hd && g_truecolor) {
                        g_view_hd = true;
                        g_view_detail = 0;
                    } else {
                        g_qauto = true;
                        g_view_hd = false;
                        g_view_detail = 0;
                    }
                    set_load(g_qauto ? 0 : -1);
                    if (g_qauto)
                        snprintf(toast, sizeof toast, "picture: automatic (follows the connection)");
                    else if (g_view_hd)
                        snprintf(toast, sizeof toast, "picture: HD, 24-bit colour - needs a fast connection");
                    else
                        snprintf(toast, sizeof toast, "picture: fixed Q%d%s", g_view_detail + 1,
                                 g_view_detail == 0 ? " (full detail)" : g_view_detail == 1 ? " (lighter)" : " (lightest)");
                    toast_t = 120;
                } else if (st == ST_PLAY) {
                    pend |= tap_bits(k);
                }
            } else if (ev.type == EV_MOUSE && st == ST_PLAY) {
                if ((ev.motion || ev.down) && g_mouse_mode == 1) {
                    /* joystick: left/right of the centre turns at a speed that grows
                     * with the distance, the height sets where you look */
                    ptr_x = ev.mx;
                    ptr_y = ev.my;
                    ptr_moved = true;
                    ptr_on = ev.mx > 1 && ev.mx < scr_w - 2 && ev.my > 0 && ev.my < scr_h - 1;
                } else if (ev.motion || ev.down) {
                    /* look by moving the mouse, like any FPS.  A terminal cannot hold
                     * the pointer in the window, so resting it near the left/right
                     * edge keeps turning that way.  The outermost cell means the
                     * pointer is leaving: stop, and re-anchor when it comes back. */
                    bool leaving = ev.mx <= 0 || ev.mx >= scr_w - 1 || ev.my <= 0 || ev.my >= scr_h - 1;
                    int dx = last_mx < 0 ? 0 : ev.mx - last_mx, dy = last_my < 0 ? 0 : ev.my - last_my;
                    if (abs(dx) > scr_w / 3 || abs(dy) > scr_h / 2) /* re-entered somewhere else */
                        dx = dy = 0;
                    if (!leaving && (dx || dy)) {
                        /* the pointer moves in whole cells; move a target and let the
                         * view ease towards it over a few ticks (no stair-stepping) */
                        if (!look_on) {
                            look_yaw = g->yaw;
                            look_pitch = g->pitch;
                            look_on = true;
                        }
                        look_yaw += (float)dx * (4.5f / (float)scr_w); /* window width = ~260 deg */
                        look_pitch = fminf(fmaxf(look_pitch - (float)dy * (2.2f / (float)scr_h), -1.0f), 1.0f);
                    }
                    last_mx = leaving ? -1 : ev.mx;
                    last_my = leaving ? -1 : ev.my;
                    int e = leaving ? 0 : ev.mx <= 3 ? -1 : ev.mx >= scr_w - 4 ? 1 : 0;
                    if (e != edge)
                        edge_since = anim;
                    edge = e;
                }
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

        if (o->mode != PM_REPLAY && !g_kitty_ok && anim == 90 && !g_told_keys) {
            snprintf(toast, sizeof toast, "Tip: this terminal hides key releases - kitty, WezTerm or Ghostty give exact control");
            toast_t = 300;
            g_told_keys = true;
        }

        /* ---------- simulation ---------- */
        int nt = exp > 5 ? 5 : (int)exp;
        for (int k = 0; k < nt; k++) {
            anim++;
            if (toast_t > 0)
                toast_t--;
            if (go_flash > 0)
                go_flash--;
            if (st == ST_COUNT) {
                if (--countdown <= 0) {
                    st = ST_PLAY;
                    go_flash = 45;
                }
                continue;
            }
            if (st != ST_PLAY || help || (paused && o->mode != PM_RACE)) {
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
                } else {
                    in.btn = pend;
                    for (int h = 0; h < HK_N; h++)
                        if (hold_until[h] > anim)
                            in.btn |= HK_BIT[h];
                    for (int h = 0; h <= HK_RIGHT; h++)
                        if (hold_until[h] > anim && sprint_key[h])
                            in.btn |= IN_SPRINT;
                    g_view_steer = 0.0f;
                    if (g_mouse_mode == 0 && edge && anim - edge_since < 150) {
                        in.btn |= edge < 0 ? IN_TURN_L : IN_TURN_R; /* pointer resting at an edge */
                        g_view_steer = (float)edge * 0.7f;
                    }
                    if (in.btn & (IN_TURN_L | IN_TURN_R | IN_LOOK_UP | IN_LOOK_DOWN))
                        look_on = false; /* keys / edge turning take over */
                    if (look_on) {
                        float dyaw = atan2f(sinf(look_yaw - g->yaw), cosf(look_yaw - g->yaw));
                        float dp = look_pitch - g->pitch;
                        in.has_aim = true;
                        in.aim = g->yaw + dyaw * 0.5f;
                        in.pitch = g->pitch + dp * 0.5f;
                        if (fabsf(dyaw) < 0.003f && fabsf(dp) < 0.003f) {
                            in.aim = look_yaw;
                            in.pitch = look_pitch;
                            look_on = false;
                        }
                    }
                    if (g_mouse_mode == 1 && ptr_on) { /* mouse joystick */
                        float dx = ((float)ptr_x + 0.5f - (float)scr_w * 0.5f) / ((float)scr_w * 0.5f);
                        float ad = fminf(fabsf(dx), 0.95f);
                        if (ad > 0.12f)
                            g_view_steer = copysignf(powf((ad - 0.12f) / 0.83f, 1.4f), dx);
                        float yaw = (in.has_aim ? in.aim : g->yaw) + g_view_steer * 3.4f / (float)TICK_HZ;
                        float pitch = in.has_aim ? in.pitch : g->pitch;
                        if (ptr_moved) {
                            float dy = ((float)ptr_y + 0.5f - (float)scr_h * 0.5f) / ((float)scr_h * 0.42f);
                            pitch = fminf(fmaxf(-dy, -1.0f), 1.0f);
                        }
                        if (g_view_steer != 0.0f || ptr_moved) {
                            in.has_aim = true;
                            in.aim = yaw;
                            in.pitch = pitch;
                        }
                        ptr_moved = false;
                    }
                    pend = 0;
                    rp_rec_push(&rec, g->tick, &in);
                }
                game_tick(g, &in);
                if (g->fx & FX_TELEPORT)
                    look_on = false; /* the view was just rotated by the rift */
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
                    if (o->mode == PM_RACE) {
                        net_send_finish(o->net, g->win_tick, g->deaths, g->shots);
                        st = ST_RACE_WAIT;
                    } else if (o->mode != PM_REPLAY) {
                        st = ST_WON;
                        save_run(o, g, &rec, &wi);
                    } else {
                        st = ST_WON;
                    }
                }
            }
            if (o->mode == PM_RACE && st == ST_PLAY && g->tick % 3 == 0)
                net_send_pos(o->net, g);
        }

        if (o->mode == PM_RACE) {
            if (ps.finished && !peer_was_done) {
                char t[16];
                fmt_time(ps.ticks, t, sizeof t);
                snprintf(toast, sizeof toast, "%s finished in %s - keep going!", ps.name, t);
                toast_t = 240;
                peer_was_done = true;
            }
            if (!ps.connected && !peer_was_gone) {
                snprintf(toast, sizeof toast, "%s left the race.", ps.name);
                toast_t = 240;
                peer_was_gone = true;
            }
            if (st == ST_RACE_WAIT && (ps.finished || !ps.connected))
                st = ST_RACE_DONE;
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
        GhostView gv = { o->mode == PM_RACE && ps.has_pos && ps.connected && !ps.pdead, ps.px, ps.py, ps.pz, ps.yaw };
        view_render(g, &gv, (int)anim);
        g_hud_fps = shown_fps;
        draw_hud(g, o, o->mode == PM_RACE ? &ps : NULL, speed);
        if (toast_t > 0 && toast[0]) {
            int len = utf8_len(toast) + 4, tx = (scr_w - len) / 2;
            scr_fill(tx, 2, len, 1, ' ', 231, 52);
            scr_text(tx + 2, 2, toast, 231, 52, AT_BOLD);
        }
        if (st == ST_COUNT) {
            int digit = (countdown + TICK_HZ - 1) / TICK_HZ;
            draw_big((digit < 1 ? 1 : digit > 3 ? 3 : digit) - 1, scr_w / 2 - 3, scr_h / 2 - 3, C_ORANGE);
        } else if (go_flash > 0) {
            draw_big(3, scr_w / 2 - 7, scr_h / 2 - 3, C_GOOD);
            draw_big(4, scr_w / 2 + 1, scr_h / 2 - 3, C_GOOD);
        }
        if (o->mode == PM_REPLAY && paused)
            scr_textc(scr_h / 2, "  PAUSED - Space to resume  ", 231, C_SEL, AT_BOLD);
        if (st == ST_WON)
            draw_win(o, g, &wi, replay_ended);
        if (st == ST_RACE_WAIT || st == ST_RACE_DONE)
            draw_race_result(g, &ps, st == ST_RACE_WAIT);
        if (paused && o->mode != PM_REPLAY && !help)
            draw_menu(o->mode == PM_RACE ? "RACE PAUSED (still running)" : "PAUSED", menu, menu_len, psel);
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
    term_kitty_keys(false);
    close(tfd);
    rp_rec_free(&rec);
    free(g);
    input_flush();
    return result;
}
