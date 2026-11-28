/*
 * util.c - file helpers, data directories and formatting.
 *
 * System calls: open, read, write, close, fstat, stat, mkdir, fsync,
 *               rename, readlink, getuid
 */
#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char g_data[PATH_CAP];
static char g_custom[PATH_CAP + 16];
static char g_replay[PATH_CAP + 16];
static char g_levels[PATH_CAP + 16];
static char g_name[24];

ssize_t write_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    size_t left = len;
    while (left > 0) {
        ssize_t n = write(fd, p, left);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN) {
                usleep(500);
                continue;
            }
            return -1;
        }
        p += n;
        left -= (size_t)n;
    }
    return (ssize_t)len;
}

ssize_t read_all(int fd, void *buf, size_t len)
{
    char *p = buf;
    size_t got = 0;
    while (got < len) {
        ssize_t n = read(fd, p + got, len - got);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            break;
        got += (size_t)n;
    }
    return (ssize_t)got;
}

int ensure_dir(const char *path)
{
    struct stat st;
    if (stat(path, &st) == 0)
        return S_ISDIR(st.st_mode) ? 0 : -1;
    if (mkdir(path, 0755) < 0 && errno != EEXIST)
        return -1;
    return 0;
}

const char *data_dir(void)
{
    if (g_data[0])
        return g_data;
    const char *home = getenv("HOME");
    if (!home || !*home) {
        struct passwd *pw = getpwuid(getuid());
        home = pw ? pw->pw_dir : "/tmp";
    }
    snprintf(g_data, sizeof g_data, "%s/.portal-c", home);
    ensure_dir(g_data);
    snprintf(g_custom, sizeof g_custom, "%s/levels", g_data);
    snprintf(g_replay, sizeof g_replay, "%s/replays", g_data);
    ensure_dir(g_custom);
    ensure_dir(g_replay);
    return g_data;
}

const char *custom_dir(void)
{
    data_dir();
    return g_custom;
}

const char *replay_dir(void)
{
    data_dir();
    return g_replay;
}

void set_levels_dir(const char *dir)
{
    snprintf(g_levels, sizeof g_levels, "%s", dir);
}

/* Campaign levels live next to the executable: resolve /proc/self/exe. */
const char *levels_dir(void)
{
    if (g_levels[0])
        return g_levels;
    char exe[PATH_CAP];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n > 0) {
        exe[n] = '\0';
        char *slash = strrchr(exe, '/');
        if (slash)
            *slash = '\0';
        snprintf(g_levels, sizeof g_levels, "%s/levels", exe);
        struct stat st;
        if (stat(g_levels, &st) == 0 && S_ISDIR(st.st_mode))
            return g_levels;
    }
    snprintf(g_levels, sizeof g_levels, "levels");
    return g_levels;
}

const char *player_name(void)
{
    if (!g_name[0]) {
        const char *u = getenv("USER");
        if (!u || !*u) {
            struct passwd *pw = getpwuid(getuid());
            u = pw ? pw->pw_name : "player";
        }
        set_player_name(u);
    }
    return g_name;
}

void set_player_name(const char *name)
{
    snprintf(g_name, sizeof g_name, "%s", name);
}

/* Reads a whole file into a NUL-terminated heap buffer. */
char *read_file(const char *path, size_t *len_out)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return NULL;
    struct stat st;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size > (1 << 22)) {
        close(fd);
        return NULL;
    }
    char *buf = malloc((size_t)st.st_size + 1);
    if (!buf) {
        close(fd);
        return NULL;
    }
    ssize_t got = read_all(fd, buf, (size_t)st.st_size);
    close(fd);
    if (got < 0) {
        free(buf);
        return NULL;
    }
    buf[got] = '\0';
    if (len_out)
        *len_out = (size_t)got;
    return buf;
}

/* Crash-safe save: write a temp file, fsync it, then rename over the target. */
int atomic_write_file(const char *path, const void *data, size_t len)
{
    char tmp[PATH_CAP + 32];
    snprintf(tmp, sizeof tmp, "%s.tmp.%d", path, (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
        return -1;
    if (write_all(fd, data, len) < 0 || fsync(fd) < 0) {
        close(fd);
        unlink(tmp);
        return -1;
    }
    close(fd);
    if (rename(tmp, path) < 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

void fmt_time(uint32_t ticks, char *out, size_t cap)
{
    uint32_t cs = (uint32_t)((uint64_t)ticks * 100 / TICK_HZ);
    snprintf(out, cap, "%u:%02u.%02u", cs / 6000, (cs / 100) % 60, cs % 100);
}

void id_to_filename(const char *id, char *out, size_t cap)
{
    size_t i = 0;
    for (; id[i] && i + 1 < cap; i++) {
        char c = id[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-';
        out[i] = ok ? c : '_';
    }
    out[i] = '\0';
}

/* Copy a filename and remove its final extension. */
void file_stem(const char *file, char *out, size_t cap)
{
    snprintf(out, cap, "%s", file);
    char *dot = strrchr(out, '.');
    if (dot)
        *dot = '\0';
}
