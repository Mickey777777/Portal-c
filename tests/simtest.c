/*
 * simtest.c - headless tests for the first-person simulation.
 *
 *   1. every campaign level parses and is solvable: an "autopilot" script
 *      drives game_tick() through the level exactly like a player would
 *   2. replays are deterministic: the recorded inputs reproduce the run
 *   3. rift physics: velocity and view direction rotate through a rift
 *   4. the records file round-trips under fcntl locking
 *
 * Script words:
 *   g X Y   walk to (X,Y)          t DEG    face DEG (0=east, 90=south)
 *   f N     walk forward N ticks   w N      wait N ticks
 *   A / B   fire blue / orange     e        grab / drop cube
 *   J X Y   jump, then walk to (X,Y)
 *
 * usage: simtest LEVEL_DIR [REPLAY_OUT_DIR]
 */
#include "game.h"
#include "level.h"
#include "records.h"
#include "replay.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_fail;

#define CHECK(cond, ...)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("  FAIL: " __VA_ARGS__);                                                        \
            printf("\n");                                                                          \
            g_fail++;                                                                              \
        }                                                                                          \
    } while (0)

typedef struct {
    const char *file;
    const char *script;
} Solution;

static const Solution SOLUTIONS[] = {
    { "01_first_rift.lvl", "t 180 A t -23.63 B g 1.5 4.5 t 180 f 30 g 15.3 4.5" },
    { "02_heavy_lifting.lvl", "g 3.5 3.4 t -90 e g 5.5 5.45 t 90 e g 6.5 4.5 g 15.3 4.5" },
    { "03_leap.lvl", "g 5.3 2.5 J 8.5 2.5 g 23.5 2.5" },
    { "04_fling.lvl", "t 110.68 B t 0 A f 90 w 60 g 17.3 5.5" },
    { "05_delivery.lvl", "g 5.5 3.5 t 0 B t 180 A g 4.4 3.5 t 180 e g 1.4 3.5 t 180 f 25 "
                         "g 12.5 3.15 t -90 e g 14.3 3.5 t 0 f 25 g 3.5 6.3 g 3.5 8.5 g 15.3 8.5" },
    { "06_express.lvl", "t 122.1 B t -68.2 A g 2.4 4.5 t 180 e g 4.5 4.5 g 4.5 3.3 t -90 f 80 w 60 "
                        "g 11.4 8.5 t 180 e g 13 8.5 g 19.3 8.5" },
};

static Game G;
static RpRecorder REC;

static void tick(uint16_t btn, bool has_aim, float yaw)
{
    TickInput in = { btn, has_aim, yaw, 0.0f };
    rp_rec_push(&REC, G.tick, &in);
    game_tick(&G, &in);
}

static void walk_to(float tx, float ty)
{
    for (int i = 0; i < 900 && !G.won; i++) {
        float dx = tx - G.px, dy = ty - G.py;
        if (dx * dx + dy * dy < 0.12f * 0.12f)
            return;
        tick(IN_FWD, true, atan2f(dy, dx));
    }
}

static void run_script(const char *script)
{
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", script);
    char *save = NULL;
    for (char *w = strtok_r(buf, " ", &save); w && !G.won; w = strtok_r(NULL, " ", &save)) {
        char c = w[0];
        float a = 0, b = 0;
        if (c == 'g' || c == 'J') {
            a = (float)atof(strtok_r(NULL, " ", &save));
            b = (float)atof(strtok_r(NULL, " ", &save));
        } else if (c == 't' || c == 'f' || c == 'w') {
            a = (float)atof(strtok_r(NULL, " ", &save));
        }
        switch (c) {
        case 'g': walk_to(a, b); break;
        case 'J': tick(IN_JUMP | IN_FWD, false, 0); walk_to(a, b); break;
        case 't': tick(0, true, a * (float)M_PI / 180.0f); break;
        case 'f': for (int i = 0; i < (int)a && !G.won; i++) tick(IN_FWD, false, 0); break;
        case 'w': for (int i = 0; i < (int)a && !G.won; i++) tick(0, false, 0); break;
        case 'A': tick(IN_FIRE_A, false, 0); break;
        case 'B': tick(IN_FIRE_B, false, 0); break;
        case 'e': tick(IN_USE, false, 0); break;
        default: printf("  bad word %s\n", w); return;
        }
    }
    for (int i = 0; i < 300 && !G.won; i++)
        tick(0, false, 0);
}

static void test_level(const char *dir, const char *outdir, const Solution *s)
{
    char path[1024], err[128];
    snprintf(path, sizeof path, "%s/%s", dir, s->file);
    Level lv;
    printf("%-24s ", s->file);
    if (level_load(path, &lv, err, sizeof err) < 0) {
        printf("\n");
        CHECK(0, "%s: %s", s->file, err);
        return;
    }
    game_init(&G, &lv);
    rp_rec_reset(&REC);
    run_script(s->script);
    if (!G.won) {
        printf("\n");
        CHECK(0, "%s not solved: player at %.2f,%.2f z %.2f, deaths %d, portals %d/%d", s->file, G.px, G.py,
              G.pz, G.deaths, G.p[0].on, G.p[1].on);
        return;
    }
    uint32_t win = G.win_tick;
    char tb[16];
    fmt_time(win, tb, sizeof tb);
    printf("solved in %-8s deaths %d shots %d  ", tb, G.deaths, G.shots);

    Game *r = malloc(sizeof *r);
    game_init(r, &lv);
    size_t ri = 0;
    while (!r->won && r->tick < win + 10) {
        TickInput in = { 0, false, 0, 0 };
        if (ri < REC.n && REC.ev[ri].tick == r->tick) {
            in.btn = REC.ev[ri].btn;
            in.has_aim = REC.ev[ri].has_aim;
            in.aim = REC.ev[ri].aim;
            in.pitch = REC.ev[ri].pitch;
            ri++;
        }
        game_tick(r, &in);
    }
    bool same = r->won && r->win_tick == win;
    printf("replay %s\n", same ? "identical" : "DIFFERENT");
    CHECK(same, "%s replay diverged", s->file);
    free(r);
    if (outdir) {
        char rp[1024];
        snprintf(rp, sizeof rp, "%s/%.*s.rpl", outdir, (int)(strlen(s->file) - 4), s->file);
        rp_save(rp, &REC, s->file, &lv, win, G.deaths, G.shots, G.coins);
    }
}

static void test_physics(void)
{
    printf("rift physics             ");
    Level lv;
    level_blank(&lv, 12, 12);
    lv.sx = 3;
    lv.sy = 5;
    game_init(&G, &lv);
    /* blue on the west wall in front of the player, orange on the north wall */
    G.p[0] = (Portal){ true, 0, 5, 1, 0 };
    G.p[1] = (Portal){ true, 7, 0, 0, 1 };
    G.yaw = (float)M_PI;
    G.vx = -8.0f; /* fast, as if launched */
    G.ground = false;
    G.pz = 0.5f;
    bool tele = false;
    for (int i = 0; i < 60 && !tele; i++) {
        TickInput in = { 0, false, 0, 0 };
        game_tick(&G, &in);
        tele = (G.fx & FX_TELEPORT) != 0;
    }
    float spd = hypotf(G.vx, G.vy);
    CHECK(tele, "no teleport happened");
    CHECK(G.vy > 6.0f && fabsf(G.vx) < 0.5f, "exit velocity %.2f,%.2f should point south", G.vx, G.vy);
    CHECK(fabsf(G.yaw - (float)M_PI_2) < 0.05f, "view should turn south, yaw %.2f", G.yaw);
    printf("in 8.0 west -> out %.1f south, view turned %.0f deg\n", spd, 90.0);
}

static void test_records(void)
{
    printf("records file locking     ");
    char tmpl[] = "/tmp/portal-c-test-XXXXXX";
    char *dir = mkdtemp(tmpl);
    if (!dir) {
        CHECK(0, "mkdtemp");
        return;
    }
    setenv("HOME", dir, 1);
    rec_attempt("t/one");
    rec_attempt("t/one");
    RunStats a = { 600, 4, 1, 0 }, b = { 500, 6, 0, 1 }, c = { 700, 1, 0, 0 };
    bool nb;
    rec_clear("t/one", &a, &nb, NULL);
    CHECK(nb, "first clear should be a best");
    rec_clear("t/one", &b, &nb, NULL);
    CHECK(nb, "faster clear should be a best");
    rec_clear("t/one", &c, &nb, NULL);
    CHECK(!nb, "slower clear must not be a best");
    rec_attempt("t/two");
    Record r;
    CHECK(rec_get("t/one", &r) && r.best_ticks == 500 && r.clears == 3 && r.attempts == 2,
          "record mismatch: best %u clears %u attempts %u", r.best_ticks, r.clears, r.attempts);
    Record *all;
    int n = rec_all(&all);
    CHECK(n == 2, "expected 2 records, got %d", n);
    free(all);
    printf("best %u ticks, %u clears, %u attempts\n", r.best_ticks, r.clears, r.attempts);
    char cmd[256];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    if (system(cmd) != 0)
        printf("  (could not remove %s)\n", dir);
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : "levels";
    const char *outdir = argc > 2 ? argv[2] : NULL;
    printf("== Portal-c simulation tests ==\n");
    for (size_t i = 0; i < sizeof SOLUTIONS / sizeof *SOLUTIONS; i++)
        test_level(dir, outdir, &SOLUTIONS[i]);
    test_physics();
    test_records();
    rp_rec_free(&REC);
    printf("%s (%d failure%s)\n", g_fail ? "FAILED" : "ALL PASSED", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
