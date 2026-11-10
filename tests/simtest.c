/*
 * simtest.c - headless tests for the first-person simulation.
 *
 *   1. every campaign level parses and is solvable: an "autopilot" script
 *      drives game_tick() through the level exactly like a player would
 *   2. replays are deterministic: the recorded inputs reproduce the run
 *   3. rift physics: velocity and view direction rotate through a rift
 *   4. the records file round-trips under fcntl locking
 *   5. every co-op chamber is solvable by two players: two simulations run
 *      side by side and exchange snapshots (coop.c) like the network would,
 *      once directly and once with every snapshot arriving 0.1 s late
 *   6. the rules that settle a cube or a wall face claimed by both players
 *
 * Script words:
 *   g X Y   walk to (X,Y)          t DEG    face DEG (0=east, 90=south)
 *   f N     walk forward N ticks   w N      wait N ticks
 *   A / B   fire blue / orange     e        grab / drop cube
 *   J X Y   jump, then walk to (X,Y)
 *   @1 @2   co-op: the words that follow are for this player (the other waits)
 *
 * usage: simtest LEVEL_DIR [REPLAY_OUT_DIR]
 */
#include "coop.h"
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

/* co-op chambers: two players take turns acting, the other one stands still */
static const Solution COOP_SOLUTIONS[] = {
    { "01_hold_the_door.lvl", "@1 g 4.5 3.5 @2 g 6.5 2.5 g 8.5 2.5 g 10.5 3.5 @1 g 6.5 4.5 g 8.5 4.5 g 14.7 3.5 "
                              "@2 g 14.7 3.5" },
    { "02_counterweight.lvl", "@2 g 7.5 3.5 @1 g 6.5 2.5 g 3.4 2.5 t 180 e g 6.5 2.5 g 10.8 4.5 t 0 e w 20 g 10.3 4.5 g 11.5 2.5 "
                              "@2 g 12.5 2.5 g 14.5 2.5 g 16.5 3.5 @1 g 12.5 4.5 g 14.5 4.5 g 18.7 3.5 @2 g 18.7 3.5" },
    { "03_leap_of_faith.lvl", "@2 g 4.5 4.5 @1 g 6.5 2.5 t 0 f 12 w 100 g 18.5 2.5 @2 g 6.5 5.5 g 14.5 5.5 g 20.7 3.5 "
                              "@1 g 20.7 3.5" },
    { "04_lend_a_rift.lvl", "@1 g 3.5 2.5 t 90 A g 17.5 2.5 t 90 B @2 g 3.5 7.5 t 90 f 30 g 17.5 5.5 "
                            "@1 g 19.5 2.5 g 19.5 4.5 g 19.7 6.5 @2 g 19.7 6.5" },
    { "05_courier.lvl", "@2 g 3.5 2.5 t 90 A g 14.5 2.5 t 90 B @1 g 14.5 7.5 t 90 f 14 g 3.5 6.6 t -90 e g 3.5 7.5 t 90 "
                        "f 14 g 13.1 5.5 t 180 e w 20 g 16.5 5.5 g 18.5 5.5 @2 g 19.5 2.5 g 19.5 4.5 g 20.7 6.5 "
                        "@1 g 20.7 6.5" },
    { "06_runway.lvl", "@1 t 0 A g 4.5 5.5 g 11.5 5.5 t -104.04 B g 4.5 5.5 g 4.5 3.5 @2 g 17.5 3.5 t 180 A g 15.5 5.5 "
                       "g 13.5 5.5 t -75.96 B g 16.5 5.5 @1 t 0 f 12 w 110 g 20.7 3.5 @2 g 20.7 3.5" },
};

static Game G;
static RpRecorder REC;

/* two players: P[0] is the first one.  Snapshots travel through a delay line
 * of LAG ticks, like a network link would add. */
#define MAX_LAG 16
static Game P[2];
static bool COOP;
static int ACT, LAG;
static CoopSnap WIRE[2][MAX_LAG + 1];
static uint32_t WIRE_N;

static Game *cur(void)
{
    return COOP ? &P[ACT] : &G;
}

static bool done(void)
{
    return COOP ? P[0].won && P[1].won : G.won;
}

static void coop_exchange(void)
{
    int slot = (int)(WIRE_N % (uint32_t)(LAG + 1));
    for (int k = 0; k < 2; k++) {
        if (P[k].fx & FX_COIN)
            game_take_coin(&P[1 - k], P[k].coin_x, P[k].coin_y);
        if (P[k].won && !P[1 - k].won)
            game_finish(&P[1 - k], P[k].win_tick);
        if (WIRE_N >= (uint32_t)LAG) { /* what this player sent LAG ticks ago arrives now */
            CoopSnap old = WIRE[k][(slot + 1) % (LAG + 1)];
            if (LAG == 0)
                coop_snap(&P[k], &old);
            coop_apply(&P[1 - k], &old, k == 1, 1.0f);
        }
        coop_snap(&P[k], &WIRE[k][slot]);
    }
    WIRE_N++;
}

static void tick(uint16_t btn, bool has_aim, float yaw)
{
    TickInput in = { btn, has_aim, yaw, 0.0f }, idle = { 0, false, 0.0f, 0.0f };
    if (!COOP) {
        rp_rec_push(&REC, G.tick, &in);
        game_tick(&G, &in);
        return;
    }
    game_tick(&P[ACT], &in);
    game_tick(&P[1 - ACT], &idle);
    coop_exchange();
}

static void walk_to(float tx, float ty)
{
    for (int i = 0; i < 900 && !done(); i++) {
        float dx = tx - cur()->px, dy = ty - cur()->py;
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
    for (char *w = strtok_r(buf, " ", &save); w && !done(); w = strtok_r(NULL, " ", &save)) {
        char c = w[0];
        float a = 0, b = 0;
        if (c == 'g' || c == 'J') {
            a = (float)atof(strtok_r(NULL, " ", &save));
            b = (float)atof(strtok_r(NULL, " ", &save));
        } else if (c == 't' || c == 'f' || c == 'w') {
            a = (float)atof(strtok_r(NULL, " ", &save));
        }
        switch (c) {
        case '@': ACT = w[1] == '2' ? 1 : 0; break;
        case 'g': walk_to(a, b); break;
        case 'J': tick(IN_JUMP | IN_FWD, false, 0); walk_to(a, b); break;
        case 't': tick(0, true, a * (float)M_PI / 180.0f); break;
        case 'f': for (int i = 0; i < (int)a && !done(); i++) tick(IN_FWD, false, 0); break;
        case 'w': for (int i = 0; i < (int)a && !done(); i++) tick(0, false, 0); break;
        case 'A': tick(IN_FIRE_A, false, 0); break;
        case 'B': tick(IN_FIRE_B, false, 0); break;
        case 'e': tick(IN_USE, false, 0); break;
        default: printf("  bad word %s\n", w); return;
        }
        if (getenv("SIMTEST_TRACE") && COOP)
            printf("\n    %-3s P1 %5.2f,%5.2f held %2d  P2 %5.2f,%5.2f held %2d  doors %d  cube %.2f,%.2f,%.2f", w, P[0].px,
                   P[0].py, P[0].held, P[1].px, P[1].py, P[1].held, game_door_mask(&P[ACT]), P[ACT].cube[0].x,
                   P[ACT].cube[0].y, P[ACT].cube[0].z);
    }
    for (int i = 0; i < 300 && !done(); i++)
        tick(0, false, 0);
}

static void coop_begin(const Level *lv, int lag)
{
    COOP = true;
    ACT = 0;
    LAG = lag;
    WIRE_N = 0;
    game_init_coop(&P[0], lv, 0);
    game_init_coop(&P[1], lv, 1);
}

static void test_coop_level(const char *dir, const Solution *s)
{
    char path[1024], err[128];
    snprintf(path, sizeof path, "%s/coop/%s", dir, s->file);
    Level lv;
    printf("coop/%-19s ", s->file);
    if (level_load(path, &lv, err, sizeof err) < 0) {
        printf("\n");
        CHECK(0, "%s: %s", s->file, err);
        return;
    }
    CHECK(lv.two, "%s has no start for the second player", s->file);
    static const int LAGS[2] = { 0, 6 };
    for (int v = 0; v < 2; v++) {
        coop_begin(&lv, LAGS[v]);
        run_script(s->script);
        bool ok = P[0].won && P[1].won;
        if (!ok) {
            printf("\n");
            CHECK(0, "%s not solved (lag %d): P1 %.2f,%.2f%s  P2 %.2f,%.2f%s  deaths %d+%d  doors %d", s->file, LAGS[v],
                  P[0].px, P[0].py, P[0].at_exit ? " at exit" : "", P[1].px, P[1].py, P[1].at_exit ? " at exit" : "",
                  P[0].deaths, P[1].deaths, game_door_mask(&P[0]));
            COOP = false;
            return;
        }
        if (v == 0) {
            char tb[16];
            fmt_time(P[0].win_tick, tb, sizeof tb);
            printf("solved in %-8s deaths %d  ", tb, P[0].deaths + P[1].deaths);
        } else {
            printf("with 0.1 s lag: solved\n");
        }
    }
    COOP = false;
}

static void test_coop_rules(void)
{
    printf("co-op claims             ");
    Level lv;
    level_blank(&lv, 12, 8);
    lv.sx = 3;
    lv.sy = 3;
    lv.two = true;
    lv.tx = 5;
    lv.ty = 3;
    lv.tface = 2;
    lv.ncube = 1;
    lv.cx[0] = 4;
    lv.cy[0] = 3;
    coop_begin(&lv, 3);
    /* both grab the cube between them in the same tick */
    TickInput use = { IN_USE, false, 0.0f, 0.0f }, idle = { 0, false, 0.0f, 0.0f };
    game_tick(&P[0], &use);
    game_tick(&P[1], &use);
    CHECK(P[0].held == 0 && P[1].held == 0, "both should have grabbed it at first");
    coop_exchange();
    for (int i = 0; i < 20; i++) {
        game_tick(&P[0], &idle);
        game_tick(&P[1], &idle);
        coop_exchange();
    }
    CHECK(P[0].held == 0 && !P[0].cube[0].remote, "the first player keeps a cube grabbed at the same time");
    CHECK(P[1].held == -1 && P[1].cube[0].remote && P[1].cube[0].held, "the second player lets go and sees it carried");
    /* the first player drops it, the second one takes it over */
    game_tick(&P[0], &use);
    game_tick(&P[1], &idle);
    coop_exchange();
    for (int i = 0; i < 40; i++) {
        game_tick(&P[0], &idle);
        game_tick(&P[1], &idle);
        coop_exchange();
    }
    CHECK(P[0].held == -1 && !P[1].cube[0].held, "dropped cube should be free on both sides");
    P[1].px = P[1].cube[0].x + 0.8f; /* step up to it */
    game_tick(&P[0], &idle);
    game_tick(&P[1], &use);
    coop_exchange();
    for (int i = 0; i < 20; i++) {
        game_tick(&P[0], &idle);
        game_tick(&P[1], &idle);
        coop_exchange();
    }
    CHECK(P[1].held == 0 && P[0].cube[0].remote && P[0].cube[0].held, "the second player carries it now");
    CHECK(fabsf(P[0].cube[0].x - P[1].cube[0].x) < 0.01f, "both sides see the cube in the same place");

    /* both open a rift on the same wall face in the same tick */
    coop_begin(&lv, 3);
    TickInput fire = { IN_FIRE_A, true, (float)M_PI, 0.0f };
    P[1].py = P[0].py; /* same row, both look west at the same panel */
    game_tick(&P[0], &fire);
    game_tick(&P[1], &fire);
    CHECK(P[0].p[0].on && P[1].p[0].on, "both shots should land at first");
    coop_exchange();
    for (int i = 0; i < 20; i++) {
        game_tick(&P[0], &idle);
        game_tick(&P[1], &idle);
        coop_exchange();
    }
    CHECK(P[0].p[0].on && !P[0].p[2].on, "the first player's rift stays on a face both claimed");
    CHECK(!P[1].p[0].on && P[1].p[2].on, "the second player's closes and shows the partner's");
    printf("cube and wall-face ties go to the first player\n");
    COOP = false;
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
    COOP = false;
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
    for (size_t i = 0; i < sizeof COOP_SOLUTIONS / sizeof *COOP_SOLUTIONS; i++)
        test_coop_level(dir, &COOP_SOLUTIONS[i]);
    test_coop_rules();
    test_physics();
    test_records();
    rp_rec_free(&REC);
    printf("%s (%d failure%s)\n", g_fail ? "FAILED" : "ALL PASSED", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
