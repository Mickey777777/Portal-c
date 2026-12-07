/*
 * level.c - text level format.
 *
 *   name: First Rift
 *   hint: one line of help shown in the HUD
 *   pad_hint: optional wording for that hint when playing with a controller
 *   par: 20
 *   face: E            which way the player looks at the start (E S W N)
 *   face2: W           the same for the second player of a co-op chamber
 *   map:
 *   ##########
 *   #S  T   E#
 *   ##########
 *
 * Map characters: see TILE_CHARS, plus S / T = start of the first / second
 * player and B = a cube.  A map with a T is a co-op chamber.  H = a cell of a
 * bridge over acid, W = a clamp plate (the squeezed window, see game.c).
 * o / u / O = a white floor / ceiling / both, which take rifts; A = a pad
 * that throws you straight up (its ceiling is white).
 * P = a perspective cube, which is as big as it is far away, and k = a heavy
 * button, which only a big one presses (game.c).
 *
 * System calls: opendir, readdir, closedir, stat (+ open/read/write/fsync/
 *               rename through util.c)
 */
#include "level.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static const char TILE_CHARS[T_COUNT] = {
    [T_EMPTY] = '.', [T_WALL] = '#',   [T_METAL] = 'X', [T_MESH] = ':',  [T_ACID] = '~',
    [T_EXIT] = 'E',  [T_BUTTON] = '_', [T_DOOR] = 'D',  [T_PAD_N] = '^', [T_PAD_E] = '>',
    [T_PAD_S] = 'v', [T_PAD_W] = '<',  [T_COIN] = '*', [T_BUTTON2] = 'c', [T_DOOR2] = 'C',
    [T_BUTTON3] = 'y', [T_DOOR3] = 'Y', [T_BRIDGE] = 'H', [T_CLAMP] = 'W',
    [T_FLOOR_W] = 'o', [T_CEIL_W] = 'u', [T_SHAFT] = 'O', [T_PAD_UP] = 'A',
    [T_HEAVY] = 'k',
};
static const char FACE_CHARS[4] = { 'E', 'S', 'W', 'N' };

char level_tile_char(int t)
{
    return (t >= 0 && t < T_COUNT) ? TILE_CHARS[t] : ' ';
}

static int char_tile(char c)
{
    for (int t = 0; t < T_COUNT; t++)
        if (TILE_CHARS[t] == c)
            return t;
    return T_EMPTY;
}

static int char_face(const char *s, size_t len)
{
    while (len && isspace((unsigned char)*s)) {
        s++;
        len--;
    }
    for (int f = 0; len && f < 4; f++)
        if (toupper((unsigned char)*s) == FACE_CHARS[f])
            return f;
    return 0;
}

static bool key_is(const char *p, size_t len, const char *key)
{
    size_t k = strlen(key);
    if (len < k)
        return false;
    for (size_t i = 0; i < k; i++)
        if (tolower((unsigned char)p[i]) != key[i])
            return false;
    return true;
}

static void copy_trim(char *dst, size_t cap, const char *s, size_t len)
{
    while (len && isspace((unsigned char)*s)) {
        s++;
        len--;
    }
    while (len && isspace((unsigned char)s[len - 1]))
        len--;
    if (len >= cap)
        len = cap - 1;
    memcpy(dst, s, len);
    dst[len] = '\0';
}

void level_blank(Level *lv, int w, int h)
{
    memset(lv, 0, sizeof *lv);
    snprintf(lv->name, sizeof lv->name, "Untitled");
    lv->par = 60;
    lv->w = w;
    lv->h = h;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            lv->t[y][x] = (x == 0 || y == 0 || x == w - 1 || y == h - 1) ? T_WALL : T_EMPTY;
    lv->sx = 2;
    lv->sy = h - 2;
}

int level_parse(const char *text, size_t len, Level *lv, char *err, size_t errcap)
{
    memset(lv, 0, sizeof *lv);
    snprintf(lv->name, sizeof lv->name, "Untitled");
    lv->par = 60;
    lv->sx = lv->sy = -1;
    const char *p = text, *end = text + len;
    bool in_map = false;
    int row = 0, last_nonblank = -1, face2 = -1;

    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *le = nl ? nl : end;
        size_t ll = (size_t)(le - p);
        if (ll && p[ll - 1] == '\r')
            ll--;
        if (!in_map) {
            if (key_is(p, ll, "name:"))
                copy_trim(lv->name, sizeof lv->name, p + 5, ll - 5);
            else if (key_is(p, ll, "hint:"))
                copy_trim(lv->hint, sizeof lv->hint, p + 5, ll - 5);
            else if (key_is(p, ll, "pad_hint:"))
                copy_trim(lv->pad_hint, sizeof lv->pad_hint, p + 9, ll - 9);
            else if (key_is(p, ll, "par:")) {
                char tmp[16];
                copy_trim(tmp, sizeof tmp, p + 4, ll - 4);
                lv->par = atoi(tmp);
            } else if (key_is(p, ll, "face:"))
                lv->sface = char_face(p + 5, ll - 5);
            else if (key_is(p, ll, "face2:"))
                lv->tface = face2 = char_face(p + 6, ll - 6);
            else if (key_is(p, ll, "map:"))
                in_map = true;
        } else {
            if (ll == 3 && memcmp(p, "end", 3) == 0)
                break;
            if (row >= LV_MAX_H) {
                snprintf(err, errcap, "map has more than %d rows", LV_MAX_H);
                return -1;
            }
            if ((int)ll > LV_MAX_W) {
                snprintf(err, errcap, "row %d is wider than %d", row + 1, LV_MAX_W);
                return -1;
            }
            for (size_t x = 0; x < ll; x++) {
                char c = p[x];
                if (c == 'S') {
                    lv->sx = (int)x;
                    lv->sy = row;
                } else if (c == 'T') {
                    lv->two = true;
                    lv->tx = (int)x;
                    lv->ty = row;
                } else if (c == 'B' || c == 'P') {
                    if (lv->ncube < MAX_CUBES) {
                        lv->cx[lv->ncube] = (int)x;
                        lv->cy[lv->ncube] = row;
                        lv->ckind[lv->ncube] = c == 'P';
                        lv->ncube++;
                    }
                } else {
                    lv->t[row][x] = (uint8_t)char_tile(c);
                }
                if (c != ' ' && c != '.')
                    last_nonblank = row;
            }
            if ((int)ll > lv->w)
                lv->w = (int)ll;
            row++;
        }
        p = nl ? nl + 1 : end;
    }
    lv->h = last_nonblank + 1;
    if (!in_map) {
        snprintf(err, errcap, "missing 'map:' section");
        return -1;
    }
    if (lv->w < 3 || lv->h < 3) {
        snprintf(err, errcap, "map is too small");
        return -1;
    }
    if (lv->sx < 0) {
        snprintf(err, errcap, "map has no start position 'S'");
        return -1;
    }
    if (lv->par <= 0)
        lv->par = 60;
    if (face2 < 0)
        lv->tface = lv->sface;
    return 0;
}

size_t level_serialize(const Level *lv, char *buf, size_t cap)
{
    size_t n = 0;
    int k = snprintf(buf, cap, "name: %s\nhint: %s\npar: %d\nface: %c\n", lv->name, lv->hint, lv->par,
                     FACE_CHARS[lv->sface & 3]);
    if (k < 0 || (size_t)k >= cap)
        return 0;
    n = (size_t)k;
    if (lv->pad_hint[0]) {
        k = snprintf(buf + n, cap - n, "pad_hint: %s\n", lv->pad_hint);
        if (k < 0 || (size_t)k >= cap - n)
            return 0;
        n += (size_t)k;
    }
    if (lv->two) {
        k = snprintf(buf + n, cap - n, "face2: %c\n", FACE_CHARS[lv->tface & 3]);
        if (k < 0 || (size_t)k >= cap - n)
            return 0;
        n += (size_t)k;
    }
    k = snprintf(buf + n, cap - n, "map:\n");
    if (k < 0 || (size_t)k >= cap - n)
        return 0;
    n += (size_t)k;
    for (int y = 0; y < lv->h; y++) {
        if (n + (size_t)lv->w + 2 >= cap)
            return 0;
        for (int x = 0; x < lv->w; x++) {
            char c = level_tile_char(lv->t[y][x]);
            if (lv->two && x == lv->tx && y == lv->ty)
                c = 'T';
            if (x == lv->sx && y == lv->sy)
                c = 'S';
            for (int b = 0; b < lv->ncube; b++)
                if (lv->cx[b] == x && lv->cy[b] == y)
                    c = lv->ckind[b] ? 'P' : 'B';
            buf[n++] = c;
        }
        buf[n++] = '\n';
    }
    buf[n] = '\0';
    return n;
}

int level_load(const char *path, Level *lv, char *err, size_t errcap)
{
    size_t len;
    char *txt = read_file(path, &len);
    if (!txt) {
        snprintf(err, errcap, "cannot read %s", path);
        return -1;
    }
    int r = level_parse(txt, len, lv, err, errcap);
    free(txt);
    return r;
}

int level_save(const char *path, const Level *lv)
{
    size_t cap = LEVEL_TEXT_CAP;
    char *buf = malloc(cap);
    if (!buf)
        return -1;
    size_t n = level_serialize(lv, buf, cap);
    int r = n ? atomic_write_file(path, buf, n) : -1;
    free(buf);
    return r;
}

static int cmp_entry(const void *a, const void *b)
{
    return strcmp(((const LevelEntry *)a)->file, ((const LevelEntry *)b)->file);
}

/* Scan a directory for *.lvl files (readdir + stat for size/mtime). */
int level_list(const char *dir, LevelEntry **out)
{
    *out = NULL;
    DIR *d = opendir(dir);
    if (!d)
        return 0;
    int n = 0, cap = 0;
    LevelEntry *arr = NULL;
    Level *tmp = malloc(sizeof *tmp);
    struct dirent *de;
    while (tmp && (de = readdir(d)) != NULL) {
        size_t L = strlen(de->d_name);
        if (L < 5 || L >= sizeof arr->file || strcmp(de->d_name + L - 4, ".lvl") != 0)
            continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 16;
            LevelEntry *na = realloc(arr, (size_t)cap * sizeof *arr);
            if (!na)
                break;
            arr = na;
        }
        LevelEntry *e = &arr[n];
        memset(e, 0, sizeof *e);
        snprintf(e->file, sizeof e->file, "%s", de->d_name);
        snprintf(e->path, sizeof e->path, "%s/%s", dir, de->d_name);
        struct stat st;
        if (stat(e->path, &st) < 0 || !S_ISREG(st.st_mode))
            continue;
        e->mtime = st.st_mtime;
        e->size = (long)st.st_size;
        char err[96];
        if (level_load(e->path, tmp, err, sizeof err) == 0) {
            snprintf(e->name, sizeof e->name, "%s", tmp->name);
            e->valid = true;
            e->two = tmp->two;
        } else {
            snprintf(e->name, sizeof e->name, "(broken: %.40s)", err);
        }
        n++;
    }
    free(tmp);
    closedir(d);
    if (n)
        qsort(arr, (size_t)n, sizeof *arr, cmp_entry);
    *out = arr;
    return n;
}
