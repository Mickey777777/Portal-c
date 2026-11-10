/*
 * common.h - shared definitions and small utilities for Portal-c.
 */
#ifndef RIFT_COMMON_H
#define RIFT_COMMON_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define APP_NAME    "Portal-c"
#define APP_VERSION "1.0"
#define PATH_CAP    512
#define TICK_HZ     60

/* util.c */
const char *data_dir(void);     /* ~/.portal-c (created on demand)       */
const char *custom_dir(void);   /* ~/.portal-c/levels  (user levels)      */
const char *replay_dir(void);   /* ~/.portal-c/replays                    */
const char *levels_dir(void);   /* <dir of executable>/levels (campaign)  */
void        set_levels_dir(const char *dir);
const char *player_name(void);
void        set_player_name(const char *name);

ssize_t write_all(int fd, const void *buf, size_t len);
ssize_t read_all(int fd, void *buf, size_t len);
int     ensure_dir(const char *path);
char   *read_file(const char *path, size_t *len_out);
int     atomic_write_file(const char *path, const void *data, size_t len);
void    fmt_time(uint32_t ticks, char *out, size_t cap);
void    id_to_filename(const char *id, char *out, size_t cap);

#endif
