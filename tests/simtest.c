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
 *   7. the squeezed window: a narrowed terminal window pushes the halves of a
 *      bridge together, but only for the player standing on a clamp plate
 *   8. rifts on floors and ceilings: a fall turns into a flight out of a wall,
 *      gets faster between a floor and a ceiling rift, an up pad reaches a
 *      ceiling rift - and the levels built on that cannot be cleared without
 *   9. eye plates: a look from the middle of a plate at its picture closes the
 *      bridge and looking away opens it; the paint lies where the plate's eye
 *      sees it and nowhere else
 *  10. perspective cubes: carried, a cube keeps the size it has in its
 *      carrier's view - small when set down close by, big far away - stops at
 *      walls, grates and the ceiling, is not set down on anybody, and presses
 *      the heavy button only when it is big
 *  11. gaps in the floor: deadly, until a perspective cube that just fits
 *      fills one - then it is ground, a rift sticks to it, and both go again
 *      when the cube is picked out
 *  12. rifts on cubes: a perspective cube stays in the air where it is left; a
 *      rift sticks to the side of a big one, goes where the cube goes, lets a
 *      player in and out, and closes when the cube gets too small
 *
 * Script words:
 *   g X Y   walk to (X,Y)          t DEG    face DEG (0=east, 90=south)
 *   f N     walk forward N ticks   w N      wait N ticks
 *   A / B   fire blue / orange     e        grab / drop cube
 *   J X Y   jump, then walk to (X,Y)
 *   a Y P   face Y degrees, look P degrees up (+) or down (-); the other words keep that pitch
 *   G X Y   walk to (X,Y), or until a rift takes you
 *   @1 @2   co-op: the words that follow are for this player (the other waits)
 *   s PCT   co-op: this player's window is now PCT percent of the way squeezed
 *
 * usage: simtest LEVEL_DIR [REPLAY_OUT_DIR]
 */
#include "coop.h"
#include "game.h"
#include "level.h"
#include "look.h"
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
    /* rifts on floors and ceilings */
    { "07_trapdoor.lvl", "a 8.13 11.2 B a 45 -23 A G 3.5 3.5 w 60 a 0 0 g 12.5 4.5 g 13.3 3.5" },
    { "08_free_fall.lvl", "a 0 35 B a 0 -16.7 A G 5.5 2.5 w 110 a 138.37 0 B w 100 a 0 0 g 19.3 6.5" },
    { "09_skyward.lvl", "a 0 35 A a 110.56 0 B G 4.5 2.5 w 90 a 0 0 g 17.3 6.5" },
    { "10_relay.lvl", "a 26.57 32.05 A a 0 13.13 B G 4.5 3.5 w 60 a 0 -57 A w 110 a 151.93 0 B w 100 a 0 0 g 21.3 6.5" },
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
    { "07_narrow_escape.lvl", "@1 g 6.5 7.5 g 12.5 7.5 s 100 w 60 @2 g 6.5 4.5 g 19.5 4.5 s 100 w 20 "
                              "@1 s 0 g 6.5 7.5 g 6.5 3.5 g 24.7 3.5 @2 s 0 g 24.7 4.5" },
    /* the first player looks from the plate on the ledge while the second one crosses; then the other way round */
    { "08_point_of_view.lvl", "@1 g 6.5 1.5 g 13.5 1.5 t 90 w 60 @2 g 6.5 7.5 g 20.5 7.5 g 23.5 4.5 g 23.5 1.5 g 22.5 1.5 "
                              "t 148.57 w 60 @1 g 6.5 1.5 g 6.5 6.5 g 26.7 6.5 @2 g 23.5 1.5 g 26.7 7.5" },
    /* the first player picks the cube up from two steps back and carries it to the acid: to its eyes nothing changes,
     * but the cube is on the far bank, and big.  The second one takes it from afar and sets it on the heavy button. */
    { "09_sense_of_scale.lvl", "@2 g 14.5 9.0 @1 a 0 -10.76 e a 0 0 g 7.6 5.5 w 5 e w 40 @2 a -110.5 0 e g 20.0 9.0 "
                               "g 21.5 7.3 a -90 0 w 5 e w 30 @1 g 7.5 1.5 g 12.5 1.5 g 16.5 9.0 g 19.0 9.0 g 24.7 5.5 "
                               "@2 g 24.7 6.5" },
    /* the first player hangs the cube on the far wall, over the acid; the second one opens a rift on its side and one on
     * the white wall, walks through, and stands on the button that lets the first one follow */
    { "10_thin_air.lvl", "@1 a -14.04 -5.27 e g 7.6 2.5 a 0 1.5 w 5 e w 30 @2 g 7.5 6.5 a -18.6 1.4 A g 2.5 7.5 a 180 0 B "
                         "G 0.6 7.5 w 20 g 17.5 7.5 @1 g 3.5 4.3 g 3.5 6.5 g 2.5 7.5 G 0.6 7.5 w 20 g 14.5 1.3 @2 g 15.5 1.3" },
};

static Game G;
static RpRecorder REC;
static float PITCH; /* where the script looks up or down: the 'a' word */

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
    TickInput in = { btn, has_aim, yaw, PITCH }, idle = { 0, false, 0.0f, 0.0f };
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

/* walk to (tx,ty) until there - or until a rift takes you somewhere else */
static void walk_into(float tx, float ty)
{
    for (int i = 0; i < 900 && !done(); i++) {
        float dx = tx - cur()->px, dy = ty - cur()->py;
        if (dx * dx + dy * dy < 0.12f * 0.12f)
            return;
        tick(IN_FWD, true, atan2f(dy, dx));
        if (cur()->fx & FX_TELEPORT)
            return;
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
        if (c == 'g' || c == 'J' || c == 'G' || c == 'a') {
            a = (float)atof(strtok_r(NULL, " ", &save));
            b = (float)atof(strtok_r(NULL, " ", &save));
        } else if (c == 't' || c == 'f' || c == 'w' || c == 's') {
            a = (float)atof(strtok_r(NULL, " ", &save));
        }
        switch (c) {
        case '@': ACT = w[1] == '2' ? 1 : 0; break;
        case 'g': walk_to(a, b); break;
        case 'G': walk_into(a, b); break;
        case 'a': PITCH = b * (float)M_PI / 180.0f; tick(0, true, a * (float)M_PI / 180.0f); break;
        case 'J': tick(IN_JUMP | IN_FWD, false, 0); walk_to(a, b); break;
        case 't': tick(0, true, a * (float)M_PI / 180.0f); break;
        case 'f': for (int i = 0; i < (int)a && !done(); i++) tick(IN_FWD, false, 0); break;
        case 'w': for (int i = 0; i < (int)a && !done(); i++) tick(0, false, 0); break;
        case 'A': tick(IN_FIRE_A, false, 0); break;
        case 'B': tick(IN_FIRE_B, false, 0); break;
        case 'e': tick(IN_USE, false, 0); break;
        case 's': cur()->squeeze = a / 100.0f; break;
        default: printf("  bad word %s\n", w); return;
        }
        if (getenv("SIMTEST_TRACE") && !COOP)
            printf("\n    %-3s %5.2f,%5.2f z %5.2f v %6.2f,%6.2f,%6.2f yaw %4.0f pitch %5.2f rifts %d%d (%d,%d,%d)(%d,%d,%d) deaths %d",
                   w, G.px, G.py, G.pz, G.vx, G.vy, G.vz, G.yaw * 57.2958f, G.pitch, G.p[0].on, G.p[1].on, G.p[0].x,
                   G.p[0].y, G.p[0].nz, G.p[1].x, G.p[1].y, G.p[1].nz, G.deaths);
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

/* both players stand still for n ticks */
static void settle(int n)
{
    TickInput idle = { 0, false, 0.0f, 0.0f };
    for (int i = 0; i < n; i++) {
        game_tick(&P[0], &idle);
        game_tick(&P[1], &idle);
        coop_exchange();
    }
}

/* six bridge cells over acid, a clamp plate on each bank, a cube */
static const char BRIDGE_LVL[] = "name: bridge\nface: E\nface2: W\nmap:\n"
                                 "XXXXXXXXXXXXXX\n"
                                 "X.W.~~~~~~.WBX\n"
                                 "X.S.HHHHHH.T.X\n"
                                 "XXXXXXXXXXXXXX\n";
/* a bridge two cells wide and four long, running north-south; the plate behind the second player */
static const char BRIDGE_NS_LVL[] = "name: bridge ns\nface: S\nface2: N\nmap:\n"
                                    "XXXXXX\nX.S..X\nX.HH.X\nX.HH.X\nX.HH.X\nX.HH.X\nX.W..X\nX.T..X\nXXXXXX\n";

static void test_squeeze_bridge(void)
{
    printf("squeezed window          ");
    Level lv, back;
    char err[96] = "", text[512];
    CHECK(level_parse(BRIDGE_LVL, sizeof BRIDGE_LVL - 1, &lv, err, sizeof err) == 0, "bridge level: %s", err);
    CHECK(lv.t[2][4] == T_BRIDGE && lv.t[2][9] == T_BRIDGE && lv.t[1][2] == T_CLAMP && lv.t[1][11] == T_CLAMP,
          "'H' should be a bridge cell and 'W' a clamp plate");
    size_t n = level_serialize(&lv, text, sizeof text);
    CHECK(n > 0 && level_parse(text, n, &back, err, sizeof err) == 0 && memcmp(lv.t, back.t, sizeof lv.t) == 0,
          "a level with a bridge should survive saving and loading");

    /* a narrow window alone moves nothing: somebody has to stand on a plate */
    coop_begin(&lv, 3);
    P[0].squeeze = 1.0f;
    settle(120);
    CHECK(P[0].bridge == 0.0f && P[1].bridge == 0.0f, "a squeeze away from the plates should not move the bridge (%.2f)",
          P[0].bridge);
    CHECK(!game_bridge_deck(&P[0], 4.2f, 2.5f), "an open bridge should have no deck, not even at the bank");

    /* on the plate: the halves slide out and meet, on both players' side */
    P[0].py = 1.5f;
    settle(1);
    CHECK(P[0].bridge > 0.0f && P[0].bridge < 0.2f, "the halves should slide, not jump (%.2f after one tick)", P[0].bridge);
    settle(120);
    CHECK(P[0].bridge == 1.0f, "a full squeeze on a plate should join the bridge (%.2f)", P[0].bridge);
    CHECK(P[1].bridge == 1.0f, "the partner should see the bridge joined too (%.2f)", P[1].bridge);
    CHECK(game_bridge_deck(&P[1], 7.0f, 2.5f), "a joined bridge should have deck in the middle");
    CHECK(game_clamp_squeeze(&P[1], 2, 1) == 1.0f && game_clamp_squeeze(&P[1], 11, 1) < 0.0f,
          "the partner should see which plate is held, and how hard (%.2f, %.2f)", game_clamp_squeeze(&P[1], 2, 1),
          game_clamp_squeeze(&P[1], 11, 1));

    /* the partner walks across; a cube can lie on the deck */
    ACT = 1;
    walk_to(3.5f, 2.5f);
    CHECK(P[1].deaths == 0 && P[1].px < 4.0f, "the partner should cross a joined bridge (at %.2f, deaths %d)", P[1].px,
          P[1].deaths);
    P[0].cube[0].x = 7.0f;
    P[0].cube[0].y = 2.5f;
    settle(30);
    CHECK(P[0].cube[0].alive && (int)P[0].cube[0].x == 7, "a cube should rest on the deck");

    /* half a squeeze: each half is out by a quarter of the span, the middle is open */
    P[0].squeeze = 0.5f;
    settle(30);
    CHECK(!P[0].cube[0].alive, "a cube over the gap should dissolve");
    settle(90);
    CHECK(fabsf(P[0].bridge - 0.5f) < 0.01f && fabsf(P[1].bridge - 0.5f) < 0.02f, "half a squeeze should half-close it (%.2f %.2f)",
          P[0].bridge, P[1].bridge);
    CHECK(game_bridge_deck(&P[1], 5.0f, 2.5f) && game_bridge_deck(&P[1], 9.0f, 2.5f), "both halves should be out by 1.5 cells");
    CHECK(!game_bridge_deck(&P[1], 7.0f, 2.5f) && !game_bridge_deck(&P[1], 5.8f, 2.5f), "the middle should still be open");

    /* widening the window again drops whoever is on the bridge */
    P[0].squeeze = 1.0f;
    settle(60);
    walk_to(7.0f, 2.5f);
    CHECK(P[1].deaths == 0 && fabsf(P[1].px - 7.0f) < 0.2f, "the partner should stand in the middle of the bridge");
    P[0].squeeze = 0.0f;
    settle(60);
    CHECK(P[1].deaths == 1, "the bridge should come apart under the partner (deaths %d)", P[1].deaths);

    /* stepping off the plate lets go of the bridge */
    P[0].squeeze = 1.0f;
    settle(60);
    CHECK(P[0].bridge == 1.0f, "the bridge should join again");
    P[0].py = 2.5f;
    settle(120);
    CHECK(P[0].bridge == 0.0f && P[1].bridge == 0.0f, "leaving the plate should let go of the bridge (%.2f)", P[0].bridge);

    /* a bridge runs the way it is longer, however wide it is - and the second player can hold it just as well */
    CHECK(level_parse(BRIDGE_NS_LVL, sizeof BRIDGE_NS_LVL - 1, &lv, err, sizeof err) == 0, "north-south level: %s", err);
    coop_begin(&lv, 0);
    P[1].py = 6.5f;
    P[1].squeeze = 0.5f;
    settle(120);
    CHECK(fabsf(P[0].bridge - 0.5f) < 0.01f, "the second player's squeeze should move the first player's bridge (%.2f)", P[0].bridge);
    CHECK(game_bridge_deck(&P[0], 2.5f, 2.5f) && game_bridge_deck(&P[0], 2.5f, 5.5f), "north-south halves should be out by a cell");
    CHECK(!game_bridge_deck(&P[0], 2.5f, 3.6f) && !game_bridge_deck(&P[0], 2.5f, 4.4f), "north-south middle should be open");
    CHECK(game_bridge_deck(&P[0], 3.5f, 2.5f) && !game_bridge_deck(&P[0], 3.5f, 3.6f) && game_bridge_deck(&P[0], 3.5f, 5.5f),
          "the second lane of a wide bridge should move like the first");
    printf("a plate and a narrow window join the bridge, letting go drops it\n");
    COOP = false;
}

/* an eye plate north-west of eight bridge cells, a pillar in the acid south of them */
static const char EYE_LVL[] = "name: eye\nface: E\nface2: W\nmap:\n"
                              "XXXXXXXXXXXXXXXX\n"
                              "X.I.~~~~~~~~...X\n"
                              "X.S.HHHHHHHH.T.X\n"
                              "X...~~~~X~~~...X\n"
                              "X...~~~~~~~~...X\n"
                              "XXXXXXXXXXXXXXXX\n";

/* where the ray (u,w) of eye plate k is when its x (wall_x >= 0) or its y (wall_y >= 0) reaches that value */
static void eye_spot(const Game *g, int k, float u, float w, float wall_x, float wall_y, float p[3])
{
    const Eye *e = &g->eye[k];
    float ex = (float)e->x + 0.5f, ey = (float)e->y + 0.5f, rx = e->dx - u * e->dy, ry = e->dy + u * e->dx;
    float depth = wall_x >= 0.0f ? (wall_x - ex) / rx : (wall_y - ey) / ry;
    p[0] = ex + depth * rx;
    p[1] = ey + depth * ry;
    p[2] = EYE_H + depth * w;
}

static void test_eye_plate(void)
{
    printf("eye plate                ");
    Level lv, back;
    char err[96] = "", text[512];
    CHECK(level_parse(EYE_LVL, sizeof EYE_LVL - 1, &lv, err, sizeof err) == 0, "eye level: %s", err);
    CHECK(lv.t[1][2] == T_EYE, "'I' should be an eye plate");
    size_t n = level_serialize(&lv, text, sizeof text);
    CHECK(n > 0 && level_parse(text, n, &back, err, sizeof err) == 0 && memcmp(lv.t, back.t, sizeof lv.t) == 0,
          "a level with an eye plate should survive saving and loading");

    coop_begin(&lv, 3);
    const Eye *e = &P[0].eye[0];
    float look = atan2f(e->dy, e->dx), away = look + (float)M_PI;
    CHECK(P[0].neye == 1 && P[1].neye == 1 && e->x == 2 && e->y == 1, "the plate should be found (%d)", P[0].neye);
    CHECK(fabsf(e->dx - 0.9839f) < 0.001f && fabsf(e->dy - 0.1789f) < 0.001f,
          "the plate should look at the middle of the bridge (%.3f %.3f)", e->dx, e->dy);

    /* the right direction from beside the plate is nothing; neither is standing on it with your back to the picture */
    P[0].yaw = look;
    settle(60);
    CHECK(!P[0].sight && P[0].bridge == 0.0f, "a look from beside the plate should not move the bridge");
    P[0].px = 2.8f;
    P[0].py = 1.3f;
    P[0].yaw = away;
    settle(60);
    CHECK(fabsf(P[0].px - 2.5f) < 0.01f && fabsf(P[0].py - 1.5f) < 0.01f, "the plate should draw you to its middle (%.2f,%.2f)",
          P[0].px, P[0].py);
    CHECK(!P[0].sight && P[0].bridge == 0.0f && game_on_eye(&P[0]) == 1 && game_on_eye(&P[1]) == 2,
          "standing on the plate with your back to the picture should not move the bridge");

    /* from the middle, looking at it: the halves slide out and meet, on both players' side */
    P[0].yaw = look;
    settle(1);
    CHECK(P[0].sight && P[0].bridge > 0.0f && P[0].bridge < 0.2f, "the halves should slide, not jump (%.2f after one tick)",
          P[0].bridge);
    settle(120);
    CHECK(P[0].bridge == 1.0f && P[1].bridge == 1.0f, "a look at the picture should join the bridge (%.2f %.2f)", P[0].bridge,
          P[1].bridge);
    CHECK(game_eye_held(&P[0], 0) && game_eye_held(&P[1], 0), "both should see the plate held");
    ACT = 1;
    walk_to(3.5f, 2.5f);
    CHECK(P[1].deaths == 0 && P[1].px < 4.0f, "the partner should cross the bridge (at %.2f, deaths %d)", P[1].px, P[1].deaths);

    /* a little to the side still counts, far to the side or at your feet does not */
    P[0].yaw = look + 0.15f;
    settle(60);
    CHECK(P[0].bridge == 1.0f, "the picture is still in view a little to the side (%.2f)", P[0].bridge);
    P[0].yaw = look + 0.40f;
    settle(60);
    CHECK(P[0].bridge == 0.0f && P[1].bridge == 0.0f, "half the picture out of view should open the bridge (%.2f)", P[0].bridge);
    P[0].yaw = look;
    P[0].pitch = -0.4f;
    settle(60);
    CHECK(!P[0].sight && P[0].bridge == 0.0f, "looking at your feet should not hold the bridge");
    P[0].pitch = 0.2f;
    settle(60);
    CHECK(P[0].bridge == 1.0f && P[1].bridge == 1.0f, "looking up at the picture again should join it");

    /* a step off the middle while walking: no picture */
    TickInput side = { IN_LEFT, false, 0.0f, 0.0f }, idle = { 0, false, 0.0f, 0.0f };
    for (int i = 0; i < 6; i++) {
        game_tick(&P[0], &side);
        game_tick(&P[1], &idle);
        coop_exchange();
    }
    CHECK(!P[0].sight && game_on_eye(&P[0]) == 1, "off the middle of the plate there should be no picture (%.2f,%.2f)", P[0].px,
          P[0].py);
    settle(120);
    CHECK(P[0].sight && P[0].bridge == 1.0f, "standing still should bring you back to the middle and the bridge with you");

    /* turning away drops whoever is on the bridge */
    walk_to(8.0f, 2.5f);
    CHECK(P[1].deaths == 0 && fabsf(P[1].px - 8.0f) < 0.2f, "the partner should stand in the middle of the bridge");
    P[0].yaw = away;
    settle(60);
    CHECK(P[1].deaths == 1, "the bridge should come apart under the partner (deaths %d)", P[1].deaths);

    /* the paint: the same piece of the picture on whatever the eye sees first along that ray */
    const Game *g = &P[0];
    float p[3];
    CHECK(game_eye_figure(0.0f, 0.05f) && game_eye_figure(0.0f, 0.39f) && game_eye_figure(0.15f, 0.2f) &&
          !game_eye_figure(0.0f, 0.2f) && !game_eye_figure(0.6f, 0.05f) && !game_eye_figure(0.0f, -0.05f),
          "the picture should be a deck, an arch and hangers, all above eye level");
    eye_spot(g, 0, -0.1f, 0.05f, 15.0f, -1.0f, p); /* the deck, left of the middle: nothing before the east wall */
    CHECK(game_eye_paint(g, -1, p[0], p[1], p[2], -1.0f, 0.0f) == 0, "the far wall should carry the deck (%.2f,%.2f,%.2f)", p[0],
          p[1], p[2]);
    eye_spot(g, 0, -0.1f, -0.03f, 15.0f, -1.0f, p);
    CHECK(game_eye_paint(g, -1, p[0], p[1], p[2], -1.0f, 0.0f) < 0, "below the picture the far wall should be bare");
    eye_spot(g, 0, 0.2f, 0.05f, 8.0f, -1.0f, p); /* right of the middle the pillar is in the way ... */
    CHECK(p[1] > 3.0f && p[1] < 4.0f && game_eye_paint(g, -1, p[0], p[1], p[2], -1.0f, 0.0f) == 0,
          "the pillar should carry its piece of the deck (%.2f,%.2f,%.2f)", p[0], p[1], p[2]);
    eye_spot(g, 0, 0.2f, 0.05f, -1.0f, 5.0f, p); /* ... so the wall behind it gets none of that piece */
    CHECK(game_eye_paint(g, -1, p[0], p[1], p[2], 0.0f, -1.0f) < 0, "the wall in the pillar's shadow should be bare (%.2f,%.2f)",
          p[0], p[1]);
    P[0].t[3][8] = T_ACID;
    CHECK(game_eye_paint(g, -1, p[0], p[1], p[2], 0.0f, -1.0f) == 0, "without the pillar the wall behind should carry the piece");
    P[0].t[3][8] = T_METAL;
    eye_spot(g, 0, 0.0f, 0.39f, 6.0f, -1.0f, p); /* the top of the arch: on the ceiling, a few cells out */
    CHECK(fabsf(p[2] - WALL_H) < 0.02f && game_eye_paint(g, -1, p[0], p[1], WALL_H, 0.0f, 0.0f) == 0,
          "the ceiling should carry the top of the arch (height %.2f)", p[2]);
    COOP = false;

    /* no partner and no window needed: the same level alone (so a replay can have a plate) */
    game_init(&G, &lv);
    G.px = 2.5f;
    G.py = 1.5f;
    for (int i = 0; i < 120; i++) {
        TickInput in = { 0, true, look, 0.0f };
        game_tick(&G, &in);
    }
    CHECK(G.sight && G.bridge == 1.0f, "a plate should work for a player alone (%.2f)", G.bridge);
    printf("a look from the plate joins the bridge, looking away drops it\n");
}

/* a perspective cube five cells east of the first start; a grate, a heavy button and two cyan buttons side by side */
static const char SCALE_LVL[] = "name: scale\nface: E\nface2: E\nmap:\n"
                                "XXXXXXXXXXXXXXXXXX\n"
                                "X..............~.X\n"
                                "X.S....P.........X\n"
                                "X................X\n"
                                "X.T.:.....k..cc..X\n"
                                "X................X\n"
                                "XXXXXXXXXXXXXXXXXX\n";

/* one tick of G: look that way (radians), with those buttons */
static void look_tick1(float yaw, float pitch, uint16_t btn)
{
    TickInput in = { btn, true, yaw, pitch };
    game_tick(&G, &in);
}

/* how big cube 0 looks to a player: half its width per unit of depth along the view */
static float looks(const Game *g)
{
    const Cube *c = &g->cube[0];
    return game_cube_r(c) / ((c->x - g->px) * cosf(g->yaw) + (c->y - g->py) * sinf(g->yaw));
}

static void test_persp_cube(void)
{
    printf("perspective cube         ");
    Level lv, back;
    char err[96] = "", text[512];
    CHECK(level_parse(SCALE_LVL, sizeof SCALE_LVL - 1, &lv, err, sizeof err) == 0, "scale level: %s", err);
    CHECK(lv.ncube == 1 && lv.ckind[0] == 1 && lv.t[4][10] == T_HEAVY, "'P' should be a perspective cube and 'k' a heavy button");
    size_t n = level_serialize(&lv, text, sizeof text);
    CHECK(n > 0 && level_parse(text, n, &back, err, sizeof err) == 0 && memcmp(lv.t, back.t, sizeof lv.t) == 0 &&
          back.ncube == 1 && back.ckind[0] == 1, "a level with a perspective cube should survive saving and loading");

    game_init(&G, &lv);
    Cube *c = &G.cube[0];
    float at = atan2f(CUBE_R - EYE_H, 5.0f); /* the way down to the middle of the cube, five cells away */
    CHECK(c->persp && c->size == 1.0f, "the cube should start at its first size");

    /* picked up from afar by a look: it stays where it is, and from then on it looks the same wherever you turn */
    look_tick1(0.0f, at, 0);
    look_tick1(0.0f, at, IN_USE);
    CHECK(G.held == 0 && fabsf(c->x - 7.5f) < 0.05f && fabsf(c->size - 1.0f) < 0.03f,
          "a look and E should pick it up from five cells away, and leave it there (%d, %.2f, size %.2f)", G.held, c->x, c->size);
    float seen = c->look;
    CHECK(fabsf(seen - CUBE_R / 5.0f) < 0.002f, "it should look as big as it did (%.4f)", seen);
    static const float VIEWS[4][2] = { { 0.3f, 0.05f }, { -0.5f, 0.2f }, { 2.5f, -0.1f }, { 1.2f, 0.4f } };
    for (int k = 0; k < 4; k++) {
        look_tick1(VIEWS[k][0], VIEWS[k][1], 0);
        float side = (c->x - G.px) * -sinf(G.yaw) + (c->y - G.py) * cosf(G.yaw);
        CHECK(fabsf(looks(&G) - seen) < 0.001f && fabsf(side) < 0.001f,
              "turning should not change how big it looks, nor move it out of the middle (view %d: %.4f, %.3f off)", k, looks(&G), side);
        CHECK(c->z > -0.001f && c->z + 2.0f * game_cube_r(c) < WALL_H + 0.001f, "it should stay between floor and ceiling (view %d)", k);
    }

    /* straight ahead it goes out until it stands on the floor: as tall as twice your eye height, far away */
    look_tick1(0.0f, 0.0f, 0);
    CHECK(fabsf(game_cube_r(c) - EYE_H) < 0.02f && c->z < 0.02f && c->x > 15.0f,
          "looking level, it should come to rest far out, on the floor (x %.2f, half-width %.2f, z %.2f)", c->x, game_cube_r(c), c->z);
    /* at your feet it is as small as it gets */
    look_tick1(0.0f, -0.8f, 0);
    CHECK(c->size == CUBE_SIZE_MIN && c->x < 3.2f, "at your feet it should be small (size %.2f at %.2f)", c->size, c->x);
    look_tick1(0.0f, -0.8f, IN_USE);
    CHECK(G.held == -1 && c->alive && c->size == CUBE_SIZE_MIN, "set down, it should stay that small (%.2f)", c->size);

    /* picked up close by it looks big - and is big once it is across the room */
    float d = c->x - G.px;
    look_tick1(0.0f, atan2f(game_cube_r(c) - EYE_H, d), IN_USE);
    CHECK(G.held == 0, "it should be picked up again");
    look_tick1(0.0f, 0.0f, 0);
    CHECK(c->size > HEAVY_SIZE && c->x > 6.0f, "close up and then far away should make it big (size %.2f at %.2f)", c->size, c->x);

    /* walls, the ceiling and a grate stop it; it never goes through */
    look_tick1(-(float)M_PI_2, 0.0f, 0);
    CHECK(c->y - game_cube_r(c) > 0.999f && c->y - game_cube_r(c) < 1.06f, "it should stop at the wall (%.3f from it)",
          c->y - game_cube_r(c) - 1.0f);
    look_tick1(0.0f, 0.7f, 0);
    CHECK(c->z + 2.0f * game_cube_r(c) > WALL_H - 0.02f && c->z + 2.0f * game_cube_r(c) < WALL_H + 0.001f,
          "looking up, it should hang under the ceiling (top at %.3f)", c->z + 2.0f * game_cube_r(c));
    G.px = 2.5f;
    G.py = 4.5f;
    look_tick1(0.0f, 0.0f, 0);
    CHECK(c->x + game_cube_r(c) < 4.0f, "a grate should stop it (reaches to %.2f)", c->x + game_cube_r(c));
    look_tick1((float)M_PI_2 * 0.3f, 0.0f, IN_USE); /* set it down beside the grate */
    CHECK(G.held == -1, "it should be set down");
    c->x = 7.5f; /* ... and then it lies behind the grate: no picking it up through that */
    c->y = 4.5f;
    c->z = 0.0f;
    c->size = 3.0f;
    look_tick1(0.0f, atan2f(3.0f * CUBE_R - EYE_H, 5.0f), IN_USE);
    CHECK(G.held == -1, "a cube behind a grate should not be picked up through it");

    /* big in your face, and you look at your feet: no room to set it down */
    G.px = 6.5f;
    look_tick1(0.0f, 0.0f, IN_USE);
    CHECK(G.held == 0 && c->look > 0.55f, "close up it should fill the view (%.2f)", c->look);
    look_tick1(0.0f, -1.0f, 0);
    look_tick1(0.0f, -1.0f, IN_USE);
    CHECK(G.held == 0 && (G.fx & FX_NO_ROOM), "it should not be set down on your own feet");
    look_tick1(0.0f, 0.0f, 0); /* it is set down where you saw it last: look first */
    look_tick1(0.0f, 0.0f, IN_USE);
    CHECK(G.held == -1, "further out there is room");

    /* buttons: whatever has its middle under the cube - but the heavy one only under a big cube, and under nothing else */
    c->x = 14.0f;
    c->y = 4.5f;
    c->z = 0.0f;
    c->rot = 0.0f;
    c->size = 1.0f;
    look_tick1(0.0f, 0.0f, 0);
    CHECK(!G.open[1], "a small cube between two buttons should press neither");
    c->size = 3.0f;
    look_tick1(0.0f, 0.0f, 0);
    CHECK(G.open[1] && game_button_down(&G, 13, 4) && game_button_down(&G, 14, 4), "a wide cube should press both buttons under it");
    c->x = 10.5f;
    c->size = 1.0f;
    look_tick1(0.0f, 0.0f, 0);
    CHECK(!G.open[0] && (G.fx & FX_LIGHT), "a small cube should be too light for the heavy button, and say so");
    look_tick1(0.0f, 0.0f, 0);
    CHECK(!(G.fx & FX_LIGHT), "... once");
    c->size = HEAVY_SIZE;
    look_tick1(0.0f, 0.0f, 0);
    CHECK(G.open[0], "a big cube should press the heavy button");
    c->persp = false;
    look_tick1(0.0f, 0.0f, 0);
    CHECK(!G.open[0], "a crate should not press the heavy button");
    c->persp = true;
    c->x = 7.5f;
    G.px = 10.5f;
    G.py = 4.5f;
    look_tick1(0.0f, 0.0f, 0);
    CHECK(!G.open[0], "a player should not press the heavy button");

    /* lost in the acid, it comes back as big as it first was */
    c->x = 15.5f;
    c->y = 1.5f;
    c->size = 1.5f;
    look_tick1(0.0f, 0.0f, 0);
    CHECK(!c->alive, "it should dissolve in the acid");
    for (int i = 0; i < 80; i++)
        look_tick1(0.0f, 0.0f, 0);
    CHECK(c->alive && c->size == 1.0f && fabsf(c->x - 7.5f) < 0.01f, "the new one should have the first size (%.2f)", c->size);

    /* two players: the partner sees it where it really is, as big as it really is, and can take it over */
    coop_begin(&lv, 0);
    P[0].yaw = 0.0f;
    P[0].pitch = at;
    TickInput use = { IN_USE, false, 0.0f, 0.0f }, idle = { 0, false, 0.0f, 0.0f };
    game_tick(&P[0], &use);
    game_tick(&P[1], &idle);
    coop_exchange();
    P[0].pitch = 0.0f;
    settle(10);
    const Cube *mine = &P[0].cube[0], *seen2 = &P[1].cube[0];
    CHECK(P[0].held == 0 && seen2->remote && seen2->held && fabsf(seen2->x - mine->x) < 0.01f &&
          fabsf(seen2->size - mine->size) < 0.01f && mine->size > 2.0f,
          "the partner should see the carried cube far out and big (%.2f %.2f, size %.2f %.2f)", mine->x, seen2->x, mine->size,
          seen2->size);
    float far_x = mine->x; /* the partner steps into the cube: it stays where it is, but cannot be set down like that */
    P[1].px = far_x;
    P[1].py = 2.5f;
    settle(10);
    CHECK(fabsf(mine->x - far_x) < 0.01f, "a partner in the way should not push the carried cube about (%.2f -> %.2f)", far_x, mine->x);
    game_tick(&P[0], &use);
    game_tick(&P[1], &idle);
    coop_exchange();
    CHECK(P[0].held == 0 && (P[0].fx & FX_NO_ROOM), "the cube should not be set down on the partner");
    P[1].px = 3.5f;
    P[1].py = 4.5f;
    settle(10);
    game_tick(&P[0], &use); /* set down far out; the partner takes it with a look from where it stands */
    game_tick(&P[1], &idle);
    coop_exchange();
    settle(10);
    P[1].px = 3.5f;
    P[1].py = 2.5f;
    P[1].yaw = 0.0f;
    P[1].pitch = 0.0f;
    settle(2);
    game_tick(&P[0], &idle);
    game_tick(&P[1], &use);
    coop_exchange();
    settle(10);
    CHECK(P[1].held == 0 && P[0].cube[0].remote && P[0].cube[0].held && fabsf(P[0].cube[0].size - P[1].cube[0].size) < 0.01f,
          "the partner should take it over, size and all (%d, %.2f %.2f)", P[1].held, P[0].cube[0].size, P[1].cube[0].size);
    COOP = false;
    printf("as big as it is far away; walls and grates stop it; the heavy button wants it big\n");
}

/* a perspective cube, a gap in the floor three cells east of it, a white floor panel for comparison */
static const char GAP_LVL[] = "name: gap\nface: E\nface2: E\nmap:\n"
                              "XXXXXXXXXXXX\n"
                              "X..........X\n"
                              "X.S..P..g..X\n"
                              "X..........X\n"
                              "X.T.....o..X\n"
                              "XXXXXXXXXXXX\n";

/* put cube 0 of G down over the gap, that big, and let the world react */
static void cube_on_gap(float size)
{
    Cube *c = &G.cube[0];
    for (int i = 0; i < 90 && !c->alive; i++) /* a lost one comes back first */
        look_tick1(0.0f, 0.0f, 0);
    c->x = 8.4f;
    c->y = 2.6f;
    c->z = 0.0f;
    c->held = c->sunk = false;
    c->size = size;
    G.held = -1;
    look_tick1(0.0f, 0.0f, 0);
}

static void test_gap(void)
{
    printf("gap in the floor         ");
    Level lv, back;
    char err[96] = "", text[512];
    CHECK(level_parse(GAP_LVL, sizeof GAP_LVL - 1, &lv, err, sizeof err) == 0, "gap level: %s", err);
    CHECK(lv.t[2][8] == T_PIT, "'g' should be a gap in the floor");
    size_t n = level_serialize(&lv, text, sizeof text);
    CHECK(n > 0 && level_parse(text, n, &back, err, sizeof err) == 0 && memcmp(lv.t, back.t, sizeof lv.t) == 0,
          "a level with a gap should survive saving and loading");

    game_init(&G, &lv);
    Cube *c = &G.cube[0];
    G.px = 8.5f; /* a gap is no place to stand */
    look_tick1(0.0f, 0.0f, 0);
    CHECK(G.deaths == 1, "a player in the gap should be lost (deaths %d)", G.deaths);
    for (int i = 0; i < 60; i++)
        look_tick1(0.0f, 0.0f, 0);

    /* too small falls through, too big stays on top, just right fills it */
    cube_on_gap(1.0f);
    CHECK(!c->alive && (G.fx & FX_FELL) && game_tile(&G, 8, 2) == T_PIT, "a small cube should fall down the gap");
    cube_on_gap(3.5f);
    CHECK(c->alive && !c->sunk && game_tile(&G, 8, 2) == T_PIT, "a cube wider than the gap should stay on top of it");
    c->persp = false;
    cube_on_gap(1.0f);
    CHECK(!c->alive, "a crate should fall down the gap");
    c->persp = true;
    cube_on_gap(PLUG_MIN / CUBE_R - 0.02f);
    CHECK(!c->alive, "a cube a little too small should still fall through");
    cube_on_gap(2.2f);
    CHECK(c->alive && c->sunk && (G.fx & FX_PLUG) && c->x == 8.5f && c->y == 2.5f, "a cube that fits should fill the gap (%d %.2f,%.2f)",
          c->sunk, c->x, c->y);
    CHECK(game_tile(&G, 8, 2) == T_PLUG && tile_white_floor(game_tile(&G, 8, 2)), "a filled gap should be white floor");

    /* ground: you can stand on it, a cube on it is not in your way, and E without a look at it leaves it alone */
    G.px = 8.5f;
    G.py = 2.5f;
    look_tick1(0.0f, 0.0f, 0);
    look_tick1(0.0f, 0.0f, IN_USE);
    CHECK(G.deaths == 1 && G.held == -1 && fabsf(G.px - 8.5f) < 0.01f, "a filled gap should carry you, and stay filled (deaths %d, held %d)",
          G.deaths, G.held);

    /* a rift sticks to it - and closes when the cube is picked out with a look, which leaves a gap again */
    G.px = 6.5f;
    float down = atan2f(-EYE_H, 2.0f);
    look_tick1(0.0f, down, 0);
    look_tick1(0.0f, down, IN_FIRE_A);
    CHECK(G.p[0].on && G.p[0].nz == 1 && G.p[0].x == 8 && G.p[0].y == 2, "a rift should stick to the filled gap");
    look_tick1(0.0f, down, IN_USE);
    CHECK(G.held == 0 && !c->sunk, "a look and E should pick the cube out of the gap (%d)", G.held);
    look_tick1(0.0f, 0.3f, 0);
    CHECK(game_tile(&G, 8, 2) == T_PIT && !G.p[0].on, "without the cube it should be a gap again, and the rift closed");
    look_tick1(0.0f, 0.3f, IN_USE);

    /* the partner sees the gap filled too */
    coop_begin(&lv, 3);
    Cube *mine = &P[0].cube[0];
    mine->x = 8.5f;
    mine->y = 2.5f;
    mine->size = 2.2f;
    settle(12);
    CHECK(mine->sunk && P[1].cube[0].sunk && game_tile(&P[1], 8, 2) == T_PLUG, "the partner should see the gap filled");
    P[1].px = 8.5f;
    P[1].py = 2.5f;
    settle(5);
    CHECK(P[1].deaths == 0, "... and should be able to stand on it");
    COOP = false;
    printf("deadly until a cube that just fits fills it: then ground, white, and gone again with the cube\n");
}

/* a perspective cube five cells east of the first start, white panels in the west wall */
static const char RIFT_CUBE_LVL[] = "name: rift cube\nface: E\nface2: E\nmap:\n"
                                    "XXXXXXXXXXXXXX\n"
                                    "#............X\n"
                                    "#.S....P.....X\n"
                                    "#............X\n"
                                    "X.T..........X\n"
                                    "XXXXXXXXXXXXXX\n";

/* G walks that way until a rift takes it (true) or n ticks are over */
static bool walk_through(float yaw, int n)
{
    for (int i = 0; i < n; i++) {
        look_tick1(yaw, 0.0f, IN_FWD);
        if (G.fx & FX_TELEPORT)
            return true;
    }
    return false;
}

static void test_cube_rift(void)
{
    printf("rifts on cubes           ");
    Level lv;
    char err[96] = "";
    CHECK(level_parse(RIFT_CUBE_LVL, sizeof RIFT_CUBE_LVL - 1, &lv, err, sizeof err) == 0, "rift cube level: %s", err);
    game_init(&G, &lv);
    Cube *c = &G.cube[0];
    const float west = (float)M_PI;

    /* left in the air, it stays in the air */
    look_tick1(0.0f, atan2f(CUBE_R - EYE_H, 5.0f), IN_USE);
    look_tick1(0.0f, 0.3f, 0);
    look_tick1(0.0f, 0.3f, IN_USE);
    float hung = c->z;
    for (int i = 0; i < 120; i++)
        look_tick1(0.0f, 0.0f, 0);
    CHECK(G.held == -1 && hung > 0.3f && c->z == hung && c->alive, "a cube left in the air should stay there (%.2f -> %.2f)", hung, c->z);

    /* a small cube takes no rift; a big one takes it on the side that is hit, one to a side */
    c->x = 7.5f;
    c->y = 2.5f;
    c->z = 0.0f;
    c->rot = 0.0f;
    c->size = 1.0f;
    look_tick1(0.0f, -0.08f, IN_FIRE_A);
    CHECK(!G.p[0].on && (G.fx & FX_SHOT_FAIL), "a small cube should not take a rift");
    c->size = 3.0f;
    look_tick1(0.0f, 0.0f, IN_FIRE_A);
    CHECK(G.p[0].on && G.p[0].cube == 1 && G.p[0].nx == -1 && G.p[0].ny == 0, "a big cube should take a rift on the side that was hit");
    look_tick1(0.0f, 0.0f, IN_FIRE_B);
    CHECK(!G.p[1].on, "one side should take one rift only");
    float fc[3], fn[3], fu[3], fr[3];
    game_rift_frame(&G, &G.p[0], fc, fn, fu, fr);
    CHECK(fabsf(fc[0] - (7.5f - 3.0f * CUBE_R)) < 0.001f && fabsf(fc[2] - 3.0f * CUBE_R) < 0.001f && fn[0] == -1.0f,
          "the rift should sit in the middle of that side (%.2f, height %.2f)", fc[0], fc[2]);

    /* with the other end on the white wall: in through the wall, out of the cube - and back */
    look_tick1(west, 0.0f, IN_FIRE_B);
    CHECK(G.p[1].on && !G.p[1].cube && G.p[1].x == 0 && G.p[1].y == 2, "the other rift should be on the white wall");
    CHECK(walk_through(west, 120) && fabsf(G.px - (7.5f - 3.0f * CUBE_R)) < 0.05f && fabsf(G.py - 2.5f) < 0.1f,
          "a walk into the wall rift should come out of the cube (at %.2f,%.2f)", G.px, G.py);
    CHECK(fabsf(atan2f(sinf(G.yaw - west), cosf(G.yaw - west))) < 0.01f && G.deaths == 0, "... still walking west (yaw %.2f)", G.yaw);
    for (int i = 0; i < 20; i++)
        look_tick1(west, 0.0f, IN_FWD);
    CHECK(G.px < 6.0f, "the cube should let go of whoever came out of it (at %.2f)", G.px);
    CHECK(walk_through(0.0f, 120) && G.px < 2.0f && fabsf(G.py - 2.5f) < 0.1f,
          "a walk into the cube's rift should come out of the wall (at %.2f,%.2f)", G.px, G.py);

    /* the rift goes where the cube goes, and closes when the cube gets too small for it */
    G.px = 3.0f;
    G.py = 2.5f;
    look_tick1(0.0f, 0.0f, 0);
    look_tick1(0.0f, 0.0f, IN_USE);
    CHECK(G.held == 0, "the cube should be picked up, rift and all");
    look_tick1(0.2f, 0.1f, 0);
    game_rift_frame(&G, &G.p[0], fc, fn, fu, fr);
    CHECK(G.p[0].on && fabsf(fc[0] - (c->x + fn[0] * game_cube_r(c))) < 0.001f && fc[1] > 3.0f && fabsf(fn[0] - -cosf(0.2f)) < 0.001f &&
          fc[2] > 1.0f, "the rift should go and turn with the cube (%.2f,%.2f, height %.2f, on %d)", fc[0], fc[1], fc[2], G.p[0].on);
    look_tick1(0.0f, -0.9f, 0);
    look_tick1(0.0f, -0.9f, 0);
    CHECK(game_cube_r(c) < RIFT_CUBE_MIN && !G.p[0].on && G.p[1].on, "a cube made small should lose its rift (half-width %.2f)", game_cube_r(c));
    look_tick1(0.0f, 0.0f, 0);
    look_tick1(0.0f, 0.0f, IN_USE);

    /* a cube over your head is not in your way */
    c->x = 6.5f;
    c->y = 2.5f;
    c->size = 2.0f;
    c->z = 1.1f;
    G.px = 5.0f;
    for (int i = 0; i < 60; i++)
        look_tick1(0.0f, 0.0f, IN_FWD);
    CHECK(G.px > 7.5f, "you should walk under a cube that hangs high (at %.2f)", G.px);
    c->z = 0.0f;
    G.px = 5.0f;
    for (int i = 0; i < 60; i++)
        look_tick1(0.0f, 0.0f, IN_FWD);
    CHECK(G.px < 6.2f, "... but not through one on the floor (at %.2f)", G.px);

    /* two players: the partner sees the rift on the cube, and it is the partner's way through as well */
    coop_begin(&lv, 3);
    P[0].cube[0].size = 3.0f;
    TickInput fire_a = { IN_FIRE_A, true, 0.0f, 0.0f }, fire_b = { IN_FIRE_B, true, west, 0.0f }, idle = { 0, false, 0.0f, 0.0f };
    settle(8);
    game_tick(&P[0], &fire_a);
    game_tick(&P[1], &idle);
    coop_exchange();
    game_tick(&P[0], &fire_b);
    game_tick(&P[1], &idle);
    coop_exchange();
    settle(8);
    CHECK(P[1].p[2].on && P[1].p[2].cube == 1 && P[1].p[2].nx == -1 && P[1].p[3].on && !P[1].p[3].cube,
          "the partner should see the rift on the cube (%d, cube %d)", P[1].p[2].on, P[1].p[2].cube);
    P[1].py = 2.5f; /* the partner walks into the wall rift */
    ACT = 1;
    for (int i = 0; i < 120 && !(P[1].fx & FX_TELEPORT); i++)
        tick(IN_FWD, true, west);
    CHECK(fabsf(P[1].px - (7.5f - 3.0f * CUBE_R)) < 0.05f, "the partner should come out of the cube too (at %.2f)", P[1].px);
    COOP = false;
    printf("a cube stays in the air; a rift on its side goes with it and is a way in and out\n");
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
    PITCH = 0.0f;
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
    G.p[0] = (Portal){ true, 0, 5, 1, 0, 0, 0, 0, 0 };
    G.p[1] = (Portal){ true, 7, 0, 0, 1, 0, 0, 0, 0 };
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

/* ---- rifts on floors and ceilings ------------------------------------------------ */

/* Scripts that must NOT clear their level: the way through really needs the
 * speed a fall or an up pad gives. */
static const Solution MUST_FAIL[] = {
    /* the wall rift is there, but stepping onto the floor rift is too slow a fall */
    { "08_free_fall.lvl", "a 0 -16.7 A a 122 0 B G 5.5 2.5 w 200" },
    /* the pad throws you out of the wall across the acid - not far enough here */
    { "10_relay.lvl", "a 26.57 32.05 A a 110.56 0 B G 4.5 3.5 w 200" },
};

static void test_must_fail(const char *dir, const Solution *s)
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
    PITCH = 0.0f;
    game_init(&G, &lv);
    rp_rec_reset(&REC);
    run_script(s->script);
    CHECK(!G.won && G.deaths > 0, "%s: the short cut should end in the acid (won %d, deaths %d)", s->file, G.won, G.deaths);
    printf("the short cut ends in the acid\n");
}

static void idle_ticks(int n)
{
    for (int i = 0; i < n; i++) {
        TickInput in = { 0, false, 0, 0 };
        game_tick(&G, &in);
    }
}

/* ticks until a rift carries the player, or -1 */
static int ticks_to_teleport(int max)
{
    for (int i = 1; i <= max; i++) {
        idle_ticks(1);
        if (G.fx & FX_TELEPORT)
            return i;
    }
    return -1;
}

static void test_flat_rifts(void)
{
    printf("floor / ceiling rifts    ");
    /* a long room: a shaft (white floor and ceiling) at 3,3, an up pad at 6,3,
     * a white floor at 3,1 and a plain floor everywhere else */
    static const char LVL[] = "name: t\nmap:\n"
                              "###################\n"
                              "#..o..............#\n"
                              "#.................#\n"
                              "#..O..A...........#\n"
                              "#.................#\n"
                              "#.S...............#\n"
                              "###################\n";
    Level lv;
    char err[128];
    CHECK(level_parse(LVL, sizeof LVL - 1, &lv, err, sizeof err) == 0, "level: %s", err);
    CHECK(lv.t[1][3] == T_FLOOR_W && lv.t[3][3] == T_SHAFT && lv.t[3][6] == T_PAD_UP, "o / O / A should parse");
    char buf[LEVEL_TEXT_CAP];
    Level back;
    CHECK(level_serialize(&lv, buf, sizeof buf) > 0 && level_parse(buf, strlen(buf), &back, err, sizeof err) == 0 &&
          memcmp(back.t, lv.t, sizeof lv.t) == 0, "o / O / A should survive saving");

    /* shots: a white floor takes a rift, a plain one does not; the shot's way is the rift's top */
    game_init(&G, &lv);
    ShotHit h;
    G.px = 2.5f;
    G.py = 3.5f;
    CHECK(game_trace_shot(&G, G.px, G.py, EYE_H, 0.0f, -0.54f, &h) && h.x == 3 && h.y == 3 && h.nz == 1 && h.ux == 1 && h.uy == 0,
          "a shot down at the shaft should hit its floor (%d,%d nz %d up %d,%d)", h.x, h.y, h.nz, h.ux, h.uy);
    CHECK(game_trace_shot(&G, G.px, G.py, EYE_H, 0.0f, 0.95f, &h) && h.x == 3 && h.y == 3 && h.nz == -1,
          "a shot up at the shaft should hit its ceiling (%d,%d nz %d)", h.x, h.y, h.nz);
    CHECK(!game_trace_shot(&G, G.px, G.py, EYE_H, (float)M_PI_2, -0.54f, &h), "a plain floor must not take a rift");
    G.p[0] = (Portal){ true, 3, 3, 0, 0, 1, 1, 0, 0 };
    G.p[1] = (Portal){ true, 0, 3, 1, 0, 0, 0, 0, 0 };
    /* down into the floor at 31 degrees: out of the wall tilted up just as much, onto the ceiling near it */
    CHECK(!game_trace_shot(&G, G.px, G.py, EYE_H, 0.0f, -0.54f, &h) && h.ix > 1.0f && h.ix < 2.0f && h.iz > WALL_H - 0.01f,
          "a shot into the floor rift should come out of the wall rift (ended at %.2f,%.2f,%.2f)", h.ix, h.iy, h.iz);

    /* into a wall rift at eye height, out of the floor rift a third of a cell from its middle, straight up */
    G.p[0] = (Portal){ true, 0, 1, 1, 0, 0, 0, 0, 0 };
    G.p[1] = (Portal){ true, 3, 1, 0, 0, 1, 1, 0, 0 };
    CHECK(!game_trace_shot(&G, 2.5f, 1.5f, EYE_H, (float)M_PI, 0.0f, &h) && fabsf(h.ix - 3.18f) < 0.02f &&
              fabsf(h.iy - 1.5f) < 0.02f && h.iz > WALL_H - 0.01f,
          "a shot into the wall rift should go up out of the floor rift (ended at %.2f,%.2f,%.2f)", h.ix, h.iy, h.iz);

    /* a fall into a floor rift comes out of the wall as a flight, a little upwards, facing where it goes */
    game_init(&G, &lv);
    G.p[0] = (Portal){ true, 3, 3, 0, 0, 1, 1, 0, 0 };
    G.p[1] = (Portal){ true, 0, 3, 1, 0, 0, 0, 0, 0 };
    G.px = 3.5f;
    G.py = 3.5f;
    G.yaw = 2.0f;
    G.ground = false;
    G.pz = 1.0f;
    G.vz = -6.0f;
    float fall = 0.0f;
    int n = 0;
    for (; n < 60; n++) {
        fall = -G.vz;
        idle_ticks(1);
        if (G.fx & FX_TELEPORT)
            break;
    }
    float out = G.vx, lift = G.vz;
    CHECK(n < 60 && fabsf(G.py - 3.5f) < 0.3f && G.px < 1.2f, "no flight out of the wall (%.2f,%.2f)", G.px, G.py);
    CHECK(fabsf(hypotf(out, lift) - fall) < 0.5f && out > 0.0f && lift > 0.2f * out && lift < 0.5f * out && fabsf(G.vy) < 0.01f,
          "a fall at %.2f should leave the wall at that speed, a little up: %.2f,%.2f,%.2f", fall, G.vx, G.vy, G.vz);
    CHECK(fabsf(G.yaw) < 0.01f && G.pitch == 0.0f, "out of the wall you face the way you fly (yaw %.2f pitch %.2f)", G.yaw, G.pitch);

    /* floor under ceiling: every fall is faster, up to the limit; the view does not turn */
    game_init(&G, &lv);
    G.px = 2.6f; /* off the middle: the rift draws you in */
    G.py = 3.4f;
    G.p[1] = (Portal){ true, 3, 3, 0, 0, -1, 0, -1, 0 };
    G.yaw = (float)M_PI_2;
    TickInput fire = { IN_FIRE_A, true, 0.0f, -0.9f }; /* the floor rift takes the ceiling rift's top, not the shot's */
    game_tick(&G, &fire);
    CHECK(G.p[0].on && G.p[0].nz == 1 && G.p[0].ux == 0 && G.p[0].uy == -1, "the two flat ends should point the same way");
    G.px = 3.2f;
    float yaw0 = G.yaw, last = 0.0f;
    bool faster = true;
    for (int loop = 0; loop < 12; loop++) {
        if (ticks_to_teleport(120) < 0) {
            faster = false;
            break;
        }
        if (loop > 0 && loop < 6)
            faster = faster && -G.vz > last + 1.0f;
        last = -G.vz;
    }
    CHECK(faster, "falls between the rifts should get faster (%.2f)", last);
    CHECK(fabsf(last - 18.0f) < 0.01f, "the fall should stop getting faster at 18, not %.2f", last);
    CHECK(fabsf(G.px - 3.5f) < 0.01f && fabsf(G.py - 3.5f) < 0.01f && G.vx == 0.0f && G.vy == 0.0f,
          "the rift should have drawn you to its middle (%.2f,%.2f)", G.px, G.py);
    CHECK(fabsf(G.yaw - yaw0) < 1e-4f, "the view should not turn between the rifts (%.3f -> %.3f)", yaw0, G.yaw);
    /* the floor rift closes under you: back on your feet */
    G.p[0].on = false;
    idle_ticks(60);
    CHECK(G.ground && G.pz == 0.0f && !G.dead, "with the rift gone you should stand on the floor (z %.2f)", G.pz);

    /* an up pad under a ceiling rift: up and out of the wall, fast */
    game_init(&G, &lv);
    G.p[0] = (Portal){ true, 6, 3, 0, 0, -1, 1, 0, 0 };
    G.p[1] = (Portal){ true, 0, 1, 1, 0, 0, 0, 0, 0 };
    G.px = 6.1f; /* stepped on near its edge */
    G.py = 3.8f;
    n = ticks_to_teleport(60);
    CHECK(n > 0 && n < 20 && G.px < 1.2f && fabsf(G.py - 1.5f) < 0.3f && G.vx > 9.0f,
          "the up pad should throw you through the ceiling rift and out of the wall (%d ticks, v %.2f)", n, G.vx);
    /* ... and with a plain ceiling it just throws you up, and you come down on it again */
    game_init(&G, &lv);
    G.px = 6.5f;
    G.py = 3.5f;
    float top = 0.0f;
    for (int i = 0; i < 40; i++) {
        idle_ticks(1);
        top = fmaxf(top, G.pz);
    }
    CHECK(top > 1.15f && top <= WALL_H - 0.8f + 1e-4f && !G.dead, "a pad under a plain ceiling: up to %.2f", top);

    /* walking into a wall rift that comes out of a floor: up out of it, and back */
    game_init(&G, &lv);
    G.p[0] = (Portal){ true, 0, 5, 1, 0, 0, 0, 0, 0 };
    G.p[1] = (Portal){ true, 3, 1, 0, 0, 1, 1, 0, 0 };
    G.px = 1.5f;
    G.py = 5.5f;
    G.yaw = (float)M_PI;
    for (int i = 0; i < 40 && !(G.fx & FX_TELEPORT); i++) {
        TickInput walk = { IN_FWD, false, 0, 0 };
        game_tick(&G, &walk);
    }
    CHECK(fabsf(G.px - 3.5f) < 0.25f && fabsf(G.py - 1.5f) < 0.25f && G.vz > 3.0f && G.pz < 0.0f,
          "out of the floor rift, going up (%.2f,%.2f z %.2f vz %.2f)", G.px, G.py, G.pz, G.vz);

    /* co-op: a partner's floor rift arrives whole, a broken one is turned off */
    Game *q = malloc(sizeof *q);
    game_init_coop(q, &lv, 1);
    CoopSnap snap;
    memset(&snap, 0, sizeof snap);
    snap.x = snap.y = 2.5f;
    snap.p[0] = (Portal){ true, 3, 3, 0, 0, -1, 0, 1, 0 };
    snap.p[1] = (Portal){ true, 3, 3, 1, 0, 1, 1, 0, 0 }; /* a wall and a floor at once: nonsense */
    coop_apply(q, &snap, false, 1.0f);
    CHECK(q->p[2].on && q->p[2].nz == -1 && q->p[2].uy == 1, "the partner's ceiling rift should arrive");
    CHECK(!q->p[3].on, "a rift that is both on a wall and on a floor must be turned off");
    free(q);
    printf("falls fly out of walls, faster each time round, up pads reach the ceiling\n");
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

/* ---- mouse look (look.c): a view that follows it the way the game does ----------------- */

static float LYAW, LPITCH;

static void look_run(Look *L, int ticks)
{
    for (int i = 0; i < ticks; i++) {
        TickInput in;
        memset(&in, 0, sizeof in);
        look_tick(L, LYAW, LPITCH, &in);
        if (in.has_aim) {
            LYAW = in.aim;
            LPITCH = fminf(fmaxf(in.pitch, -PITCH_MAX), PITCH_MAX);
        }
    }
}

/* the pointer glides to (x, y), a report per cell and `per` reports per tick */
static void look_glide(Look *L, int x, int y, int w, int h, int per)
{
    int n = 0;
    while (L->x != x || L->y != y) {
        int nx = L->x + (x > L->x) - (x < L->x), ny = L->y + (y > L->y) - (y < L->y);
        look_pointer(L, nx, ny, w, h);
        if (++n % per == 0)
            look_run(L, 1);
    }
    look_run(L, 20); /* let the view catch up */
}

static Look look_at_centre(int mode, int w, int h)
{
    Look L;
    memset(&L, 0, sizeof L);
    L.mode = mode;
    L.sens = LOOK_SENS_DEF;
    look_reset(&L);
    LYAW = LPITCH = 0.0f;
    look_pointer(&L, w / 2, h / 2, w, h);
    look_run(&L, 5);
    return L;
}

/* The pointer moves steadily, cps cells a second, and is reported every time it
 * crosses a 1/sub of a cell (1: a terminal that reports cells, 8: one that
 * reports pixels).  The turn per tick from warm to cold, as a share of the mean,
 * and whether the view ends up exactly where the pointer did. */
static void look_steady(int sub, float cps, float *lo, float *hi, bool *exact)
{
    const int W = 200, H = 50;
    Look L;
    memset(&L, 0, sizeof L);
    L.sens = LOOK_SENS_DEF;
    look_reset(&L);
    LYAW = LPITCH = 0.0f;
    float pos = 25.0f, last = pos, sum = 0.0f, mn = 1e9f, mx = 0.0f; /* left of the middle, right of the band */
    look_pointer(&L, pos, H / 2, W, H);
    int n = 0;
    for (int t = 0; t < 200; t++) { /* 40 cells a second end 133 cells further: still short of the band */
        pos += cps / TICK_HZ;
        float q = floorf(pos * (float)sub) / (float)sub;
        if (q != last)
            look_pointer(&L, q, H / 2, W, H);
        last = q;
        float before = LYAW;
        look_run(&L, 1);
        if (t >= 90) { /* warm: the time between reports is known by now */
            float d = LYAW - before;
            sum += d;
            mn = fminf(mn, d);
            mx = fmaxf(mx, d);
            n++;
        }
    }
    look_run(&L, 20); /* stopped: the view catches up */
    *lo = mn / (sum / (float)n);
    *hi = mx / (sum / (float)n);
    *exact = fabsf(LYAW - (last - 25.0f) * 4.5f / (float)W) < 1e-4f;
}

static void test_look(void)
{
    const int W = 200, H = 50;
    const float cell = 4.5f / (float)W, row = 2.2f / (float)H;

    /* moving the mouse turns the view by as much, and a still mouse leaves it alone */
    Look L = look_at_centre(LOOK_MOVE, W, H);
    CHECK(LYAW == 0.0f && LPITCH == 0.0f, "the first report must not move the view (%.3f %.3f)", LYAW, LPITCH);
    look_glide(&L, W / 2 + 20, H / 2, W, H, 2);
    CHECK(fabsf(LYAW - 20.0f * cell) < 1e-3f, "20 cells right: yaw %.4f, expected %.4f", LYAW, 20.0f * cell);
    look_glide(&L, W / 2 + 20, H / 2 - 5, W, H, 2);
    CHECK(fabsf(LPITCH - 5.0f * row) < 1e-3f, "5 rows up: pitch %.4f, expected %.4f", LPITCH, 5.0f * row);
    float y0 = LYAW, p0 = LPITCH;
    look_run(&L, 300);
    CHECK(LYAW == y0 && LPITCH == p0, "a resting pointer in the middle must not turn the view");
    look_glide(&L, W / 2, H / 2, W, H, 2);
    CHECK(fabsf(LYAW) < 1e-3f && fabsf(LPITCH) < 1e-3f, "back at the centre: %.4f %.4f", LYAW, LPITCH);

    /* pushed against the right edge of a full-screen window: the view goes on turning */
    L = look_at_centre(LOOK_MOVE, W, H);
    look_glide(&L, W - 1, H / 2, W, H, 3);
    y0 = LYAW;
    look_run(&L, 60);
    CHECK(LYAW - y0 > 3.0f && LYAW - y0 < 3.4f, "a second in the last column turned %.2f rad, expected the turn keys' 3.2", LYAW - y0);
    CHECK(L.steer == 1.0f, "steer %.2f in the last column", L.steer);

    /* ... slowly where the band begins, faster towards the edge, and not at all inside */
    L = look_at_centre(LOOK_MOVE, W, H);
    look_glide(&L, W - 21, H / 2, W, H, 3); /* just inside: the band is the outer 20 cells */
    y0 = LYAW;
    look_run(&L, 60);
    CHECK(LYAW == y0, "no turning 21 cells from the edge of a %d wide window", W);
    look_glide(&L, W - 20, H / 2, W, H, 3);
    y0 = LYAW;
    look_run(&L, 60);
    float slow = LYAW - y0;
    look_glide(&L, W - 10, H / 2, W, H, 3);
    y0 = LYAW;
    look_run(&L, 60);
    float mid = LYAW - y0;
    CHECK(slow > 0.0f && slow < 0.1f && mid > 0.8f && mid < 1.6f, "band speeds: %.3f rad/s where it begins, %.3f half way", slow, mid);

    /* the left edge turns the other way */
    L = look_at_centre(LOOK_MOVE, W, H);
    look_glide(&L, 0, H / 2, W, H, 3);
    y0 = LYAW;
    look_run(&L, 60);
    CHECK(LYAW - y0 < -3.0f, "a second in the first column turned %.2f rad", LYAW - y0);

    /* a corner does both */
    L = look_at_centre(LOOK_MOVE, W, H);
    LPITCH = -0.5f;
    look_glide(&L, W - 1, 0, W, H, 3);
    y0 = LYAW;
    look_run(&L, 60);
    CHECK(LYAW - y0 > 3.0f && LPITCH == PITCH_MAX, "top right corner: turned %.2f rad, pitch %.2f", LYAW - y0, LPITCH);

    /* the pointer came in at the top of the window: you can still look up, and down again at once */
    memset(&L, 0, sizeof L);
    L.sens = LOOK_SENS_DEF;
    look_reset(&L);
    LYAW = LPITCH = 0.0f;
    look_pointer(&L, W / 2, 1, W, H);
    look_run(&L, 90);
    CHECK(LPITCH == PITCH_MAX && LYAW == 0.0f, "resting in the top rows: pitch %.2f yaw %.2f", LPITCH, LYAW);
    look_glide(&L, W / 2, 6, W, H, 2); /* out of the band, which is the outer 6 rows */
    p0 = LPITCH;
    look_glide(&L, W / 2, 16, W, H, 2);
    CHECK(p0 > 0.7f && fabsf(LPITCH - (p0 - 10.0f * row)) < 1e-3f, "10 rows down from %.3f: pitch %.3f", p0, LPITCH);
    look_glide(&L, W / 2, H - 1, W, H, 2);
    look_run(&L, 90);
    CHECK(LPITCH == -PITCH_MAX, "bottom row: pitch %.2f", LPITCH);

    /* nobody may be there: a rest turns the view one and a half times round, any movement starts it again */
    L = look_at_centre(LOOK_MOVE, W, H);
    look_glide(&L, W - 1, H / 2, W, H, 3);
    look_pointer(&L, W - 1, H / 2, W, H); /* the rest begins with the last report */
    float total = 0.0f;
    for (int i = 0; i < 20 * TICK_HZ; i++) {
        float before = LYAW;
        look_run(&L, 1);
        total += LYAW - before;
    }
    CHECK(L.tired && total > 9.0f && total < 9.8f, "a 20 s rest at the edge turned %.2f rad, expected about 3 pi", total);
    y0 = LYAW;
    look_pointer(&L, W - 1, H / 2 + 1, W, H);
    look_run(&L, 30);
    CHECK(!L.tired && LYAW - y0 > 1.4f, "moving the mouse along the edge should start the turn again (%.2f)", LYAW - y0);

    /* out on the right, back in near the middle: the view does not jump to the new place */
    L = look_at_centre(LOOK_MOVE, W, H);
    look_glide(&L, W - 1, H / 2, W, H, 3);
    look_run(&L, 30);
    y0 = LYAW;
    look_pointer(&L, W / 2 + 10, H / 2 + 8, W, H);
    look_run(&L, 30);
    CHECK(LYAW == y0 && LPITCH == 0.0f, "re-entry moved the view by %.3f rad, pitch %.3f", LYAW - y0, LPITCH);
    look_glide(&L, W / 2, H / 2 + 8, W, H, 2);
    CHECK(fabsf(LYAW - (y0 - 10.0f * cell)) < 1e-3f, "after re-entry the mouse looks again: %.4f", LYAW - y0);

    /* a burst of reports that arrive together (a slow link) is one big step, not a re-entry */
    L = look_at_centre(LOOK_MOVE, W, H);
    look_pointer(&L, W / 2 + 70, H / 2, W, H);
    look_run(&L, 30);
    CHECK(fabsf(LYAW - 70.0f * cell) < 1e-3f, "a 70 cell step from the middle turned %.3f, expected %.3f", LYAW, 70.0f * cell);

    /* after a pause the pointer is somewhere else: the next report only says where */
    look_reset(&L);
    LYAW = LPITCH = 0.0f;
    look_run(&L, 30);
    look_pointer(&L, 30, 30, W, H);
    look_run(&L, 30);
    CHECK(LYAW == 0.0f && LPITCH == 0.0f, "the report after a reset moved the view (%.3f %.3f)", LYAW, LPITCH);

    /* looking further than the limit is not owed back */
    L = look_at_centre(LOOK_MOVE, W, H);
    L.sens = LOOK_SENS_N - 1;
    look_glide(&L, W / 2, H / 2 - 15, W, H, 2); /* 15 rows at twice the speed = 1.32 rad, the limit is 1 */
    look_glide(&L, W / 2, H / 2 - 12, W, H, 2);
    CHECK(fabsf(LPITCH - (PITCH_MAX - 6.0f * row)) < 1e-3f, "3 rows back from beyond the limit: pitch %.3f", LPITCH);
    look_glide(&L, W / 2 + 10, H / 2 - 12, W, H, 2);
    CHECK(fabsf(LYAW - 20.0f * cell) < 1e-3f, "highest sensitivity is twice the middle one: %.4f", LYAW);

    /* joystick: off-centre turns, the centre is still, the last column works, the height is the pitch */
    L = look_at_centre(LOOK_STICK, W, H);
    look_run(&L, 60);
    CHECK(LYAW == 0.0f && fabsf(LPITCH) < 0.05f, "joystick at the centre: %.3f %.3f", LYAW, LPITCH);
    look_pointer(&L, W - 1, H / 2, W, H);
    y0 = LYAW;
    look_run(&L, 60);
    CHECK(LYAW - y0 > 3.2f, "joystick in the last column turned %.2f rad in a second", LYAW - y0);
    look_pointer(&L, W / 2, 2, W, H);
    y0 = LYAW;
    look_run(&L, 60);
    CHECK(LYAW == y0 && fabsf(LPITCH - PITCH_MAX) < 1e-4f, "joystick at the top centre: turned %.3f, pitch %.2f", LYAW - y0, LPITCH);
    look_pointer(&L, W * 3 / 4, H / 2, W, H);
    total = 0.0f;
    for (int i = 0; i < 60 * TICK_HZ; i++) {
        float before = LYAW;
        look_run(&L, 1);
        total += LYAW - before;
    }
    CHECK(L.tired && total > 9.0f && total < 9.8f, "joystick left alone for a minute turned %.2f rad", total);

    /* a mouse that moves steadily turns the view steadily: each step is shown
     * over the time to the next one - with reports in cells (every 2.4 ticks
     * at 25 cells a second, so 2 and 3 ticks apart) and in pixels */
    static const struct { int sub; float cps, spread; } STEADY[] = {
        { 1, 10.0f, 0.05f }, { 1, 25.0f, 0.30f }, { 1, 40.0f, 0.45f }, { 8, 3.0f, 0.25f }, { 8, 10.0f, 0.25f }, { 8, 25.0f, 0.15f },
    };
    for (size_t i = 0; i < sizeof STEADY / sizeof *STEADY; i++) {
        float lo, hi;
        bool exact;
        look_steady(STEADY[i].sub, STEADY[i].cps, &lo, &hi, &exact);
        CHECK(lo > 1.0f - STEADY[i].spread && hi < 1.0f + STEADY[i].spread,
              "%.0f cells a second in steps of 1/%d cell: the turn per tick goes from %.2f to %.2f of the mean", STEADY[i].cps,
              STEADY[i].sub, lo, hi);
        CHECK(exact, "%.0f cells a second in steps of 1/%d cell: the view should end where the pointer did", STEADY[i].cps,
              STEADY[i].sub);
    }
    /* a single step after a rest shows at once */
    L = look_at_centre(LOOK_MOVE, W, H);
    look_run(&L, 60);
    look_pointer(&L, W / 2 + 1, H / 2, W, H);
    look_run(&L, 3);
    CHECK(fabsf(LYAW - cell) < 1e-4f, "one cell after a rest should be shown within 3 ticks (%.4f of %.4f)", LYAW, cell);

    /* whatever arrives - reports from outside the window, resizes, resets, mode changes - the view stays sane */
    unsigned rnd = 12345u;
    bool sane = true;
    L = look_at_centre(LOOK_MOVE, W, H);
    for (int i = 0; i < 200000 && sane; i++) {
        rnd = rnd * 1664525u + 1013904223u;
        unsigned r = rnd >> 8;
        int w = (r & 1024) ? W : 60 + (int)(r % 240), h = (r & 2048) ? H : 16 + (int)(r % 60);
        switch (r % 13) {
        case 0: look_reset(&L); break;
        case 1: L.mode = L.mode == LOOK_MOVE ? LOOK_STICK : LOOK_MOVE; break;
        case 2: L.sens = (int)(r >> 4) % LOOK_SENS_N; break;
        case 3: case 4: case 5: look_pointer(&L, (int)(r >> 3) % (w + 40) - 20, (int)(r >> 5) % (h + 20) - 10, w, h); break;
        default: look_run(&L, 1 + (int)(r % 7)); break;
        }
        sane = isfinite(LYAW) && fabsf(LPITCH) <= PITCH_MAX && fabsf(L.steer) <= 1.0f && fabsf(L.tilt) <= 1.0f &&
               fabsf(L.dyaw) < 100.0f && L.coast <= 3.0f * (float)M_PI + 0.1f;
        LYAW = atan2f(sinf(LYAW), cosf(LYAW)); /* as the game does */
    }
    CHECK(sane, "random pointer reports broke the view: yaw %f pitch %f steer %f tilt %f", LYAW, LPITCH, L.steer, L.tilt);
    printf("%-24s edges and corners keep turning, a rest stops after 1.5 turns\n", "mouse look");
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
    test_squeeze_bridge();
    test_eye_plate();
    test_persp_cube();
    test_gap();
    test_cube_rift();
    test_physics();
    for (size_t i = 0; i < sizeof MUST_FAIL / sizeof *MUST_FAIL; i++)
        test_must_fail(dir, &MUST_FAIL[i]);
    test_flat_rifts();
    test_look();
    test_records();
    rp_rec_free(&REC);
    printf("%s (%d failure%s)\n", g_fail ? "FAILED" : "ALL PASSED", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
