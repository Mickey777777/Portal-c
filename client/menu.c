/*
 * menu.c - campaign, custom levels, replays, records and the main menu.
 * Command-line startup is in main.c; co-op sessions are in lobby.c.
 */
#include "menu.h"
#include "campaign.h"
#include "editor.h"
#include "level.h"
#include "lobby.h"
#include "library.h"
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
            snprintf(items[i].label, sizeof items[i].label, "%s", ents[i].name);
            if (clr) {
                char tb[16];
                fmt_time(r.best_ticks, tb, sizeof tb);
                Level tmp;
                char e[8];
                int par = level_load(ents[i].path, &tmp, e, sizeof e) == 0 ? tmp.par : 0;
                snprintf(items[i].detail, 64, "%s%s", tb, r.best_ticks <= (uint64_t)par * TICK_HZ ? " *" : "");
                cleared++;
            }
            items[i].locked = !unlock_all && !prev_clear;
            prev_clear = clr;
        }
        int s = (items && ids) ? campaign_select(ents, items, n, sel, cleared) : -1;
        if (s >= 0)
            sel = s;
        if (s >= 0 && !items[s].locked) {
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

static void custom_card(LibraryCard *card, int i, const UiList *list, void *arg)
{
    (void)list;
    const LevelEntry *entries = arg;
    if (!i) {
        level_blank(&card->level, 24, 14);
        card->has_map = true;
        snprintf(card->title, sizeof card->title, "Create a new level");
        snprintf(card->status, sizeof card->status, "New chamber");
        card->label[0] = "DEFAULT SIZE";
        snprintf(card->value[0], sizeof card->value[0], "24 x 14");
        card->label[1] = "MAXIMUM SIZE";
        snprintf(card->value[1], sizeof card->value[1], "%d x %d", LV_MAX_W, LV_MAX_H);
        snprintf(card->note, sizeof card->note, "Choose a size, then paint your chamber. Saved levels appear in ~/.portal-c/levels.");
        return;
    }
    const LevelEntry *e = &entries[i - 1];
    snprintf(card->status, sizeof card->status, "%s", !e->valid ? "Invalid level" : e->two ? "Two-player chamber" : "Solo chamber");
    card->label[0] = "MODIFIED";
    struct tm tm;
    localtime_r(&e->mtime, &tm);
    strftime(card->value[0], sizeof card->value[0], "%Y-%m-%d %H:%M", &tm);
    card->label[1] = "FILE SIZE";
    snprintf(card->value[1], sizeof card->value[1], "%ld bytes", e->size);
    if (library_load_level(card, e->path))
        snprintf(card->note, sizeof card->note, "%s", e->file);
}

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
        snprintf(items[0].label, 96, "Create a new level");
        for (int i = 0; i < n; i++) {
            snprintf(items[i + 1].label, sizeof items[i + 1].label, "%s", ents[i].name);
            snprintf(items[i + 1].detail, sizeof items[i + 1].detail, "%s",
                     !ents[i].valid ? "Invalid" : ents[i].two ? "Co-op" : "Solo");
        }
        char sub[64];
        snprintf(sub, sizeof sub, "%d saved", n);
        UiList L = { .title = "CUSTOM LEVELS & EDITOR", .subtitle = sub, .items = items,
                     .n = total, .sel = sel, .keys = "ed",
                     .footer = "Enter open   E edit   D delete   Esc back",
                     .pad_footer = "D-pad move   A open   Y edit   Start back" };
        LibraryPage page = { .kind = LIB_CUSTOM, .heading = "LEVELS", .column = "MODE",
                             .inspect = custom_card, .data = ents };
        int s = library_select(&L, &page);
        if (s >= 0)
            sel = s;
        if (s == 0) {
            if (L.key != 'd')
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

static const char *replay_kind(const char *file)
{
    return strncmp(file, "best-", 5) == 0 ? "Best" : strcmp(file, "last.rpl") == 0 ? "Last" : "File";
}

static void replay_card(LibraryCard *card, int i, const UiList *list, void *arg)
{
    (void)list;
    const RpFile *file = &((const RpFile *)arg)[i];
    Replay rp;
    if (rp_open(file->path, &rp) < 0) {
        snprintf(card->status, sizeof card->status, "Damaged recording");
        snprintf(card->note, sizeof card->note, "%s",
                 ui_hint("Press D to delete this replay.", "Use the keyboard to delete this replay (D)."));
        card->caption = "Playback unavailable";
        return;
    }
    char err[128];
    card->has_map = level_parse(rp.level_text, rp.hdr->level_len, &card->level, err, sizeof err) == 0;
    if (card->has_map)
        snprintf(card->title, sizeof card->title, "%s", card->level.name);
    snprintf(card->status, sizeof card->status, "%s recording", replay_kind(file->file));
    card->label[0] = "DURATION";
    fmt_time(rp.hdr->total_ticks, card->value[0], sizeof card->value[0]);
    card->label[1] = "PLAYER";
    snprintf(card->value[1], sizeof card->value[1], "%.24s", rp.hdr->player);
    if (card->has_map)
        snprintf(card->note, sizeof card->note, "%u shots   %u deaths   %u coins   |   %s",
                 rp.hdr->shots, rp.hdr->deaths, rp.hdr->coins, ui_hint("Space pause   +/- speed", "A pause   Back restart"));
    else {
        card->caption = "Map unavailable";
        snprintf(card->note, sizeof card->note, "%s", err);
    }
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
                Level lv;
                char error[80];
                if (level_parse(rp.level_text, rp.hdr->level_len, &lv, error, sizeof error) == 0)
                    snprintf(items[i].label, sizeof items[i].label, "%s", lv.name);
                else
                    snprintf(items[i].label, sizeof items[i].label, "%.64s", rp.hdr->level_id);
                snprintf(items[i].detail, sizeof items[i].detail, "%s %s", replay_kind(files[i].file), tb);
                rp_close(&rp);
            } else {
                snprintf(items[i].label, 128, "%s", files[i].file);
                snprintf(items[i].detail, 96, "damaged");
            }
        }
        char sub[64];
        snprintf(sub, sizeof sub, "%d recording%s", n, n == 1 ? "" : "s");
        UiList L = { .title = "REPLAYS", .subtitle = sub, .items = items, .n = n, .sel = sel,
                     .keys = "d", .footer = "Enter watch   D delete   Esc back",
                     .pad_footer = "D-pad move   A watch   Start back" };
        LibraryPage page = { .kind = LIB_REPLAYS, .heading = "RECORDINGS", .column = "RUN",
                             .empty = "No replays yet", .empty_note = "Clear a solo chamber to save your run.",
                             .inspect = replay_card, .data = files };
        int s = items ? library_select(&L, &page) : -1;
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
    return strncmp(((const Record *)a)->id, ((const Record *)b)->id, sizeof ((const Record *)a)->id);
}

static void record_card(LibraryCard *card, int i, const UiList *list, void *arg)
{
    const Record *r = &((const Record *)arg)[i];
    snprintf(card->status, sizeof card->status, "%.64s", r->id);
    snprintf(card->feature, sizeof card->feature, "%.31s", r->best_ticks ? list->items[i].detail : "--:--");
    card->caption = r->best_ticks ? "Best time" : "No clear yet";
    card->label[0] = "CLEARS / ATTEMPTS";
    snprintf(card->value[0], sizeof card->value[0], "%u / %u", r->clears, r->attempts);
    if (r->best_ticks) {
        card->label[1] = "RECORD HOLDER";
        snprintf(card->value[1], sizeof card->value[1], "%.24s", r->player);
        time_t t = (time_t)r->when;
        struct tm local;
        char day[24] = "";
        if (localtime_r(&t, &local))
            strftime(day, sizeof day, "%Y-%m-%d", &local);
        snprintf(card->note, sizeof card->note, "%u shots   %u deaths   %u coins   |   %s",
                 r->best_shots, r->best_deaths, r->best_coins, day);
    }
}

/* Records outlive their level files. Prefer the current chamber title when
 * its ID names a known collection, and keep the stored ID available. */
static void record_label(const Record *record, char *label, size_t cap)
{
    char id[sizeof record->id + 1];
    snprintf(id, sizeof id, "%.64s", record->id);
    const char *base = strchr(id, '/');
    snprintf(label, cap, "%s", base ? base + 1 : id);
    if (!base || !base[1] || strchr(base + 1, '/'))
        return;
    const char *dir = NULL, *sub = "";
    if (!strncmp(id, "campaign/", 9))
        dir = levels_dir();
    else if (!strncmp(id, "coop/", 5)) {
        dir = levels_dir();
        sub = "/coop";
    } else if (!strncmp(id, "custom/", 7) || !strncmp(id, "coop-custom/", 12))
        dir = custom_dir();
    if (dir) {
        Level lv;
        char path[PATH_CAP + 80], err[64];
        snprintf(path, sizeof path, "%s%s/%s.lvl", dir, sub, base + 1);
        if (level_load(path, &lv, err, sizeof err) == 0)
            snprintf(label, cap, "%s", lv.name);
    }
}

static void records_menu(void)
{
    Record *recs;
    int n = rec_all(&recs);
    if (n)
        qsort(recs, (size_t)n, sizeof *recs, cmp_rec);
    UiItem *items = calloc((size_t)n + 1, sizeof *items);
    for (int i = 0; items && i < n; i++) {
        record_label(&recs[i], items[i].label, sizeof items[i].label);
        if (recs[i].best_ticks)
            fmt_time(recs[i].best_ticks, items[i].detail, sizeof items[i].detail);
        else
            snprintf(items[i].detail, sizeof items[i].detail, "--:--");
    }
    char sub[64];
    snprintf(sub, sizeof sub, "%d chamber%s", n, n == 1 ? "" : "s");
    UiList L = { .title = "RECORDS", .subtitle = sub, .items = items, .n = n, .footer = "W/S move   Esc back",
                 .pad_footer = "D-pad move   Start back" };
    LibraryPage page = { .kind = LIB_RECORDS, .heading = "CHAMBERS", .column = "BEST TIME",
                         .empty = "No records yet", .empty_note = "Play a chamber to log your first attempt.",
                         .inspect = record_card, .data = recs };
    if (items)
        library_select(&L, &page);
    free(items), free(recs);
}

void menu_run(bool unlock_all)
{
    static const UiItem items[] = {
        { "Campaign", "Solve the chambers in order.", false },
        { "Custom levels & editor", "Play or build a custom chamber.", false },
        { "Co-op escape", "Solve a chamber with a partner.", false },
        { "Replays", "Watch a recorded run.", false },
        { "Records", "View your best chamber times.", false },
        { "How to play", "Learn the controls and rules.", false },
        { "Quit", "Return to the terminal.", false },
    };
    uint64_t launch_time = mono_ms();
    UiList L = { .items = items, .n = sizeof items / sizeof items[0], .keys = "c",
                 .draw = ui_draw_title, .draw_arg = &launch_time };
    for (;;) {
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
