/*
 * records.h - persistent best times / attempts, shared safely between
 * several running game instances with fcntl() record locks.
 */
#ifndef RIFT_RECORDS_H
#define RIFT_RECORDS_H

#include "common.h"

typedef struct {
    char id[64];
    char player[24];
    uint32_t best_ticks;  /* 0 = never cleared */
    uint32_t best_shots;
    uint32_t best_deaths;
    uint32_t best_coins;
    uint32_t clears;
    uint32_t attempts;
    int64_t when;         /* unix time of the best run */
    uint8_t pad[8];
} Record;                 /* 128 bytes on disk */

typedef struct {
    uint32_t ticks, shots, deaths, coins;
} RunStats;

bool rec_get(const char *id, Record *out);
int  rec_attempt(const char *id);
int  rec_clear(const char *id, const RunStats *run, bool *new_best, Record *after);
int  rec_all(Record **out);

#endif
