/*
 * view.c - the first-person picture for terminal mode.
 *
 * A grid ray caster draws into a sample buffer that holds 2 x 4 samples for
 * every terminal cell.  The samples of a cell are then reduced to two colours
 * and one block glyph: a quadrant glyph (2 x 2 sub-pixels per cell, twice the
 * horizontal resolution of half-block "pixels") or a quarter-height split,
 * which lets flat edges and lines step by a quarter of a cell.
 *
 * What makes it fast over SSH is not our CPU time but the number of bytes a
 * frame needs, and most of those are colour escape codes.  So the picture is
 * built to need few of them:
 *   - every colour is snapped to the fixed xterm-256 palette (short codes,
 *     and the terminal keeps seeing the same few colours again and again);
 *   - edges are drawn with sub-pixel glyphs instead of blended in-between
 *     colours, so a row keeps alternating between the same two colours;
 *   - lighting comes from a light map baked per level (lamps, shadows cast by
 *     walls) and only depends on where a surface is, not on where the camera
 *     looks: turning moves the picture but does not recolour it;
 *   - thin lines are widened to what a cell can show (one sample across, two
 *     up and down) and faded out with distance instead of flickering.
 *
 * Rifts: a ray that enters a linked rift's oval continues out of the partner
 * rift (rotated), up to MAX_DEPTH times.  Cubes, your co-op partner and your
 * own body are real boxes intersected per ray, so they are also seen through
 * rifts.  Your rifts are blue and orange, your partner's violet and pink.
 * A rift on a floor or a ceiling turns rays out of the vertical plane their
 * column casts in; from there on each sample is traced by itself (trace3).
 *
 * Eye plates: their paint is not a texture of a wall but a picture thrown
 * from the plate onto whatever it reaches first (game_eye_paint), so every
 * wall and ceiling sample asks whether it lies in one.
 *
 * The work is spread over all cores with the worker pool (pool.c).
 */
#include "view.h"
#include "pool.h"
#include "term.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PLANE     0.90f /* tan(fov/2): ~84 degree horizontal field of view */
#define MAX_DEPTH 10    /* rifts seen through rifts */
#define MAX_MESH  6
#define FIG_PARTS 10    /* boxes a figure is built from */
#define MAX_BOX   (MAX_CUBES + 2 * FIG_PARTS)
#define MAX_BH    800   /* sample rows: the column renderer keeps per-row flags on the stack */
#define PORTAL_A  0.40f /* oval half-width (cells)  */
#define PORTAL_ZC RIFT_ZC /* oval centre height      */
#define PORTAL_ZR 0.86f /* oval half-height          */
#define FOG_RGB   0x0C0C0Cu
#define EMIT      0x1000000u /* texture colour flag: glows by itself, not lit */
#define BARE      0x2000000u /* ... and not dimmed by distance either (the paint of an eye plate) */

int g_view_detail = 0;
bool g_view_hd = false;
bool g_view_motion = false;
bool g_view_minimap = true;
bool g_view_still = false;
float g_view_steer = 0.0f;
float g_view_tilt = 0.0f;

typedef struct {
    float lstep; /* light is rounded to this step (fewer shades = fewer bytes) */
    bool ao;     /* contact shadows in corners                                 */
    bool glow;   /* coloured light around rifts                                */
    bool trim;   /* skirting boards and other fine wall detail                 */
    float lod;   /* how far away joints stay visible                           */
} Detail;
static const Detail DETAIL[VIEW_LEVELS] = {
    { 0.0f, true, true, true, 1.0f },
    { 0.07f, false, true, true, 0.55f },
    { 0.14f, false, false, false, 0.30f },
};
static Detail DT;

/* ---- sample buffer ------------------------------------------------------------ */

static uint32_t *B; /* BW x BH colours        */
static float *DZ;   /* depth of what the main view shows there (for sprites) */
static int BW, BH, BCAP, COLS, ROWS;
static float FOCAL, HZ;
static float RK[MAX_BH];   /* per row: height gained per unit of depth */
static float FOGT[260];

static double g_bench_ms;
static int g_bench_n;

static inline uint32_t rgbc(int r, int g, int b)
{
    r = r < 0 ? 0 : r > 255 ? 255 : r;
    g = g < 0 ? 0 : g > 255 ? 255 : g;
    b = b < 0 ? 0 : b > 255 ? 255 : b;
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static inline uint32_t mix(uint32_t a, uint32_t b, float t)
{
    int ar = (a >> 16) & 255, ag = (a >> 8) & 255, ab = a & 255;
    int br = (b >> 16) & 255, bg = (b >> 8) & 255, bb = b & 255;
    return rgbc(ar + (int)((float)(br - ar) * t), ag + (int)((float)(bg - ag) * t), ab + (int)((float)(bb - ab) * t));
}

static inline uint32_t shade(uint32_t c, float k)
{
    int f = (int)(k * 256.0f);
    return rgbc((int)((c >> 16) & 255) * f >> 8, (int)((c >> 8) & 255) * f >> 8, (int)(c & 255) * f >> 8);
}

static inline float frac(float v)
{
    return v - floorf(v);
}

static inline float clamp01(float v)
{
    return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
}

static inline float smooth(float v)
{
    v = clamp01(v);
    return v * v * (3.0f - 2.0f * v);
}

static inline uint32_t fog(uint32_t c, float dist)
{
    int i = (int)(dist * 4.0f);
    return mix(FOG_RGB, c, FOGT[i > 255 ? 255 : i]);
}

/* fog, for a texture colour with its flags: bare colours stay as they are */
static inline uint32_t haze(uint32_t c, float dist)
{
    return (c & BARE) ? (c & 0xFFFFFFu) : fog(c & 0xFFFFFFu, dist);
}

static uint32_t portal_rgb(int k)
{
    static const uint32_t RGB[MAX_PORTALS] = { 0x0087FFu, 0xFF8700u, 0xAF5FFFu, 0xFF5FAFu };
    return RGB[k & 3];
}

/* doors and their buttons come in three colours */
static const uint32_t DOOR_BODY[NCHAN] = { 0xFF8700u, 0x00AFD7u, 0xFFD700u };
static const uint32_t DOOR_LINE[NCHAN] = { 0xFFAF5Fu, 0x87D7FFu, 0xFFFF87u };
static const uint32_t DOOR_SEAM[NCHAN] = { 0x3A1C00u, 0x00303Au, 0x3A3000u };
static const uint32_t DOOR_BAND[NCHAN] = { 0xD7AF00u, 0xD7D7D7u, 0xD7D7D7u };
static const uint32_t BTN_UP[NCHAN] = { 0xD70000u, 0x005F87u, 0x875F00u };
static const uint32_t BTN_RING[NCHAN] = { 0x9E9E9Eu, 0x00AFD7u, 0xFFD700u };

/* Eye plates: each has its own paint.  It glows and distance does not dim it:
 * from the plate the pieces on a pillar close by and on the far wall have to
 * be one colour, or their borders would give the picture away - and the same
 * few colours wherever it lies is also what a slow link likes best. */
static const uint32_t EYE_RGB[MAX_EYES] = { 0xD7005Fu, 0xFFD700u, 0x5F5FFFu, 0x00AFAFu };
#define EYE_HELD  0x00AF5Fu /* somebody has the picture in view */
#define EYE_WHOLE 0x87FF87u /* ... and the bridge it closes is whole */

/* ---- colours -> xterm-256 ------------------------------------------------------- */

static uint8_t PLUT[32768]; /* 5 bits per channel -> palette index */
static uint32_t PRGB[256];
static bool g_plut_ok;

static void plut_init(void)
{
    for (int i = 0; i < 256; i++)
        PRGB[i] = term_pal_rgb(i);
    for (int i = 0; i < 32768; i++) {
        int r = ((i >> 10) & 31) * 255 / 31, g = ((i >> 5) & 31) * 255 / 31, b = (i & 31) * 255 / 31;
        int mx = r > g ? (r > b ? r : b) : (g > b ? g : b), mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
        int best = 16;
        if (mx - mn <= 10) { /* greys stay exactly grey: 0, the 24-step ramp, 255 */
            int v = (r + g + b) / 3;
            best = v < 4 ? 16 : v > 246 ? 231 : 232 + (v - 3) / 10;
            if (best > 255)
                best = 255;
        } else {
            long bd = 1L << 60;
            for (int c = 16; c < 256; c++) {
                int cr = (int)((PRGB[c] >> 16) & 255), cg = (int)((PRGB[c] >> 8) & 255), cb = (int)(PRGB[c] & 255);
                long d = 3L * (r - cr) * (r - cr) + 4L * (g - cg) * (g - cg) + 2L * (b - cb) * (b - cb);
                if (d < bd) {
                    bd = d;
                    best = c;
                }
            }
        }
        PLUT[i] = (uint8_t)best;
    }
    for (int i = 0; i < 260; i++)
        FOGT[i] = expf(-(float)i * 0.25f * 0.028f);
    g_plut_ok = true;
}

/* a sample colour -> what the terminal will be told (palette index, or 24-bit in HD) */
static inline uint32_t key_of(uint32_t rgb)
{
    if (g_view_hd)
        return RGB_FLAG | (rgb & 0xF8F8F8u);
    return PLUT[((rgb >> 9) & 0x7C00u) | ((rgb >> 6) & 0x3E0u) | ((rgb >> 3) & 0x1Fu)];
}

static inline uint32_t rgb_of(uint32_t key)
{
    return (key & RGB_FLAG) ? (key & 0xFFFFFFu) : PRGB[key & 255];
}

static inline int cdist(uint32_t a, uint32_t b)
{
    int dr = (int)((a >> 16) & 255) - (int)((b >> 16) & 255);
    int dg = (int)((a >> 8) & 255) - (int)((b >> 8) & 255);
    int db = (int)(a & 255) - (int)(b & 255);
    return 3 * dr * dr + 4 * dg * dg + 2 * db * db;
}

/* ---- light map ---------------------------------------------------------------------
 * Every third ceiling tile carries a lamp.  For a grid of points (LMR per cell)
 * the light arriving from the lamps around is added up; a lamp only counts as
 * far as it can be seen from that point, so walls and closed doors cast (soft)
 * shadows.  Baked once per level and again when the doors move.
 */
#define LMR 4
static float LM[LV_MAX_H * LMR][LV_MAX_W * LMR];
static uint8_t NB[LV_MAX_H][LV_MAX_W]; /* solid neighbours: 1 west, 2 east, 4 north, 8 south */
static int LMW, LMH;
static uint32_t g_lm_key;
static bool g_lm_ok;
typedef struct {
    float x, y;
} Lamp;
static Lamp LAMP[(LV_MAX_W / 3 + 1) * (LV_MAX_H / 3 + 1)];
static int NLAMP;

static inline bool opaque(const Game *g, int x, int y)
{
    return game_blocks_view(g, game_tile(g, x, y));
}

static bool sees(const Game *g, float ax, float ay, float bx, float by)
{
    int cx = (int)floorf(ax), cy = (int)floorf(ay), ex = (int)floorf(bx), ey = (int)floorf(by);
    float dx = bx - ax, dy = by - ay;
    int stx = dx > 0 ? 1 : -1, sty = dy > 0 ? 1 : -1;
    float tdx = fabsf(dx) < 1e-6f ? 1e30f : fabsf(1.0f / dx), tdy = fabsf(dy) < 1e-6f ? 1e30f : fabsf(1.0f / dy);
    float tmx = fabsf(dx) < 1e-6f ? 1e30f : (dx > 0 ? ((float)cx + 1.0f - ax) : (ax - (float)cx)) * tdx;
    float tmy = fabsf(dy) < 1e-6f ? 1e30f : (dy > 0 ? ((float)cy + 1.0f - ay) : (ay - (float)cy)) * tdy;
    for (int n = 0; n < 64 && (cx != ex || cy != ey); n++) {
        if (tmx < tmy) {
            cx += stx;
            tmx += tdx;
        } else {
            cy += sty;
            tmy += tdy;
        }
        if (opaque(g, cx, cy))
            return false;
    }
    return true;
}

static void lm_rows(int lo, int hi, void *arg)
{
    const Game *g = arg;
    static const float OFF[4][2] = { { -0.2f, -0.2f }, { 0.2f, -0.2f }, { -0.2f, 0.2f }, { 0.2f, 0.2f } };
    for (int ty = lo; ty < hi; ty++)
        for (int tx = 0; tx < LMW; tx++) {
            float px = ((float)tx + 0.5f) / LMR, py = ((float)ty + 0.5f) / LMR;
            if (opaque(g, tx / LMR, ty / LMR)) {
                LM[ty][tx] = -1.0f;
                continue;
            }
            float e = 0.0f;
            for (int i = 0; i < NLAMP; i++) {
                float dx = LAMP[i].x - px, dy = LAMP[i].y - py, d2 = dx * dx + dy * dy;
                if (d2 > 56.0f)
                    continue;
                float vis = 0.0f;
                for (int k = 0; k < 4; k++)
                    if (sees(g, px, py, LAMP[i].x + OFF[k][0], LAMP[i].y + OFF[k][1]))
                        vis += 0.25f;
                e += vis / (1.0f + d2 / 4.4f);
            }
            LM[ty][tx] = e;
        }
}

static void lm_build(const Game *g)
{
    LMW = g->lv.w * LMR;
    LMH = g->lv.h * LMR;
    NLAMP = 0;
    for (int y = 0; y < g->lv.h; y++)
        for (int x = 0; x < g->lv.w; x++) {
            if (x % 3 == 1 && y % 3 == 1 && !opaque(g, x, y) && !tile_white_ceil(g->lv.t[y][x]))
                LAMP[NLAMP++] = (Lamp){ (float)x + 0.5f, (float)y + 0.5f }; /* (a white ceiling panel has none) */
            NB[y][x] = (uint8_t)((opaque(g, x - 1, y) ? 1 : 0) | (opaque(g, x + 1, y) ? 2 : 0) |
                                 (opaque(g, x, y - 1) ? 4 : 0) | (opaque(g, x, y + 1) ? 8 : 0));
        }
    pool_run(lm_rows, LMH, (void *)g);
    /* points inside walls take the light of the open points next to them, so
     * that interpolating close to a wall does not darken or brighten it */
    for (int pass = 0; pass < 2; pass++)
        for (int ty = 0; ty < LMH; ty++)
            for (int tx = 0; tx < LMW; tx++) {
                if (LM[ty][tx] >= 0.0f)
                    continue;
                float s = 0.0f;
                int n = 0;
                for (int oy = -1; oy <= 1; oy++)
                    for (int ox = -1; ox <= 1; ox++) {
                        int x = tx + ox, y = ty + oy;
                        if (x >= 0 && y >= 0 && x < LMW && y < LMH && LM[y][x] >= 0.0f) {
                            s += LM[y][x];
                            n++;
                        }
                    }
                if (n)
                    LM[ty][tx] = -2.0f - s / (float)n; /* marked: filled in this pass */
            }
    for (int ty = 0; ty < LMH; ty++)
        for (int tx = 0; tx < LMW; tx++) {
            float e = LM[ty][tx];
            if (e <= -2.0f)
                e = -2.0f - e;
            else if (e < 0.0f)
                e = 0.6f;
            /* brightness: a dark ambient floor plus the lamps, levelling off under them */
            LM[ty][tx] = 0.32f + 0.72f * (1.0f - expf(-2.1f * e));
        }
}

static uint32_t lm_key(const Game *g)
{
    uint32_t h = (uint32_t)g->lv.w * 31u + (uint32_t)g->lv.h;
    for (int y = 0; y < g->lv.h; y++)
        for (int x = 0; x < g->lv.w; x++)
            h = h * 16777619u ^ g->lv.t[y][x];
    return h * 8u + (uint32_t)game_door_mask(g);
}

static inline float lm_at(float x, float y)
{
    float fx = x * LMR - 0.5f, fy = y * LMR - 0.5f;
    if (fx < 0.0f)
        fx = 0.0f;
    if (fy < 0.0f)
        fy = 0.0f;
    int ix = (int)fx, iy = (int)fy;
    if (ix > LMW - 2)
        ix = LMW - 2;
    if (iy > LMH - 2)
        iy = LMH - 2;
    if (ix < 0 || iy < 0)
        return 0.7f;
    float ax = clamp01(fx - (float)ix), ay = clamp01(fy - (float)iy);
    float a = LM[iy][ix] + (LM[iy][ix + 1] - LM[iy][ix]) * ax;
    float b = LM[iy + 1][ix] + (LM[iy + 1][ix + 1] - LM[iy + 1][ix]) * ax;
    return a + (b - a) * ay;
}

static inline float lstep(float v)
{
    return DT.lstep > 0.0f ? floorf(v / DT.lstep + 0.5f) * DT.lstep : v;
}

/* ---- per-frame scene data ----------------------------------------------------------- */

/* A cube is one box; a player is a small figure built from several: helmet,
 * torso, back pack, two arms (the right one bent forward, holding the rift
 * caster) and two legs that swing as it walks. */
enum { BX_CRATE, BX_HEAD, BX_BODY, BX_PACK, BX_ARM_L, BX_ARM_R, BX_FOREARM, BX_TOOL, BX_LEG, BX_PCUBE };

typedef struct {
    float x, y, rx, ry, z0, z1, c, s; /* footprint centre, half sizes along / across its facing, height range, rotation */
    float light;
    float shadow; /* radius of the blob shadow on the floor, 0 = casts none */
    uint8_t kind;
    uint8_t pal;  /* figure colours: 0 = you, 1 = your partner */
    bool self;    /* your own body: only ever seen through a rift */
} Box;

typedef struct {
    bool on;
    float x, y, z, nx, ny, nz;
    int r, g, b;
} Glow;

typedef struct {
    const Game *g;
    float dirx, diry, eye;
    int anim;
    bool link[MAX_PORTALS]; /* that rift leads somewhere */
    Box box[MAX_BOX];
    int nbox;
    Glow glow[MAX_PORTALS];
    bool any_glow;
    int nflat, flat[MAX_PORTALS]; /* the rifts on floors and ceilings */
    uint32_t eye_ink[MAX_EYES];   /* what the paint of each eye plate looks like right now */
    int eye_first;                /* the plate you stand on: where pictures cross, yours is on top (-1: on none) */
    int8_t box_rift[MAX_BOX][6];  /* the rift on that side of that box (a perspective cube), or -1 */
    int npit;                     /* gaps in the floor with a carried cube over them: would it fit? */
    struct {
        int x, y;
        bool fits;
    } pit[MAX_CUBES];
} Frame;

/* the paint of an eye plate on a wall or a ceiling covers what is there */
static inline uint32_t eye_paint(const Frame *F, uint32_t c, float x, float y, float z, float nx, float ny)
{
    int k = game_eye_paint(F->g, F->eye_first, x, y, z, nx, ny);
    return k < 0 ? c : F->eye_ink[k];
}

/* coloured light around a rift, added to a lit surface colour */
static inline uint32_t add_glow(const Frame *F, uint32_t c, float wx, float wy, float wz, float bright)
{
    for (int k = 0; k < MAX_PORTALS; k++) {
        const Glow *q = &F->glow[k];
        if (!q->on)
            continue;
        float ex = wx - q->x, ey = wy - q->y, ez = wz - q->z;
        if (ex * q->nx + ey * q->ny + ez * q->nz < -0.27f)
            continue; /* behind the wall (floor, ceiling) the rift sits on */
        float d2 = ex * ex + ey * ey + ez * ez * 0.5f;
        if (d2 > 3.0f)
            continue;
        float a = (0.62f / (1.0f + d2 * 2.4f) - 0.0756f) * bright;
        c = rgbc((int)((c >> 16) & 255) + (int)((float)q->r * a), (int)((c >> 8) & 255) + (int)((float)q->g * a),
                 (int)(c & 255) + (int)((float)q->b * a));
    }
    return c;
}

/* ---- procedural textures --------------------------------------------------------------
 * Every texture gets the size of one sample on the surface ("footprint"):
 * joints are never thinner than a sample across the screen and two samples up
 * and down (no dotted lines), and lose contrast with distance until they are
 * gone (no shimmer).  Two samples in height, because a cell can only show a
 * line that reaches its upper or lower edge: a line half a cell tall does so
 * in three of the four places it can be in, a thinner one in two (see
 * encode_rows).
 */
#define LINE_H 1.0f /* half the least height of a line, in samples */
static inline float line_k(float fp, float nominal)
{
    return clamp01(1.9f - fp / (nominal * 2.6f * DT.lod));
}

/* a face of a perspective cube: frames inside frames, like a corridor seen head-on, round a pale light */
static uint32_t pcube_face(float p, float q)
{
    float e = fminf(fminf(p, 1.0f - p), fminf(q, 1.0f - q));
    if (e < 0.06f)
        return 0x303030u;
    if (e < 0.17f)
        return 0xEEEEEEu;
    if (e < 0.23f)
        return 0x303030u;
    if (e < 0.33f)
        return 0xDADADAu;
    if (e < 0.38f)
        return 0x303030u;
    return 0xAFFFFFu | EMIT;
}

static uint32_t tex_wall(int tile, float u, float z, float fu, float fz, int anim)
{
    int door = tile_door(tile);
    if (door >= 0) {
        if (z < 0.22f || z > WALL_H - 0.22f) /* warning band top and bottom */
            return frac((u + z) * 2.0f) < 0.5f ? 0x262626u : DOOR_BAND[door];
        float hu = fu * 0.55f > 0.025f ? fu * 0.55f : 0.025f;
        if (fabsf(u - 0.5f) < hu)
            return DOOR_SEAM[door];
        return fabsf(z - WALL_H * 0.5f) < 0.07f ? DOOR_LINE[door] : DOOR_BODY[door];
    }
    switch (tile) {
    case T_WALL: { /* pale rift-able panels, one per cell and two high */
        uint32_t c = 0xE4E4E4u;
        if (DT.trim) {
            if (z < 0.09f)
                return 0x767676u; /* skirting board */
            if (z > WALL_H - 0.06f)
                return 0x9E9E9Eu;
        }
        float du = u < 0.5f ? u : 1.0f - u, dz = fabsf(z - WALL_H * 0.5f);
        float hu = fu * 0.55f > 0.02f ? fu * 0.55f : 0.02f, hz = fz * LINE_H > 0.02f ? fz * LINE_H : 0.02f;
        /* where two joints cross the clearer one shows: one that has faded
         * away must not cut a gap into the other */
        float ku = du < hu ? line_k(fu, 0.02f) : 0.0f, kz = dz < hz ? line_k(fz, 0.02f) : 0.0f;
        return mix(c, 0x808080u, ku > kz ? ku : kz);
    }
    case T_METAL: { /* dark plates with two grooves */
        uint32_t c = 0x4E4E4Eu;
        float du = u < 0.5f ? u : 1.0f - u;
        float hu = fu * 0.55f > 0.025f ? fu * 0.55f : 0.025f, hz = fz * LINE_H > 0.03f ? fz * LINE_H : 0.03f;
        float g1 = fabsf(z - WALL_H / 3.0f), g2 = fabsf(z - WALL_H * 2.0f / 3.0f);
        float ku = du < hu ? line_k(fu, 0.025f) : 0.0f, kz = g1 < hz || g2 < hz ? line_k(fz, 0.03f) : 0.0f;
        if (ku > 0.0f && ku >= kz)
            c = mix(c, 0x262626u, ku);
        else if (kz > 0.0f)
            c = mix(c, 0x303030u, kz);
        else if (DT.trim && fu < 0.03f && du > 0.07f && du < 0.11f && (fabsf(z - 0.18f) < 0.04f || fabsf(z - WALL_H + 0.18f) < 0.04f))
            c = 0x808080u; /* rivets, close up only */
        return c;
    }
    case T_EXIT: {
        if (u < 0.10f || u > 0.90f || z > WALL_H * 0.90f)
            return 0x005F00u;
        /* chevrons climbing up: "this way out" */
        float ph = frac(z * 1.5f - fabsf(u - 0.5f) - (float)(anim / 4) * 0.08f);
        return (ph < 0.22f ? 0xAFFFAFu : fabsf(u - 0.5f) < 0.24f ? 0x00D75Fu : 0x00AF5Fu) | EMIT;
    }
    }
    return 0x444444u;
}

/* The grate: a bar every quarter cell across and every 0.385 up.  Like the
 * joints, a bar is never thinner than a sample across and two samples up and
 * down - and where the bars would then come closer together than three times
 * their width (far away, or seen at a flat angle), every other one is left
 * out, again and again, so that it stays a grate instead of becoming noise. */
static bool mesh_opaque(float u, float z, float fu, float fz)
{
    float wu = fu > 0.042f ? fu : 0.042f, wz = fz * 2.0f * LINE_H > 0.054f ? fz * 2.0f * LINE_H : 0.054f;
    float pu = 0.25f, pz = 1.0f / 2.6f;
    while (pu < 1.0f && pu < wu * 3.0f)
        pu *= 2.0f;
    while (pz < 3.0f && pz < wz * 3.0f)
        pz *= 2.0f;
    return frac(u / pu) * pu < wu || frac(z / pz) * pz < wz;
}

/* The deck of a bridge half (the squeezed window, game.c).  depth: how far
 * behind the tip of its half the point is; v: where it is across this lane,
 * lo / hi: the lane has an open side there (a kerb).
 * fa / ha: footprint and line half-width along the span, fv: footprint across.
 * The joints are counted from the tip, so they travel with the half as it
 * slides; the tip is a lit strip that turns green once the halves have met. */
static uint32_t tex_deck(const Game *g, float depth, float v, bool lo, bool hi, float fa, float ha, float fv)
{
    float kerb = fv > 0.07f ? fv : 0.07f, tip = fa * 1.1f > 0.09f ? fa * 1.1f : 0.09f;
    if (depth < tip)
        return (g->bridge >= 1.0f ? 0x00D75Fu : 0xFFFFFFu) | EMIT;
    if ((lo && v < kerb) || (hi && v > 1.0f - kerb))
        return 0xE4E4E4u;
    float dj = frac(depth * 2.0f) * 0.5f; /* a joint every half cell */
    if (dj > 0.25f)
        dj = 0.5f - dj;
    return mix(0x9E9E9Eu, 0x4E4E4Eu, dj < ha ? line_k(fa, 0.03f) : 0.0f);
}

/* A clamp plate: white, with a picture of what to do on it - a window between
 * two arrows that push its sides in.  While somebody stands on it the picture
 * is green (bright once the bridge is whole) and the window in it as narrow as
 * that player's really is. */
static uint32_t tex_clamp(const Game *g, int cx, int cy, float fx, float fy, float fp)
{
    float s = game_clamp_squeeze(g, cx, cy), ex = fabsf(fx - 0.5f), ey = fabsf(fy - 0.5f);
    uint32_t ink = s < 0.0f ? 0x262626u : g->bridge >= 1.0f ? 0x00D75Fu | EMIT : 0x008700u;
    if (ex > 0.45f || ey > 0.45f)
        return 0x767676u; /* rim */
    if (fp > 0.08f) /* too far away for the picture: a white plate, tinted while it is in use */
        return s < 0.0f ? 0xE4E4E4u : mix(0xE4E4E4u, ink & 0xFFFFFFu, 0.4f);
    float hw = 0.22f - 0.12f * (s > 0.0f ? s : 0.0f); /* half the width of the window in the picture */
    if (ex < hw && ey < 0.24f && (ex > hw - 0.05f || ey > 0.19f))
        return ink; /* its frame */
    float a = ex - hw - 0.04f; /* outwards from the tip of an arrow */
    if (a > 0.0f && ((a < 0.13f && ey < a * 0.9f) || (a < 0.19f && ey < 0.035f)))
        return ink;
    return 0xE4E4E4u;
}

/* An eye plate: white, with an eye on it in the colour of its paint and an
 * arrow head beyond the eye that points the way to look.  The picture turns
 * with the plate's line of sight; it is green while somebody holds the view. */
static uint32_t tex_eye(const Frame *F, int k, float fx, float fy, float fp)
{
    const Eye *e = &F->g->eye[k];
    uint32_t ink = F->eye_ink[k];
    if (fabsf(fx - 0.5f) > 0.45f || fabsf(fy - 0.5f) > 0.45f)
        return 0x767676u; /* rim */
    if (fp > 0.08f) /* too far away for the picture: a plate tinted with its paint */
        return mix(0xE4E4E4u, ink & 0xFFFFFFu, 0.45f);
    float a = (fx - 0.5f) * e->dx + (fy - 0.5f) * e->dy, b = fabsf((fx - 0.5f) * -e->dy + (fy - 0.5f) * e->dx);
    if (a * a + b * b < 0.075f * 0.075f)
        return ink; /* the pupil */
    float lid = 0.17f * (1.0f - (b / 0.36f) * (b / 0.36f)); /* the two lids are arcs that meet in the corners */
    if (b < 0.36f && fabsf(a) < lid && fabsf(a) > lid - 0.045f)
        return ink;
    if (a > 0.27f && a < 0.41f && b < 0.41f - a)
        return ink; /* the arrow head */
    return 0xE4E4E4u;
}

/* fpx / fpy: sample footprint across a line x = const / y = const;
 * hx / hy: half the width such a line is drawn with */
static uint32_t tex_floor(const Frame *F, float wx, float wy, float fpx, float fpy, float hx, float hy)
{
    const Game *g = F->g;
    int cx = (int)floorf(wx), cy = (int)floorf(wy);
    float fx = wx - (float)cx, fy = wy - (float)cy;
    int t = game_tile(g, cx, cy);
    float fp = fpx > fpy ? fpx : fpy;
    uint32_t base = 0x5C5C5Cu, joint = 0x303030u;
    if (t == T_BRIDGE) {
        bool we;
        float depth = game_bridge_depth(g, wx, wy, &we);
        if (depth >= 0.0f) /* a wide bridge has kerbs along its two outer lanes only */
            return we ? tex_deck(g, depth, fy, game_tile(g, cx, cy - 1) != T_BRIDGE, game_tile(g, cx, cy + 1) != T_BRIDGE, fpx, hx, fpy)
                      : tex_deck(g, depth, fx, game_tile(g, cx - 1, cy) != T_BRIDGE, game_tile(g, cx + 1, cy) != T_BRIDGE, fpy, hy, fpx);
        t = T_ACID; /* between the halves: the acid below */
    } else if (t == T_CLAMP) {
        return tex_clamp(g, cx, cy, fx, fy, fp);
    } else if (t == T_EYE && game_eye_at(g, cx, cy) >= 0) {
        return tex_eye(F, game_eye_at(g, cx, cy), fx, fy, fp);
    }
    if (t == T_PIT) { /* a gap: a dark shaft inside warning stripes - green when the cube carried over it would fill
                       * it, red when it would not */
        float e = fminf(fminf(fx, 1.0f - fx), fminf(fy, 1.0f - fy));
        if (e >= 0.10f)
            return e < 0.22f ? 0x1C1C1Cu : 0x080808u;
        for (int i = 0; i < F->npit; i++)
            if (F->pit[i].x == cx && F->pit[i].y == cy)
                return (F->pit[i].fits ? 0x00D75Fu : 0xD70000u) | EMIT;
        return frac((fx + fy) * 4.0f) < 0.5f ? 0xD7AF00u : 0x262626u;
    }
    if (t == T_PLUG) /* ... and with the cube in it: the top of the cube, level with the floor */
        return pcube_face(fx, fy);
    if (t == T_HEAVY) { /* a square plate in a dark frame, as wide as the cell: it wants a cube, and a big one */
        float e = fmaxf(fabsf(fx - 0.5f), fabsf(fy - 0.5f));
        uint32_t lit = (game_button_down(g, cx, cy) ? 0x00D75Fu : BTN_UP[0]) | EMIT;
        if (e > 0.45f || (e > 0.28f && e < 0.33f))
            return 0x303030u;
        return e > 0.33f || e < 0.10f ? lit : 0x9E9E9Eu;
    }
    int btn = tile_button(t);
    if (btn >= 0) { /* the ring keeps the colour of its doors, the middle turns green under a weight */
        float d = hypotf(fx - 0.5f, fy - 0.5f);
        if (d < 0.30f)
            return (game_button_down(g, cx, cy) ? 0x00D75Fu : BTN_UP[btn]) | EMIT;
        if (d < 0.38f)
            return btn ? BTN_RING[btn] | EMIT : BTN_RING[btn];
    } else if (tile_door(t) >= 0) {
        return 0x3A3A3Au; /* threshold of an open door */
    }
    switch (t) {
    case T_ACID: {
        int ph = F->anim / 6;
        float w = sinf(wx * 3.1f + (float)ph * 0.35f) + sinf(wy * 3.7f - (float)ph * 0.28f) + sinf((wx + wy) * 2.2f + (float)ph * 0.2f);
        if (fp > 0.25f)
            return 0x00AF00u | EMIT;
        return (w > 1.5f ? 0x87FF5Fu : w > 0.2f ? 0x00D700u : w > -1.2f ? 0x00AF00u : 0x008700u) | EMIT;
    }
    case T_PAD_N:
    case T_PAD_E:
    case T_PAD_S:
    case T_PAD_W: {
        if (fx < 0.07f || fy < 0.07f || fx > 0.93f || fy > 0.93f)
            return 0x808080u;
        if (fp > 0.16f)
            return 0xD7AF00u | EMIT;
        float dx = t == T_PAD_E ? 1.0f : t == T_PAD_W ? -1.0f : 0.0f;
        float dy = t == T_PAD_S ? 1.0f : t == T_PAD_N ? -1.0f : 0.0f;
        float a = (fx - 0.5f) * dx + (fy - 0.5f) * dy, b = fabsf((fx - 0.5f) * -dy + (fy - 0.5f) * dx);
        return (frac((a - b) * 2.0f - (float)(F->anim / 4) * 0.12f) < 0.45f ? 0xFFD700u : 0xAF8700u) | EMIT;
    }
    case T_PAD_UP: { /* rings that close in on the middle: up, through the ceiling */
        if (fx < 0.07f || fy < 0.07f || fx > 0.93f || fy > 0.93f)
            return 0x808080u;
        if (fp > 0.16f)
            return 0xD7AF00u | EMIT;
        float r = hypotf(fx - 0.5f, fy - 0.5f);
        if (r < 0.08f)
            return 0xFFFFAFu | EMIT;
        return (frac(r * 4.0f + (float)(F->anim / 4) * 0.12f) < 0.45f ? 0xFFD700u : 0xAF8700u) | EMIT;
    }
    case T_FLOOR_W:
    case T_SHAFT: /* white panels: a rift goes here */
        base = 0xC6C6C6u;
        joint = 0x767676u;
        break;
    }
    /* tile joints */
    float dx = fx < 0.5f ? fx : 1.0f - fx, dy = fy < 0.5f ? fy : 1.0f - fy;
    float kx = dx < hx ? line_k(fpx, 0.03f) : 0.0f, ky = dy < hy ? line_k(fpy, 0.03f) : 0.0f;
    return mix(base, joint, kx > ky ? kx : ky);
}

static uint32_t tex_ceil(const Game *g, float wx, float wy, float fpx, float fpy, float hx, float hy)
{
    int cx = (int)floorf(wx), cy = (int)floorf(wy);
    float fx = wx - (float)cx, fy = wy - (float)cy;
    float dx = fx < 0.5f ? fx : 1.0f - fx, dy = fy < 0.5f ? fy : 1.0f - fy;
    float kx = dx < hx ? line_k(fpx, 0.03f) : 0.0f, ky = dy < hy ? line_k(fpy, 0.03f) : 0.0f;
    if (tile_white_ceil(game_tile(g, cx, cy))) /* a white panel instead of a lamp: a rift goes here */
        return mix(0xBCBCBCu, 0x767676u, kx > ky ? kx : ky);
    if (((cx % 3 + 3) % 3) == 1 && ((cy % 3 + 3) % 3) == 1) { /* lamp */
        float e = fabsf(fx - 0.5f) > fabsf(fy - 0.5f) ? fabsf(fx - 0.5f) : fabsf(fy - 0.5f);
        if (e < 0.30f)
            return 0xFFFFD7u | EMIT;
        if (e < 0.36f)
            return 0xA8A8A8u;
    }
    uint32_t base = 0x444444u;
    return mix(base, 0x262626u, kx > ky ? kx : ky);
}

/* The two suits.  You wear your rift colours (blue left shoulder, orange
 * right, as on the crosshair); your partner is purple with the colours its
 * rifts have on your screen.  Visor, chest light and pack cell glow, so a
 * figure can be made out in the dark and from behind. */
typedef struct {
    uint32_t helmet, suit, plate, legs, dark, visor, left, right;
} FigPal;
static const FigPal FIG[2] = {
    { 0xE4E4E4u, 0x5F87AFu, 0x87AFD7u, 0x5F5F87u, 0x262626u, 0xFFAF00u, 0x0087FFu, 0xFF8700u },
    { 0xD7AFFFu, 0xAF5FD7u, 0xD787FFu, 0x5F00AFu, 0x30003Au, 0xFF87D7u, 0xAF5FFFu, 0xFF5FAFu },
};

enum { FACE_FRONT, FACE_BACK, FACE_RIGHT, FACE_LEFT, FACE_TOP, FACE_BOTTOM };

/* Faces of a box.  Front and back: p runs from the figure's left to its
 * right; the sides: p from back to front; q from top to bottom.  Top and
 * bottom: p back to front, q left to right. */
static uint32_t tex_box(const Box *b, int face, float p, float q)
{
    const FigPal *f = &FIG[b->pal & 1];
    bool side = face == FACE_RIGHT || face == FACE_LEFT, lid = face >= FACE_TOP;
    switch (b->kind) {
    case BX_CRATE: {
        float e = fminf(fminf(p, 1.0f - p), fminf(q, 1.0f - q));
        if (e < 0.09f)
            return 0x3A3A3Au;
        if (e < 0.20f)
            return 0xBCBCBCu;
        float d = hypotf(p - 0.5f, q - 0.5f);
        if (d < 0.13f)
            return 0xFFAF00u | EMIT;
        if (d < 0.19f)
            return 0x444444u;
        return 0x949494u;
    }
    case BX_PCUBE: { /* its light is green while it is carried over a gap it would fill, red over one it would not */
        uint32_t c = pcube_face(p, q);
        return (c & EMIT) && b->pal ? (b->pal == 1 ? 0x00D75Fu : 0xD70000u) | EMIT : c;
    }
    case BX_HEAD: /* helmet: a glowing visor that wraps round to the sides, a stripe over the top */
        if (lid)
            return fabsf(q - 0.5f) < 0.16f ? f->left : f->helmet;
        if (q > 0.86f)
            return f->dark; /* neck ring */
        if (face == FACE_FRONT && q > 0.26f && q < 0.66f && p > 0.12f && p < 0.88f)
            return f->visor | EMIT;
        if (side && q > 0.26f && q < 0.66f && p > 0.58f)
            return f->visor | EMIT;
        if (side && hypotf(p - 0.34f, q - 0.46f) < 0.15f)
            return f->dark; /* ear piece */
        if (face == FACE_BACK && fabsf(p - 0.5f) < 0.16f && q < 0.70f)
            return f->left;
        return f->helmet;
    case BX_BODY:
        if (lid)
            return f->plate;
        if (q > 0.84f)
            return f->dark; /* belt */
        if (q < 0.10f)
            return f->dark; /* collar */
        if (face == FACE_FRONT) {
            if (fabsf(p - 0.5f) < 0.10f && q > 0.26f && q < 0.48f)
                return f->visor | EMIT; /* chest light */
            if (fabsf(p - 0.5f) < 0.30f && q > 0.16f && q < 0.62f)
                return f->plate;
        }
        return f->suit;
    case BX_PACK: /* power pack: its cell glows in the colour of the first rift */
        if (face == FACE_BACK && fabsf(p - 0.5f) < 0.20f && q > 0.14f && q < 0.82f)
            return f->left | EMIT;
        if (lid)
            return fabsf(q - 0.5f) < 0.20f ? f->left | EMIT : f->dark;
        return face == FACE_BACK && (q < 0.08f || q > 0.90f) ? f->legs : f->dark;
    case BX_ARM_L:
    case BX_ARM_R: /* shoulder pads in the two rift colours, gloves */
        if (lid)
            return b->kind == BX_ARM_L ? f->left : f->right;
        if (q < 0.30f)
            return b->kind == BX_ARM_L ? f->left : f->right;
        return q > 0.80f ? f->dark : f->suit;
    case BX_FOREARM: /* held out forwards: the glove is at the front end */
        if (side || lid)
            return p > 0.70f ? f->dark : f->suit;
        return face == FACE_FRONT ? f->dark : f->suit;
    case BX_TOOL: /* the rift caster in its hand: pale shell, dark underside, a lit muzzle */
        if (face == FACE_FRONT)
            return f->right | EMIT;
        if (face == FACE_TOP)
            return fabsf(q - 0.5f) < 0.22f && p > 0.25f ? f->left | EMIT : 0xE4E4E4u;
        if (side)
            return p > 0.86f ? 0x303030u : q > 0.58f ? 0x4E4E4Eu : 0xE4E4E4u;
        return 0x4E4E4Eu;
    case BX_LEG:
        if (lid)
            return f->legs;
        if (q > 0.80f)
            return f->dark; /* boot */
        if (face == FACE_FRONT && q > 0.40f && q < 0.56f)
            return f->plate; /* knee pad */
        return f->legs;
    }
    return 0x808080u;
}

/* ---- ray casting ------------------------------------------------------------------- */

/* A rift that is not open to anywhere, or the rim round one: e is where the
 * sample is, (distance from the middle / radius) squared. */
static uint32_t rift_rim(const Frame *F, int k, float e)
{
    uint32_t pc = portal_rgb(k);
    if (e < 1.0f) { /* a lone rift: slow rings on a dim surface */
        int ring = (int)floorf(sqrtf(e) * 3.2f - (float)F->anim * 0.035f) & 1;
        return shade(pc, ring ? 0.42f : 0.62f) | EMIT;
    }
    return e < 1.14f ? mix(pc, 0xFFFFFFu, 0.72f) | EMIT : pc | EMIT;
}

/* the rift on the floor (nz = 1) or the ceiling (nz = -1) whose rim reaches
 * the point (wx,wy) of it, or -1; *e as for rift_rim */
static int flat_rift_at(const Frame *F, float wx, float wy, int nz, float *e)
{
    for (int i = 0; i < F->nflat; i++) {
        const Portal *p = &F->g->p[F->flat[i]];
        if (p->nz != nz)
            continue;
        float dx = wx - ((float)p->x + 0.5f), dy = wy - ((float)p->y + 0.5f);
        float q = (dx * dx + dy * dy) * (1.0f / (RIFT_R * RIFT_R));
        if (q < 1.38f) {
            *e = q;
            return F->flat[i];
        }
    }
    return -1;
}

/* A ray from o along the unit vector d into a box: entry distance and the axis
 * of the entered face (0 front / back, 1 the sides, 2 top / bottom). */
static bool box3(const Box *b, const float o[3], const float d[3], float tmax, float *t, int *axis)
{
    float rx = o[0] - b->x, ry = o[1] - b->y;
    float l[3] = { b->c * rx + b->s * ry, -b->s * rx + b->c * ry, o[2] };
    float ld[3] = { b->c * d[0] + b->s * d[1], -b->s * d[0] + b->c * d[1], d[2] };
    float lo[3] = { -b->rx, -b->ry, b->z0 }, hi[3] = { b->rx, b->ry, b->z1 };
    float tin = -1e30f, tout = 1e30f;
    for (int a = 0; a < 3; a++) {
        if (fabsf(ld[a]) < 1e-7f) {
            if (l[a] < lo[a] || l[a] > hi[a])
                return false;
            continue;
        }
        float t1 = (lo[a] - l[a]) / ld[a], t2 = (hi[a] - l[a]) / ld[a];
        if (t1 > t2) {
            float tmp = t1;
            t1 = t2;
            t2 = tmp;
        }
        if (t1 > tin) {
            tin = t1;
            *axis = a;
        }
        if (t2 < tout)
            tout = t2;
    }
    if (tout <= tin || tin < 1e-4f || tin >= tmax)
        return false;
    *t = tin;
    return true;
}

static uint32_t box3_colour(const Box *b, const float o[3], const float d[3], float t, int axis)
{
    float rx = o[0] + d[0] * t - b->x, ry = o[1] + d[1] * t - b->y, z = o[2] + d[2] * t;
    float lx = b->c * rx + b->s * ry, ly = -b->s * rx + b->c * ry;
    float ldx = b->c * d[0] + b->s * d[1], ldy = -b->s * d[0] + b->c * d[1];
    float pu = (lx + b->rx) * (0.5f / b->rx), pv = (ly + b->ry) * (0.5f / b->ry), q = (b->z1 - z) / (b->z1 - b->z0);
    uint32_t c;
    float l;
    if (axis == 0) {
        c = tex_box(b, ldx < 0.0f ? FACE_FRONT : FACE_BACK, pv, q);
        l = 1.0f;
    } else if (axis == 1) {
        c = tex_box(b, ldy < 0.0f ? FACE_RIGHT : FACE_LEFT, pu, q);
        l = 0.80f;
    } else {
        c = tex_box(b, d[2] < 0.0f ? FACE_TOP : FACE_BOTTOM, pu, pv);
        l = d[2] < 0.0f ? 1.12f : 0.6f;
    }
    return (c & EMIT) ? (c & 0xFFFFFFu) : shade(c, b->light * l);
}

static uint32_t trace3(const Frame *F, float o[3], float d[3], float dist, int depth);

/* (p,q) on a side of a cube, both 0..1: where that is in the rift there, as for rift_rim
 * ((distance from the middle / radius) squared) */
static inline float cube_rift_e(float p, float q)
{
    float eu = (p - 0.5f) * (2.0f / RIFT_CUBE_A), ez = (q - 0.5f) * (2.0f / RIFT_CUBE_ZR);
    return eu * eu + ez * ez;
}

/* which side of a box a ray entered (see box3), and where on it */
static int box3_face(const Box *b, const float o[3], const float d[3], float t, int axis, float *p, float *q)
{
    float rx = o[0] + d[0] * t - b->x, ry = o[1] + d[1] * t - b->y, z = o[2] + d[2] * t;
    float lx = b->c * rx + b->s * ry, ly = -b->s * rx + b->c * ry;
    float ldx = b->c * d[0] + b->s * d[1], ldy = -b->s * d[0] + b->c * d[1];
    *q = (b->z1 - z) / (b->z1 - b->z0);
    if (axis == 0) {
        *p = (ly + b->ry) * (0.5f / b->ry);
        return ldx < 0.0f ? FACE_FRONT : FACE_BACK;
    }
    *p = (lx + b->rx) * (0.5f / b->rx);
    return axis == 1 ? (ldy < 0.0f ? FACE_RIGHT : FACE_LEFT) : (d[2] < 0.0f ? FACE_TOP : FACE_BOTTOM);
}

/* A sample that went into rift k at o (along d, dist so far): what it sees
 * out of the other end.  o and d are used up. */
static uint32_t rift_view(const Frame *F, int k, float o[3], float d[3], float dist, int depth)
{
    float c[3], n[3], up[3], r[3];
    game_portal_xform3(F->g, k, o, d);
    game_rift_frame(F->g, &F->g->p[k ^ 1], c, n, up, r);
    for (int i = 0; i < 3; i++)
        o[i] += n[i] * 1e-3f;
    return trace3(F, o, d, dist, depth + 1);
}

/* One sample's ray in three dimensions, from o along d: walls, grates, the
 * floor and the ceiling, boxes, and on through rifts.  Lit like the main
 * view, but without contact shadows; the result is fogged.  dist: how far
 * the ray has come already (fog, and how fine the textures may be). */
static uint32_t trace3(const Frame *F, float o[3], float d[3], float dist, int depth)
{
    const Game *g = F->g;
    for (; depth < MAX_DEPTH; depth++) {
        float dl = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (dl < 1e-6f)
            break;
        for (int i = 0; i < 3; i++)
            d[i] /= dl;
        float tz = d[2] < -1e-6f ? -o[2] / d[2] : d[2] > 1e-6f ? (WALL_H - o[2]) / d[2] : 1e30f;
        if (tz < 0.0f)
            tz = 0.0f;
        float tb = 1e30f;
        int bi = -1, bax = 0;
        for (int i = 0; i < F->nbox; i++) {
            float t;
            int ax = 0;
            if (box3(&F->box[i], o, d, tb, &t, &ax)) {
                tb = t;
                bi = i;
                bax = ax;
            }
        }
        /* along the grid, up to the floor or the ceiling (or a nearer box) */
        int cx = (int)floorf(o[0]), cy = (int)floorf(o[1]);
        int stx = d[0] > 0 ? 1 : -1, sty = d[1] > 0 ? 1 : -1;
        float tdx = fabsf(d[0]) < 1e-6f ? 1e30f : fabsf(1.0f / d[0]);
        float tdy = fabsf(d[1]) < 1e-6f ? 1e30f : fabsf(1.0f / d[1]);
        float tmx = fabsf(d[0]) < 1e-6f ? 1e30f : (d[0] > 0 ? ((float)cx + 1.0f - o[0]) : (o[0] - (float)cx)) * tdx;
        float tmy = fabsf(d[1]) < 1e-6f ? 1e30f : (d[1] > 0 ? ((float)cy + 1.0f - o[1]) : (o[1] - (float)cy)) * tdy;
        float tend = fminf(tz, tb), t = tz;
        int side = 0, tile = T_EMPTY, hit = 0; /* 0 floor / ceiling / box, 1 a wall, 2 a grate bar */
        bool in_mesh = false;
        for (int n = 0; n < 160; n++) {
            float tn = tmx < tmy ? tmx : tmy;
            if (tn >= tend)
                break;
            if (tmx < tmy) {
                cx += stx;
                tmx += tdx;
                side = 0;
            } else {
                cy += sty;
                tmy += tdy;
                side = 1;
            }
            tile = game_tile(g, cx, cy);
            if (tile == T_MESH) {
                if (!in_mesh) {
                    float mx = o[0] + d[0] * tn, my = o[1] + d[1] * tn, fp = (dist + tn) / FOCAL;
                    if (mesh_opaque(side == 0 ? my - floorf(my) : mx - floorf(mx), o[2] + d[2] * tn, fp, fp)) {
                        hit = 2;
                        t = tn;
                        break;
                    }
                }
                in_mesh = true;
                continue;
            }
            in_mesh = false;
            if (game_blocks_view(g, tile)) {
                hit = 1;
                t = tn;
                break;
            }
        }
        if (!hit && tb < tz) {
            float fp, fq;
            int rk = F->box[bi].kind == BX_PCUBE ? F->box_rift[bi][box3_face(&F->box[bi], o, d, tb, bax, &fp, &fq)] : -1;
            float e = rk >= 0 ? cube_rift_e(fp, fq) : 2.0f;
            if (e < 1.0f && F->link[rk]) { /* a rift on that side of the cube: look through */
                float p[3] = { o[0] + d[0] * tb, o[1] + d[1] * tb, o[2] + d[2] * tb };
                return rift_view(F, rk, p, d, dist + tb, depth);
            }
            if (e < 1.38f)
                return fog(rift_rim(F, rk, e) & 0xFFFFFFu, dist + tb);
            return fog(box3_colour(&F->box[bi], o, d, tb, bax), dist + tb);
        }
        if (!hit && t > 1e29f)
            break;
        float hx = o[0] + d[0] * t, hy = o[1] + d[1] * t, hz = o[2] + d[2] * t, fp = (dist + t) / FOCAL;
        uint32_t c;
        if (hit == 2) {
            c = shade(0x5F8787u, lstep(lm_at(hx, hy)) * (side ? 0.86f : 1.0f));
        } else if (hit == 1) {
            int nx = side == 0 ? -stx : 0, ny = side == 1 ? -sty : 0;
            float fcx = (float)cx + 0.5f + 0.5f * (float)nx, fcy = (float)cy + 0.5f + 0.5f * (float)ny;
            float u = 0.5f + (hx - fcx) * (float)-ny + (hy - fcy) * (float)nx;
            int pk = game_portal_face(g, cx, cy, nx, ny);
            float e = 2.0f;
            if (pk >= 0) {
                float eu = (u - 0.5f) / PORTAL_A, ez = (hz - PORTAL_ZC) / PORTAL_ZR;
                e = eu * eu + ez * ez;
            }
            if (e < 1.0f && F->link[pk]) {
                float p[3] = { hx, hy, hz };
                return rift_view(F, pk, p, d, dist + t, depth);
            }
            c = e < 1.38f ? rift_rim(F, pk, e) : tex_wall(tile, u, hz, fp, fp, F->anim);
            if (g->neye && !(c & EMIT))
                c = eye_paint(F, c, hx, hy, hz, (float)nx, (float)ny);
            if (!(c & EMIT)) {
                float l = lm_at(hx + (float)nx * 0.2f, hy + (float)ny * 0.2f) * (side ? 0.86f : 1.0f);
                if (tile_door(tile) >= 0)
                    l = 0.62f + 0.38f * l;
                c = shade(c, lstep(l));
                if (F->any_glow)
                    c = add_glow(F, c, hx, hy, hz, 0.85f);
            }
        } else {
            int nz = d[2] < 0.0f ? 1 : -1;
            float e = 2.0f;
            int fk = F->nflat ? flat_rift_at(F, hx, hy, nz, &e) : -1;
            if (fk >= 0 && e < 1.0f && F->link[fk]) {
                float p[3] = { hx, hy, nz > 0 ? 0.0f : WALL_H };
                return rift_view(F, fk, p, d, dist + t, depth);
            }
            float hl = fmaxf(fp * 0.55f, 0.022f);
            if (fk >= 0) {
                c = rift_rim(F, fk, e);
            } else if (nz > 0) {
                c = tex_floor(F, hx, hy, fp, fp, hl, hl);
                if (!(c & EMIT)) {
                    c = shade(c, lstep(lm_at(hx, hy)));
                    if (F->any_glow)
                        c = add_glow(F, c, hx, hy, 0.0f, 0.75f);
                }
            } else {
                c = tex_ceil(g, hx, hy, fp, fp, hl, hl);
                if (g->neye) /* a lamp in the way is painted over: a hole would spoil the picture */
                    c = eye_paint(F, c, hx, hy, WALL_H, 0.0f, 0.0f);
                if (!(c & EMIT)) {
                    c = shade(c, lstep(0.50f + 0.55f * lm_at(hx, hy)));
                    if (F->any_glow)
                        c = add_glow(F, c, hx, hy, WALL_H, 0.5f);
                }
            }
        }
        return haze(c, dist + t);
    }
    return 0x121212u;
}

typedef struct {
    float t;
    int kind; /* 0 = grate, 1 = box */
    int idx;
    float u;          /* grate: position across the face */
    int side;         /* grate: face orientation; box: entry axis */
    float tout;       /* box: exit distance */
    float lx, ly, ldx, ldy; /* box: ray in box space */
} Layer;

static void render_column(const Frame *F, int x)
{
    uint8_t open[MAX_BH];
    const Game *g = F->g;
    float eye = F->eye;
    float camx = 2.0f * ((float)x + 0.5f) / (float)BW - 1.0f;
    float dx = F->dirx + -F->diry * PLANE * camx, dy = F->diry + F->dirx * PLANE * camx;
    float len = sqrtf(dx * dx + dy * dy);
    float ox = g->px, oy = g->py, t0 = 0.0f;
    int nopen = BH;
    memset(open, 1, (size_t)BH);

    for (int depth = 0; depth < MAX_DEPTH && nopen > 0; depth++) {
        Layer lay[MAX_MESH + MAX_BOX];
        int nlay = 0;
        int cx = (int)floorf(ox), cy = (int)floorf(oy);
        int stx = dx > 0 ? 1 : -1, sty = dy > 0 ? 1 : -1;
        float tdx = fabsf(dx) < 1e-6f ? 1e30f : fabsf(1.0f / dx);
        float tdy = fabsf(dy) < 1e-6f ? 1e30f : fabsf(1.0f / dy);
        float tmx = fabsf(dx) < 1e-6f ? 1e30f : (dx > 0 ? ((float)cx + 1.0f - ox) : (ox - (float)cx)) * tdx;
        float tmy = fabsf(dy) < 1e-6f ? 1e30f : (dy > 0 ? ((float)cy + 1.0f - oy) : (oy - (float)cy)) * tdy;
        float s = 60.0f;
        int side = 0, tile = T_METAL;
        bool in_mesh = false;
        for (int n = 0; n < 160; n++) {
            if (tmx < tmy) {
                cx += stx;
                s = tmx;
                tmx += tdx;
                side = 0;
            } else {
                cy += sty;
                s = tmy;
                tmy += tdy;
                side = 1;
            }
            tile = game_tile(g, cx, cy);
            if (tile == T_MESH) {
                /* a run of grate cells is one fence: only the face the ray comes in
                 * through is drawn, not the borders between the cells behind it */
                if (!in_mesh && nlay < MAX_MESH) {
                    float mx = ox + dx * s, my = oy + dy * s;
                    lay[nlay++] = (Layer){ .t = s, .kind = 0, .u = side == 0 ? my - floorf(my) : mx - floorf(mx), .side = side };
                }
                in_mesh = true;
                continue;
            }
            in_mesh = false;
            if (game_blocks_view(g, tile))
                break;
        }
        /* boxes the ray passes before the wall */
        for (int i = 0; i < F->nbox; i++) {
            const Box *b = &F->box[i];
            if (b->self && depth == 0)
                continue;
            float rx = ox - b->x, ry = oy - b->y;
            float lx = b->c * rx + b->s * ry, ly = -b->s * rx + b->c * ry;
            float ldx = b->c * dx + b->s * dy, ldy = -b->s * dx + b->c * dy;
            float tin = -1e30f, tout = 1e30f;
            int axis = 0;
            if (fabsf(ldx) < 1e-6f) {
                if (fabsf(lx) > b->rx)
                    continue;
            } else {
                float a = (-b->rx - lx) / ldx, c = (b->rx - lx) / ldx;
                if (a > c) {
                    float tmp = a;
                    a = c;
                    c = tmp;
                }
                tin = a;
                tout = c;
            }
            if (fabsf(ldy) < 1e-6f) {
                if (fabsf(ly) > b->ry)
                    continue;
            } else {
                float a = (-b->ry - ly) / ldy, c = (b->ry - ly) / ldy;
                if (a > c) {
                    float tmp = a;
                    a = c;
                    c = tmp;
                }
                if (a > tin) {
                    tin = a;
                    axis = 1;
                }
                if (c < tout)
                    tout = c;
            }
            if (tout <= tin || tout < 0.02f || tin >= s)
                continue;
            if (nlay < MAX_MESH + MAX_BOX)
                lay[nlay++] = (Layer){ .t = tin, .kind = 1, .idx = i, .side = axis, .tout = tout < s ? tout : s,
                                       .lx = lx, .ly = ly, .ldx = ldx, .ldy = ldy };
        }
        for (int i = 1; i < nlay; i++) { /* near to far */
            Layer k = lay[i];
            int j = i - 1;
            while (j >= 0 && lay[j].t > k.t) {
                lay[j + 1] = lay[j];
                j--;
            }
            lay[j + 1] = k;
        }

        for (int li = 0; li < nlay && nopen > 0; li++) {
            const Layer *L = &lay[li];
            if (L->kind == 0) { /* grate */
                float mt = t0 + L->t;
                if (mt < 0.02f)
                    continue;
                float mtop = HZ - (WALL_H - eye) * FOCAL / mt, mbot = HZ + eye * FOCAL / mt;
                int y0 = (int)floorf(mtop) < 0 ? 0 : (int)floorf(mtop);
                int y1 = (int)ceilf(mbot) >= BH ? BH - 1 : (int)ceilf(mbot);
                float fz = mt / FOCAL, fu = mt / (FOCAL * fabsf(L->side == 0 ? dx : dy));
                float mhx = ox + dx * L->t, mhy = oy + dy * L->t;
                float li2 = lstep(lm_at(mhx, mhy)) * (L->side ? 0.86f : 1.0f);
                uint32_t bar = fog(shade(0x5F8787u, li2), mt * len);
                for (int y = y0; y <= y1; y++) {
                    float yc = (float)y + 0.5f;
                    if (!open[y] || yc < mtop || yc > mbot)
                        continue;
                    float z = eye + (HZ - yc) * mt / FOCAL;
                    if (!mesh_opaque(L->u, z, fu, fz))
                        continue;
                    B[y * BW + x] = bar;
                    open[y] = 0;
                    nopen--;
                    if (depth == 0)
                        DZ[y * BW + x] = mt;
                }
                continue;
            }
            /* box */
            const Box *b = &F->box[L->idx];
            float Tin = t0 + L->t, Tout = t0 + L->tout;
            float Tn = Tin > 0.03f ? Tin : 0.03f;
            if (Tout <= Tn)
                continue;
            float ya = HZ - (b->z1 - eye) * FOCAL / Tn, yb = HZ - (b->z1 - eye) * FOCAL / Tout;
            float yc0 = HZ - (b->z0 - eye) * FOCAL / Tn, yd = HZ - (b->z0 - eye) * FOCAL / Tout;
            float ymin = fminf(fminf(ya, yb), fminf(yc0, yd)), ymax = fmaxf(fmaxf(ya, yb), fmaxf(yc0, yd));
            int y0 = ymin < 0.0f ? 0 : (int)ymin, y1 = ymax >= (float)BH ? BH - 1 : (int)ymax;
            float ix = 0.5f / b->rx, iy = 0.5f / b->ry;
            /* which way the entered face looks decides how bright it is */
            float face_l = L->side == 0 ? 1.0f : 0.80f;
            /* the +x face is the front of a figure, +y its right-hand side */
            int face = L->side == 0 ? (L->ldx < 0.0f ? FACE_FRONT : FACE_BACK) : (L->ldy < 0.0f ? FACE_RIGHT : FACE_LEFT);
            float su = L->side == 0 ? (L->ly + L->ldy * L->t + b->ry) * iy : (L->lx + L->ldx * L->t + b->rx) * ix;
            for (int y = y0; y <= y1; y++) {
                if (!open[y])
                    continue;
                float k = RK[y];
                uint32_t c;
                float T;
                float zin = eye + k * Tin;
                if (Tin > 0.03f && zin >= b->z0 && zin <= b->z1) {
                    float q = (b->z1 - zin) / (b->z1 - b->z0);
                    int rk = b->kind == BX_PCUBE ? F->box_rift[L->idx][face] : -1;
                    float e = rk >= 0 ? cube_rift_e(su, q) : 2.0f;
                    T = Tin;
                    if (e < 1.0f && F->link[rk]) { /* a rift on that side of the cube: what it sees out of its other end */
                        float p[3] = { ox + dx * L->t, oy + dy * L->t, zin }, v[3] = { dx, dy, k };
                        B[y * BW + x] = rift_view(F, rk, p, v, Tin * len, depth);
                        open[y] = 0;
                        nopen--;
                        if (depth == 0)
                            DZ[y * BW + x] = T;
                        continue;
                    }
                    c = e < 1.38f ? rift_rim(F, rk, e) : tex_box(b, face, su, q);
                    c = (c & EMIT) ? (c & 0xFFFFFFu) : shade(c, b->light * face_l);
                } else {
                    float zp = k < 0.0f ? b->z1 : b->z0; /* top when looking down on it, else the underside */
                    if (fabsf(k) < 1e-6f || (k < 0.0f && eye < b->z1) || (k > 0.0f && eye > b->z0))
                        continue;
                    T = (zp - eye) / k;
                    if (T < Tn || T > Tout)
                        continue;
                    float sl = T - t0;
                    float pu = (L->lx + L->ldx * sl + b->rx) * ix, pv = (L->ly + L->ldy * sl + b->ry) * iy;
                    c = tex_box(b, k < 0.0f ? FACE_TOP : FACE_BOTTOM, pu, pv);
                    c = (c & EMIT) ? (c & 0xFFFFFFu) : shade(c, b->light * (k < 0.0f ? 1.12f : 0.6f));
                }
                B[y * BW + x] = fog(c, T * len);
                open[y] = 0;
                nopen--;
                if (depth == 0)
                    DZ[y * BW + x] = T;
            }
        }

        /* the wall at the end of this stretch, and floor and ceiling in front of it */
        int nx = side == 0 ? -stx : 0, ny = side == 1 ? -sty : 0;
        float t1 = t0 + s;
        if (t1 < 0.01f)
            t1 = 0.01f;
        float hx = ox + dx * s, hy = oy + dy * s;
        float fcx = (float)cx + 0.5f + 0.5f * (float)nx, fcy = (float)cy + 0.5f + 0.5f * (float)ny;
        float u = 0.5f + (hx - fcx) * (float)-ny + (hy - fcy) * (float)nx;
        int pk = game_portal_face(g, cx, cy, nx, ny);
        float ytop = HZ - (WALL_H - eye) * FOCAL / t1, ybot = HZ + eye * FOCAL / t1;
        bool through = false;
        /* wall light: the light map just in front of the face, darker in concave corners */
        float wl = lm_at(hx + (float)nx * 0.2f, hy + (float)ny * 0.2f) * (side ? 0.86f : 1.0f);
        if (DT.ao) {
            int c0x = cx + nx + (side == 0 ? 0 : ny), c0y = cy + ny + (side == 0 ? -nx : 0);
            int c1x = cx + nx + (side == 0 ? 0 : -ny), c1y = cy + ny + (side == 0 ? nx : 0);
            /* two flat steps instead of a gradient: every extra shade is an edge
             * that has to be redrawn whenever the view moves */
            float e = u < 0.5f ? (opaque(g, c0x, c0y) ? u : 1.0f) : (opaque(g, c1x, c1y) ? 1.0f - u : 1.0f);
            if (tile_door(tile) >= 0 || tile == T_EXIT)
                e = 1.0f;
            if (e < 0.07f)
                wl *= 0.80f;
            else if (e < 0.19f)
                wl *= 0.90f;
        }
        float wfu = t1 / (FOCAL * fabsf(side == 0 ? dx : dy)), wfz = t1 / FOCAL;
        float wdist = t1 * len;
        float rdx = dx / len, rdy = dy / len;

        for (int y = 0; y < BH; y++) {
            if (!open[y])
                continue;
            float yc = (float)y + 0.5f;
            uint32_t c;
            float dz;
            if (yc < ytop || yc > ybot) {
                bool ceil = yc < ytop;
                float d = ceil ? (WALL_H - eye) / RK[y] : -eye / RK[y];
                float wx = ox + dx * (d - t0), wy = oy + dy * (d - t0);
                float fl = d / FOCAL, fd = d * d * len / (FOCAL * (ceil ? WALL_H - eye : eye));
                float fpx = fabsf(rdx) * fd + fabsf(rdy) * fl, fpy = fabsf(rdy) * fd + fabsf(rdx) * fl;
                /* a joint's width: a sample step sideways must not jump over it, nor two steps up or down */
                float hx = fmaxf(fmaxf(fabsf(rdx) * fd * LINE_H, fabsf(rdy) * fl * 0.55f), 0.022f);
                float hy = fmaxf(fmaxf(fabsf(rdy) * fd * LINE_H, fabsf(rdx) * fl * 0.55f), 0.022f);
                dz = d;
                float fe = 2.0f;
                int fk = F->nflat ? flat_rift_at(F, wx, wy, ceil ? -1 : 1, &fe) : -1;
                if (fk >= 0 && fe < 1.0f && F->link[fk]) { /* a rift in the floor or the ceiling: look through */
                    float p[3] = { wx, wy, ceil ? WALL_H : 0.0f }, v[3] = { dx, dy, RK[y] };
                    c = rift_view(F, fk, p, v, d * len, depth);
                    goto put;
                }
                if (fk >= 0) {
                    c = rift_rim(F, fk, fe);
                } else if (ceil) {
                    c = tex_ceil(g, wx, wy, fpx, fpy, hx, hy);
                    if (g->neye) /* a lamp in the way is painted over: a hole would spoil the picture */
                        c = eye_paint(F, c, wx, wy, WALL_H, 0.0f, 0.0f);
                    if (!(c & EMIT)) {
                        c = shade(c, lstep(0.50f + 0.55f * lm_at(wx, wy)));
                        if (F->any_glow)
                            c = add_glow(F, c, wx, wy, WALL_H, 0.5f);
                    }
                } else {
                    c = tex_floor(F, wx, wy, fpx, fpy, hx, hy);
                    if (!(c & EMIT)) {
                        float l = lm_at(wx, wy);
                        int icx = (int)floorf(wx), icy = (int)floorf(wy);
                        if (DT.ao && icx >= 0 && icy >= 0 && icx < g->lv.w && icy < g->lv.h && NB[icy][icx]) {
                            int nb = NB[icy][icx];
                            float fx = wx - (float)icx, fy = wy - (float)icy, e = 1.0f;
                            if ((nb & 1) && fx < e)
                                e = fx;
                            if ((nb & 2) && 1.0f - fx < e)
                                e = 1.0f - fx;
                            if ((nb & 4) && fy < e)
                                e = fy;
                            if ((nb & 8) && 1.0f - fy < e)
                                e = 1.0f - fy;
                            if (e < 0.09f)
                                l *= 0.76f;
                            else if (e < 0.22f)
                                l *= 0.89f;
                        }
                        for (int i = 0; i < F->nbox; i++) { /* blob shadows under boxes */
                            const Box *b = &F->box[i];
                            if (b->shadow <= 0.0f || (b->self && depth == 0))
                                continue;
                            float ex = wx - b->x, ey = wy - b->y, e2 = ex * ex + ey * ey, r2 = b->shadow;
                            if (e2 < r2 * r2)
                                l *= 0.55f + 0.45f * smooth((sqrtf(e2) / r2 - 0.45f) / 0.55f);
                        }
                        c = shade(c, lstep(l));
                        if (F->any_glow)
                            c = add_glow(F, c, wx, wy, 0.0f, 0.75f);
                    }
                }
                c = haze(c, d * len);
            } else {
                float z = eye + (HZ - yc) * t1 / FOCAL;
                dz = t1;
                if (pk >= 0) {
                    float eu = (u - 0.5f) / PORTAL_A, ez = (z - PORTAL_ZC) / PORTAL_ZR;
                    float e = eu * eu + ez * ez;
                    if (e < 1.0f && F->link[pk] && rift_free(&g->p[pk ^ 1])) { /* comes out of a floor, a ceiling or a cube */
                        float p[3] = { hx, hy, z }, v[3] = { dx, dy, RK[y] };
                        c = rift_view(F, pk, p, v, wdist, depth);
                        goto put;
                    }
                    if (e < 1.0f && F->link[pk]) {
                        through = true;
                        if (depth == 0)
                            DZ[y * BW + x] = t1;
                        continue; /* filled by the view out of the other rift */
                    }
                    c = e < 1.38f ? rift_rim(F, pk, e) : tex_wall(tile, u, z, wfu, wfz, F->anim);
                } else {
                    c = tex_wall(tile, u, z, wfu, wfz, F->anim);
                }
                if (g->neye && !(c & EMIT))
                    c = eye_paint(F, c, hx, hy, z, (float)nx, (float)ny);
                if (!(c & EMIT)) {
                    float l = wl;
                    if (tile_door(tile) >= 0) {
                        l = 0.62f + 0.38f * l; /* painted in a signal colour: keeps its hue in the dark */
                    } else if (DT.ao) {
                        if (z < 0.22f)
                            l *= 0.88f;
                        else if (z > WALL_H - 0.16f)
                            l *= 0.90f;
                    }
                    c = shade(c, lstep(l));
                    if (F->any_glow)
                        c = add_glow(F, c, hx, hy, z, 0.85f);
                }
                c = haze(c, wdist);
            }
        put:
            B[y * BW + x] = c;
            open[y] = 0;
            nopen--;
            if (depth == 0)
                DZ[y * BW + x] = dz;
        }
        if (!through)
            return;
        /* continue the ray out of the partner rift */
        game_portal_xform(g, pk, &hx, &hy, &dx, &dy);
        const Portal *o = &g->p[pk ^ 1];
        ox = hx + (float)o->nx * 1e-4f;
        oy = hy + (float)o->ny * 1e-4f;
        t0 = t1;
    }
    for (int y = 0; y < BH; y++)
        if (open[y])
            B[y * BW + x] = 0x121212u;
}

static void cast_cols(int lo, int hi, void *arg)
{
    for (int x = lo; x < hi; x++)
        render_column(arg, x);
}

/* ---- sprites (coins, shot flashes): flat, facing the camera, main view only ---------- */

enum { SP_COIN, SP_SPLAT, SP_PING };

typedef struct {
    float x, y, z0, z1, w, depth, lat;
    int kind, aux;
    uint32_t col;
} Sprite;

static bool sprite_px(const Sprite *s, float u, float v, int anim, uint32_t *c, float *alpha)
{
    *alpha = 1.0f;
    switch (s->kind) {
    case SP_COIN: {
        float sc = fabsf(cosf((float)anim * 0.07f + (float)s->aux));
        if (sc < 0.18f)
            sc = 0.18f;
        float du = fabsf(u - 0.5f) / sc, dv = fabsf(v - 0.5f);
        float d = hypotf(du, dv);
        if (d > 0.5f)
            return false;
        *c = d > 0.40f ? 0xD7AF00u : (du < 0.22f && dv < 0.28f && dv > 0.12f * sc) ? 0xFFFFAFu : 0xFFD700u;
        return true;
    }
    case SP_SPLAT: {
        float r = hypotf(u - 0.5f, v - 0.5f) * 2.0f;
        if (r >= 1.0f)
            return false;
        *c = s->col;
        *alpha = (1.0f - r) * (float)s->aux / 14.0f;
        return true;
    }
    case SP_PING: { /* a ring that keeps closing in on the marked spot */
        float r = hypotf(u - 0.5f, v - 0.5f) * 2.0f;
        float in = 0.95f - 0.5f * frac((float)anim * 0.03f);
        if (r >= 1.0f || (r > 0.22f && (r < in - 0.22f || r > in)))
            return false;
        *c = r <= 0.22f ? 0xFFFFFFu : s->col;
        *alpha = s->aux < 40 ? (float)s->aux / 40.0f : 1.0f;
        return true;
    }
    }
    return false;
}

static void draw_sprites(const Frame *F)
{
    const Game *g = F->g;
    Sprite sp[80];
    int n = 0;
    for (int y = 0; y < g->lv.h && n < 76; y++)
        for (int x = 0; x < g->lv.w && n < 76; x++)
            if (g->t[y][x] == T_COIN) {
                float bob = 0.05f * sinf((float)F->anim * 0.06f + (float)(x + y));
                sp[n++] = (Sprite){ (float)x + 0.5f, (float)y + 0.5f, 0.42f + bob, 0.80f + bob, 0.38f, 0, 0,
                                    SP_COIN, x * 3 + y, 0 };
            }
    if (g->shot_life > 0) {
        uint32_t col = g->shot_ok ? portal_rgb(g->shot_who) : 0xFF0000u;
        float bx = g->shot_x - cosf(g->yaw) * 0.05f, by = g->shot_y - sinf(g->yaw) * 0.05f;
        sp[n++] = (Sprite){ bx, by, g->shot_z - 0.35f, g->shot_z + 0.35f, 0.7f, 0, 0, SP_SPLAT, g->shot_life, col };
    }
    for (int k = 0; k < 2; k++) { /* pings: yours white-blue, your partner's in its colour */
        const Ping *q = &g->ping[k];
        if (q->life > 0)
            sp[n++] = (Sprite){ q->x, q->y, q->z - 0.30f, q->z + 0.30f, 0.6f, 0, 0, SP_PING, q->life,
                                k ? 0xFF5FFFu : 0x5FD7FFu };
    }
    for (int i = 0; i < n; i++) {
        const Sprite *s = &sp[i];
        float rx = s->x - g->px, ry = s->y - g->py;
        float depth = rx * F->dirx + ry * F->diry, lat = rx * -F->diry + ry * F->dirx;
        if (depth < 0.12f)
            continue;
        float xc = (float)BW * 0.5f + lat * FOCAL / depth;
        float wpx = s->w * FOCAL / depth;
        float ytop = HZ - (s->z1 - F->eye) * FOCAL / depth, ybot = HZ - (s->z0 - F->eye) * FOCAL / depth;
        int x0 = (int)floorf(xc - wpx * 0.5f), x1 = (int)ceilf(xc + wpx * 0.5f);
        int y0 = (int)floorf(ytop), y1 = (int)ceilf(ybot);
        for (int x = x0 < 0 ? 0 : x0; x < BW && x <= x1; x++) {
            float u = ((float)x + 0.5f - (xc - wpx * 0.5f)) / wpx;
            if (u < 0 || u > 1)
                continue;
            for (int y = y0 < 0 ? 0 : y0; y < BH && y <= y1; y++) {
                float v = ((float)y + 0.5f - ytop) / (ybot - ytop);
                if (v < 0 || v > 1 || (s->kind != SP_PING && depth >= DZ[y * BW + x]))
                    continue; /* hidden - but a ping is meant to be found, so it shows through everything */
                uint32_t c;
                float a;
                if (!sprite_px(s, u, v, F->anim, &c, &a))
                    continue;
                B[y * BW + x] = s->kind == SP_PING ? mix(B[y * BW + x], c, a)
                                                   : a >= 0.99f ? fog(c, depth) : mix(B[y * BW + x], c, a);
            }
        }
    }
}

/* ---- overlays ------------------------------------------------------------------------- */

/* one "square" overlay pixel: a cell wide, half a cell tall (2 x 2 samples) */
static void sput(int x, int y, uint32_t c)
{
    if (x < 0 || y < 0 || x * 2 + 1 >= BW || y * 2 + 1 >= BH)
        return;
    uint32_t *p = B + (size_t)(y * 2) * (size_t)BW + (size_t)(x * 2);
    p[0] = p[1] = p[BW] = p[BW + 1] = c;
}

static void draw_crosshair(const Game *g)
{
    int cx = COLS / 2, cy = BH / 4;
    ShotHit h;
    bool ok = game_trace_shot(g, g->px, g->py, g->pz + EYE_H, g->yaw, g->pitch, &h);
    uint32_t dot = ok ? 0xFFFFFFu : 0xFF5F5Fu;
    uint32_t ca = g->p[0].on ? portal_rgb(0) : 0x444444u, cb = g->p[1].on ? portal_rgb(1) : 0x444444u;
    sput(cx, cy, dot);
    sput(cx - 1, cy, dot);
    sput(cx + 1, cy, dot);
    sput(cx, cy - 1, dot);
    sput(cx, cy + 1, dot);
    for (int k = -1; k <= 1; k++) {
        sput(cx - 4, cy + k, ca);
        sput(cx + 4, cy + k, cb);
    }
    sput(cx - 3, cy - 1, ca);
    sput(cx - 3, cy + 1, ca);
    sput(cx + 3, cy - 1, cb);
    sput(cx + 3, cy + 1, cb);
    if (g_view_steer != 0.0f) { /* mouse steering: arrows show which way and how fast */
        int dir = g_view_steer > 0 ? 1 : -1, n = 1 + (int)(fabsf(g_view_steer) * 3.0f);
        for (int i = 0; i < n && i < 4; i++) {
            int ax = cx + dir * (7 + i * 2);
            sput(ax, cy, 0xFFFFFFu);
            sput(ax - dir, cy - 1, 0xC6C6C6u);
            sput(ax - dir, cy + 1, 0xC6C6C6u);
        }
    }
    if (g_view_tilt != 0.0f) { /* ... and up / down */
        int dir = g_view_tilt > 0 ? -1 : 1, n = 1 + (int)(fabsf(g_view_tilt) * 3.0f);
        for (int i = 0; i < n && i < 4; i++) {
            int ay = cy + dir * (4 + i * 2);
            sput(cx, ay, 0xFFFFFFu);
            sput(cx - 1, ay - dir, 0xC6C6C6u);
            sput(cx + 1, ay - dir, 0xC6C6C6u);
        }
    }
}

/*
 * The rift caster in your hand: a few dozen boxes in front of the camera, ray
 * traced per sample (all parts share one orientation, so in the caster's own
 * space they are axis-aligned and a ray needs one slab test per part).
 *
 * It is seen from behind and a little from the left, so what tells you
 * something is on top and at the back: a conduit for each of your two rifts
 * runs along the top and ends in a status light on the end cap - bright
 * while that rift is open, dark while it is not, flashing when you fire it.
 * The lens between the two jaws and the groove in the side glow in the
 * colour of the last shot.
 */
typedef struct {
    float f, r, u;    /* centre: forward, right, up */
    float sr, su, sf; /* half sizes: right, up, forward */
    uint32_t col;
    int glow;         /* 0 plain, 1 colour of the last shot, 2 pulsing lens, 3 / 4 the blue / orange rift's channel */
} GunPart;
static const GunPart GUN[] = {
    /* power cell at the back: end cap with the two status lights, a vent panel on top */
    { -0.150f, 0.000f, 0.000f, 0.058f, 0.054f, 0.060f, 0xD0D0D0u, 0 },
    { -0.213f, 0.000f, 0.000f, 0.052f, 0.048f, 0.004f, 0x262626u, 0 },
    { -0.219f, -0.026f, 0.006f, 0.018f, 0.018f, 0.003f, 0, 3 },
    { -0.219f, 0.026f, 0.006f, 0.018f, 0.018f, 0.003f, 0, 4 },
    { -0.150f, 0.000f, 0.056f, 0.040f, 0.003f, 0.040f, 0x3A3A3Au, 0 },
    /* body: a graphite frame between two pale shells; the groove between them glows */
    { 0.022f, 0.000f, -0.004f, 0.036f, 0.034f, 0.116f, 0x3A3A3Au, 0 },
    { 0.022f, 0.000f, 0.030f, 0.045f, 0.012f, 0.106f, 0xE4E4E4u, 0 },
    { 0.022f, 0.000f, -0.036f, 0.045f, 0.012f, 0.106f, 0xBCBCBCu, 0 },
    { 0.022f, 0.000f, -0.003f, 0.040f, 0.006f, 0.100f, 0, 1 },
    /* the two conduits along the top */
    { 0.022f, -0.022f, 0.043f, 0.011f, 0.003f, 0.100f, 0, 3 },
    { 0.022f, 0.022f, 0.043f, 0.011f, 0.003f, 0.100f, 0, 4 },
    /* emitter: a collar, then a fork of two jaws with the lens between them */
    { 0.146f, 0.000f, 0.000f, 0.053f, 0.051f, 0.012f, 0x303030u, 0 },
    { 0.180f, 0.000f, 0.000f, 0.022f, 0.022f, 0.022f, 0, 2 },
    { 0.220f, -0.043f, 0.000f, 0.009f, 0.020f, 0.064f, 0xE4E4E4u, 0 },
    { 0.220f, 0.043f, 0.000f, 0.009f, 0.020f, 0.064f, 0xE4E4E4u, 0 },
    { 0.287f, -0.043f, 0.000f, 0.006f, 0.012f, 0.004f, 0, 1 },
    { 0.287f, 0.043f, 0.000f, 0.006f, 0.012f, 0.004f, 0, 1 },
    /* grip */
    { -0.072f, 0.000f, -0.092f, 0.022f, 0.046f, 0.028f, 0x262626u, 0 },
};
#define GUN_SCALE 1.25f
#define NGUN ((int)(sizeof GUN / sizeof *GUN))

typedef struct {
    float base[3], ax[3][3]; /* gun origin and axes (right, up, forward) in view space */
    uint32_t glow, chan[2];
    float pulse;
    int x0, y0;
} GunJob;

static void gun_rows(int lo, int hi, void *arg)
{
    const GunJob *j = arg;
    float o[3];
    for (int a = 0; a < 3; a++)
        o[a] = -(j->base[0] * j->ax[a][0] + j->base[1] * j->ax[a][1] + j->base[2] * j->ax[a][2]);
    for (int y = j->y0 + lo; y < j->y0 + hi; y++)
        for (int x = j->x0; x < BW; x++) {
            float v[3] = { ((float)x + 0.5f - (float)BW * 0.5f) / FOCAL, -((float)y + 0.5f - (float)BH * 0.5f) / FOCAL, -1.0f };
            float d[3];
            for (int a = 0; a < 3; a++)
                d[a] = v[0] * j->ax[a][0] + v[1] * j->ax[a][1] + v[2] * j->ax[a][2];
            float best = 1e30f;
            int bi = -1, bax = 0;
            for (int i = 0; i < NGUN; i++) {
                const GunPart *p = &GUN[i];
                float c[3] = { p->r * GUN_SCALE, p->u * GUN_SCALE, p->f * GUN_SCALE };
                float h[3] = { p->sr * GUN_SCALE, p->su * GUN_SCALE, p->sf * GUN_SCALE };
                float tin = -1e30f, tout = 1e30f;
                int axis = 0;
                bool miss = false;
                for (int a = 0; a < 3 && !miss; a++) {
                    float rel = o[a] - c[a];
                    if (fabsf(d[a]) < 1e-7f) {
                        miss = fabsf(rel) > h[a];
                        continue;
                    }
                    float t1 = (-h[a] - rel) / d[a], t2 = (h[a] - rel) / d[a];
                    if (t1 > t2) {
                        float tmp = t1;
                        t1 = t2;
                        t2 = tmp;
                    }
                    if (t1 > tin) {
                        tin = t1;
                        axis = a;
                    }
                    if (t2 < tout)
                        tout = t2;
                }
                if (miss || tout <= tin || tin < 0.0f || tin >= best)
                    continue;
                best = tin;
                bi = i;
                bax = axis;
            }
            if (bi < 0)
                continue;
            const GunPart *p = &GUN[bi];
            uint32_t c;
            if (p->glow == 2)
                c = mix(j->glow, 0xFFFFFFu, 0.25f + 0.35f * j->pulse);
            else if (p->glow == 1)
                c = j->glow;
            else if (p->glow >= 3)
                c = j->chan[p->glow - 3];
            else /* three flat shades: top, side, end faces */
                c = shade(p->col, bax == 1 ? (d[1] < 0 ? 1.0f : 0.45f) : bax == 0 ? 0.78f : 0.60f);
            B[y * BW + x] = c;
        }
}

static void draw_gun(const Game *g, int anim)
{
    if (g->dead)
        return;
    float spd = hypotf(g->vx, g->vy);
    /* it sways with your steps - unless the link is the limit: a caster that moves
     * has to be sent again every frame (measured: a sixth of a walking frame) */
    float bob = g->ground && !g_view_still ? sinf(g->walk * 3.0f) * 0.010f * fminf(spd / 3.0f, 1.0f) : 0.0f;
    float rec = g->shot_life > 0 ? (float)g->shot_life / 14.0f * 0.08f : 0.0f;
    float a = 0.44f, tilt = 0.17f; /* turned towards the crosshair and slightly up */
    GunJob j;
    float vh = (float)BH / (2.0f * FOCAL); /* half the vertical field of view (tan) */
    /* far enough away that perspective does not blow up the near end */
    j.base[2] = -1.10f + rec;
    j.base[0] = 0.57f * PLANE * 1.10f;
    j.base[1] = -vh * 0.60f * 1.10f + bob;
    float ca = cosf(a), sa = sinf(a), ct = cosf(tilt), st = sinf(tilt);
    /* forward: mostly into the screen, a little left and up */
    float fwd[3] = { -sa * ct, st, -ca * ct };
    float right[3] = { ca, 0.0f, -sa };
    float up[3] = { right[1] * fwd[2] - right[2] * fwd[1], right[2] * fwd[0] - right[0] * fwd[2],
                    right[0] * fwd[1] - right[1] * fwd[0] }; /* right x forward */
    for (int k = 0; k < 3; k++) {
        j.ax[0][k] = right[k];
        j.ax[1][k] = up[k];
        j.ax[2][k] = fwd[k];
    }
    j.glow = portal_rgb(g->shots > 0 ? g->shot_who & 1 : 0); /* the lens keeps the colour of the last shot */
    for (int k = 0; k < 2; k++) { /* each rift's channel: lit while it is open, a flash when it is fired */
        j.chan[k] = g->p[k].on ? portal_rgb(k) : k ? 0xAF875Fu : 0x5F87AFu; /* unlit: the painted colour code */
        if (g->shot_life > 7 && g->shot_who == k)
            j.chan[k] = mix(portal_rgb(k), 0xFFFFFFu, 0.7f);
    }
    j.pulse = (anim / 10) & 1 ? 1.0f : 0.0f;
    j.x0 = BW / 2;
    j.y0 = BH / 2;
    pool_run(gun_rows, BH - j.y0, &j);
}

static uint32_t map_color(const Game *g, int x, int y)
{
    static const uint32_t DOOR[NCHAN] = { 0xD75F00u, 0x00AFD7u, 0xD7D700u };
    static const uint32_t BTN[NCHAN] = { 0xD70000u, 0x0087AFu, 0xAF8700u };
    int door = tile_door(g->t[y][x]), btn = tile_button(g->t[y][x]);
    if (door >= 0)
        return g->open[door] ? 0x303030u : DOOR[door];
    if (btn >= 0)
        return game_button_down(g, x, y) ? 0x00D75Fu : BTN[btn];
    switch (g->t[y][x]) {
    case T_WALL: return 0xA8A8A8u;
    case T_METAL: return 0x4E4E4Eu;
    case T_MESH: return 0x5F8787u;
    case T_ACID: return 0x00AF00u;
    case T_EXIT: return 0x5FFF87u;
    case T_PAD_N: case T_PAD_E: case T_PAD_S: case T_PAD_W: return 0xD7AF00u;
    case T_COIN: return 0xFFD700u;
    case T_BRIDGE: return game_bridge_deck(g, (float)x + 0.5f, (float)y + 0.5f) ? 0xBCBCBCu : 0x005F00u;
    case T_CLAMP: return 0xFFFFFFu;
    case T_EYE: {
        int k = game_eye_at(g, x, y);
        return k < 0 ? 0xFFFFFFu : game_eye_held(g, k) ? EYE_WHOLE : EYE_RGB[k];
    }
    case T_PIT: return 0x870000u;
    case T_PLUG: return 0xFFFFFFu;
    case T_FLOOR_W: return 0x808080u;
    case T_CEIL_W: return 0x3A3A3Au;
    case T_SHAFT: return 0xBCBCBCu;
    case T_PAD_UP: return 0xFFD75Fu;
    }
    return 0x1C1C1Cu;
}

static void draw_minimap(const Game *g, int anim)
{
    int k = (g->lv.w * 2 <= COLS / 5 && g->lv.h * 2 <= BH / 8) ? 2 : 1;
    if (!g_view_minimap || g->lv.w * k > COLS / 3 || g->lv.h * k > BH / 4)
        return;
    int x0 = COLS - g->lv.w * k - 2, y0 = 1;
    for (int y = -1; y <= g->lv.h * k; y++)
        for (int x = -1; x <= g->lv.w * k; x++)
            sput(x0 + x, y0 + y, 0x080808u);
#define MAPPX(mx, my, col)                               \
    for (int a_ = 0; a_ < k; a_++)                       \
        for (int b_ = 0; b_ < k; b_++)                   \
            sput(x0 + (mx) * k + a_, y0 + (my) * k + b_, col)
    for (int y = 0; y < g->lv.h; y++)
        for (int x = 0; x < g->lv.w; x++)
            MAPPX(x, y, map_color(g, x, y));
    for (int p = 0; p < MAX_PORTALS; p++)
        if (g->p[p].on && !g->p[p].cube)
            MAPPX(g->p[p].x, g->p[p].y, portal_rgb(p));
    for (int i = 0; i < g->ncube; i++) {
        const Cube *c = &g->cube[i];
        if (!c->alive || c->sunk)
            continue;
        if (c->persp) { /* the map shows how big it really is - also to whoever carries it and cannot see that */
            float r = game_cube_r(c) * 1.4143f;
            for (int y = (int)floorf(c->y - r); y <= (int)floorf(c->y + r); y++)
                for (int x = (int)floorf(c->x - r); x <= (int)floorf(c->x + r); x++)
                    if (x >= 0 && y >= 0 && x < g->lv.w && y < g->lv.h &&
                        ((x == (int)floorf(c->x) && y == (int)floorf(c->y)) || game_cube_dist(c, (float)x + 0.5f, (float)y + 0.5f) <= 0.0f))
                        MAPPX(x, y, 0xFFFFFFu);
            for (int p = 0; p < MAX_PORTALS; p++) /* a rift on it: the middle of the cube in that rift's colour */
                if (g->p[p].on && g->p[p].cube == i + 1 && c->x >= 0.0f && c->y >= 0.0f && c->x < (float)g->lv.w && c->y < (float)g->lv.h)
                    MAPPX((int)c->x, (int)c->y, portal_rgb(p));
            continue;
        }
        MAPPX((int)c->x, (int)c->y, 0xD7AF87u);
    }
    int px = (int)floorf(g->px), py = (int)floorf(g->py);
    int fx = (int)floorf(g->px + cosf(g->yaw) * 1.2f), fy = (int)floorf(g->py + sinf(g->yaw) * 1.2f);
    if ((fx != px || fy != py) && fx >= 0 && fy >= 0 && fx < g->lv.w && fy < g->lv.h)
        MAPPX(fx, fy, 0x87875Fu);
    if (px >= 0 && py >= 0 && px < g->lv.w && py < g->lv.h)
        MAPPX(px, py, (anim / 15) & 1 ? 0xFFFF5Fu : 0xFFFFFFu);
    if (g->peer.on && !g->peer.dead) { /* your partner */
        int qx = (int)floorf(g->peer.x), qy = (int)floorf(g->peer.y);
        if (qx >= 0 && qy >= 0 && qx < g->lv.w && qy < g->lv.h)
            MAPPX(qx, qy, (anim / 15) & 1 ? 0xD787FFu : 0xAF5FD7u);
    }
    for (int i = 0; i < 2; i++) { /* pings blink */
        int qx = (int)floorf(g->ping[i].x), qy = (int)floorf(g->ping[i].y);
        if (g->ping[i].life > 0 && ((anim / 6) & 1) && qx >= 0 && qy >= 0 && qx < g->lv.w && qy < g->lv.h)
            MAPPX(qx, qy, i ? 0xFF5FFFu : 0x5FD7FFu);
    }
#undef MAPPX
}

/* ---- samples -> terminal cells ----------------------------------------------------------
 * A cell has 2 x 4 samples but can only show two colours and one glyph.  The
 * block glyphs every terminal font has split a cell into quadrants (2 x 2) or
 * into an upper and a lower part at a quarter, half or three quarters of its
 * height.  So: pick the two colours that matter (the most frequent, and the
 * one that differs most among the rest), note which of the two every sample
 * shows, and take the glyph that gets the most samples right.
 *
 * The quarter splits are what keeps slanted lines and edges from breaking up:
 * they step by a sample row where quadrants alone step by two.
 */
typedef struct {
    uint8_t mask;  /* bit row * 2 + column: that sample shows the second colour */
    uint16_t ch;
    bool swap;     /* the glyph's foreground is the first colour */
} Shape;
static Shape SHAPES[20];
static uint8_t SHAPE_OF[256]; /* sample pattern -> best shape */

static void shapes_init(void)
{
    int n = 0;
    for (int q = 0; q < 16; q++) /* blank, the quadrant glyphs, full block */
        SHAPES[n++] = (Shape){ (uint8_t)(((q & 1) ? 0x05 : 0) | ((q & 2) ? 0x0A : 0) | ((q & 4) ? 0x50 : 0) |
                                         ((q & 8) ? 0xA0 : 0)),
                               (uint16_t)term_block_glyph(q), false };
    /* lower quarter and lower three quarters; there is no "upper quarter"
     * glyph, so those are the same two with the colours the other way round */
    SHAPES[n++] = (Shape){ 0xC0, 0x2582, false };
    SHAPES[n++] = (Shape){ 0xFC, 0x2586, false };
    SHAPES[n++] = (Shape){ 0x03, 0x2586, true };
    SHAPES[n++] = (Shape){ 0x3F, 0x2582, true };
    for (int p = 0; p < 256; p++) {
        int best = 0;
        long bc = 1L << 30;
        for (int i = 0; i < n; i++) {
            int m = SHAPES[i].mask, diff = p ^ m, err = __builtin_popcount((unsigned)diff);
            int area = abs(__builtin_popcount((unsigned)m) - __builtin_popcount((unsigned)p));
            bool blank = m == 0 || m == 255; /* would drop the minority colour altogether */
            /* one straight border (halves, quarter splits) before an L or a single
             * quadrant: keeps a thin line thin where it does not quite fit */
            bool straight = i >= 16 || i == 3 || i == 12 || i == 5 || i == 10 || blank;
            int high = 0; /* a line in the middle of a cell cannot be shown as it is: let it grow upwards, always */
            for (int b = 0; b < 8; b++)
                if (diff >> b & 1)
                    high += b >> 1;
            long c = err * 1000L + (straight ? 0 : 400) + area * 100L + (blank && p != m ? 50 : 0) + high;
            if (c < bc) {
                bc = c;
                best = i;
            }
        }
        SHAPE_OF[p] = (uint8_t)best;
    }
}

static void encode_rows(int lo, int hi, void *unused)
{
    (void)unused;
    bool blocks = !g_ascii;
    for (int r = lo; r < hi; r++)
        for (int x = 0; x < COLS; x++) {
            const uint32_t *s0 = B + (size_t)(r * 4) * (size_t)BW + (size_t)(x * 2);
            uint32_t k[8];
            bool same = true;
            for (int i = 0; i < 8; i++) {
                k[i] = key_of(s0[(i >> 1) * BW + (i & 1)]); /* i = row * 2 + column */
                if (k[i] != k[0])
                    same = false;
            }
            if (same) {
                scr_put(x, 1 + r, ' ', k[0], k[0], 0);
                continue;
            }
            uint32_t dc[8];
            int dn[8], nd = 0;
            for (int i = 0; i < 8; i++) {
                int j = 0;
                while (j < nd && dc[j] != k[i])
                    j++;
                if (j == nd) {
                    dc[nd] = k[i];
                    dn[nd++] = 0;
                }
                dn[j]++;
            }
            int ia = 0;
            for (int j = 1; j < nd; j++)
                if (dn[j] > dn[ia])
                    ia = j;
            uint32_t A = dc[ia], Argb = rgb_of(A);
            if (!blocks) {
                scr_put(x, 1 + r, ' ', A, A, 0);
                continue;
            }
            int ib = -1;
            long bs = -1;
            for (int j = 0; j < nd; j++) {
                if (j == ia)
                    continue;
                long sc = (long)dn[j] * (2000 + cdist(Argb, rgb_of(dc[j])));
                if (sc > bs) {
                    bs = sc;
                    ib = j;
                }
            }
            uint32_t Bk = dc[ib], Brgb = rgb_of(Bk);
            int pat = 0;
            for (int i = 0; i < 8; i++) {
                bool is_b = k[i] == Bk;
                if (!is_b && k[i] != A) {
                    uint32_t prgb = rgb_of(k[i]);
                    is_b = cdist(prgb, Brgb) < cdist(prgb, Argb);
                }
                if (is_b)
                    pat |= 1 << i;
            }
            const Shape *sh = &SHAPES[SHAPE_OF[pat]];
            /* A single odd sample in the top or bottom row is the tip of something
             * that goes on in the next cell.  If only the sample straight above or
             * below continues it, it is a steep thin line: widen it along the line,
             * not across.  (Both samples there: the corner of an area - stays flat.) */
            int odd = __builtin_popcount((unsigned)pat) == 1 ? pat : __builtin_popcount((unsigned)pat) == 7 ? pat ^ 255 : 0;
            if (odd & 0xC3) {
                int i = __builtin_ctz((unsigned)odd), yy = r * 4 + (i < 2 ? -1 : 4);
                if (yy >= 0 && yy < BH) {
                    const uint32_t *nb = B + (size_t)yy * (size_t)BW + (size_t)(x * 2);
                    if (key_of(nb[i & 1]) == k[i] && key_of(nb[(i & 1) ^ 1]) != k[i]) {
                        int q = 1 << ((i < 2 ? 0 : 2) + (i & 1));
                        sh = &SHAPES[odd == pat ? q : 15 ^ q];
                    }
                }
            }
            if (sh->mask == 0)
                scr_put(x, 1 + r, ' ', A, A, 0);
            else if (sh->mask == 255)
                scr_put(x, 1 + r, ' ', Bk, Bk, 0);
            else if (sh->swap)
                scr_put(x, 1 + r, sh->ch, A, Bk, 0);
            else
                scr_put(x, 1 + r, sh->ch, Bk, A, 0);
        }
}

/* ---- the frame --------------------------------------------------------------------------- */

static bool canvas_init(void)
{
    COLS = scr_w;
    ROWS = scr_h - 2;
    if (ROWS < 2)
        ROWS = 2;
    if (ROWS * 4 > MAX_BH)
        ROWS = MAX_BH / 4;
    BW = COLS * 2;
    BH = ROWS * 4;
    if (BW * BH > BCAP) {
        free(B);
        free(DZ);
        B = malloc((size_t)BW * (size_t)BH * sizeof *B);
        DZ = malloc((size_t)BW * (size_t)BH * sizeof *DZ);
        BCAP = B && DZ ? BW * BH : 0;
    }
    /* a sample is half a cell wide and a quarter of a cell tall: square */
    FOCAL = (float)BW / (2.0f * PLANE);
    return B && DZ;
}

/* One part of a figure: centre (fwd, right) and half sizes in the figure's
 * own frame, heights above its feet. */
static void add_part(Frame *F, float x, float y, float z, float c, float s, float fwd, float right, float rx, float ry,
                     float z0, float z1, int kind, int pal, bool self, float light)
{
    float lo = fmaxf(z + z0, 0.0f), hi = fminf(z + z1, WALL_H); /* half way into a floor or ceiling rift */
    if (F->nbox >= MAX_BOX || hi <= lo)
        return;
    F->box[F->nbox++] = (Box){ x + c * fwd - s * right, y + s * fwd + c * right, rx, ry, lo, hi, c, s, light, 0.0f,
                               (uint8_t)kind, (uint8_t)pal, self };
}

/* walk: phase that grows with the distance walked; stride 0..1: how much it
 * is striding right now (0 = standing still) */
static void add_figure(Frame *F, float x, float y, float z, float yaw, int pal, bool self, float walk, float stride,
                       bool air)
{
    float c = cosf(yaw), s = sinf(yaw), light = lm_at(x, y);
    float sw = air ? 0.75f : sinf(walk * 1.5f) * stride; /* in the air: one leg forward, one back */
    float leg = 0.065f * sw, arm = -0.045f * sw;
    float bob = air ? 0.0f : fabsf(cosf(walk * 1.5f)) * 0.014f * stride; /* up between two steps */
    int first = F->nbox;
    add_part(F, x, y, z, c, s, leg, -0.058f, 0.046f, 0.044f, 0.0f, 0.36f + bob, BX_LEG, pal, self, light);
    add_part(F, x, y, z, c, s, -leg, 0.058f, 0.046f, 0.044f, 0.0f, 0.36f + bob, BX_LEG, pal, self, light);
    z += bob;
    add_part(F, x, y, z, c, s, 0.0f, 0.0f, 0.066f, 0.112f, 0.36f, 0.645f, BX_BODY, pal, self, light);
    add_part(F, x, y, z, c, s, -0.100f, 0.0f, 0.036f, 0.082f, 0.40f, 0.630f, BX_PACK, pal, self, light);
    add_part(F, x, y, z, c, s, 0.004f, 0.0f, 0.080f, 0.086f, 0.655f, 0.860f, BX_HEAD, pal, self, light);
    add_part(F, x, y, z, c, s, arm, -0.148f, 0.038f, 0.034f, 0.375f, 0.635f, BX_ARM_L, pal, self, light);
    /* the right arm is bent: upper arm down to the elbow, forearm out forwards with the caster beyond the glove */
    add_part(F, x, y, z, c, s, 0.0f, 0.148f, 0.038f, 0.034f, 0.490f, 0.635f, BX_ARM_R, pal, self, light);
    add_part(F, x, y, z, c, s, 0.074f, 0.148f, 0.074f, 0.030f, 0.440f, 0.505f, BX_FOREARM, pal, self, light);
    add_part(F, x, y, z, c, s, 0.215f, 0.148f, 0.074f, 0.027f, 0.432f, 0.520f, BX_TOOL, pal, self, light);
    if (first < F->nbox)
        F->box[first + (F->nbox - first > 2 ? 2 : 0)].shadow = 0.36f; /* one shadow, under the torso */
}

void view_render(const Game *g, int anim)
{
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    if (!g_plut_ok) {
        plut_init();
        shapes_init();
    }
    if (!canvas_init())
        return;
    /* While the view sweeps round quickly nobody can see fine shading, but
     * every shade is an edge that crosses the whole screen: with g_view_motion
     * the picture goes flat during fast turns and settles again afterwards. */
    static float last_yaw;
    static int last_anim, fast;
    int dt = anim - last_anim;
    float turn = fabsf(atan2f(sinf(g->yaw - last_yaw), cosf(g->yaw - last_yaw))) / (float)(dt > 0 && dt < 30 ? dt : 1);
    last_yaw = g->yaw;
    last_anim = anim;
    if (dt <= 0 || dt >= 30 || (g->fx & FX_TELEPORT))
        turn = 0.0f; /* a rift turned the view: not a sweep */
    /* two fast frames in a row start it; the first slow one ends it, so the
     * full picture is back the moment the view comes to rest */
    fast = turn > 0.028f ? (fast < 2 ? fast + 1 : 2) : turn < 0.014f ? 0 : fast;
    int detail = g_view_detail < 0 ? 0 : g_view_detail >= VIEW_LEVELS ? VIEW_LEVELS - 1 : g_view_detail;
    if (g_view_motion && fast >= 2)
        detail = VIEW_LEVELS - 1;
    DT = DETAIL[detail];
    uint32_t key = lm_key(g);
    if (!g_lm_ok || key != g_lm_key) {
        lm_build(g);
        g_lm_key = key;
        g_lm_ok = true;
    }

    Frame F;
    memset(&F, 0, sizeof F);
    memset(F.box_rift, -1, sizeof F.box_rift);
    F.g = g;
    F.anim = anim;
    F.dirx = cosf(g->yaw);
    F.diry = sinf(g->yaw);
    float bob = g->ground && !g_view_still ? sinf(g->walk * 3.0f) * 0.025f : 0.0f;
    F.eye = EYE_H + g->pz + bob;
    for (int k = 0; k < MAX_PORTALS; k++)
        F.link[k] = game_linked(g, k);
    for (int k = 0; k < g->neye; k++)
        F.eye_ink[k] = (game_eye_held(g, k) ? (g->bridge >= 1.0f ? EYE_WHOLE : EYE_HELD) : EYE_RGB[k]) | EMIT | BARE;
    F.eye_first = g->dead ? -1 : game_eye_at(g, (int)floorf(g->px), (int)floorf(g->py));
    HZ = (float)BH * 0.5f + tanf(g->pitch) * FOCAL; /* y-shearing fakes looking up/down */
    for (int y = 0; y < BH; y++) {
        float k = (HZ - ((float)y + 0.5f)) / FOCAL;
        RK[y] = fabsf(k) < 1e-5f ? (k < 0 ? -1e-5f : 1e-5f) : k;
    }
    for (int i = 0; i < g->ncube; i++) {
        const Cube *c = &g->cube[i];
        if (!c->alive || c->sunk || F.nbox >= MAX_BOX)
            continue;
        int over = 0; /* carried over a gap in the floor: 1 = it would fill it, 2 = it would not */
        if (c->persp && c->held && c->z < 0.35f && game_tile(g, (int)floorf(c->x), (int)floorf(c->y)) == T_PIT) {
            over = game_cube_plugs(c) ? 1 : 2;
            F.pit[F.npit].x = (int)floorf(c->x);
            F.pit[F.npit].y = (int)floorf(c->y);
            F.pit[F.npit++].fits = over == 1;
        }
        if (c->persp) { /* where it is and as big as it is, carried or not: that it looks the same is the point */
            float r = game_cube_r(c);
            for (int k = 0; k < MAX_PORTALS; k++) { /* the rifts on its sides */
                const Portal *p = &g->p[k];
                if (p->on && p->cube == i + 1)
                    F.box_rift[F.nbox][p->nx > 0 ? FACE_FRONT : p->nx < 0 ? FACE_BACK : p->ny > 0 ? FACE_RIGHT : FACE_LEFT] = (int8_t)k;
            }
            F.box[F.nbox++] = (Box){ c->x, c->y, r, r, c->z, c->z + r * 2.0f, cosf(c->rot), sinf(c->rot),
                                     lm_at(c->x, c->y), c->z > 0.7f ? 0.0f : r * 1.9f, BX_PCUBE, (uint8_t)over, false };
            continue;
        }
        if (c->held && i != g->held) { /* your partner carries it, in front of its chest */
            float r = CUBE_R * 0.75f;
            F.box[F.nbox++] = (Box){ c->x, c->y, r, r, g->peer.z + 0.22f, g->peer.z + 0.22f + r * 2.0f, cosf(g->peer.yaw),
                                     sinf(g->peer.yaw), lm_at(c->x, c->y), 0.0f, BX_CRATE, 0, false };
        } else if (c->held) { /* carried: shown smaller and below eye level so it does not wall off the view */
            float r = CUBE_R * 0.60f;
            F.box[F.nbox++] = (Box){ c->x, c->y, r, r, g->pz + 0.13f, g->pz + 0.13f + r * 2.0f, cosf(g->yaw), sinf(g->yaw),
                                     lm_at(g->px, g->py), r * 2.1f, BX_CRATE, 0, false };
        } else {
            F.box[F.nbox++] = (Box){ c->x, c->y, CUBE_R, CUBE_R, c->z, c->z + CUBE_R * 2.0f, 1.0f, 0.0f,
                                     lm_at(c->x, c->y), c->z > 0.7f ? 0.0f : CUBE_R * 2.1f, BX_CRATE, 0, false };
        }
    }
    if (g->peer.on && !g->peer.dead)
        add_figure(&F, g->peer.x, g->peer.y, g->peer.z, g->peer.yaw, 1, false, g->peer.walk, g->peer.stride,
                   g->peer.z > 0.04f);
    if (game_any_link(g) && !g->dead)
        add_figure(&F, g->px, g->py, g->pz, g->yaw, 0, true, g->walk, fminf(hypotf(g->vx, g->vy) / 3.0f, 1.0f),
                   !g->ground);
    for (int k = 0; k < MAX_PORTALS; k++) {
        const Portal *p = &g->p[k];
        if (p->on && p->nz)
            F.flat[F.nflat++] = k;
        if (p->on && DT.glow) {
            float c[3], n[3], up[3], r[3];
            game_rift_frame(g, p, c, n, up, r);
            uint32_t pc = portal_rgb(k);
            F.glow[k] = (Glow){ true, c[0] + n[0] * 0.25f, c[1] + n[1] * 0.25f, c[2] + n[2] * 0.12f, n[0], n[1], n[2],
                                (int)((pc >> 16) & 255), (int)((pc >> 8) & 255), (int)(pc & 255) };
            F.any_glow = true;
        }
    }

    pool_run(cast_cols, BW, &F); /* ray casting, all cores */
    draw_sprites(&F);
    draw_gun(g, anim);
    draw_crosshair(g);
    draw_minimap(g, anim);
    if (g->dead) { /* acid: everything turns red as you dissolve */
        float k = 0.35f + 0.5f * (1.0f - (float)g->dead / 50.0f);
        for (int i = 0; i < BW * BH; i++)
            B[i] = mix(B[i], 0x5F0000u, k);
    }
    pool_run(encode_rows, ROWS, NULL); /* samples -> cells, split by row */
    clock_gettime(CLOCK_MONOTONIC, &t1);
    g_bench_ms += (double)(t1.tv_sec - t0.tv_sec) * 1e3 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    g_bench_n++;
}

void view_size(int *w, int *h)
{
    *w = COLS * 2;
    *h = ROWS * 2;
}

double view_bench_ms(int *frames)
{
    *frames = g_bench_n;
    return g_bench_n ? g_bench_ms / g_bench_n : 0.0;
}
