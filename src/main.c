/*
 * main.c - command line, main menu and the menu screens that glue the
 * subsystems together (campaign, custom levels, co-op lobby, replays, records).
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
        char (*ids)[96] = calloc((size_t)n, sizeof *ids);
        UiItem *items = calloc((size_t)n, sizeof *items);
        bool prev_clear = true;
        int cleared = 0;
        for (int i = 0; ids && items && i < n; i++) {
            char base[96];
            strip_ext(ents[i].file, base, sizeof base);
            snprintf(ids[i], sizeof ids[i], "campaign/%s", base);
            Record r;
            bool clr = rec_get(ids[i], &r) && r.best_ticks > 0;
            snprintf(items[i].label, 96, "%2d  %s", i + 1, ents[i].name);
            if (clr) {
                char tb[16];
                fmt_time(r.best_ticks, tb, sizeof tb);
                Level tmp;
                char e[8];
                int par = level_load(ents[i].path, &tmp, e, sizeof e) == 0 ? tmp.par : 0;
                snprintf(items[i].detail, 64, "best %s %s", tb, r.best_ticks <= (uint32_t)par * TICK_HZ ? "*" : " ");
                cleared++;
            } else {
                snprintf(items[i].detail, 64, "--:--  ");
            }
            items[i].locked = !g_unlock_all && !prev_clear;
            prev_clear = clr;
        }
        char sub[96];
        snprintf(sub, sizeof sub, "%d / %d chambers cleared   ( * = under par )", cleared, n);
        UiList L = { .title = "CAMPAIGN", .subtitle = sub, .items = items,
                     .n = n, .sel = sel,
                     .footer = "Enter play   Esc back   (a level unlocks when the previous one is cleared)" };
        int s = (items && ids) ? ui_list(&L) : -1;
        sel = s >= 0 ? s : sel;
        if (s >= 0 && items[s].locked) {
            msg1("LOCKED", "Clear the previous chamber first.");
        } else if (s >= 0) {
            for (int i = s; i < n; i++) {
                PlayResult r = play_path(ents[i].path, ids[i], i + 1 < n);
                if (r != PR_NEXT)
                    break;
                sel = i + 1;
            }
        }
        free(ids);
        free(items);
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
        UiItem *items = calloc((size_t)total, sizeof *items);
        if (!items) {
            free(ents);
            return;
        }
        snprintf(items[0].label, 96, "+ Create a new level");
        for (int i = 0; i < n; i++) {
            struct tm tm;
            localtime_r(&ents[i].mtime, &tm);
            char when[32];
            strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tm);
            snprintf(items[i + 1].label, 96, "%s", ents[i].name);
            snprintf(items[i + 1].detail, 64, "%-18.18s %5ldB  %s", ents[i].file, ents[i].size, when);
        }
        char sub[PATH_CAP + 16];
        snprintf(sub, sizeof sub, "stored in %s", custom_dir());
        UiList L = { .title = "CUSTOM LEVELS & EDITOR", .subtitle = sub, .items = items,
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
        free(items), free(ents);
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
        UiItem *items = calloc((size_t)n + 1, sizeof *items);
        for (int i = 0; items && i < n; i++) {
            Replay rp;
            if (rp_open(files[i].path, &rp) == 0) {
                char tb[16];
                fmt_time(rp.hdr->total_ticks, tb, sizeof tb);
                const char *kind = strncmp(files[i].file, "best-", 5) == 0 ? "best"
                                   : strcmp(files[i].file, "last.rpl") == 0 ? "last"
                                                                            : "file";
                snprintf(items[i].label, 128, "[%s] %s", kind, rp.hdr->level_id);
                snprintf(items[i].detail, 96, "%s by %.16s", tb, rp.hdr->player);
                rp_close(&rp);
            } else {
                snprintf(items[i].label, 128, "%s", files[i].file);
                snprintf(items[i].detail, 96, "damaged");
            }
        }
        UiList L = { .title = "REPLAYS", .subtitle = "[best] = personal best per level,  [last] = most recent clear",
                     .items = items, .n = n, .sel = sel, .keys = "d",
                     .footer = "Enter watch   D delete   Esc back      (while watching: +/- speed, Space pause)" };
        int s = items ? ui_list(&L) : -1;
        if (s >= 0) {
            sel = s;
            if (L.key == 'd') {
                if (ui_confirm("DELETE", "Delete this replay?"))
                    unlink(files[s].path);
            } else {
                watch_replay(files[s].path);
            }
        }
        free(items), free(files);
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
    UiItem *items = calloc((size_t)n + 1, sizeof *items);
    for (int i = 0; items && i < n; i++) {
        snprintf(items[i].label, 80, "%s", recs[i].id);
        if (recs[i].best_ticks) {
            char tb[16], when[16];
            time_t t = (time_t)recs[i].when;
            struct tm tm;
            localtime_r(&t, &tm);
            strftime(when, sizeof when, "%m-%d", &tm);
            fmt_time(recs[i].best_ticks, tb, sizeof tb);
            snprintf(items[i].detail, 96, "%s  %-10.10s %2u shots %u/%u clears  %s", tb, recs[i].player,
                     recs[i].best_shots, recs[i].clears, recs[i].attempts, when);
        } else {
            snprintf(items[i].detail, 96, "not cleared yet   0/%u", recs[i].attempts);
        }
    }
    UiList L = { .title = "RECORDS", .subtitle = "best time, holder, shots and clears/attempts per level",
                 .items = items, .n = n, .footer = "Esc back" };
    if (items)
        ui_list(&L);
    free(items), free(recs);
}

/* ---- co-op over the network ---------------------------------------------------
 * The host picks the chamber to start with and listens; the guest connects.
 * From then on the two stay connected from chamber to chamber: the host sends
 * each level file, the guest answers READY, the host says GO.
 */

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

/* Waits until want() is true; returns 1 ok, 0 cancelled/timeout, -1 partner lost. */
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

static bool want_hello(Net *n) { return n->got_hello; }
static bool want_ready(Net *n) { return n->peer_ready; }
static bool want_level(Net *n) { return n->level_ready; }
static bool want_go(Net *n) { return n->go; }

/* Both sides say hello first; two different versions would not understand each other. */
static bool greet(Net *n, const char *title)
{
    net_send_hello(n);
    const char *wl[] = { "Connected - saying hello...", "", "Esc = cancel" };
    int r = lobby_wait(n, want_hello, title, wl, 3, 10);
    if (r != 1) {
        msg1(title, r < 0 ? "The other player disconnected." : "The other player did not answer.");
        return false;
    }
    pthread_mutex_lock(&n->mu);
    int ver = n->peer_version;
    pthread_mutex_unlock(&n->mu);
    if (ver != NET_VERSION) {
        char m[120];
        snprintf(m, sizeof m, "The other player runs a different version of Portal-c (protocol %d, yours is %d).", ver,
                 NET_VERSION);
        msg1(title, m);
        return false;
    }
    return true;
}

typedef struct {
    char path[PATH_CAP];
    char id[96];
    char name[64];
    bool custom;
} Chamber;

/* The co-op chambers that come with the game (levels/coop), followed by the
 * player's own levels that have a start for a second player. */
static int coop_chambers(Chamber **out)
{
    char dir[PATH_CAP + 8];
    snprintf(dir, sizeof dir, "%s/coop", levels_dir());
    LevelEntry *a, *b;
    int na = level_list(dir, &a), nb = level_list(custom_dir(), &b), n = 0;
    Chamber *ch = calloc((size_t)(na + nb) + 1, sizeof *ch);
    for (int i = 0; ch && i < na + nb; i++) {
        const LevelEntry *e = i < na ? &a[i] : &b[i - na];
        if (!e->valid || (i >= na && !e->two))
            continue;
        char base[96];
        strip_ext(e->file, base, sizeof base);
        snprintf(ch[n].path, sizeof ch[n].path, "%s", e->path);
        snprintf(ch[n].id, sizeof ch[n].id, "%s/%.80s", i < na ? "coop" : "coop-custom", base);
        snprintf(ch[n].name, sizeof ch[n].name, "%s", e->name);
        ch[n].custom = i >= na;
        n++;
    }
    free(a), free(b);
    *out = ch;
    return ch ? n : 0;
}

/* Plays the chambers from `first` on with the connected guest. */
static void host_session(Net *n, const Chamber *ch, int total, int first)
{
    uint8_t round = 0;
    Level *lv = malloc(sizeof *lv);
    for (int i = first; lv && i < total; i++) {
        size_t len;
        char err[160];
        char *text = read_file(ch[i].path, &len);
        if (!text || level_parse(text, len, lv, err, sizeof err) < 0) {
            msg1("CO-OP", "Could not load that chamber.");
            free(text);
            break;
        }
        round++;
        net_new_round(n);
        net_send_level(n, round, i, total, ch[i].id, text, len);
        free(text);
        const char *wl[] = { "Sending the chamber to your partner...", lv->name, "Esc = cancel" };
        int r = lobby_wait(n, want_ready, "CO-OP", wl, 3, 20);
        if (r != 1) {
            msg1("CO-OP", r < 0 ? "Your partner disconnected." : "Your partner did not get ready.");
            break;
        }
        net_send_go(n);
        PlayOpts o = { .lv = lv, .level_id = ch[i].id, .mode = PM_COOP, .net = n, .round = &round,
                       .index = i, .total = total, .has_next = i + 1 < total };
        if (play_level(&o) != PR_NEXT)
            break;
    }
    free(lv);
    net_send_bye(n);
}

static void host_coop(int first, int port)
{
    Chamber *ch;
    int total = coop_chambers(&ch);
    char portbuf[8], err[160];
    if (total == 0) {
        char m[PATH_CAP + 64];
        snprintf(m, sizeof m, "No co-op chambers found in %s/coop", levels_dir());
        msg1("CO-OP", m);
        free(ch);
        return;
    }
    if (first < 0) { /* from the menu: ask */
        UiItem *items = calloc((size_t)total, sizeof *items);
        for (int i = 0; items && i < total; i++) {
            snprintf(items[i].label, 96, "%2d  %s", i + 1, ch[i].name);
            Record r;
            if (rec_get(ch[i].id, &r) && r.best_ticks > 0) {
                char tb[16];
                fmt_time(r.best_ticks, tb, sizeof tb);
                snprintf(items[i].detail, 64, "%s best %s", ch[i].custom ? "custom " : "", tb);
            } else {
                snprintf(items[i].detail, 64, "%s", ch[i].custom ? "custom" : "--:--");
            }
        }
        UiList L = { .title = "HOST A CO-OP GAME", .subtitle = "pick the chamber to start with - the next ones follow",
                     .items = items, .n = total, .footer = "Enter choose   Esc back" };
        first = items ? ui_list(&L) : -1;
        free(items);
        snprintf(portbuf, sizeof portbuf, "%d", NET_DEFAULT_PORT);
        if (first < 0 || !ui_prompt("HOST A CO-OP GAME", "TCP port to listen on:", portbuf, sizeof portbuf)) {
            free(ch);
            return;
        }
        port = atoi(portbuf);
    }
    if (first >= total)
        first = total - 1;
    int lfd = net_listen(port, err, sizeof err);
    if (lfd < 0) {
        msg1("CO-OP", err);
        free(ch);
        return;
    }
    char addrs[128], l1[160], l2[96];
    net_local_addrs(addrs, sizeof addrs);
    snprintf(l1, sizeof l1, "Your address: %s   port %d", addrs, port);
    snprintf(l2, sizeof l2, "First chamber: %s", ch[first].name);
    const char *lines[] = { "Waiting for your partner to join...", l1, l2, "", "Esc = cancel" };
    int fd = -1;
    for (int anim = 0; fd < 0; anim++) {
        lobby_frame("HOST A CO-OP GAME", lines, 5, anim);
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
            if (greet(&n, "HOST A CO-OP GAME"))
                host_session(&n, ch, total, first);
            else
                net_send_bye(&n);
            net_close(&n);
        }
    }
    free(ch);
}

/* The address typed last is offered again, also the next time the game runs. */
static void last_host(char *host, size_t hcap, char *port, size_t pcap, bool save)
{
    char path[PATH_CAP + 16];
    snprintf(path, sizeof path, "%s/coop-host", data_dir());
    if (save) {
        char line[96];
        int k = snprintf(line, sizeof line, "%s %s\n", host, port);
        atomic_write_file(path, line, (size_t)k);
        return;
    }
    size_t len;
    char *txt = read_file(path, &len), h[64], p[8];
    if (txt && sscanf(txt, "%63s %7s", h, p) == 2) {
        snprintf(host, hcap, "%s", h);
        snprintf(port, pcap, "%s", p);
    }
    free(txt);
}

static void join_coop(const char *addr)
{
    char host[64] = "127.0.0.1", portbuf[8], err[160];
    snprintf(portbuf, sizeof portbuf, "%d", NET_DEFAULT_PORT);
    if (addr) { /* --join HOST[:PORT] */
        snprintf(host, sizeof host, "%s", addr);
        char *colon = strrchr(host, ':');
        if (colon) {
            *colon = '\0';
            snprintf(portbuf, sizeof portbuf, "%s", colon + 1);
        }
    } else {
        last_host(host, sizeof host, portbuf, sizeof portbuf, false);
        if (!ui_prompt("JOIN A CO-OP GAME", "Host address (IP or name):", host, sizeof host))
            return;
        if (!ui_prompt("JOIN A CO-OP GAME", "Port:", portbuf, sizeof portbuf))
            return;
    }
    const char *cl[] = { "Connecting...", host };
    lobby_frame("JOIN A CO-OP GAME", cl, 2, 0);
    int fd = net_connect(host, atoi(portbuf), 5000, err, sizeof err);
    if (fd < 0) {
        msg1("JOIN A CO-OP GAME", err);
        return;
    }
    Net n;
    if (net_start(&n, fd, false) < 0) {
        msg1("JOIN A CO-OP GAME", "Could not start the network thread.");
        return;
    }
    if (!addr)
        last_host(host, sizeof host, portbuf, sizeof portbuf, true);
    Level *lv = malloc(sizeof *lv);
    bool ok = lv && greet(&n, "JOIN A CO-OP GAME");
    while (ok) {
        const char *wl[] = { "Waiting for the host to send the chamber...", "", "Esc = cancel" };
        int r = lobby_wait(&n, want_level, "JOIN A CO-OP GAME", wl, 3, 30);
        if (r != 1) {
            msg1("JOIN A CO-OP GAME", r < 0 ? "The host ended the game." : "Gave up waiting for the host.");
            break;
        }
        char id[64];
        pthread_mutex_lock(&n.mu);
        int pr = level_parse(n.level_text, n.level_len, lv, err, sizeof err);
        int index = n.level_index, total = n.level_total;
        uint8_t round = n.level_round;
        snprintf(id, sizeof id, "%s", n.level_id);
        n.level_ready = false; /* taken; the next one sets it again */
        pthread_mutex_unlock(&n.mu);
        if (pr < 0) {
            msg1("JOIN A CO-OP GAME", err);
            break;
        }
        net_send_ready(&n);
        const char *gl[] = { "Chamber received. Waiting for the host to start...", lv->name, "Esc = cancel" };
        r = lobby_wait(&n, want_go, "JOIN A CO-OP GAME", gl, 3, 30);
        if (r != 1) {
            msg1("JOIN A CO-OP GAME", r < 0 ? "The host ended the game." : "Gave up waiting for the host.");
            break;
        }
        PlayOpts o = { .lv = lv, .level_id = id, .mode = PM_COOP, .net = &n, .round = &round,
                       .index = index, .total = total, .has_next = index + 1 < total };
        if (play_level(&o) != PR_NEXT)
            break;
    }
    free(lv);
    net_send_bye(&n);
    net_close(&n);
}

static void coop_menu(void)
{
    static const UiItem items[] = {
        { "Host a game", "choose the chamber, wait for your partner", false },
        { "Join a game", "connect to the host's IP address", false },
    };
    UiList L = { .title = "CO-OP ESCAPE", .subtitle = "two players, one way out: shared rifts, cubes, buttons and doors (TCP)",
                 .items = items, .n = 2 };
    for (;;) {
        int s = ui_list(&L);
        if (s < 0)
            return;
        if (s == 0)
            host_coop(-1, 0);
        else
            join_coop(NULL);
    }
}

/* ---- main menu --------------------------------------------------------------- */

static void main_menu(void)
{
    static const UiItem items[] = {
        { "Campaign", "the chambers, in order", false },
        { "Custom levels & editor", "build, save, test, share", false },
        { "Co-op escape", "two players, one way out (TCP)", false },
        { "Replays", "watch recorded runs", false },
        { "Records", "best times", false },
        { "How to play", "controls and rules", false },
        { "Quit", "", false },
    };
    UiList L = { .items = items, .n = 7 };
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
        case 2: coop_menu(); break;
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
           "  --name NAME      player name used for records and co-op\n"
           "  --host [PORT]    host a co-op game right away (first chamber, port 4620)\n"
           "  --chamber N      with --host: the chamber to start with\n"
           "  --join HOST[:PORT]  join a co-op game right away\n"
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
    const char *play_file = NULL, *replay_file = NULL, *join_addr = NULL;
    int host_port = 0, host_first = 0;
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
        else if (!strcmp(a, "--host"))
            host_port = i + 1 < argc && atoi(argv[i + 1]) > 0 ? atoi(argv[++i]) : NET_DEFAULT_PORT;
        else if (!strcmp(a, "--chamber") && i + 1 < argc)
            host_first = atoi(argv[++i]) > 0 ? atoi(argv[i]) - 1 : 0;
        else if (!strcmp(a, "--join") && i + 1 < argc)
            join_addr = argv[++i];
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
    } else if (host_port) {
        host_coop(host_first, host_port);
    } else if (join_addr) {
        join_coop(join_addr);
    } else {
        main_menu();
    }
    input_stop();
    term_restore();
    return 0;
}
