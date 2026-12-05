/*
 * replay.c - record the per-tick input stream and play it back.
 *
 * A replay file is self-contained: it embeds the level text, so it can be
 * watched even if the level file changes later.  Playback maps the whole
 * file into memory with mmap(2) and reads the header / events in place.
 *
 * System calls: open, fstat, mmap, munmap, close (+ atomic write via util.c)
 */
#include "replay.h"
#include "level.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define RP_MAGIC "RFT3"

_Static_assert(sizeof(RpEvent) == 16, "RpEvent must be 16 bytes");
_Static_assert(sizeof(RpHeader) == 128, "RpHeader must be 128 bytes");

/* Event records begin on a four-byte boundary after the embedded level. */
static size_t event_offset(size_t level_len)
{
    return sizeof(RpHeader) + ((level_len + 3) & ~(size_t)3);
}

void rp_rec_reset(RpRecorder *r)
{
    r->n = 0;
}

void rp_rec_free(RpRecorder *r)
{
    free(r->ev);
    r->ev = NULL;
    r->n = r->cap = 0;
}

void rp_rec_push(RpRecorder *r, uint32_t tick, const TickInput *in)
{
    if (!in->btn && !in->has_aim)
        return;
    if (r->n == r->cap) {
        size_t cap = r->cap ? r->cap * 2 : 256;
        RpEvent *p = realloc(r->ev, cap * sizeof *p);
        if (!p)
            return;
        r->ev = p;
        r->cap = cap;
    }
    r->ev[r->n++] = (RpEvent){ tick, in->btn, in->has_aim ? 1 : 0, 0, in->aim, in->pitch };
}

int rp_save(const char *path, const RpRecorder *r, const char *level_id, const Level *lv,
            uint32_t total_ticks, int deaths, int shots, int coins)
{
    size_t lcap = LEVEL_TEXT_CAP;
    size_t total = sizeof(RpHeader) + lcap + r->n * sizeof(RpEvent);
    char *buf = malloc(total);
    if (!buf)
        return -1;
    RpHeader *h = (RpHeader *)buf;
    memset(h, 0, sizeof *h);
    memcpy(h->magic, RP_MAGIC, 4);
    h->version = 5; /* v5: walk 3.8, accel 48, sprint 1.6x, look up/down */
    snprintf(h->level_id, sizeof h->level_id, "%s", level_id ? level_id : "test");
    snprintf(h->player, sizeof h->player, "%s", player_name());
    size_t llen = level_serialize(lv, buf + sizeof *h, lcap);
    h->total_ticks = total_ticks;
    h->nevents = (uint32_t)r->n;
    h->level_len = (uint32_t)llen;
    h->deaths = (uint32_t)deaths;
    h->shots = (uint32_t)shots;
    h->coins = (uint32_t)coins;
    h->when = (int64_t)time(NULL);
    /* keep the event array 4-byte aligned inside the file */
    size_t evoff = event_offset(llen);
    memset(buf + sizeof *h + llen, 0, evoff - sizeof *h - llen);
    if (r->n)
        memcpy(buf + evoff, r->ev, r->n * sizeof(RpEvent));
    int rc = atomic_write_file(path, buf, evoff + r->n * sizeof(RpEvent));
    free(buf);
    return rc;
}

int rp_open(const char *path, Replay *rp)
{
    memset(rp, 0, sizeof *rp);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size < (off_t)sizeof(RpHeader)) {
        close(fd);
        return -1;
    }
    void *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd); /* the mapping stays valid after close */
    if (m == MAP_FAILED)
        return -1;
    const RpHeader *h = m;
    size_t evoff = event_offset(h->level_len);
    if (memcmp(h->magic, RP_MAGIC, 4) != 0 || h->version != 5 ||
        evoff + (size_t)h->nevents * sizeof(RpEvent) > (size_t)st.st_size) {
        munmap(m, (size_t)st.st_size);
        return -1;
    }
    rp->map = m;
    rp->map_len = (size_t)st.st_size;
    rp->hdr = h;
    rp->level_text = (const char *)m + sizeof *h;
    rp->ev = (const RpEvent *)((const char *)m + evoff);
    return 0;
}

void rp_close(Replay *rp)
{
    if (rp->map)
        munmap(rp->map, rp->map_len);
    memset(rp, 0, sizeof *rp);
}
