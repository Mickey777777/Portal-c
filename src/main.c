/*
 * main.c - command line, main menu and the menu screens that glue the
 * subsystems together (campaign, custom levels, race lobby, replays, records).
 */
#include "editor.h"
#include "level.h"
#include "net.h"
#include "play.h"
#include "pool.h"
#include "records.h"
#include "replay.h"
#include "ui.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static bool g_unlock_all;

static void msg1(const char *title, const char *line)
{
    const char *l[] = { line };
    ui_message(title, l, 1);
}

static void strip_ext(const char *file, char *out, size_t cap)
{
    snprintf(out, cap, "%s", file);
    char *dot = strrchr(out, '.');
    if (dot)
        *dot = '\0';
}

static PlayResult play_path(const char *path, const char *id, bool has_next)
{
    Level *lv = malloc(sizeof *lv);
    char err[160];
    if (!lv)
        return PR_MENU;
    if (level_load(path, lv, err, sizeof err) < 0) {
        msg1("CANNOT LOAD LEVEL", err);
        free(lv);
        return PR_MENU;
    }
    PlayOpts o = { .lv = lv, .level_id = id, .mode = PM_NORMAL, .has_next = has_next };
    PlayResult r = play_level(&o);
    free(lv);
    return r;
}

/* ---- campaign ------------------------------------------------------------ */

static void campaign_menu(void)
{
    int sel = 0;
    for (;;) {
        LevelEntry *ents;
        int n = level_list(levels_dir(), &ents);
        if (n == 0) {
            char m[PATH_CAP + 32];
            snprintf(m, sizeof m, "No levels found in %s", levels_dir());
            msg1("CAMPAIGN", m);
            return;
        }
        char (*lab)[96] = calloc((size_t)n, sizeof *lab);
        char (*det)[64] = calloc((size_t)n, sizeof *det);
        char (*ids)[96] = calloc((size_t)n, sizeof *ids);
        const char **labels = calloc((size_t)n, sizeof *labels);
        const char **details = calloc((size_t)n, sizeof *details);
        bool *locked = calloc((size_t)n, sizeof *locked);
        bool prev_clear = true;
        int cleared = 0;
        for (int i = 0; lab && det && ids && labels && details && locked && i < n; i++) {
            char base[96];
            strip_ext(ents[i].file, base, sizeof base);
            snprintf(ids[i], sizeof ids[i], "campaign/%s", base);
            Record r;
            bool clr = rec_get(ids[i], &r) && r.best_ticks > 0;
            snprintf(lab[i], sizeof lab[i], "%2d  %s", i + 1, ents[i].name);
            if (clr) {
                char tb[16];
                fmt_time(r.best_ticks, tb, sizeof tb);
                Level tmp;
                char e[8];
                int par = level_load(ents[i].path, &tmp, e, sizeof e) == 0 ? tmp.par : 0;
                snprintf(det[i], sizeof det[i], "best %s %s", tb, r.best_ticks <= (uint32_t)par * TICK_HZ ? "*" : " ");
                cleared++;
            } else {
                snprintf(det[i], sizeof det[i], "--:--  ");
            }
            labels[i] = lab[i];
            details[i] = det[i];
            locked[i] = !g_unlock_all && !prev_clear;
            prev_clear = clr;
        }
        char sub[96];
        snprintf(sub, sizeof sub, "%d / %d chambers cleared   ( * = under par )", cleared, n);
        UiList L = { .title = "CAMPAIGN", .subtitle = sub, .labels = labels, .details = details,
                     .locked = locked, .n = n, .sel = sel,
                     .footer = "Enter play   Esc back   (a level unlocks when the previous one is cleared)" };
        int s = (labels && details && locked) ? ui_list(&L) : -1;
        sel = s >= 0 ? s : sel;
        if (s >= 0 && locked[s]) {
            msg1("LOCKED", "Clear the previous chamber first.");
        } else if (s >= 0) {
            for (int i = s; i < n; i++) {
                PlayResult r = play_path(ents[i].path, ids[i], i + 1 < n);
                if (r != PR_NEXT)
                    break;
                sel = i + 1;
            }
        }
        free(lab);
        free(det);
        free(ids);
        free(labels);
        free(details);
        free(locked);
        free(ents);
        if (s < 0)
            return;
    }
}

/* ---- custom levels ----------------------------------------------------------- */

static void custom_menu(void)
{
    int sel = 0;
    for (;;) {
        LevelEntry *ents;
        int n = level_list(custom_dir(), &ents);
        int total = n + 1;
        char (*lab)[96] = calloc((size_t)total, sizeof *lab);
        char (*det)[64] = calloc((size_t)total, sizeof *det);
        const char **labels = calloc((size_t)total, sizeof *labels);
        const char **details = calloc((size_t)total, sizeof *details);
        if (!lab || !det || !labels || !details) {
            free(lab), free(det), free(labels), free(details), free(ents);
            return;
        }
        snprintf(lab[0], sizeof lab[0], "+ Create a new level");
        labels[0] = lab[0];
        details[0] = "";
        for (int i = 0; i < n; i++) {
            struct tm tm;
            localtime_r(&ents[i].mtime, &tm);
            char when[32];
            strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tm);
            snprintf(lab[i + 1], sizeof lab[i + 1], "%s", ents[i].name);
            snprintf(det[i + 1], sizeof det[i + 1], "%-18.18s %5ldB  %s", ents[i].file, ents[i].size, when);
            labels[i + 1] = lab[i + 1];
            details[i + 1] = det[i + 1];
        }
        char sub[PATH_CAP + 16];
        snprintf(sub, sizeof sub, "stored in %s", custom_dir());
        UiList L = { .title = "CUSTOM LEVELS & EDITOR", .subtitle = sub, .labels = labels, .details = details,
                     .n = total, .sel = sel, .keys = "ed",
                     .footer = "Enter play   E edit   D delete   Esc back" };
        int s = ui_list(&L);
        if (s >= 0)
            sel = s;
        if (s == 0) {
            editor_run(NULL);
        } else if (s > 0) {
            LevelEntry *e = &ents[s - 1];
            if (L.key == 'e') {
                editor_run(e->path);
            } else if (L.key == 'd') {
                char q[200];
                snprintf(q, sizeof q, "Delete %s for good?", e->file);
                if (ui_confirm("DELETE", q) && unlink(e->path) < 0)
                    msg1("DELETE", "Could not delete the file.");
            } else if (e->valid) {
                char id[160], base[96];
                strip_ext(e->file, base, sizeof base);
                snprintf(id, sizeof id, "custom/%s", base);
                play_path(e->path, id, false);
            } else {
                msg1("BROKEN LEVEL", e->name);
            }
        }
        free(lab), free(det), free(labels), free(details), free(ents);
        if (s < 0)
            return;
    }
}

/* ---- replays ----------------------------------------------------------------- */

typedef struct {
    char file[128];
    char path[PATH_CAP + 136];
} RpFile;

static int cmp_rp(const void *a, const void *b)
{
    return strcmp(((const RpFile *)a)->file, ((const RpFile *)b)->file);
}

static void watch_replay(const char *path)
{
    Replay rp;
    if (rp_open(path, &rp) < 0) {
        msg1("REPLAY", "This replay file is damaged.");
        return;
    }
    Level *lv = malloc(sizeof *lv);
    char err[128];
    if (lv && level_parse(rp.level_text, rp.hdr->level_len, lv, err, sizeof err) == 0) {
        PlayOpts o = { .lv = lv, .mode = PM_REPLAY, .replay = &rp };
        play_level(&o);
    } else {
        msg1("REPLAY", "The level stored in this replay is invalid.");
    }
    free(lv);
    rp_close(&rp);
}

static void replays_menu(void)
{
    int sel = 0;
    for (;;) {
        DIR *d = opendir(replay_dir());
        RpFile *files = NULL;
        int n = 0, cap = 0;
        struct dirent *de;
        while (d && (de = readdir(d)) != NULL) {
            size_t L = strlen(de->d_name);
            if (L < 5 || L >= 128 || strcmp(de->d_name + L - 4, ".rpl") != 0)
                continue;
            if (n == cap) {
                cap = cap ? cap * 2 : 16;
                RpFile *nf = realloc(files, (size_t)cap * sizeof *nf);
                if (!nf)
                    break;
                files = nf;
            }
            snprintf(files[n].file, sizeof files[n].file, "%s", de->d_name);
            snprintf(files[n].path, sizeof files[n].path, "%s/%s", replay_dir(), de->d_name);
            n++;
        }
        if (d)
            closedir(d);
        if (n)
            qsort(files, (size_t)n, sizeof *files, cmp_rp);
        char (*lab)[128] = calloc((size_t)n + 1, sizeof *lab);
        char (*det)[96] = calloc((size_t)n + 1, sizeof *det);
        const char **labels = calloc((size_t)n + 1, sizeof *labels);
        const char **details = calloc((size_t)n + 1, sizeof *details);
        for (int i = 0; lab && det && labels && details && i < n; i++) {
            Replay rp;
            if (rp_open(files[i].path, &rp) == 0) {
                char tb[16];
                fmt_time(rp.hdr->total_ticks, tb, sizeof tb);
                const char *kind = strncmp(files[i].file, "best-", 5) == 0 ? "best"
                                   : strcmp(files[i].file, "last.rpl") == 0 ? "last"
                                                                            : "file";
                snprintf(lab[i], sizeof lab[i], "[%s] %s", kind, rp.hdr->level_id);
                snprintf(det[i], sizeof det[i], "%s by %.16s", tb, rp.hdr->player);
                rp_close(&rp);
            } else {
                snprintf(lab[i], sizeof lab[i], "%s", files[i].file);
                snprintf(det[i], sizeof det[i], "damaged");
            }
            labels[i] = lab[i];
            details[i] = det[i];
        }
        UiList L = { .title = "REPLAYS", .subtitle = "[best] = personal best per level,  [last] = most recent clear",
                     .labels = labels, .details = details, .n = n, .sel = sel, .keys = "d",
                     .footer = "Enter watch   D delete   Esc back      (while watching: +/- speed, Space pause)" };
        int s = (labels && details) ? ui_list(&L) : -1;
        if (s >= 0) {
            sel = s;
            if (L.key == 'd') {
                if (ui_confirm("DELETE", "Delete this replay?"))
                    unlink(files[s].path);
            } else {
                watch_replay(files[s].path);
            }
        }
        free(lab), free(det), free(labels), free(details), free(files);
        if (s < 0)
            return;
    }
}

/* ---- records ----------------------------------------------------------------- */

static int cmp_rec(const void *a, const void *b)
{
    return strcmp(((const Record *)a)->id, ((const Record *)b)->id);
}

static void records_menu(void)
{
    Record *recs;
    int n = rec_all(&recs);
    if (n)
        qsort(recs, (size_t)n, sizeof *recs, cmp_rec);
    char (*lab)[80] = calloc((size_t)n + 1, sizeof *lab);
    char (*det)[96] = calloc((size_t)n + 1, sizeof *det);
    const char **labels = calloc((size_t)n + 1, sizeof *labels);
    const char **details = calloc((size_t)n + 1, sizeof *details);
    for (int i = 0; lab && det && labels && details && i < n; i++) {
        snprintf(lab[i], sizeof lab[i], "%s", recs[i].id);
        if (recs[i].best_ticks) {
            char tb[16], when[16];
            time_t t = (time_t)recs[i].when;
            struct tm tm;
            localtime_r(&t, &tm);
            strftime(when, sizeof when, "%m-%d", &tm);
            fmt_time(recs[i].best_ticks, tb, sizeof tb);
            snprintf(det[i], sizeof det[i], "%s  %-10.10s %2u shots %u/%u clears  %s", tb, recs[i].player,
                     recs[i].best_shots, recs[i].clears, recs[i].attempts, when);
        } else {
            snprintf(det[i], sizeof det[i], "not cleared yet   0/%u", recs[i].attempts);
        }
        labels[i] = lab[i];
        details[i] = det[i];
    }
    UiList L = { .title = "RECORDS", .subtitle = "best time, holder, shots and clears/attempts per level",
                 .labels = labels, .details = details, .n = n, .footer = "Esc back" };
    if (labels && details)
        ui_list(&L);
    free(lab), free(det), free(labels), free(details), free(recs);
}

/* ---- network race ------------------------------------------------------------ */

static void lobby_frame(const char *title, const char *const *lines, int n, int anim)
{
    ui_background(anim);
    int w = 24;
    for (int i = 0; i < n; i++)
        if (utf8_len(lines[i]) + 6 > w)
            w = utf8_len(lines[i]) + 6;
    if (w > scr_w - 2)
        w = scr_w - 2;
    int h = n + 4, x = (scr_w - w) / 2, y = (scr_h - h) / 2;
    ui_panel(x, y, w, h, title, 177);
    for (int i = 0; i < n; i++)
        scr_text(x + 3, y + 2 + i, lines[i], i == 0 ? 231 : C_TEXT, C_PANEL, i == 0 ? AT_BOLD : 0);
    static const char spin[] = "|/-\\";
    scr_put(x + w - 3, y + 2, (uint32_t)spin[(anim / 6) & 3], C_ORANGE2, C_PANEL, AT_BOLD);
    scr_flush();
}

/* Waits until want() is true; returns 1 ok, 0 cancelled/timeout, -1 peer lost. */
static int lobby_wait(Net *n, bool (*want)(Net *), const char *title, const char *const *lines, int nl,
                      int timeout_s)
{
    time_t start = time(NULL);
    for (int anim = 0;; anim++) {
        pthread_mutex_lock(&n->mu);
        bool ok = want(n), alive = n->connected && !n->peer_quit;
        pthread_mutex_unlock(&n->mu);
        if (ok)
            return 1;
        if (!alive)
            return -1;
        if (time(NULL) - start > timeout_s)
            return 0;
        lobby_frame(title, lines, nl, anim);
        Event ev;
        if (ui_get(&ev, 30) && ev.type == EV_KEY && ev.key == K_ESC)
            return 0;
    }
}

static bool want_ready(Net *n) { return n->got_hello && n->peer_ready; }
static bool want_level(Net *n) { return n->got_hello && n->level_ready; }
static bool want_go(Net *n) { return n->go; }

static void race(Net *n, const Level *lv)
{
    PlayOpts o = { .lv = lv, .mode = PM_RACE, .net = n };
    play_level(&o);
}

static bool pick_any_level(char *path, size_t pcap, char *id, size_t icap)
{
    LevelEntry *a, *b;
    int na = level_list(levels_dir(), &a), nb = level_list(custom_dir(), &b);
    int n = na + nb;
    if (n == 0) {
        free(a), free(b);
        msg1("RACE", "No levels available.");
        return false;
    }
    char (*lab)[96] = calloc((size_t)n, sizeof *lab);
    const char **labels = calloc((size_t)n, sizeof *labels);
    const char **details = calloc((size_t)n, sizeof *details);
    bool ok = false;
    if (lab && labels && details) {
        for (int i = 0; i < n; i++) {
            LevelEntry *e = i < na ? &a[i] : &b[i - na];
            snprintf(lab[i], sizeof lab[i], "%s", e->name);
            labels[i] = lab[i];
            details[i] = i < na ? "campaign" : "custom";
        }
        UiList L = { .title = "HOST A RACE", .subtitle = "pick the level to race on - it is sent to your opponent",
                     .labels = labels, .details = details, .n = n };
        int s = ui_list(&L);
        if (s >= 0) {
            LevelEntry *e = s < na ? &a[s] : &b[s - na];
            char base[96];
            strip_ext(e->file, base, sizeof base);
            snprintf(path, pcap, "%s", e->path);
            snprintf(id, icap, "%s/%s", s < na ? "campaign" : "custom", base);
            ok = true;
        }
    }
    free(lab), free(labels), free(details), free(a), free(b);
    return ok;
}

static void host_race(void)
{
    char path[PATH_CAP], id[128], portbuf[8] = "4620", err[160];
    if (!pick_any_level(path, sizeof path, id, sizeof id))
        return;
    size_t len;
    char *text = read_file(path, &len);
    Level *lv = malloc(sizeof *lv);
    if (!text || !lv || level_parse(text, len, lv, err, sizeof err) < 0) {
        msg1("RACE", "Could not load that level.");
        free(text), free(lv);
        return;
    }
    if (!ui_prompt("HOST A RACE", "TCP port to listen on:", portbuf, sizeof portbuf)) {
        free(text), free(lv);
        return;
    }
    int port = atoi(portbuf);
    int lfd = net_listen(port, err, sizeof err);
    if (lfd < 0) {
        msg1("RACE", err);
        free(text), free(lv);
        return;
    }
    char addrs[128], l1[160], l2[96];
    net_local_addrs(addrs, sizeof addrs);
    snprintf(l1, sizeof l1, "Your address: %s   port %d", addrs, port);
    snprintf(l2, sizeof l2, "Level: %s", lv->name);
    const char *lines[] = { "Waiting for an opponent to join...", l1, l2, "", "Esc = cancel" };
    int fd = -1;
    for (int anim = 0; fd < 0; anim++) {
        lobby_frame("HOST A RACE", lines, 5, anim);
        Event ev;
        if (ui_get(&ev, 0) && ev.type == EV_KEY && ev.key == K_ESC)
            break;
        fd = net_accept(lfd, 50);
        if (fd == -2)
            break;
    }
    close(lfd);
    if (fd >= 0) {
        Net n;
        if (net_start(&n, fd, true) == 0) {
            net_send_hello(&n);
            net_send_level(&n, id, text, len);
            const char *wl[] = { "Opponent connected - sending the level...", "", "Esc = cancel" };
            int r = lobby_wait(&n, want_ready, "HOST A RACE", wl, 3, 20);
            if (r == 1) {
                net_send_go(&n);
                race(&n, lv);
            } else {
                net_send_bye(&n);
                msg1("RACE", r < 0 ? "The opponent disconnected." : "The opponent did not get ready.");
            }
            net_close(&n);
        }
    }
    free(text), free(lv);
}

static void join_race(void)
{
    char host[64] = "127.0.0.1", portbuf[8] = "4620", err[160];
    if (!ui_prompt("JOIN A RACE", "Host address (IP or name):", host, sizeof host))
        return;
    if (!ui_prompt("JOIN A RACE", "Port:", portbuf, sizeof portbuf))
        return;
    const char *cl[] = { "Connecting...", host };
    lobby_frame("JOIN A RACE", cl, 2, 0);
    int fd = net_connect(host, atoi(portbuf), 5000, err, sizeof err);
    if (fd < 0) {
        msg1("JOIN A RACE", err);
        return;
    }
    Net n;
    if (net_start(&n, fd, false) < 0) {
        msg1("JOIN A RACE", "Could not start the network thread.");
        return;
    }
    net_send_hello(&n);
    const char *wl[] = { "Connected - receiving the level...", "", "Esc = cancel" };
    int r = lobby_wait(&n, want_level, "JOIN A RACE", wl, 3, 20);
    Level *lv = malloc(sizeof *lv);
    if (r == 1 && lv) {
        pthread_mutex_lock(&n.mu);
        int pr = level_parse(n.level_text, n.level_len, lv, err, sizeof err);
        pthread_mutex_unlock(&n.mu);
        if (pr == 0) {
            net_send_ready(&n);
            const char *gl[] = { "Level received. Waiting for the host to start...", lv->name, "Esc = cancel" };
            r = lobby_wait(&n, want_go, "JOIN A RACE", gl, 3, 30);
            if (r == 1)
                race(&n, lv);
        } else {
            msg1("JOIN A RACE", err);
            r = 1;
        }
    }
    if (r != 1) {
        net_send_bye(&n);
        msg1("JOIN A RACE", r < 0 ? "The host disconnected." : "Gave up waiting for the host.");
    }
    free(lv);
    net_close(&n);
}

static void race_menu(void)
{
    const char *labels[] = { "Host a race", "Join a race" };
    const char *details[] = { "wait for a friend, choose the level", "connect to a host's IP address" };
    UiList L = { .title = "NETWORK RACE", .subtitle = "two players, same level, live ghost of your rival (TCP)",
                 .labels = labels, .details = details, .n = 2 };
    for (;;) {
        int s = ui_list(&L);
        if (s < 0)
            return;
        if (s == 0)
            host_race();
        else
            join_race();
    }
}

/* ---- main menu --------------------------------------------------------------- */

static void main_menu(void)
{
    const char *labels[] = { "Campaign", "Custom levels & editor", "Network race", "Replays", "Records",
                             "How to play", "Quit" };
    const char *details[] = { "the chambers, in order", "build, save, test, share", "race a friend over TCP",
                              "watch recorded runs", "best times", "controls and rules", "" };
    UiList L = { .labels = labels, .details = details, .n = 7 };
    for (;;) {
        char sub[128];
        const char *pad = input_joystick();
        snprintf(sub, sizeof sub, "player: %s    gamepad: %s    colour: %s (C switches)", player_name(),
                 pad ? pad : "none", g_truecolor ? "24-bit" : "256");
        L.keys = "c";
        L.title = "first-person rift puzzles, rendered in your terminal";
        L.subtitle = sub;
        L.footer = "Up/Down + Enter  (mouse works too)   Ctrl-Z suspend   Ctrl-C quit";
        int s = ui_list(&L);
        if (s >= 0 && L.key == 'c') { /* terminal without 24-bit colour support: use 256 */
            g_truecolor = !g_truecolor;
            scr_invalidate();
            continue;
        }
        switch (s) {
        case 0: campaign_menu(); break;
        case 1: custom_menu(); break;
        case 2: race_menu(); break;
        case 3: replays_menu(); break;
        case 4: records_menu(); break;
        case 5: play_help(); break;
        default: return;
        }
    }
}

static void usage(const char *argv0)
{
    printf("Portal-c %s - a first-person rift puzzle game played inside the terminal (also over SSH)\n\n"
           "usage: %s [options]\n"
           "  --ascii          ASCII-only glyphs\n"
           "  --no-mouse       disable mouse reporting (mouse look / click to fire)\n"
           "  --truecolor      force 24-bit colour   (default: from $COLORTERM)\n"
           "  --256            force 256-colour output\n"
           "  --name NAME      player name used for records and races\n"
           "  --levels DIR     campaign level directory (default: <exe dir>/levels)\n"
           "  --play FILE      play a single .lvl file and exit\n"
           "  --replay FILE    watch a .rpl replay and exit\n"
           "  --unlock-all     unlock every campaign level\n"
           "  --help           this text\n\n"
           "data directory: ~/.portal-c  (records.dat, levels/, replays/)\n"
           "gamepad: /dev/input/js0 (override with PORTAL_C_JOYSTICK)\n",
           APP_VERSION, argv0);
}

int main(int argc, char **argv)
{
    const char *play_file = NULL, *replay_file = NULL;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--tty"))
            continue; /* from when there also was a window mode: accepted, means nothing now */
        else if (!strcmp(a, "--ascii"))
            g_ascii = true;
        else if (!strcmp(a, "--no-mouse"))
            g_mouse = false;
        else if (!strcmp(a, "--truecolor"))
            setenv("PORTAL_C_TRUECOLOR", "1", 1);
        else if (!strcmp(a, "--256"))
            setenv("PORTAL_C_256", "1", 1);
        else if (!strcmp(a, "--unlock-all"))
            g_unlock_all = true;
        else if (!strcmp(a, "--name") && i + 1 < argc)
            set_player_name(argv[++i]);
        else if (!strcmp(a, "--levels") && i + 1 < argc)
            set_levels_dir(argv[++i]);
        else if (!strcmp(a, "--play") && i + 1 < argc)
            play_file = argv[++i];
        else if (!strcmp(a, "--replay") && i + 1 < argc)
            replay_file = argv[++i];
        else if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
            usage(argv[0]);
            return 0;
        } else if (!strcmp(a, "--version")) {
            printf("portal-c %s\n", APP_VERSION);
            return 0;
        } else {
            fprintf(stderr, "unknown option: %s (try --help)\n", a);
            return 2;
        }
    }
    data_dir();
    if (term_init() < 0)
        return 1;
    pool_init(0); /* renderer worker threads, one per spare CPU core */
    if (input_start() < 0) {
        term_restore();
        fprintf(stderr, "portal-c: cannot start the input thread\n");
        return 1;
    }
    if (play_file) {
        char id[160], base[96];
        const char *slash = strrchr(play_file, '/');
        strip_ext(slash ? slash + 1 : play_file, base, sizeof base);
        snprintf(id, sizeof id, "file/%s", base);
        play_path(play_file, id, false);
    } else if (replay_file) {
        watch_replay(replay_file);
    } else {
        main_menu();
    }
    input_stop();
    term_restore();
    return 0;
}
