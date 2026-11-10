/*
 * records.c - fixed-size binary record file (~/.portal-c/records.dat).
 *
 *   [header 16 bytes][record 0][record 1]...   (128 bytes per record)
 *
 * Readers take a shared lock, writers an exclusive lock (fcntl F_SETLKW),
 * so two game processes on the same machine (e.g. both players of a co-op game)
 * can update their results at the same time without corrupting the file.
 * Records are addressed directly with pread/pwrite at computed offsets.
 *
 * System calls: open, fcntl, lseek, pread, pwrite, fsync, close
 */
#include "records.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define REC_MAGIC "RFTR"

typedef struct {
    char magic[4];
    uint32_t version;
    uint32_t count;
    uint32_t reserved;
} RecHeader;

_Static_assert(sizeof(Record) == 128, "Record must be 128 bytes");
_Static_assert(sizeof(RecHeader) == 16, "RecHeader must be 16 bytes");

static int lock_fd(int fd, short type)
{
    struct flock fl;
    memset(&fl, 0, sizeof fl);
    fl.l_type = type;
    fl.l_whence = SEEK_SET;
    while (fcntl(fd, F_SETLKW, &fl) < 0)
        if (errno != EINTR)
            return -1;
    return 0;
}

/* Opens + locks the file and loads the header.  Returns fd or -1. */
static int open_locked(short type, RecHeader *h)
{
    char path[PATH_CAP + 32];
    snprintf(path, sizeof path, "%s/records.dat", data_dir());
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0)
        return -1;
    if (lock_fd(fd, type) < 0) {
        close(fd);
        return -1;
    }
    off_t size = lseek(fd, 0, SEEK_END);
    memset(h, 0, sizeof *h);
    if (size < (off_t)sizeof *h) {
        memcpy(h->magic, REC_MAGIC, 4);
        h->version = 1;
        if (type == F_WRLCK && pwrite(fd, h, sizeof *h, 0) != (ssize_t)sizeof *h) {
            close(fd);
            return -1;
        }
        return fd;
    }
    if (pread(fd, h, sizeof *h, 0) != (ssize_t)sizeof *h || memcmp(h->magic, REC_MAGIC, 4) != 0) {
        close(fd);
        return -1;
    }
    off_t fit = (size - (off_t)sizeof *h) / (off_t)sizeof(Record);
    if ((off_t)h->count > fit) /* truncated file: trust what is really there */
        h->count = (uint32_t)fit;
    return fd;
}

static off_t rec_off(uint32_t idx)
{
    return (off_t)sizeof(RecHeader) + (off_t)idx * (off_t)sizeof(Record);
}

static int find(int fd, const RecHeader *h, const char *id, Record *out)
{
    for (uint32_t i = 0; i < h->count; i++) {
        if (pread(fd, out, sizeof *out, rec_off(i)) != (ssize_t)sizeof *out)
            return -1;
        if (strncmp(out->id, id, sizeof out->id) == 0)
            return (int)i;
    }
    return -1;
}

bool rec_get(const char *id, Record *out)
{
    RecHeader h;
    int fd = open_locked(F_RDLCK, &h);
    if (fd < 0)
        return false;
    int idx = find(fd, &h, id, out);
    close(fd); /* closing releases the lock */
    return idx >= 0;
}

/* Read-modify-write one record under an exclusive lock. */
static int update(const char *id, const RunStats *run, bool *new_best, Record *after)
{
    RecHeader h;
    int fd = open_locked(F_WRLCK, &h);
    if (fd < 0)
        return -1;
    Record r;
    int idx = find(fd, &h, id, &r);
    if (idx < 0) {
        memset(&r, 0, sizeof r);
        snprintf(r.id, sizeof r.id, "%s", id);
        idx = (int)h.count;
        h.count++;
    }
    if (new_best)
        *new_best = false;
    if (!run) {
        r.attempts++;
    } else {
        r.clears++;
        if (r.best_ticks == 0 || run->ticks < r.best_ticks) {
            r.best_ticks = run->ticks;
            r.best_shots = run->shots;
            r.best_deaths = run->deaths;
            r.best_coins = run->coins;
            r.when = (int64_t)time(NULL);
            snprintf(r.player, sizeof r.player, "%s", player_name());
            if (new_best)
                *new_best = true;
        }
    }
    int rc = 0;
    if (pwrite(fd, &r, sizeof r, rec_off((uint32_t)idx)) != (ssize_t)sizeof r ||
        pwrite(fd, &h, sizeof h, 0) != (ssize_t)sizeof h)
        rc = -1;
    fsync(fd);
    close(fd);
    if (after)
        *after = r;
    return rc;
}

int rec_attempt(const char *id)
{
    return update(id, NULL, NULL, NULL);
}

int rec_clear(const char *id, const RunStats *run, bool *new_best, Record *after)
{
    return update(id, run, new_best, after);
}

int rec_all(Record **out)
{
    *out = NULL;
    RecHeader h;
    int fd = open_locked(F_RDLCK, &h);
    if (fd < 0)
        return 0;
    Record *arr = h.count ? calloc(h.count, sizeof *arr) : NULL;
    int n = 0;
    for (uint32_t i = 0; arr && i < h.count; i++)
        if (pread(fd, &arr[n], sizeof *arr, rec_off(i)) == (ssize_t)sizeof *arr)
            n++;
    close(fd);
    *out = arr;
    return n;
}
