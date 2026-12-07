/* Co-op: the way to a server, its rooms, and a session with the partner found there. */
#include "lobby.h"
#include "level.h"
#include "library.h"
#include "match.h"
#include "net.h"
#include "play.h"
#include "records.h"
#include "ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ---- co-op through a server -----------------------------------------------------
 * Neither player listens: both connect out to a portal-server (server/), where
 * one opens a room and the other joins it.  Who opened the room is the host
 * from then on: it picks the chamber to start with and sends each level file,
 * the guest answers READY, the host says GO.  The two stay connected from
 * chamber to chamber.
 */

#define TITLE          "CO-OP ESCAPE"
#define DEFAULT_SERVER "127.0.0.1" /* offered the very first time; a server run on this machine */

static char g_server[80]; /* HOST[:PORT]: from --server, else the one typed last */

static void lobby_frame(const char *title, const char *const *lines, int n)
{
    const char *footer = NULL;
    char pad_footer[64];
    if (n && !strncmp(lines[n - 1], "Esc", 3)) {
        footer = lines[--n];
        snprintf(pad_footer, sizeof pad_footer, "Start%s", footer + 3);
        footer = ui_hint(footer, pad_footer);
        while (n && !*lines[n - 1]) n--;
    }
    ui_notice(title, lines, n, footer);
    scr_flush();
}

/* Waits until want() is true; returns 1 ok, 0 cancelled/timeout, -1 partner lost. */
static int lobby_wait(Net *n, bool (*want)(Net *), const char *title, const char *const *lines, int nl,
                      int timeout_s)
{
    time_t start = time(NULL);
    for (;;) {
        pthread_mutex_lock(&n->mu);
        bool ok = want(n), alive = n->connected && !n->peer_quit;
        pthread_mutex_unlock(&n->mu);
        if (ok)
            return 1;
        if (!alive)
            return -1;
        if (time(NULL) - start > timeout_s)
            return 0;
        lobby_frame(title, lines, nl);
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
static bool greet(Net *n)
{
    const char *title = TITLE;
    net_send_hello(n);
    const char *wl[] = { "Partner found - saying hello...", "", "Esc = cancel" };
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
            ui_message_one(TITLE, "Could not load that chamber.");
            free(text);
            break;
        }
        round++;
        net_new_round(n);
        net_send_level(n, round, i, total, ch[i].id, text, len);
        free(text);
        const char *wl[] = { "Sending the chamber to your partner...", lv->name, "Esc = cancel" };
        int r = lobby_wait(n, want_ready, TITLE, wl, 3, 20);
        if (r != 1) {
            ui_message_one(TITLE, r < 0 ? "Your partner disconnected." : "Your partner did not get ready.");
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

/* The guest's side: plays what the host sends, chamber after chamber. */
static void guest_session(Net *n)
{
    char err[160];
    Level *lv = malloc(sizeof *lv);
    while (lv) {
        const char *wl[] = { "Waiting for your partner to send the chamber...", "", "Esc = cancel" };
        int r = lobby_wait(n, want_level, TITLE, wl, 3, 30);
        if (r != 1) {
            ui_message_one(TITLE, r < 0 ? "Your partner ended the game." : "Gave up waiting for your partner.");
            break;
        }
        char id[64];
        pthread_mutex_lock(&n->mu);
        int pr = level_parse(n->level_text, n->level_len, lv, err, sizeof err);
        int index = n->level_index, total = n->level_total;
        uint8_t round = n->level_round;
        snprintf(id, sizeof id, "%s", n->level_id);
        n->level_ready = false; /* taken; the next one sets it again */
        pthread_mutex_unlock(&n->mu);
        if (pr < 0) {
            ui_message_one(TITLE, err);
            break;
        }
        net_send_ready(n);
        const char *gl[] = { "Chamber received. Waiting for your partner to start...", lv->name, "Esc = cancel" };
        r = lobby_wait(n, want_go, TITLE, gl, 3, 30);
        if (r != 1) {
            ui_message_one(TITLE, r < 0 ? "Your partner ended the game." : "Gave up waiting for your partner.");
            break;
        }
        PlayOpts o = { .lv = lv, .level_id = id, .mode = PM_COOP, .net = n, .round = &round,
                       .index = index, .total = total, .has_next = index + 1 < total };
        if (play_level(&o) != PR_NEXT)
            break;
    }
    free(lv);
    net_send_bye(n);
}

/* ---- the server ----------------------------------------------------------------- */

void lobby_set_server(const char *addr)
{
    snprintf(g_server, sizeof g_server, "%s", addr);
}

/* The address typed last is offered again, also the next time the game runs. */
static void saved_server(char *addr, size_t cap, bool save)
{
    char path[PATH_CAP + 16];
    snprintf(path, sizeof path, "%s/server", data_dir());
    if (save) {
        char line[96];
        int k = snprintf(line, sizeof line, "%s\n", addr);
        atomic_write_file(path, line, (size_t)k);
        return;
    }
    size_t len;
    char *txt = read_file(path, &len), a[80];
    if (txt && sscanf(txt, "%79s", a) == 1)
        snprintf(addr, cap, "%s", a);
    free(txt);
}

/* Connects to the server; with `ask` the player types (or confirms) its address
 * first and may try again.  False when there is no connection in the end. */
static bool reach_server(Match *m, bool ask)
{
    ui_check_keyboard(); /* before either player starts waiting on a partner */
    m->fd = -1;
    if (!g_server[0]) {
        snprintf(g_server, sizeof g_server, "%s", DEFAULT_SERVER);
        saved_server(g_server, sizeof g_server, false);
    }
    for (;;) {
        if (ask && !ui_prompt(TITLE, "Server address (name or IP; add :PORT if it is not 4620):", g_server,
                              sizeof g_server))
            return false;
        char host[80];
        snprintf(host, sizeof host, "%s", g_server);
        char *colon = strrchr(host, ':');
        int port = colon && atoi(colon + 1) > 0 ? atoi(colon + 1) : NET_DEFAULT_PORT;
        if (colon)
            *colon = '\0';
        const char *cl[] = { "Connecting to the server...", g_server };
        lobby_frame(TITLE, cl, 2);
        if (host[0] && match_open(m, host, port) == 0) {
            if (ask)
                saved_server(g_server, 0, true);
            return true;
        }
        char l1[120];
        snprintf(l1, sizeof l1, "No Portal-c server answers at %s", g_server);
        const char *el[] = { l1, host[0] ? m->err : "", "", "Is portal-server running there, and can its port be reached from here?" };
        ui_message(TITLE, el, 4);
        if (!ask)
            return false;
    }
}

/* Draws the waiting box until the server says something.
 * 1 = a message, 0 = Esc or time over, -1 = connection lost. */
static int server_wait(Match *m, const char *const *lines, int nl, int timeout_s)
{
    time_t start = time(NULL);
    for (;;) {
        int r = match_recv(m, 0);
        if (r)
            return r;
        if (timeout_s && time(NULL) - start > timeout_s)
            return 0;
        lobby_frame(TITLE, lines, nl);
        Event ev;
        if (ui_get(&ev, 30) && ev.type == EV_KEY && ev.key == K_ESC)
            return 0;
    }
}

/* Waits for the server's verdict on a room: true when the partner is there.
 * Answers to earlier questions (room lists) may still be on their way. */
static bool wait_paired(Match *m, const char *const *lines, int nl, int timeout_s, bool quiet)
{
    int r;
    do
        r = server_wait(m, lines, nl, timeout_s);
    while (r == 1 && m->type != L_PAIRED && m->type != L_ERROR);
    if (r == 1 && m->type == L_PAIRED)
        return true;
    if (r == 0) { /* gave up: the server may be about to pair us, so the connection is of no use any more */
        match_close(m);
        return false;
    }
    if (r == 1 && match_error(m) != LE_NO_ROOM)
        match_close(m);
    if (!quiet || m->fd < 0)
        ui_message_one(TITLE, m->err);
    return false;
}

/* The server has found the partner: from here on the connection is the game's. */
static void play_together(Match *m, const Chamber *ch, int total, int first)
{
    bool host = m->body[0] == 0;
    Net n;
    if (net_start(&n, match_take(m), host) < 0) {
        ui_message_one(TITLE, "Could not start the network thread.");
        return;
    }
    if (!greet(&n))
        net_send_bye(&n);
    else if (host)
        host_session(&n, ch, total, first);
    else
        guest_session(&n);
    net_close(&n);
}

static void open_room(Match *m, const Chamber *ch, int total, int first)
{
    char l1[120], l2[96];
    snprintf(l1, sizeof l1, "Server: %s", g_server);
    snprintf(l2, sizeof l2, "First chamber: %s", ch[first].name);
    const char *lines[] = { "Your room is open - waiting for a partner to join...", l1, l2, "", "Esc = close the room" };
    match_create(m, ch[first].name);
    if (wait_paired(m, lines, 5, 0, false))
        play_together(m, ch, total, first);
}

static void join_room(Match *m, uint16_t room, bool quiet)
{
    const char *lines[] = { "Joining the room...", "", "Esc = cancel" };
    match_join(m, room);
    if (wait_paired(m, lines, 3, 10, quiet))
        play_together(m, NULL, 0, 0);
}

/* The chamber a new room starts with; -1 = changed their mind. */
static void coop_chamber_card(LibraryCard *card, int i, const UiList *list, void *arg)
{
    const Chamber *ch = &((const Chamber *)arg)[i];
    snprintf(card->status, sizeof card->status, "%s", ch->custom ? "Custom co-op chamber" : "Two-player chamber");
    card->label[0] = "PLAYERS";
    snprintf(card->value[0], sizeof card->value[0], "2");
    card->label[1] = "BEST TIME";
    snprintf(card->value[1], sizeof card->value[1], "%s", list->items[i].detail);
    if (library_load_level(card, ch->path))
        snprintf(card->note, sizeof card->note, "%s", level_hint(&card->level, input_using_gamepad()));
}

static int pick_chamber(const Chamber *ch, int total)
{
    UiItem *items = calloc((size_t)total, sizeof *items);
    for (int i = 0; items && i < total; i++) {
        snprintf(items[i].label, 96, "%s", ch[i].name);
        Record r;
        if (rec_get(ch[i].id, &r) && r.best_ticks > 0) {
            char tb[16];
            fmt_time(r.best_ticks, tb, sizeof tb);
            snprintf(items[i].detail, 64, "%s", tb);
        } else {
            snprintf(items[i].detail, 64, "--:--");
        }
    }
    UiList L = { .title = "OPEN A CO-OP ROOM", .subtitle = "Starting chamber",
                 .items = items, .n = total, .footer = "Enter choose   Esc back",
                 .pad_footer = "D-pad move   A choose   Start back" };
    LibraryPage page = { .kind = LIB_COOP, .heading = "CHAMBERS", .column = "BEST TIME",
                         .inspect = coop_chamber_card, .data = (void *)ch };
    int first = items ? library_select(&L, &page) : -1;
    free(items);
    return first;
}

static int chambers_or_message(Chamber **ch)
{
    int total = coop_chambers(ch);
    if (total == 0) {
        char m[PATH_CAP + 64];
        snprintf(m, sizeof m, "No co-op chambers found in %s/coop", levels_dir());
        ui_message_one(TITLE, m);
    }
    return total;
}

/* ---- the rooms of a server -------------------------------------------------------- */

typedef struct {
    Match *m;
    MatchRoom rooms[LOBBY_MAX_ROOMS];
    UiItem items[1 + LOBBY_MAX_ROOMS];
    int n, playing;
    bool received;
    uint64_t asked;
    char sub[160];
} Rooms;

/* Before every frame of the list: take the server's answers, ask again once a second. */
static bool rooms_tick(UiList *L, void *arg)
{
    Rooms *v = arg;
    int r;
    while ((r = match_recv(v->m, 0)) == 1) {
        if (v->m->type != L_ROOMS)
            continue;
        uint16_t chosen = L->sel > 0 && L->sel <= v->n ? v->rooms[L->sel - 1].id : 0;
        int sel = chosen ? 0 : L->sel; /* a chosen room that is gone must not turn into its neighbour */
        v->n = match_rooms(v->m, v->rooms, LOBBY_MAX_ROOMS, &v->playing);
        v->received = true;
        for (int i = 0; i < v->n; i++) {
            snprintf(v->items[1 + i].label, sizeof v->items[0].label, "Join %s", v->rooms[i].name);
            snprintf(v->items[1 + i].detail, sizeof v->items[0].detail, "%s", v->rooms[i].title);
            if (chosen == v->rooms[i].id)
                sel = 1 + i;
        }
        L->n = 1 + v->n;
        L->sel = sel < L->n ? sel : 0;
        snprintf(v->sub, sizeof v->sub, "%d waiting   %d playing", v->n, v->playing);
    }
    if (r < 0)
        return false;
    if (mono_ms() - v->asked >= 1000) {
        match_list(v->m);
        v->asked = mono_ms();
    }
    return true;
}

enum { ROOMS_BACK = -1, ROOMS_LOST = -2, ROOMS_OPEN = 0, ROOMS_JOIN = 1 };

static void room_card(LibraryCard *card, int i, const UiList *list, void *arg)
{
    (void)list;
    const Rooms *v = arg;
    snprintf(card->status, sizeof card->status, "%s", i ? "Waiting for a partner" : "Host a co-op session");
    snprintf(card->feature, sizeof card->feature, "%s", i ? "1 / 2" : "2P");
    card->caption = i ? "Players in room" : "Cooperative play";
    card->label[0] = "SERVER";
    snprintf(card->value[0], sizeof card->value[0], "%s", g_server);
    card->label[1] = i ? "FIRST CHAMBER" : "OPEN ROOMS";
    if (i)
        snprintf(card->value[1], sizeof card->value[1], "%s", v->rooms[i - 1].title);
    else if (v->received)
        snprintf(card->value[1], sizeof card->value[1], "%d", v->n);
    else
        snprintf(card->value[1], sizeof card->value[1], "...");
    snprintf(card->note, sizeof card->note, "%s",
             i ? "Join this room to enter its first chamber together." : "Pick a starting chamber and wait for your partner.");
}

static int rooms_screen(Match *m, uint16_t *room)
{
    Rooms *v = calloc(1, sizeof *v);
    if (!v)
        return ROOMS_BACK;
    v->m = m;
    snprintf(v->items[0].label, sizeof v->items[0].label, "Open a room");
    snprintf(v->items[0].detail, sizeof v->items[0].detail, "Host");
    snprintf(v->sub, sizeof v->sub, "Finding rooms...");
    UiList L = { .title = TITLE, .subtitle = v->sub, .items = v->items, .n = 1,
                 .footer = "Enter choose   Esc back",
                 .pad_footer = "D-pad move   A choose   Start back",
                 .tick = rooms_tick, .tick_arg = v };
    LibraryPage page = { .kind = LIB_COOP, .heading = "ROOMS", .inspect = room_card, .data = v };
    int s = library_select(&L, &page), res = ROOMS_BACK;
    if (s < 0)
        res = m->fd < 0 ? ROOMS_LOST : ROOMS_BACK;
    else if (s == 0)
        res = ROOMS_OPEN;
    else if (s <= v->n) {
        *room = v->rooms[s - 1].id;
        res = ROOMS_JOIN;
    }
    free(v);
    return res;
}

void lobby_menu(void)
{
    Match m;
    if (!reach_server(&m, true))
        return;
    for (;;) {
        uint16_t room = 0;
        int pick = rooms_screen(&m, &room);
        if (pick == ROOMS_BACK)
            break;
        if (pick == ROOMS_LOST) {
            ui_message_one(TITLE, "Lost the connection to the server.");
        } else if (pick == ROOMS_JOIN) {
            join_room(&m, room, false);
        } else {
            Chamber *ch;
            int total = chambers_or_message(&ch), first = total ? pick_chamber(ch, total) : -1;
            if (first >= 0)
                open_room(&m, ch, total, first);
            free(ch);
        }
        /* a game uses the connection up: back to the rooms on a new one */
        if (m.fd < 0 && !reach_server(&m, false))
            break;
    }
    match_close(&m);
}

/* --host: a room on the server right away */
void lobby_host(int first)
{
    Chamber *ch;
    int total = chambers_or_message(&ch);
    Match m;
    if (total && reach_server(&m, false)) {
        open_room(&m, ch, total, first < total ? first : total - 1);
        match_close(&m);
    }
    free(ch);
}

/* --join [NAME]: the first room that waits for a partner (NAME's room), as soon as there is one */
void lobby_join(const char *who)
{
    Match m;
    if (!reach_server(&m, false))
        return;
    char l1[96], l2[120];
    if (who)
        snprintf(l1, sizeof l1, "Looking for %.40s's room...", who);
    else
        snprintf(l1, sizeof l1, "Looking for a room that waits for a partner...");
    snprintf(l2, sizeof l2, "Server: %s", g_server);
    const char *lines[] = { l1, l2, "", "Esc = cancel" };
    MatchRoom *rooms = calloc(LOBBY_MAX_ROOMS, sizeof *rooms);
    uint64_t asked = 0;
    while (rooms && m.fd >= 0) {
        if (mono_ms() - asked >= 500) {
            match_list(&m);
            asked = mono_ms();
        }
        int r = match_recv(&m, 0), playing;
        if (r < 0) {
            ui_message_one(TITLE, "Lost the connection to the server.");
            break;
        }
        if (r == 1) {
            int n = match_rooms(&m, rooms, LOBBY_MAX_ROOMS, &playing), i = 0;
            while (i < n && who && strncmp(who, rooms[i].name, NAME_CAP - 1) != 0) /* names are cut on the wire */
                i++;
            if (i < n) {
                join_room(&m, rooms[i].id, true);
                if (m.fd < 0) /* played, or gave up */
                    break;
            }
            continue; /* that room was taken in the meantime: keep looking */
        }
        lobby_frame(TITLE, lines, 4);
        Event ev;
        if (ui_get(&ev, 30) && ev.type == EV_KEY && ev.key == K_ESC)
            break;
    }
    free(rooms);
    match_close(&m);
}
