/*
 * match.c - finding a partner on a Portal-c server (messages: common/proto.h).
 *
 * Until the server says PAIRED the connection carries lobby messages.  They
 * are read here without a thread, and never a byte beyond the message at
 * hand: what follows PAIRED already comes from the partner and is net.c's.
 *
 * System calls: poll, recv, send, close
 */
#include "match.h"
#include "net.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void lost(Match *m, const char *why)
{
    snprintf(m->err, sizeof m->err, "%s", why);
    match_close(m);
}

static void send_frame(Match *m, int type, const uint8_t *payload, size_t len)
{
    uint8_t b[MSG_HDR + 64] = { (uint8_t)type, 0 };
    if (m->fd < 0 || len > 64)
        return;
    put16(b + 2, (uint16_t)len);
    if (len)
        memcpy(b + MSG_HDR, payload, len);
    for (size_t off = 0; off < MSG_HDR + len;) {
        ssize_t k = send(m->fd, b + off, MSG_HDR + len - off, MSG_NOSIGNAL);
        if (k < 0 && errno == EINTR)
            continue;
        if (k < 0) {
            lost(m, "Lost the connection to the server.");
            return;
        }
        off += (size_t)k;
    }
}

int match_recv(Match *m, int timeout_ms)
{
    uint64_t end = mono_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0);
    while (m->fd >= 0) {
        ssize_t k;
        if (m->nh < MSG_HDR) {
            k = recv(m->fd, m->hdr + m->nh, (size_t)(MSG_HDR - m->nh), MSG_DONTWAIT);
            if (k > 0)
                m->nh += (int)k;
        } else {
            k = recv(m->fd, m->body + m->nb, (size_t)(get16(m->hdr + 2) - m->nb), MSG_DONTWAIT);
            if (k > 0)
                m->nb += (int)k;
        }
        if (m->nh == MSG_HDR) {
            int len = get16(m->hdr + 2);
            if (len > (int)sizeof m->body) {
                lost(m, "That is not a Portal-c server.");
                break;
            }
            if (m->nb == len) {
                m->type = m->hdr[0];
                m->len = len;
                m->nh = m->nb = 0;
                return 1;
            }
        }
        if (k > 0 || (k < 0 && errno == EINTR))
            continue;
        if (k == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
            lost(m, "The server closed the connection.");
            break;
        }
        uint64_t now = mono_ms();
        if (now >= end)
            return 0;
        struct pollfd p = { .fd = m->fd, .events = POLLIN };
        poll(&p, 1, (int)(end - now));
    }
    return -1;
}

int match_open(Match *m, const char *host, int port)
{
    memset(m, 0, sizeof *m);
    m->fd = net_connect(host, port, 5000, m->err, sizeof m->err);
    if (m->fd < 0)
        return -1;
    uint8_t b[4 + NAME_CAP] = { LOBBY_VERSION, 0 };
    put16(b + 2, NET_VERSION);
    snprintf((char *)b + 4, NAME_CAP, "%s", player_name());
    send_frame(m, L_HELLO, b, sizeof b);
    int r = match_recv(m, 5000);
    if (r == 1 && m->type == L_WELCOME && m->len >= 4) {
        m->online = get16(m->body + 2);
        return 0;
    }
    if (r == 1 && m->type == L_ERROR)
        match_error(m);
    else if (r >= 0)
        snprintf(m->err, sizeof m->err, "%s", r ? "That is not a Portal-c server." : "The server did not answer.");
    match_close(m);
    return -1;
}

void match_close(Match *m)
{
    if (m->fd >= 0)
        close(m->fd);
    m->fd = -1;
    m->nh = m->nb = 0;
}

int match_take(Match *m)
{
    int fd = m->fd;
    m->fd = -1;
    return fd;
}

void match_list(Match *m)
{
    send_frame(m, L_LIST, NULL, 0);
}

void match_create(Match *m, const char *title)
{
    uint8_t b[TITLE_CAP];
    memset(b, 0, sizeof b);
    snprintf((char *)b, sizeof b, "%s", title);
    send_frame(m, L_CREATE, b, sizeof b);
}

void match_join(Match *m, uint16_t room)
{
    uint8_t b[2];
    put16(b, room);
    send_frame(m, L_JOIN, b, sizeof b);
}

int match_rooms(const Match *m, MatchRoom *out, int max, int *playing)
{
    if (m->type != L_ROOMS || m->len < 4)
        return 0;
    int n = m->body[2];
    if (n > (m->len - 4) / ROOM_WIRE)
        n = (m->len - 4) / ROOM_WIRE;
    if (n > max)
        n = max;
    *playing = get16(m->body);
    for (int i = 0; i < n; i++) {
        const uint8_t *r = m->body + 4 + i * ROOM_WIRE;
        out[i].id = get16(r);
        memcpy(out[i].name, r + 2, NAME_CAP);
        memcpy(out[i].title, r + 2 + NAME_CAP, TITLE_CAP);
        out[i].name[NAME_CAP - 1] = out[i].title[TITLE_CAP - 1] = '\0';
    }
    return n;
}

int match_error(Match *m)
{
    if (m->type != L_ERROR || m->len < 1)
        return 0;
    int n = m->len - 1 < (int)sizeof m->err - 1 ? m->len - 1 : (int)sizeof m->err - 1;
    memcpy(m->err, m->body + 1, (size_t)n);
    m->err[n] = '\0';
    return m->body[0];
}
