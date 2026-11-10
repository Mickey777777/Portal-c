/*
 * net.c - TCP race protocol.
 *
 * Each player simulates their own world; only small state messages are
 * exchanged.  Every message is   [type:1][0:1][len:2 big-endian][payload].
 *
 *   HELLO  version:2 name:24        both sides, first message
 *   LEVEL  idlen:1 id  text         host -> guest (the level travels on the wire)
 *   READY                           guest -> host once the level is parsed
 *   GO                              host -> guest, both start the countdown
 *   POS    tick:4 x:4 y:4 z:4 yaw:4 flags:1           ~20 times a second
 *   FINISH ticks:4 deaths:2 shots:2
 *   BYE
 *
 * A receiver thread per connection decodes messages into the shared Net
 * struct (mutex protected); the game thread only reads snapshots of it.
 *
 * System calls: socket, setsockopt, bind, listen, accept, connect, poll,
 *               fcntl, getsockopt, send, recv, shutdown, close, getaddrinfo,
 *               getifaddrs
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
#include <sys/socket.h>
#include <unistd.h>

enum { M_HELLO = 1, M_LEVEL, M_READY, M_GO, M_POS, M_FINISH, M_BYE };
#define NET_VERSION 2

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
    if (send_all(n->fd, hdr, 4) == 0 && len)
        send_all(n->fd, payload, len);
    pthread_mutex_unlock(&n->send_mu);
}

/* ---- receiver thread ---------------------------------------------------- */

static void handle(Net *n, int type, const uint8_t *p, size_t len)
{
    switch (type) {
    case M_HELLO:
        if (len >= 26) {
            memcpy(n->peer_name, p + 2, 24);
            n->peer_name[23] = '\0';
            n->got_hello = true;
        }
        break;
    case M_LEVEL:
        if (len >= 1 && (size_t)p[0] + 1 <= len) {
            size_t il = p[0];
            if (il >= sizeof n->level_id)
                il = sizeof n->level_id - 1;
            memcpy(n->level_id, p + 1, il);
            n->level_id[il] = '\0';
            size_t tl = len - 1 - p[0];
            free(n->level_text);
            n->level_text = malloc(tl + 1);
            if (n->level_text) {
                memcpy(n->level_text, p + 1 + p[0], tl);
                n->level_text[tl] = '\0';
                n->level_len = tl;
                n->level_ready = true;
            }
        }
        break;
    case M_READY:
        n->peer_ready = true;
        break;
    case M_GO:
        n->go = true;
        break;
    case M_POS:
        if (len >= 21) {
            n->ptick = get32(p);
            n->px = (float)(int32_t)get32(p + 4) / 256.0f;
            n->py = (float)(int32_t)get32(p + 8) / 256.0f;
            n->pz = (float)(int32_t)get32(p + 12) / 256.0f;
            n->pyaw = (float)(int32_t)get32(p + 16) / 10000.0f;
            n->pdead = p[20] & 1;
            n->has_pos = true;
        }
        break;
    case M_FINISH:
        if (len >= 8) {
            n->peer_ticks = get32(p);
            n->peer_deaths = get16(p + 4);
            n->peer_shots = get16(p + 6);
            n->peer_finished = true;
        }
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

/* ---- senders -------------------------------------------------------------- */

void net_send_hello(Net *n)
{
    uint8_t b[26];
    memset(b, 0, sizeof b);
    put16(b, NET_VERSION);
    snprintf((char *)b + 2, 24, "%s", player_name());
    send_msg(n, M_HELLO, b, sizeof b);
}

void net_send_level(Net *n, const char *id, const char *text, size_t len)
{
    size_t il = strlen(id);
    if (il > 63)
        il = 63;
    if (len > 60000)
        len = 60000;
    uint8_t *b = malloc(1 + il + len);
    if (!b)
        return;
    b[0] = (uint8_t)il;
    memcpy(b + 1, id, il);
    memcpy(b + 1 + il, text, len);
    send_msg(n, M_LEVEL, b, 1 + il + len);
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

void net_send_pos(Net *n, const Game *g)
{
    uint8_t b[21];
    put32(b, g->tick);
    put32(b + 4, (uint32_t)(int32_t)lroundf(g->px * 256.0f));
    put32(b + 8, (uint32_t)(int32_t)lroundf(g->py * 256.0f));
    put32(b + 12, (uint32_t)(int32_t)lroundf(g->pz * 256.0f));
    put32(b + 16, (uint32_t)(int32_t)lroundf(g->yaw * 10000.0f));
    b[20] = (uint8_t)(g->dead ? 1 : 0);
    send_msg(n, M_POS, b, sizeof b);
}

void net_send_finish(Net *n, uint32_t ticks, int deaths, int shots)
{
    uint8_t b[8];
    put32(b, ticks);
    put16(b + 4, (uint16_t)deaths);
    put16(b + 6, (uint16_t)shots);
    send_msg(n, M_FINISH, b, sizeof b);
}

void net_send_bye(Net *n)
{
    send_msg(n, M_BYE, NULL, 0);
}
