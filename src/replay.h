/*
 * replay.h - input recordings (*.rpl) that reproduce a run tick-for-tick.
 */
#ifndef RIFT_REPLAY_H
#define RIFT_REPLAY_H

#include "game.h"

typedef struct {
    uint32_t tick;
    uint16_t btn;
    uint8_t has_aim;
    uint8_t pad;
    float aim, pitch;
} RpEvent; /* 16 bytes */

typedef struct {
    char magic[4];
    uint32_t version;
    char level_id[64];
    char player[24];
    uint32_t total_ticks, nevents, level_len, deaths, shots, coins;
    int64_t when;
} RpHeader; /* 128 bytes, followed by level text, then events */

typedef struct {
    RpEvent *ev;
    size_t n, cap;
} RpRecorder;

typedef struct {
    void *map;
    size_t map_len;
    const RpHeader *hdr;
    const char *level_text;
    const RpEvent *ev;
} Replay;

void rp_rec_reset(RpRecorder *r);
void rp_rec_free(RpRecorder *r);
void rp_rec_push(RpRecorder *r, uint32_t tick, const TickInput *in);
int  rp_save(const char *path, const RpRecorder *r, const char *level_id, const Level *lv,
             uint32_t total_ticks, int deaths, int shots, int coins);
int  rp_open(const char *path, Replay *rp);
void rp_close(Replay *rp);

#endif
