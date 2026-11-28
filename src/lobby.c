/* Co-op chamber selection, connection dialogs and session startup. */
#include "lobby.h"
#include "level.h"
#include "net.h"
#include "play.h"
#include "records.h"
#include "ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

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
        ui_message_one(title, r < 0 ? "The other player disconnected." : "The other player did not answer.");
        return false;
    }
    pthread_mutex_lock(&n->mu);
    int ver = n->peer_version;
    pthread_mutex_unlock(&n->mu);
    if (ver != NET_VERSION) {
        char m[120];
        snprintf(m, sizeof m, "The other player runs a different version of Portal-c (protocol %d, yours is %d).", ver,
                 NET_VERSION);
        ui_message_one(title, m);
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
        file_stem(e->file, base, sizeof base);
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
            ui_message_one("CO-OP", "Could not load that chamber.");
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
            ui_message_one("CO-OP", r < 0 ? "Your partner disconnected." : "Your partner did not get ready.");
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

void lobby_host(int first, int port)
{
    Chamber *ch;
    int total = coop_chambers(&ch);
    char portbuf[8], err[160];
    if (total == 0) {
        char m[PATH_CAP + 64];
        snprintf(m, sizeof m, "No co-op chambers found in %s/coop", levels_dir());
        ui_message_one("CO-OP", m);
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
        ui_message_one("CO-OP", err);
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

void lobby_join(const char *addr)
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
        ui_message_one("JOIN A CO-OP GAME", err);
        return;
    }
    Net n;
    if (net_start(&n, fd, false) < 0) {
        ui_message_one("JOIN A CO-OP GAME", "Could not start the network thread.");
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
            ui_message_one("JOIN A CO-OP GAME", r < 0 ? "The host ended the game." : "Gave up waiting for the host.");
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
            ui_message_one("JOIN A CO-OP GAME", err);
            break;
        }
        net_send_ready(&n);
        const char *gl[] = { "Chamber received. Waiting for the host to start...", lv->name, "Esc = cancel" };
        r = lobby_wait(&n, want_go, "JOIN A CO-OP GAME", gl, 3, 30);
        if (r != 1) {
            ui_message_one("JOIN A CO-OP GAME", r < 0 ? "The host ended the game." : "Gave up waiting for the host.");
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

void lobby_menu(void)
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
            lobby_host(-1, 0);
        else
            lobby_join(NULL);
    }
}
