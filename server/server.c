/*
 * server.c - portal-server: where two players of Portal-c find each other.
 *
 * The game itself runs on each player's own machine.  For co-op both games
 * connect out to this program, so neither of them has to be reachable from
 * the internet.  The server keeps the rooms that wait for a second player
 * and, once a room is full, carries every byte one game sends to the other
 * (common/proto.h).  It does not look inside and simulates nothing, so a
 * small machine can serve many pairs.
 *
 * One thread, non-blocking sockets, epoll.  Every connection has an output
 * buffer of OUT_CAP bytes.  While a player's buffer is full the server does
 * not read from the partner: the partner's own socket fills up and its game
 * leaves snapshots out (client/net.c), instead of a queue growing here.
 *
 * Nobody can hold the server up: a connection that does not take what waits
 * for it within STALL seconds is dropped, a new one has to say hello in time,
 * and one address gets only so many connections.
 *
 * System calls: socket, setsockopt, bind, listen, accept4, epoll_create1,
 *               epoll_ctl, epoll_wait, recv, send, close, sigaction,
 *               clock_gettime, getifaddrs, getrlimit
 */
#include "proto.h"
#include "version.h"

#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define OUT_CAP    65536 /* bytes that may wait here for one player */
#define LOBBY_MSG  64    /* the longest payload a game sends to the server itself */
#define CHUNK      16384 /* carried from one player to the other per read */
#define MAX_EVENTS 64

enum { ST_HELLO, ST_LOBBY, ST_WAITING, ST_PAIRED };

typedef struct Conn {
    int fd;          /* -1: closed; the struct is freed at the end of the event round */
    int state;
    uint32_t events; /* what epoll watches on fd */
    bool closing;    /* nothing more is read; closed as soon as `out` is sent */
    time_t born;     /* when it connected */
    time_t moved;    /* when `out` last got shorter, or stopped being empty */
    uint32_t ip;
    uint16_t game, room;
    char name[NAME_CAP], title[TITLE_CAP], addr[INET_ADDRSTRLEN];
    struct Conn *peer;
    uint8_t in[MSG_HDR + LOBBY_MSG]; /* the lobby message being received */
    size_t nin;
    uint8_t *out; /* OUT_CAP bytes, allocated when first needed */
    size_t out_off, nout;
    struct Conn *next;
} Conn;

static Conn *g_conns, **g_tail = &g_conns; /* oldest first: who waits longest is listed first */
static int g_ep = -1, g_nconn, g_ndead, g_online, g_playing;
static int g_max = 256, g_per_addr = 64, g_hello_timeout = 10, g_stall = 30;
static uint16_t g_last_room;
static bool g_quiet;
static volatile sig_atomic_t g_stop;

static time_t mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

static void say(const char *fmt, ...)
{
    if (g_quiet)
        return;
    char stamp[32];
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(stamp, sizeof stamp, "%m-%d %H:%M:%S", &tm);
    printf("%s  ", stamp);
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
}

/* ---- connections ---------------------------------------------------------- */

/* A connection is read while there is something to do with what it says: a
 * lobby message, or a partner with room for it. */
static void rewatch(Conn *c)
{
    if (c->fd < 0)
        return;
    uint32_t ev = c->nout ? EPOLLOUT : 0;
    if (!c->closing && (c->state != ST_PAIRED || (c->peer && c->peer->nout < OUT_CAP)))
        ev |= EPOLLIN;
    if (ev == c->events)
        return;
    struct epoll_event e = { .events = ev, .data.ptr = c };
    epoll_ctl(g_ep, EPOLL_CTL_MOD, c->fd, &e);
    c->events = ev;
}

static void conn_close(Conn *c)
{
    if (c->fd < 0)
        return;
    epoll_ctl(g_ep, EPOLL_CTL_DEL, c->fd, NULL);
    close(c->fd);
    c->fd = -1;
    free(c->out);
    c->out = NULL;
    c->nout = 0;
    g_nconn--;
    g_ndead++;
    if (c->state != ST_HELLO)
        g_online--;
    if (c->state == ST_WAITING)
        say("room %u closed: %s left", c->room, c->name);
    Conn *p = c->peer;
    c->peer = NULL;
    if (p) { /* the game is over for the partner too, after what is still on its way */
        g_playing--;
        say("game over: %s left %s", c->name, p->name);
        p->peer = NULL;
        if (p->nout) {
            p->closing = true;
            rewatch(p);
        } else {
            conn_close(p);
        }
    }
}

/* Sends what waits in the buffer, as far as the socket takes it. */
static void flush(Conn *c)
{
    while (c->fd >= 0 && c->nout) {
        ssize_t k = send(c->fd, c->out + c->out_off, c->nout, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (k < 0) {
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                conn_close(c);
            break;
        }
        c->out_off += (size_t)k;
        c->nout -= (size_t)k;
        if (k > 0)
            c->moved = mono_s();
    }
    if (c->fd < 0)
        return;
    if (!c->nout) {
        c->out_off = 0;
        if (c->closing) {
            conn_close(c);
            return;
        }
    }
    rewatch(c);
    if (c->peer)
        rewatch(c->peer); /* there may be room for the partner's bytes again */
}

/* Appends to the buffer; the caller has checked that it fits. */
static bool out_add(Conn *c, const void *data, size_t len)
{
    if (c->fd < 0 || len > OUT_CAP - c->nout)
        return false;
    if (!c->out && !(c->out = malloc(OUT_CAP))) {
        conn_close(c);
        return false;
    }
    if (c->out_off && c->out_off + c->nout + len > OUT_CAP) {
        memmove(c->out, c->out + c->out_off, c->nout);
        c->out_off = 0;
    }
    if (!c->nout)
        c->moved = mono_s();
    memcpy(c->out + c->out_off + c->nout, data, len);
    c->nout += len;
    return true;
}

/* A whole message or none.  Who has let OUT_CAP of the server's answers pile
 * up unread is not playing, and is dropped. */
static void send_msg(Conn *c, int type, const uint8_t *payload, size_t len)
{
    uint8_t hdr[MSG_HDR] = { (uint8_t)type, 0, 0, 0 };
    put16(hdr + 2, (uint16_t)len);
    if (c->fd < 0)
        return;
    if (MSG_HDR + len > OUT_CAP - c->nout) {
        conn_close(c);
        return;
    }
    if (out_add(c, hdr, MSG_HDR) && (!len || out_add(c, payload, len)))
        flush(c);
}

static void send_error(Conn *c, int code, const char *text, bool fatal)
{
    uint8_t b[1 + 96];
    b[0] = (uint8_t)code;
    size_t n = strlen(text) < 96 ? strlen(text) : 96;
    memcpy(b + 1, text, n);
    if (fatal)
        c->closing = true;
    send_msg(c, L_ERROR, b, 1 + n);
}

/* ---- the lobby ------------------------------------------------------------ */

/* Text from the wire: always terminated, no control characters. */
static void take_text(char *dst, size_t cap, const uint8_t *src, const char *fallback)
{
    size_t n = 0;
    for (; n + 1 < cap && src[n]; n++)
        dst[n] = src[n] < 32 || src[n] == 127 ? '?' : (char)src[n];
    dst[n] = '\0';
    if (!n)
        snprintf(dst, cap, "%s", fallback);
}

static uint16_t new_room(void)
{
    for (;;) {
        if (++g_last_room == 0)
            g_last_room = 1;
        bool taken = false;
        for (Conn *c = g_conns; c && !taken; c = c->next)
            taken = c->fd >= 0 && c->state == ST_WAITING && c->room == g_last_room;
        if (!taken)
            return g_last_room;
    }
}

static void send_rooms(Conn *to)
{
    uint8_t b[4 + LOBBY_MAX_ROOMS * ROOM_WIRE];
    int n = 0;
    memset(b, 0, sizeof b);
    for (Conn *c = g_conns; c && n < LOBBY_MAX_ROOMS; c = c->next) {
        if (c->fd < 0 || c->state != ST_WAITING || c->game != to->game)
            continue;
        uint8_t *r = b + 4 + n * ROOM_WIRE;
        put16(r, c->room);
        memcpy(r + 2, c->name, NAME_CAP);
        memcpy(r + 2 + NAME_CAP, c->title, TITLE_CAP);
        n++;
    }
    put16(b, (uint16_t)g_playing);
    b[2] = (uint8_t)n;
    send_msg(to, L_ROOMS, b, 4 + (size_t)n * ROOM_WIRE);
}

static void send_paired(Conn *to, int role, const Conn *partner)
{
    uint8_t b[2 + NAME_CAP] = { (uint8_t)role, 0 };
    memcpy(b + 2, partner->name, NAME_CAP);
    send_msg(to, L_PAIRED, b, sizeof b);
}

static void join_room(Conn *c, uint16_t room)
{
    Conn *owner = NULL;
    for (Conn *o = g_conns; o && !owner; o = o->next)
        if (o->fd >= 0 && o->state == ST_WAITING && o->room == room && o->game == c->game)
            owner = o;
    if (!owner) {
        send_error(c, LE_NO_ROOM, "That room is gone.", false);
        return;
    }
    owner->state = c->state = ST_PAIRED;
    owner->peer = c;
    c->peer = owner;
    g_playing++;
    say("room %u: %s and %s play \"%s\"  (%d playing)", room, owner->name, c->name, owner->title, g_playing);
    send_paired(owner, 0, c);
    if (c->fd >= 0)
        send_paired(c, 1, owner);
}

static void lobby_message(Conn *c, int type, const uint8_t *p, size_t len)
{
    if (c->state == ST_HELLO && type == L_HELLO && len >= 4 + NAME_CAP) {
        take_text(c->name, sizeof c->name, p + 4, "player");
        c->game = get16(p + 2);
        if (p[0] != LOBBY_VERSION) {
            char m[96];
            snprintf(m, sizeof m, "This server is for another release of the game (lobby protocol %d, yours is %d).",
                     LOBBY_VERSION, p[0]);
            say("%s (%s) refused: lobby protocol %d", c->name, c->addr, p[0]);
            send_error(c, LE_VERSION, m, true);
            return;
        }
        c->state = ST_LOBBY;
        g_online++;
        say("%s joined from %s  (%d online)", c->name, c->addr, g_online);
        uint8_t b[4] = { LOBBY_VERSION, 0, 0, 0 };
        put16(b + 2, (uint16_t)g_online);
        send_msg(c, L_WELCOME, b, sizeof b);
    } else if (c->state == ST_LOBBY && type == L_LIST) {
        send_rooms(c);
    } else if (c->state == ST_LOBBY && type == L_CREATE && len >= TITLE_CAP) {
        take_text(c->title, sizeof c->title, p, "co-op");
        c->room = new_room();
        c->state = ST_WAITING;
        say("room %u opened by %s: \"%s\"", c->room, c->name, c->title);
        uint8_t b[2];
        put16(b, c->room);
        send_msg(c, L_CREATED, b, sizeof b);
    } else if (c->state == ST_LOBBY && type == L_JOIN && len >= 2) {
        join_room(c, get16(p));
    } else {
        send_error(c, LE_PROTOCOL, "The server did not understand that.", true);
    }
}

/* One lobby message at most per call, and never a byte beyond it: what follows
 * the message that fills a room already belongs to the partner. */
static void lobby_read(Conn *c)
{
    size_t want = c->nin < MSG_HDR ? MSG_HDR - c->nin : MSG_HDR + get16(c->in + 2) - c->nin;
    ssize_t k = recv(c->fd, c->in + c->nin, want, 0);
    if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        return;
    if (k <= 0 || c->state == ST_WAITING) { /* gone - or talking in a room nobody else is in yet */
        conn_close(c);
        return;
    }
    c->nin += (size_t)k;
    if (c->nin < MSG_HDR)
        return;
    size_t len = get16(c->in + 2);
    if (len > LOBBY_MSG) {
        conn_close(c); /* not a game */
        return;
    }
    if (c->nin == MSG_HDR + len) {
        c->nin = 0;
        lobby_message(c, c->in[0], c->in + MSG_HDR, len);
    }
}

/* ---- a game in progress --------------------------------------------------- */

static void carry(Conn *c)
{
    Conn *d = c->peer;
    size_t room = d ? OUT_CAP - d->nout : 0;
    if (!room) { /* nowhere to put it right now */
        rewatch(c);
        return;
    }
    uint8_t buf[CHUNK];
    ssize_t k = recv(c->fd, buf, room < CHUNK ? room : CHUNK, 0);
    if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        return;
    if (k <= 0) {
        conn_close(c);
        return;
    }
    size_t done = 0;
    if (!d->nout) { /* the usual case: straight on, no copy */
        ssize_t s = send(d->fd, buf, (size_t)k, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (s < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            conn_close(d);
            return;
        }
        done = s > 0 ? (size_t)s : 0;
    }
    if (done < (size_t)k)
        out_add(d, buf + done, (size_t)k - done);
    rewatch(d);
    rewatch(c);
}

/* ---- sockets -------------------------------------------------------------- */

static void tune_socket(int fd)
{
    int one = 1, idle = 30, every = 10, tries = 3;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    /* a player whose machine vanished without a word is noticed within a minute */
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof idle);
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &every, sizeof every);
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &tries, sizeof tries);
}

/* Tells a connection we cannot take why, and closes it. */
static void refuse(int fd, const char *why)
{
    uint8_t m[MSG_HDR + 1 + 96] = { L_ERROR, 0, 0, 0, LE_FULL };
    size_t n = strlen(why) < 96 ? strlen(why) : 96;
    put16(m + 2, (uint16_t)(1 + n));
    memcpy(m + MSG_HDR + 1, why, n);
    send(fd, m, MSG_HDR + 1 + n, MSG_NOSIGNAL | MSG_DONTWAIT);
    close(fd);
}

static void accept_all(int lfd)
{
    for (;;) {
        struct sockaddr_in a;
        socklen_t al = sizeof a;
        int fd = accept4(lfd, (struct sockaddr *)&a, &al, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
        tune_socket(fd);
        int same = 0; /* one machine (or one careless script) must not fill the server */
        for (Conn *o = g_conns; o; o = o->next)
            same += o->fd >= 0 && o->ip == a.sin_addr.s_addr;
        if (g_nconn >= g_max || same >= g_per_addr) {
            refuse(fd, g_nconn >= g_max ? "The server is full. Try again in a while."
                                        : "Too many connections from your address.");
            continue;
        }
        Conn *c = calloc(1, sizeof *c);
        struct epoll_event e = { .events = EPOLLIN, .data.ptr = c };
        if (!c || epoll_ctl(g_ep, EPOLL_CTL_ADD, fd, &e) < 0) {
            refuse(fd, "The server is out of memory.");
            free(c);
            continue;
        }
        c->fd = fd;
        c->events = EPOLLIN;
        c->born = c->moved = mono_s();
        c->ip = a.sin_addr.s_addr;
        inet_ntop(AF_INET, &a.sin_addr, c->addr, sizeof c->addr);
        *g_tail = c;
        g_tail = &c->next;
        g_nconn++;
    }
}

/* Drops who connected but stays silent and who does not take what waits for
 * them, then frees what was closed in this round. */
static void sweep(void)
{
    time_t now = mono_s();
    for (Conn *c = g_conns; c; c = c->next) {
        if (c->fd < 0)
            continue;
        if ((c->state == ST_HELLO && now - c->born > g_hello_timeout) || (c->nout && now - c->moved > g_stall))
            conn_close(c);
    }
    if (!g_ndead)
        return;
    g_tail = &g_conns;
    while (*g_tail) {
        Conn *c = *g_tail;
        if (c->fd < 0) {
            *g_tail = c->next;
            free(c);
        } else {
            g_tail = &c->next;
        }
    }
    g_ndead = 0;
}

static int listen_on(int port)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        perror("portal-server: socket");
        return -1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 64) < 0) {
        fprintf(stderr, "portal-server: port %d: %s\n", port, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

/* The addresses of this machine a player could type in. */
static void local_addrs(char *out, size_t cap)
{
    out[0] = '\0';
    struct ifaddrs *ifs = NULL;
    if (getifaddrs(&ifs) == 0) {
        size_t used = 0;
        for (struct ifaddrs *i = ifs; i; i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET)
                continue;
            /* docker / virtual bridges only confuse people */
            if (strncmp(i->ifa_name, "docker", 6) == 0 || strncmp(i->ifa_name, "br-", 3) == 0 ||
                strncmp(i->ifa_name, "veth", 4) == 0 || strncmp(i->ifa_name, "virbr", 5) == 0)
                continue;
            char ip[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, ip, sizeof ip);
            if (strncmp(ip, "127.", 4) == 0)
                continue;
            int k = snprintf(out + used, cap - used, "%s%s", used ? "  " : "", ip);
            if (k < 0 || (size_t)k >= cap - used) {
                out[used] = '\0';
                break;
            }
            used += (size_t)k;
        }
        freeifaddrs(ifs);
    }
    if (!out[0])
        snprintf(out, cap, "127.0.0.1");
}

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void usage(const char *argv0)
{
    printf("portal-server %s - where two players of Portal-c find each other for co-op\n\n"
           "usage: %s [options]\n"
           "  --port N           TCP port to listen on (default %d)\n"
           "  --max N            connections at the same time (default %d)\n"
           "  --per-address N    ... of them from one address (default %d)\n"
           "  --hello-timeout S  seconds a new connection may stay silent (default %d)\n"
           "  --stall-timeout S  seconds a player may leave what was sent to them unread (default %d)\n"
           "  --quiet            do not print who comes and goes\n"
           "  --help             this text\n\n"
           "Players start the game with  portal-c --server THIS_MACHINE[:PORT]  or type the\n"
           "address in its co-op menu.  The port has to be reachable from where they are.\n",
           APP_VERSION, argv0, NET_DEFAULT_PORT, g_max, g_per_addr, g_hello_timeout, g_stall);
}

int main(int argc, char **argv)
{
    int port = NET_DEFAULT_PORT;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        int v = i + 1 < argc ? atoi(argv[i + 1]) : 0;
        if (!strcmp(a, "--port") && v > 0 && v < 65536)
            port = v, i++;
        else if (!strcmp(a, "--max") && v > 0)
            g_max = v, i++;
        else if (!strcmp(a, "--per-address") && v > 0)
            g_per_addr = v, i++;
        else if (!strcmp(a, "--hello-timeout") && v > 0)
            g_hello_timeout = v, i++;
        else if (!strcmp(a, "--stall-timeout") && v > 0)
            g_stall = v, i++;
        else if (!strcmp(a, "--quiet"))
            g_quiet = true;
        else if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
            usage(argv[0]);
            return 0;
        } else if (!strcmp(a, "--version")) {
            printf("portal-server %s\n", APP_VERSION);
            return 0;
        } else {
            fprintf(stderr, "portal-server: bad option: %s (try --help)\n", a);
            return 2;
        }
    }
    /* never more connections than there are descriptors (or room numbers) for */
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY && (rlim_t)g_max + 16 > rl.rlim_cur)
        g_max = rl.rlim_cur > 17 ? (int)rl.rlim_cur - 16 : 1;
    if (g_max > 60000)
        g_max = 60000;
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);

    int lfd = listen_on(port);
    if (lfd < 0)
        return 1;
    g_ep = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event le = { .events = EPOLLIN, .data.ptr = NULL }; /* NULL marks the listening socket */
    if (g_ep < 0 || epoll_ctl(g_ep, EPOLL_CTL_ADD, lfd, &le) < 0) {
        perror("portal-server: epoll");
        return 1;
    }
    char addrs[256];
    local_addrs(addrs, sizeof addrs);
    if (!g_quiet)
        printf("%s server %s - listening on TCP port %d\n"
               "players enter this machine's address in the game's co-op menu: %s\n"
               "Ctrl-C stops the server\n\n",
               APP_NAME, APP_VERSION, port, addrs);

    time_t swept = mono_s();
    while (!g_stop) {
        struct epoll_event evs[MAX_EVENTS];
        int n = epoll_wait(g_ep, evs, MAX_EVENTS, 1000);
        if (n < 0 && errno != EINTR) {
            perror("portal-server: epoll_wait");
            break;
        }
        bool knock = false;
        for (int i = 0; i < n; i++) {
            Conn *c = evs[i].data.ptr;
            uint32_t e = evs[i].events;
            if (!c) {
                knock = true;
                continue;
            }
            if (c->fd >= 0 && (e & EPOLLIN) && !c->closing) {
                if (c->state == ST_PAIRED)
                    carry(c);
                else
                    lobby_read(c);
            }
            if (c->fd >= 0 && (e & EPOLLOUT))
                flush(c);
            /* reading finds out by itself; who is not being read has to be told */
            if (c->fd >= 0 && (e & (EPOLLERR | EPOLLHUP)) && !(e & EPOLLIN))
                conn_close(c);
        }
        if (g_ndead || mono_s() != swept) {
            sweep();
            swept = mono_s();
        }
        if (knock) /* last, so that places freed in this round can be taken */
            accept_all(lfd);
    }
    for (Conn *c = g_conns; c; c = c->next)
        conn_close(c);
    sweep();
    close(lfd);
    close(g_ep);
    say("stopped");
    return 0;
}
