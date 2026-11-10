/*
 * net.h - two-player network race over TCP.
 */
#ifndef RIFT_NET_H
#define RIFT_NET_H

#include "game.h"
#include <pthread.h>

#define NET_DEFAULT_PORT 4620

typedef struct {
    int fd;
    bool is_host;
    pthread_t th;
    bool th_started;
    pthread_mutex_t mu;      /* guards everything below */
    pthread_mutex_t send_mu; /* serialises writers on fd */

    bool connected;
    char peer_name[24];
    bool got_hello, peer_ready, go;
    char level_id[64];
    char *level_text;
    size_t level_len;
    bool level_ready;

    bool has_pos, pdead;
    float px, py, pz, pyaw;
    uint32_t ptick;

    bool peer_finished, peer_quit;
    uint32_t peer_ticks;
    int peer_deaths, peer_shots;
} Net;

int  net_listen(int port, char *err, size_t errcap);
int  net_accept(int lfd, int timeout_ms);
int  net_connect(const char *host, int port, int timeout_ms, char *err, size_t errcap);
void net_local_addrs(char *out, size_t cap);

int  net_start(Net *n, int fd, bool host);
void net_close(Net *n);

void net_send_hello(Net *n);
void net_send_level(Net *n, const char *id, const char *text, size_t len);
void net_send_ready(Net *n);
void net_send_go(Net *n);
void net_send_pos(Net *n, const Game *g);
void net_send_finish(Net *n, uint32_t ticks, int deaths, int shots);
void net_send_bye(Net *n);

#endif
