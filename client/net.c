/*
 * net.c - TCP protocol of the two-player co-op game.
 *
 * Each player simulates their own body; what the other one has to know goes
 * over one TCP connection.  Every message is
 *   [type:1][0:1][len:2 big-endian][payload].
 *
 *   HELLO   version:2 name:24                 both sides, first message
 *   LEVEL   round:1 index:1 total:1 idlen:1 id text    host -> guest
 *   READY                                     guest -> host once the level is parsed
 *   GO                                        host -> guest, both start the countdown
 *   SNAP    round:1 + body, rifts, squeeze, cubes   ~30 times a second (see pack_snap)
 *   COIN    round:1 x:1 y:1                   a coin was picked up
 *   PING    round:1 x:4 y:4 z:4               "look here"
 *   RESTART round:1                           start this chamber again, as round N
 *   FINISH  round:1 ticks:4                   the chamber is cleared
 *   ECHO    t:4 / ECHO_R t:4                  round-trip time, once a second
 *   BYE
 *
 * A chamber can be restarted and a new one can begin while old messages are
 * still under way, so everything about the world carries the number of the
 * round it belongs to; the receiver ignores what is not from the current one.
 *
 * A receiver thread per connection decodes messages into the shared Net
 * struct (mutex protected); the game thread takes a copy once per loop
 * (net_view).  Snapshots replace each other, so one is simply left out when
 * the socket's send queue is filling up; a send that cannot finish within a
 * few seconds ends the connection instead of freezing the game.
 *
 * System calls: socket, setsockopt, bind, listen, accept4, connect, poll,
 *               fcntl, getsockopt, ioctl, send, recv, shutdown, close,
 *               getaddrinfo, getifaddrs
 */
#include "net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <math.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

enum { M_HELLO = 1, M_LEVEL, M_READY, M_GO, M_SNAP, M_COIN, M_PING, M_RESTART, M_FINISH, M_ECHO, M_ECHO_R, M_BYE };

#define SNAP_HEAD   30    /* bytes before the cubes */
#define SNAP_CUBE   16
#define SNAP_MAX    (SNAP_HEAD + MAX_CUBES * SNAP_CUBE)
#define QUEUE_LIMIT 32768 /* unsent bytes above which snapshots are skipped */

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t get32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* lengths in cells with 10 fractional bits */
static void putf(uint8_t *p, float v)
{
    put32(p, (uint32_t)(int32_t)lroundf(v * 1024.0f));
}

static float getf(const uint8_t *p)
{
    return (float)(int32_t)get32(p) / 1024.0f;
}

static int send_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len > 0) {
        ssize_t k = send(fd, p, len, MSG_NOSIGNAL);
        if (k < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += k;
        len -= (size_t)k;
    }
    return 0;
}

static int recv_all(int fd, void *buf, size_t len)
{
    char *p = buf;
    while (len > 0) {
        ssize_t k = recv(fd, p, len, 0);
        if (k < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (k == 0)
            return 0;
        p += k;
        len -= (size_t)k;
    }
    return 1;
}

static void send_msg(Net *n, int type, const uint8_t *payload, size_t len)
{
    if (n->fd < 0 || len > 0xFFFF)
        return;
    uint8_t hdr[4] = { (uint8_t)type, 0, 0, 0 };
    put16(hdr + 2, (uint16_t)len);
    pthread_mutex_lock(&n->send_mu);
    /* a message cut short would leave the stream unreadable: give the connection up */
    if (send_all(n->fd, hdr, 4) < 0 || (len && send_all(n->fd, payload, len) < 0))
        shutdown(n->fd, SHUT_RDWR);
    pthread_mutex_unlock(&n->send_mu);
}

/* ---- snapshots ---------------------------------------------------------- */

static const int DIRS[4][2] = { { 1, 0 }, { 0, 1 }, { -1, 0 }, { 0, -1 } };

static size_t pack_snap(uint8_t *b, uint8_t round, const CoopSnap *s)
{
    b[0] = round;
    b[1] = s->flags;
    put16(b + 2, s->deaths);
    put16(b + 4, s->shots);
    putf(b + 6, s->x);
    putf(b + 10, s->y);
    putf(b + 14, s->z);
    put32(b + 18, (uint32_t)(int32_t)lroundf(s->yaw * 10000.0f));
    for (int k = 0; k < 2; k++) { /* on:1 top:2 face:3 (0..3 a wall's normal, 4 floor, 5 ceiling), x, y */
        const Portal *p = &s->p[k];
        uint8_t *q = b + 22 + k * 3;
        int face = p->nz > 0 ? 4 : p->nz < 0 ? 5 : 0, top = 0;
        for (int d = 0; d < 4; d++) {
            if (!p->nz && DIRS[d][0] == p->nx && DIRS[d][1] == p->ny)
                face = d;
            if (DIRS[d][0] == p->ux && DIRS[d][1] == p->uy)
                top = d;
        }
        q[0] = (uint8_t)((p->on ? 0x80 : 0) | top << 3 | face);
        q[1] = (uint8_t)p->x;
        q[2] = (uint8_t)p->y;
    }
    int nc = s->ncube < MAX_CUBES ? s->ncube : MAX_CUBES;
    b[28] = (uint8_t)nc;
    b[29] = (uint8_t)lroundf(fminf(fmaxf(s->squeeze, 0.0f), 1.0f) * 255.0f); /* how narrow the sender's window is */
    for (int i = 0; i < nc; i++) {
        const CoopCube *c = &s->cube[i];
        uint8_t *q = b + SNAP_HEAD + i * SNAP_CUBE;
        q[0] = c->idx;
        q[1] = c->flags;
        put16(q + 2, c->ver);
        putf(q + 4, c->x);
        putf(q + 8, c->y);
        putf(q + 12, c->z);
    }
    return SNAP_HEAD + (size_t)nc * SNAP_CUBE;
}

static bool unpack_snap(const uint8_t *b, size_t len, uint8_t *round, CoopSnap *s)
{
    if (len < SNAP_HEAD || b[28] > MAX_CUBES || len < SNAP_HEAD + (size_t)b[28] * SNAP_CUBE)
        return false;
    memset(s, 0, sizeof *s);
    *round = b[0];
    s->flags = b[1];
    s->deaths = get16(b + 2);
    s->shots = get16(b + 4);
    s->x = getf(b + 6);
    s->y = getf(b + 10);
    s->z = getf(b + 14);
    s->yaw = (float)(int32_t)get32(b + 18) / 10000.0f;
    for (int k = 0; k < 2; k++) {
        const uint8_t *q = b + 22 + k * 3;
        int face = q[0] & 7, top = (q[0] >> 3) & 3;
        if (face < 4)
            s->p[k] = (Portal){ (q[0] & 0x80) != 0, q[1], q[2], DIRS[face][0], DIRS[face][1], 0, 0, 0 };
        else /* face 6 and 7 are not faces: coop_apply turns such a rift off */
            s->p[k] = (Portal){ (q[0] & 0x80) != 0, q[1], q[2], 0, 0, face == 4 ? 1 : face == 5 ? -1 : 0,
                                DIRS[top][0], DIRS[top][1] };
    }
    s->ncube = b[28];
    s->squeeze = (float)b[29] / 255.0f;
    for (int i = 0; i < s->ncube; i++) {
        const uint8_t *q = b + SNAP_HEAD + i * SNAP_CUBE;
        s->cube[i] = (CoopCube){ q[0], q[1], get16(q + 2), getf(q + 4), getf(q + 8), getf(q + 12) };
    }
    return true;
}

/* ---- receiver thread ---------------------------------------------------- */

static void push_event(Net *n, const NetEvent *e)
{
    if (n->nev < NET_MAX_EVENTS)
        n->ev[n->nev++] = *e;
}

static void handle(Net *n, int type, const uint8_t *p, size_t len)
{
    NetEvent e;
    memset(&e, 0, sizeof e);
    n->last_rx = mono_ms();
    switch (type) {
    case M_HELLO:
        if (len >= 26) {
            n->peer_version = get16(p);
            memcpy(n->peer_name, p + 2, 24);
            n->peer_name[23] = '\0';
            n->got_hello = true;
        }
        break;
    case M_LEVEL:
        if (len >= 4 && (size_t)p[3] + 4 <= len) {
            size_t il = p[3];
            n->level_round = p[0];
            n->level_index = p[1];
            n->level_total = p[2];
            if (il >= sizeof n->level_id)
                il = sizeof n->level_id - 1;
            memcpy(n->level_id, p + 4, il);
            n->level_id[il] = '\0';
            size_t tl = len - 4 - p[3];
            free(n->level_text);
            n->level_text = malloc(tl + 1);
            if (n->level_text) {
                memcpy(n->level_text, p + 4 + p[3], tl);
                n->level_text[tl] = '\0';
                n->level_len = tl;
                n->level_ready = true;
                n->go = false; /* a new chamber: nothing of the old one counts any more */
                n->has_snap = false;
                n->nev = 0;
            }
        }
        break;
    case M_READY:
        n->peer_ready = true;
        break;
    case M_GO:
        n->go = true;
        break;
    case M_SNAP: {
        CoopSnap s;
        uint8_t round;
        if (unpack_snap(p, len, &round, &s)) {
            n->snap = s;
            n->snap_round = round;
            n->snap_seq++;
            n->has_snap = true;
        }
        break;
    }
    case M_COIN:
        if (len >= 3) {
            e.type = NE_COIN;
            e.round = p[0];
            e.a = p[1];
            e.b = p[2];
            push_event(n, &e);
        }
        break;
    case M_PING:
        if (len >= 13) {
            e.type = NE_PING;
            e.round = p[0];
            e.x = getf(p + 1);
            e.y = getf(p + 5);
            e.z = getf(p + 9);
            push_event(n, &e);
        }
        break;
    case M_RESTART:
        if (len >= 1) {
            e.type = NE_RESTART;
            e.round = p[0];
            n->has_snap = false; /* the snapshot we hold is from the round that just ended */
            push_event(n, &e);
        }
        break;
    case M_FINISH:
        if (len >= 5) {
            e.type = NE_FINISH;
            e.round = p[0];
            e.ticks = get32(p + 1);
            push_event(n, &e);
        }
        break;
    case M_ECHO_R:
        if (len >= 4)
            n->rtt_ms = (int)((uint32_t)mono_ms() - get32(p));
        break;
    case M_BYE:
        n->peer_quit = true;
        break;
    }
}

static void *net_thread(void *arg)
{
    Net *n = arg;
    uint8_t hdr[4];
    uint8_t *buf = malloc(65536);
    while (buf) {
        if (recv_all(n->fd, hdr, 4) <= 0)
            break;
        size_t len = get16(hdr + 2);
        if (len && recv_all(n->fd, buf, len) <= 0)
            break;
        pthread_mutex_lock(&n->mu);
        handle(n, hdr[0], buf, len);
        pthread_mutex_unlock(&n->mu);
        if (hdr[0] == M_ECHO && len >= 4)
            send_msg(n, M_ECHO_R, buf, 4); /* straight back: the sender measures the round trip */
        if (hdr[0] == M_BYE)
            break;
    }
    pthread_mutex_lock(&n->mu);
    n->connected = false;
    pthread_mutex_unlock(&n->mu);
    free(buf);
    return NULL;
}

/* ---- connection setup ---------------------------------------------------- */

static void tune_socket(int fd)
{
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
}

int net_listen(int port, char *err, size_t errcap)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        snprintf(err, errcap, "socket: %s", strerror(errno));
        return -1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 1) < 0) {
        snprintf(err, errcap, "port %d: %s", port, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

/* Returns a connected fd, -1 on timeout, -2 on error. */
int net_accept(int lfd, int timeout_ms)
{
    struct pollfd p = { .fd = lfd, .events = POLLIN };
    int r = poll(&p, 1, timeout_ms);
    if (r < 0)
        return errno == EINTR ? -1 : -2;
    if (r == 0)
        return -1;
    int fd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
    if (fd < 0)
        return -2;
    tune_socket(fd);
    return fd;
}

int net_connect(const char *host, int port, int timeout_ms, char *err, size_t errcap)
{
    char ps[16];
    snprintf(ps, sizeof ps, "%d", port);
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    int gr = getaddrinfo(host, ps, &hints, &res);
    if (gr != 0 || !res) {
        snprintf(err, errcap, "cannot resolve %s: %s", host, gai_strerror(gr));
        return -1;
    }
    int fd = socket(res->ai_family, res->ai_socktype | SOCK_CLOEXEC, res->ai_protocol);
    if (fd < 0) {
        snprintf(err, errcap, "socket: %s", strerror(errno));
        freeaddrinfo(res);
        return -1;
    }
    /* non-blocking connect so that we can time out instead of hanging */
    int fl = fcntl(fd, F_GETFL);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int r = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (r < 0 && errno != EINPROGRESS) {
        snprintf(err, errcap, "connect: %s", strerror(errno));
        close(fd);
        return -1;
    }
    if (r < 0) {
        struct pollfd p = { .fd = fd, .events = POLLOUT };
        if (poll(&p, 1, timeout_ms) <= 0) {
            snprintf(err, errcap, "connection timed out");
            close(fd);
            return -1;
        }
        int soerr = 0;
        socklen_t sl = sizeof soerr;
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
        if (soerr) {
            snprintf(err, errcap, "connect: %s", strerror(soerr));
            close(fd);
            return -1;
        }
    }
    fcntl(fd, F_SETFL, fl);
    tune_socket(fd);
    return fd;
}

void net_local_addrs(char *out, size_t cap)
{
    out[0] = '\0';
    struct ifaddrs *ifs = NULL;
    if (getifaddrs(&ifs) == 0) {
        size_t used = 0;
        int shown = 0;
        for (struct ifaddrs *i = ifs; i && shown < 3; i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET)
                continue;
            /* skip docker / virtual bridges, they only confuse players */
            if (strncmp(i->ifa_name, "docker", 6) == 0 || strncmp(i->ifa_name, "br-", 3) == 0 ||
                strncmp(i->ifa_name, "veth", 4) == 0 || strncmp(i->ifa_name, "virbr", 5) == 0)
                continue;
            char ip[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, ip, sizeof ip);
            if (strncmp(ip, "127.", 4) == 0)
                continue;
            int k = snprintf(out + used, cap - used, "%s%s", used ? "  " : "", ip);
            if (k < 0 || (size_t)k >= cap - used)
                break;
            used += (size_t)k;
            shown++;
        }
        freeifaddrs(ifs);
    }
    if (!out[0])
        snprintf(out, cap, "127.0.0.1");
}

int net_start(Net *n, int fd, bool host)
{
    memset(n, 0, sizeof *n);
    n->fd = fd;
    n->is_host = host;
    n->connected = true;
    n->rtt_ms = -1;
    n->last_rx = mono_ms();
    /* a partner that stopped reading must not be able to block us for long */
    struct timeval tv = { 4, 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    pthread_mutex_init(&n->mu, NULL);
    pthread_mutex_init(&n->send_mu, NULL);
    if (pthread_create(&n->th, NULL, net_thread, n) != 0) {
        close(fd);
        n->fd = -1;
        n->connected = false;
        return -1;
    }
    n->th_started = true;
    return 0;
}

void net_close(Net *n)
{
    if (n->fd >= 0)
        shutdown(n->fd, SHUT_RDWR); /* wakes the receiver thread */
    if (n->th_started)
        pthread_join(n->th, NULL);
    if (n->fd >= 0)
        close(n->fd);
    n->fd = -1;
    n->th_started = false;
    free(n->level_text);
    n->level_text = NULL;
    pthread_mutex_destroy(&n->mu);
    pthread_mutex_destroy(&n->send_mu);
}

void net_new_round(Net *n)
{
    pthread_mutex_lock(&n->mu);
    n->has_snap = false;
    n->nev = 0;
    n->peer_ready = false;
    n->go = false;
    pthread_mutex_unlock(&n->mu);
}

void net_view(Net *n, NetView *v)
{
    pthread_mutex_lock(&n->mu);
    v->connected = n->connected && !n->peer_quit;
    v->has_snap = n->has_snap;
    v->level_ready = n->level_ready;
    v->snap_round = n->snap_round;
    v->snap_seq = n->snap_seq;
    v->snap = n->snap;
    v->nev = n->nev;
    memcpy(v->ev, n->ev, (size_t)n->nev * sizeof *n->ev);
    n->nev = 0;
    v->rtt_ms = n->rtt_ms;
    v->last_rx = n->last_rx;
    snprintf(v->name, sizeof v->name, "%s", n->peer_name[0] ? n->peer_name : "partner");
    pthread_mutex_unlock(&n->mu);
}

/* ---- senders -------------------------------------------------------------- */

void net_send_hello(Net *n)
{
    uint8_t b[26];
    memset(b, 0, sizeof b);
    put16(b, NET_VERSION);
    snprintf((char *)b + 2, 24, "%s", player_name());
    send_msg(n, M_HELLO, b, sizeof b);
}

void net_send_level(Net *n, uint8_t round, int index, int total, const char *id, const char *text, size_t len)
{
    size_t il = strlen(id);
    if (il > 63)
        il = 63;
    if (len > 60000)
        len = 60000;
    uint8_t *b = malloc(4 + il + len);
    if (!b)
        return;
    b[0] = round;
    b[1] = (uint8_t)index;
    b[2] = (uint8_t)total;
    b[3] = (uint8_t)il;
    memcpy(b + 4, id, il);
    memcpy(b + 4 + il, text, len);
    send_msg(n, M_LEVEL, b, 4 + il + len);
    free(b);
}

void net_send_ready(Net *n)
{
    send_msg(n, M_READY, NULL, 0);
}

void net_send_go(Net *n)
{
    send_msg(n, M_GO, NULL, 0);
}

void net_send_snap(Net *n, uint8_t round, const CoopSnap *s)
{
    int queued = 0;
    if (n->fd < 0 || (ioctl(n->fd, TIOCOUTQ, &queued) == 0 && queued > QUEUE_LIMIT))
        return; /* the link is behind: the next snapshot will do */
    uint8_t b[SNAP_MAX];
    send_msg(n, M_SNAP, b, pack_snap(b, round, s));
}

void net_send_coin(Net *n, uint8_t round, int x, int y)
{
    uint8_t b[3] = { round, (uint8_t)x, (uint8_t)y };
    send_msg(n, M_COIN, b, sizeof b);
}

void net_send_ping(Net *n, uint8_t round, float x, float y, float z)
{
    uint8_t b[13];
    b[0] = round;
    putf(b + 1, x);
    putf(b + 5, y);
    putf(b + 9, z);
    send_msg(n, M_PING, b, sizeof b);
}

void net_send_restart(Net *n, uint8_t round)
{
    send_msg(n, M_RESTART, &round, 1);
}

void net_send_finish(Net *n, uint8_t round, uint32_t ticks)
{
    uint8_t b[5];
    b[0] = round;
    put32(b + 1, ticks);
    send_msg(n, M_FINISH, b, sizeof b);
}

void net_send_echo(Net *n)
{
    uint8_t b[4];
    put32(b, (uint32_t)mono_ms());
    send_msg(n, M_ECHO, b, sizeof b);
}

void net_send_bye(Net *n)
{
    send_msg(n, M_BYE, NULL, 0);
}
