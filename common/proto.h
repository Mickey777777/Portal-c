/*
 * proto.h - what the game (client/) and the server (server/) agree on.
 *
 * Every message on a Portal-c connection is
 *   [type:1][0:1][len:2 big-endian][payload].
 */
#ifndef PORTAL_PROTO_H
#define PORTAL_PROTO_H

#include <stdint.h>

#define NET_DEFAULT_PORT 4620
#define MSG_HDR          4  /* bytes before the payload */
#define NAME_CAP         24 /* a player's name on the wire, NUL included */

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
