/*
 * menu.c - campaign, custom levels, replays, records and the main menu.
 * Command-line startup is in main.c; co-op sessions are in lobby.c.
 */
#include "menu.h"
#include "editor.h"
#include "level.h"
#include "lobby.h"
#include "play.h"
#include "records.h"
#include "replay.h"
#include "ui.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static PlayResult play_path(const char *path, const char *id, bool has_next)
{
    Level *lv = malloc(sizeof *lv);
    char err[160];
    if (!lv)
        return PR_MENU;
    if (level_load(path, lv, err, sizeof err) < 0) {
        ui_message_one("CANNOT LOAD LEVEL", err);
        free(lv);
        return PR_MENU;
    }
    PlayOpts o = { .lv = lv, .level_id = id, .mode = PM_NORMAL, .has_next = has_next };
    PlayResult r = play_level(&o);
    free(lv);
    return r;
}

/* ---- campaign ------------------------------------------------------------ */

static void campaign_menu(bool unlock_all)
{
    int sel = 0;
    for (;;) {
        LevelEntry *ents;
        int n = level_list(levels_dir(), &ents);
        if (n == 0) {
            char m[PATH_CAP + 32];
            snprintf(m, sizeof m, "No levels found in %s", levels_dir());
            ui_message_one("CAMPAIGN", m);
            return;
        }
        char (*ids)[96] = calloc((size_t)n, sizeof *ids);
        UiItem *items = calloc((size_t)n, sizeof *items);
        bool prev_clear = true;
        int cleared = 0;
        for (int i = 0; ids && items && i < n; i++) {
            char base[96];
            file_stem(ents[i].file, base, sizeof base);
            snprintf(ids[i], sizeof ids[i], "campaign/%s", base);
            Record r;
            bool clr = rec_get(ids[i], &r) && r.best_ticks > 0;
            snprintf(items[i].label, 96, "%2d  %s", i + 1, ents[i].name);
            if (clr) {
                char tb[16];
                fmt_time(r.best_ticks, tb, sizeof tb);
                Level tmp;
                char e[8];
                int par = level_load(ents[i].path, &tmp, e, sizeof e) == 0 ? tmp.par : 0;
                snprintf(items[i].detail, 64, "best %s %s", tb, r.best_ticks <= (uint32_t)par * TICK_HZ ? "*" : " ");
                cleared++;
            } else {
                snprintf(items[i].detail, 64, "--:--  ");
            }
            items[i].locked = !unlock_all && !prev_clear;
            prev_clear = clr;
        }
        char sub[96];
        snprintf(sub, sizeof sub, "%d / %d chambers cleared   ( * = under par )", cleared, n);
        UiList L = { .title = "CAMPAIGN", .subtitle = sub, .items = items,
                     .n = n, .sel = sel,
                     .footer = "Enter play   Esc back   (a level unlocks when the previous one is cleared)" };
        int s = (items && ids) ? ui_list(&L) : -1;
        sel = s >= 0 ? s : sel;
        if (s >= 0 && items[s].locked) {
            ui_message_one("LOCKED", "Clear the previous chamber first.");
        } else if (s >= 0) {
            for (int i = s; i < n; i++) {
                PlayResult r = play_path(ents[i].path, ids[i], i + 1 < n);
                if (r != PR_NEXT)
                    break;
                sel = i + 1;
            }
        }
        free(ids);
        free(items);
        free(ents);
        if (s < 0)
            return;
    }
}

/* ---- custom levels ----------------------------------------------------------- */

static void custom_menu(void)
{
    int sel = 0;
    for (;;) {
        LevelEntry *ents;
        int n = level_list(custom_dir(), &ents);
        int total = n + 1;
        UiItem *items = calloc((size_t)total, sizeof *items);
        if (!items) {
            free(ents);
            return;
        }
        snprintf(items[0].label, 96, "+ Create a new level");
        for (int i = 0; i < n; i++) {
            struct tm tm;
            localtime_r(&ents[i].mtime, &tm);
            char when[32];
            strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tm);
            snprintf(items[i + 1].label, 96, "%s", ents[i].name);
            snprintf(items[i + 1].detail, 64, "%-18.18s %5ldB  %s", ents[i].file, ents[i].size, when);
        }
        char sub[PATH_CAP + 16];
        snprintf(sub, sizeof sub, "stored in %s", custom_dir());
        UiList L = { .title = "CUSTOM LEVELS & EDITOR", .subtitle = sub, .items = items,
                     .n = total, .sel = sel, .keys = "ed",
                     .footer = "Enter play   E edit   D delete   Esc back" };
        int s = ui_list(&L);
        if (s >= 0)
            sel = s;
        if (s == 0) {
            editor_run(NULL);
        } else if (s > 0) {
            LevelEntry *e = &ents[s - 1];
            if (L.key == 'e') {
                editor_run(e->path);
            } else if (L.key == 'd') {
                char q[200];
                snprintf(q, sizeof q, "Delete %s for good?", e->file);
                if (ui_confirm("DELETE", q) && unlink(e->path) < 0)
                    ui_message_one("DELETE", "Could not delete the file.");
            } else if (e->valid) {
                char id[160], base[96];
                file_stem(e->file, base, sizeof base);
                snprintf(id, sizeof id, "custom/%s", base);
                play_path(e->path, id, false);
            } else {
                ui_message_one("BROKEN LEVEL", e->name);
            }
        }
        free(items), free(ents);
        if (s < 0)
            return;
    }
}

/* ---- replays ----------------------------------------------------------------- */

typedef struct {
    char file[128];
    char path[PATH_CAP + 136];
} RpFile;

static int cmp_rp(const void *a, const void *b)
{
    return strcmp(((const RpFile *)a)->file, ((const RpFile *)b)->file);
}

void menu_watch_replay(const char *path)
{
    Replay rp;
    if (rp_open(path, &rp) < 0) {
        ui_message_one("REPLAY", "This replay file is damaged.");
        return;
    }
    Level *lv = malloc(sizeof *lv);
    char err[128];
    if (lv && level_parse(rp.level_text, rp.hdr->level_len, lv, err, sizeof err) == 0) {
        PlayOpts o = { .lv = lv, .mode = PM_REPLAY, .replay = &rp };
        play_level(&o);
    } else {
        ui_message_one("REPLAY", "The level stored in this replay is invalid.");
    }
    free(lv);
    rp_close(&rp);
}

static void replays_menu(void)
{
    int sel = 0;
    for (;;) {
        DIR *d = opendir(replay_dir());
        RpFile *files = NULL;
        int n = 0, cap = 0;
        struct dirent *de;
        while (d && (de = readdir(d)) != NULL) {
            size_t L = strlen(de->d_name);
            if (L < 5 || L >= 128 || strcmp(de->d_name + L - 4, ".rpl") != 0)
                continue;
            if (n == cap) {
                cap = cap ? cap * 2 : 16;
                RpFile *nf = realloc(files, (size_t)cap * sizeof *nf);
                if (!nf)
                    break;
                files = nf;
            }
            snprintf(files[n].file, sizeof files[n].file, "%s", de->d_name);
            snprintf(files[n].path, sizeof files[n].path, "%s/%s", replay_dir(), de->d_name);
            n++;
        }
        if (d)
            closedir(d);
        if (n)
            qsort(files, (size_t)n, sizeof *files, cmp_rp);
        UiItem *items = calloc((size_t)n + 1, sizeof *items);
        for (int i = 0; items && i < n; i++) {
            Replay rp;
            if (rp_open(files[i].path, &rp) == 0) {
                char tb[16];
                fmt_time(rp.hdr->total_ticks, tb, sizeof tb);
                const char *kind = strncmp(files[i].file, "best-", 5) == 0 ? "best"
                                   : strcmp(files[i].file, "last.rpl") == 0 ? "last"
                                                                            : "file";
                snprintf(items[i].label, 128, "[%s] %s", kind, rp.hdr->level_id);
                snprintf(items[i].detail, 96, "%s by %.16s", tb, rp.hdr->player);
                rp_close(&rp);
            } else {
                snprintf(items[i].label, 128, "%s", files[i].file);
                snprintf(items[i].detail, 96, "damaged");
            }
        }
        UiList L = { .title = "REPLAYS", .subtitle = "[best] = personal best per level,  [last] = most recent clear",
                     .items = items, .n = n, .sel = sel, .keys = "d",
                     .footer = "Enter watch   D delete   Esc back      (while watching: +/- speed, Space pause)" };
        int s = items ? ui_list(&L) : -1;
        if (s >= 0) {
            sel = s;
            if (L.key == 'd') {
                if (ui_confirm("DELETE", "Delete this replay?"))
                    unlink(files[s].path);
            } else {
                menu_watch_replay(files[s].path);
            }
        }
        free(items), free(files);
        if (s < 0)
            return;
    }
}

/* ---- records ----------------------------------------------------------------- */

static int cmp_rec(const void *a, const void *b)
{
    return strcmp(((const Record *)a)->id, ((const Record *)b)->id);
}

static void records_menu(void)
{
    Record *recs;
    int n = rec_all(&recs);
    if (n)
        qsort(recs, (size_t)n, sizeof *recs, cmp_rec);
    UiItem *items = calloc((size_t)n + 1, sizeof *items);
    for (int i = 0; items && i < n; i++) {
        snprintf(items[i].label, 80, "%s", recs[i].id);
        if (recs[i].best_ticks) {
            char tb[16], when[16];
            time_t t = (time_t)recs[i].when;
            struct tm tm;
            localtime_r(&t, &tm);
            strftime(when, sizeof when, "%m-%d", &tm);
            fmt_time(recs[i].best_ticks, tb, sizeof tb);
            snprintf(items[i].detail, 96, "%s  %-10.10s %2u shots %u/%u clears  %s", tb, recs[i].player,
                     recs[i].best_shots, recs[i].clears, recs[i].attempts, when);
        } else {
            snprintf(items[i].detail, 96, "not cleared yet   0/%u", recs[i].attempts);
        }
    }
    UiList L = { .title = "RECORDS", .subtitle = "best time, holder, shots and clears/attempts per level",
                 .items = items, .n = n, .footer = "Esc back" };
    if (items)
        ui_list(&L);
    free(items), free(recs);
}

void menu_run(bool unlock_all)
{
    static const UiItem items[] = {
        { "Campaign", "the chambers, in order", false },
        { "Custom levels & editor", "build, save, test, share", false },
        { "Co-op escape", "two players, one way out (through a server)", false },
        { "Replays", "watch recorded runs", false },
        { "Records", "best times", false },
        { "How to play", "controls and rules", false },
        { "Quit", "", false },
    };
    UiList L = { .items = items, .n = 7 };
    for (;;) {
        char sub[128];
        const char *pad = input_joystick();
        snprintf(sub, sizeof sub, "player: %s    gamepad: %s    colour: %s (C switches)", player_name(),
                 pad ? pad : "none", g_truecolor ? "24-bit" : "256");
        L.keys = "c";
        L.title = "first-person rift puzzles, rendered in your terminal";
        L.subtitle = sub;
        L.footer = "Up/Down + Enter  (mouse works too)   Ctrl-Z suspend   Ctrl-C quit";
        int s = ui_list(&L);
        if (s >= 0 && L.key == 'c') { /* terminal without 24-bit colour support: use 256 */
            g_truecolor = !g_truecolor;
            scr_invalidate();
            continue;
        }
        switch (s) {
        case 0: campaign_menu(unlock_all); break;
        case 1: custom_menu(); break;
        case 2: lobby_menu(); break;
        case 3: replays_menu(); break;
        case 4: records_menu(); break;
        case 5: play_help(); break;
        default: return;
        }
    }
}

/* Play a file selected by the command line, using the same record ID as before. */
void menu_play_file(const char *path)
{
    char id[160], base[96];
    const char *slash = strrchr(path, '/');
    file_stem(slash ? slash + 1 : path, base, sizeof base);
    snprintf(id, sizeof id, "file/%s", base);
    play_path(path, id, false);
}
