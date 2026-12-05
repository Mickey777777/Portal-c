/*
 * proto.h - what the game (client/) and the server (server/) agree on.
 *
 * Every message on a Portal-c connection is
 *   [type:1][0:1][len:2 big-endian][payload].
 *
 * A game first talks to the server: the messages below, types from 0x40 on.
 * Once the server has put two players together it sends each of them PAIRED
 * and from then on only carries bytes from one to the other.  What two games
 * tell each other (types below 0x40, client/net.c) is none of the server's
 * business, so a new chamber never needs a new server.
 *
 *   game -> server
 *   L_HELLO   lobby:1 0:1 game:2 name:24   first message; game = the game protocol this player speaks
 *   L_LIST                                 which rooms wait for a second player?
 *   L_CREATE  title:40                     open a room and wait in it
 *   L_JOIN    room:2                       become the second player of that room
 *
 *   server -> game
 *   L_WELCOME lobby:1 0:1 online:2         answer to HELLO
 *   L_ROOMS   playing:2 n:1 0:1, then n x (room:2 name:24 title:40)   answer to LIST
 *   L_CREATED room:2                       answer to CREATE
 *   L_PAIRED  role:1 0:1 name:24           the partner is there (role 0 opened the room)
 *   L_ERROR   code:1 text                  LE_NO_ROOM leaves the connection open, the others end it
 *
 * Only rooms of players who speak the same game protocol are listed and can
 * be joined, so one server can serve several releases of the game at once.
 */
#ifndef PORTAL_PROTO_H
#define PORTAL_PROTO_H

#include <stdint.h>

#define NET_DEFAULT_PORT 4620
#define MSG_HDR          4  /* bytes before the payload */
#define NAME_CAP         24 /* a player's name on the wire, NUL included */

#define LOBBY_VERSION    1
#define TITLE_CAP        40 /* what a room is about: the chamber it starts with */
#define LOBBY_MAX_ROOMS  64 /* rooms in one L_ROOMS */
#define ROOM_WIRE        (2 + NAME_CAP + TITLE_CAP)

enum { L_HELLO = 0x40, L_LIST, L_CREATE, L_JOIN, L_WELCOME = 0x60, L_ROOMS, L_CREATED, L_PAIRED, L_ERROR };
enum { LE_VERSION = 1, LE_FULL, LE_NO_ROOM, LE_PROTOCOL };

static inline void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static inline void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static inline uint16_t get16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

static inline uint32_t get32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

#endif
