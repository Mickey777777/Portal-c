/*
 * net.h - two-player co-op over TCP: lobby, level transfer, world snapshots.
 */
#ifndef RIFT_NET_H
#define RIFT_NET_H

#include "coop.h"
#include "proto.h"
#include <pthread.h>

#define NET_VERSION      5 /* v5: rifts on floors and ceilings */
#define NET_MAX_EVENTS   32

/* things that happen once (snapshots are sent over and over instead) */
enum { NE_COIN, NE_PING, NE_RESTART, NE_FINISH };

typedef struct {
    int type;
    uint8_t round;
    int a, b;       /* coin cell     */
    float x, y, z;  /* ping position */
    uint32_t ticks; /* finish time   */
} NetEvent;

typedef struct {
    int fd;
    bool is_host;
    pthread_t th;
    bool th_started;
    pthread_mutex_t mu;      /* guards everything below */
    pthread_mutex_t send_mu; /* serialises writers on fd */

    bool connected, peer_quit;
    char peer_name[NAME_CAP];
    int peer_version;
    bool got_hello, peer_ready, go;
    uint64_t last_rx; /* mono_ms() of the last message */
    int rtt_ms;       /* round trip of the last echo, -1 = not measured yet */

    /* the chamber the host sent */
    char level_id[64];
    char *level_text;
    size_t level_len;
    bool level_ready;
    int level_index, level_total;
    uint8_t level_round;

    /* the partner's latest snapshot, and what happened since we last looked */
    bool has_snap;
    uint8_t snap_round;
    uint32_t snap_seq;
    CoopSnap snap;
    NetEvent ev[NET_MAX_EVENTS];
    int nev;
} Net;

/* what the game loop takes out of Net once per iteration */
typedef struct {
    bool connected, has_snap, level_ready;
    uint8_t snap_round;
    uint32_t snap_seq;
    CoopSnap snap;
    NetEvent ev[NET_MAX_EVENTS];
    int nev, rtt_ms;
    uint64_t last_rx;
    char name[NAME_CAP];
} NetView;

int  net_listen(int port, char *err, size_t errcap);
int  net_accept(int lfd, int timeout_ms);
int  net_connect(const char *host, int port, int timeout_ms, char *err, size_t errcap);
void net_local_addrs(char *out, size_t cap);

int  net_start(Net *n, int fd, bool host);
void net_close(Net *n);
void net_new_round(Net *n); /* forget the partner's state of the chamber before */
void net_view(Net *n, NetView *v);

void net_send_hello(Net *n);
void net_send_level(Net *n, uint8_t round, int index, int total, const char *id, const char *text, size_t len);
void net_send_ready(Net *n);
void net_send_go(Net *n);
void net_send_snap(Net *n, uint8_t round, const CoopSnap *s);
void net_send_coin(Net *n, uint8_t round, int x, int y);
void net_send_ping(Net *n, uint8_t round, float x, float y, float z);
void net_send_restart(Net *n, uint8_t round);
void net_send_finish(Net *n, uint8_t round, uint32_t ticks);
void net_send_echo(Net *n);
void net_send_bye(Net *n);

#endif
