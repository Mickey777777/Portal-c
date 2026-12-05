/*
 * match.h - the way to a partner: a Portal-c server and its rooms.
 */
#ifndef RIFT_MATCH_H
#define RIFT_MATCH_H

#include "common.h"
#include "proto.h"

typedef struct {
    uint16_t id;
    char name[NAME_CAP];   /* who waits in it */
    char title[TITLE_CAP]; /* the chamber it starts with */
} MatchRoom;

typedef struct {
    int fd;       /* -1: not connected */
    int online;   /* players on the server when we said hello */
    char err[160]; /* why the connection ended, or what the server refused */
    /* the message received last (match_recv returned 1) */
    int type, len;
    uint8_t body[4 + LOBBY_MAX_ROOMS * ROOM_WIRE];
    /* the one being received */
    uint8_t hdr[MSG_HDR];
    int nh, nb;
} Match;

int  match_open(Match *m, const char *host, int port); /* connect and say hello; 0 ok, -1 see m->err */
void match_close(Match *m);
int  match_take(Match *m); /* after L_PAIRED: the socket, which now carries the game (net_start) */

/* 1 = a message is in type/len/body, 0 = none within the time, -1 = connection lost (m->err) */
int  match_recv(Match *m, int timeout_ms);
void match_list(Match *m);
void match_create(Match *m, const char *title);
void match_join(Match *m, uint16_t room);

int  match_rooms(const Match *m, MatchRoom *out, int max, int *playing); /* of an L_ROOMS */
int  match_error(Match *m); /* of an L_ERROR: its text goes to m->err, its code is returned */

#endif
