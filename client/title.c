/* title.c - The main menu and its miniature portal chamber. */
#include "ui.h"
#include "menu_style.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    float x, y, z;
} Point;

typedef struct {
    Point lo, hi;
} Box;

enum Surface { DECK, BLUE_WALL, AMBER_WALL, CUBE };
enum Face { X_FACE, Y_FACE, TOP };

typedef struct {
    float depth;
    Point p;
    enum Surface surface;
    enum Face face;
} Hit;

/* Orthographic view from (+x,+y,+z). At depth t, the ray goes through
 * (t + u, t - u, .86t - v). Keep the closest visible face of each box. */
static void intersect(Hit *hit, float u, float v, Box b, enum Surface surface)
{
    float tx = b.hi.x - u, ty = b.hi.y + u, tz = (b.hi.z + v) / .86f;
    float t = fminf(tx, fminf(ty, tz));
    if (t <= hit->depth)
        return;
    Point p = { t + u, t - u, .86f * t - v };
    if (p.x < b.lo.x || p.y < b.lo.y || p.z < b.lo.z)
        return;
    *hit = (Hit){ t, p, surface, t == tz ? TOP : t == tx ? X_FACE : Y_FACE };
}

typedef struct {
    Box cube;
    float radius[2];       /* blue and orange, in units of the idle aperture */
    float wave[2];         /* expanding wall ripple, zero once it dissipates */
    float glint;
    bool show_cube;
} ChamberFrame;

static float unit(float x)
{
    return fminf(1, fmaxf(0, x));
}

static ChamberFrame chamber_frame(uint64_t elapsed)
{
    ChamberFrame frame = {0};
    for (int i = 0; i < 2; i++) {
        float p = unit(((float)elapsed - 70 - i * 110) / 380);
        /* Snap open, overshoot the rim, then settle against the wall. */
        frame.radius[i] = p * (2 - p) + .28f * sinf(3.141593f * p);
        float wave = unit(((float)elapsed - 140 - i * 110) / 540);
        frame.wave[i] = wave > 0 && wave < 1 ? wave : 0;
    }
    const unsigned open_ms = 600;
    float t = elapsed < open_ms ? 0.f : (float)((elapsed - open_ms) % 8000) / 8000;
    float arc = sinf(t * 3.141593f);
    Point p = { 5.6f - 6.9f * t + arc * 3.3f, -1.3f + 6.9f * t + arc * 3.3f, 2.8f + .72f * arc };
    frame.cube = (Box){ {p.x - .88f, p.y - .88f, p.z - .88f}, {p.x + .88f, p.y + .88f, p.z + .88f} };
    frame.glint = cosf(t * 6.283185f);
    frame.show_cube = elapsed >= open_ms;
    return frame;
}

static uint32_t portal_face(float along, float z, bool blue, const ChamberFrame *frame)
{
    float x = (along - 5.6f) / 1.96f, y = (z - 3.0f) / 2.62f;
    float ring = x * x + y * y;
    float wave = frame->wave[!blue];
    float crest = 1.0f + 1.25f * wave;
    if (wave > 0 && fabsf(ring - crest * crest) < .15f * (1 - wave))
        return blue ? ICE : AMBER;
    float radius = frame->radius[!blue];
    ring = radius > .01f ? ring / (radius * radius) : 100;

    if (ring < .64f) {
        /* Through the opening: a distant lit doorway above a tiled floor. */
        float ax = (x + (blue ? .18f : -.18f)) * 3.5f, ay = (y - .16f) * 2.7f;
        float door = ax * ax + ay * ay;
        if (door > .65f && door < 1.2f)
            return blue ? RGB(245, 157, 92) : RGB(103, 205, 239);
        if (y < -.20f) {
            float tile = fmodf((x + 1.6f) / (.30f - y) * 2, 1);
            if (tile < .09f || fabsf(y + .45f) < .026f)
                return blue ? RGB(75, 142, 172) : RGB(177, 112, 78);
            return blue ? RGB(35, 89, 119) : RGB(115, 65, 48);
        }
        if (fabsf(x + .55f) < .035f)
            return blue ? RGB(57, 130, 165) : RGB(154, 93, 71);
        return blue ? RGB(16, 45, 65) : RGB(65, 39, 42);
    }
    if (ring < .80f)
        return blue ? RGB(34, 135, 202) : RGB(230, 92, 46);
    if (ring < .97f)
        return blue ? RGB(58, 196, 255) : RGB(255, 141, 55);
    if (ring < 1.12f)
        return y * frame->glint + x > .1f ? RGB(255, 246, 219) : blue ? ICE : RGB(255, 195, 108);
    if (ring < 1.28f)
        return blue ? RGB(79, 152, 183) : RGB(215, 154, 114);
    if (z > 5.59f && z < 5.76f && along > 2.6f && along < 3.8f)
        return blue ? ICE : AMBER;
    /* Individual ceramic panels and their recessed joints. */
    float seam = fmodf(along, 2.8f);
    if (seam < .075f || fmodf(z, 2.0f) < .065f)
        return blue ? RGB(105, 139, 152) : RGB(145, 146, 144);
    return blue ? RGB(156, 182, 192) : RGB(198, 197, 183);
}

static uint32_t chamber_pixel(float u, float v, const ChamberFrame *frame)
{
    Box cube = frame->cube;
    Hit h = { .depth = -100 };
    intersect(&h, u, v, (Box){ {0, 0, -1.45f}, {10, 10, 0} }, DECK);
    intersect(&h, u, v, (Box){ {.15f, 1.8f, 0}, {1.0f, 9.4f, 6.15f} }, BLUE_WALL);
    intersect(&h, u, v, (Box){ {2.2f, .10f, 0}, {9.1f, 1.0f, 6.0f} }, AMBER_WALL);
    if (frame->show_cube)
        intersect(&h, u, v, cube, CUBE);
    Point p = h.p;
    if (h.depth == -100)
        return INK;
    if (h.surface == CUBE) {
        float a = h.face == X_FACE ? p.y - cube.lo.y : p.x - cube.lo.x;
        float b = h.face == TOP ? p.y - cube.lo.y : p.z - cube.lo.z;
        float da = fabsf(a - .88f), db = fabsf(b - .88f);
        if (da * da + db * db < .20f)
            return h.face == TOP ? PAPER : ICE;
        if (da + db < 1.02f || da < .20f || db < .20f)
            return RGB(51, 73, 88);
        return h.face == TOP ? RGB(248, 240, 213) : h.face == X_FACE ? RGB(159, 182, 191) : PAPER;
    }
    if (h.surface != DECK) {
        bool blue = h.surface == BLUE_WALL;
        if (h.face == TOP)
            return blue ? RGB(208, 226, 226) : RGB(240, 230, 205);
        if (h.face == (blue ? X_FACE : Y_FACE))
            return portal_face(blue ? p.y : p.x, p.z, blue, frame);
        return blue ? RGB(62, 87, 103) : RGB(95, 103, 106);
    }
    if (h.face != TOP) {
        float along = h.face == X_FACE ? p.y : p.x;
        if (p.z > -.24f)
            return RGB(162, 185, 190);
        if (p.z > -.62f && along > 2.5f && along < 6.2f)
            return h.face == X_FACE ? AMBER : ICE;
        if (p.z < -1.12f || fmodf(along, 2.5f) < .14f)
            return RGB(38, 53, 66);
        return h.face == X_FACE ? RGB(56, 75, 93) : RGB(77, 95, 109);
    }
    float dx = p.x - cube.lo.x - .88f, dy = p.y - cube.lo.y - .88f;
    if (frame->show_cube && dx * dx + dy * dy < .75f)
        return RGB(65, 83, 97);
    if (fmodf(p.x, 2.5f) < .09f || fmodf(p.y, 2.5f) < .09f)
        return RGB(85, 106, 119);
    if (p.x < 1 + 2.8f * frame->radius[0] && fabsf(p.y - 5.6f) < 1.6f)
        return RGB(107, 170, 190);
    if (p.y < 1 + 2.8f * frame->radius[1] && fabsf(p.x - 5.6f) < 1.6f)
        return RGB(202, 163, 128);
    return ((int)(p.x / 2.5f) + (int)(p.y / 2.5f)) % 2 ?
        RGB(140, 159, 167) : RGB(155, 172, 176);
}

static int colour_distance(uint32_t a, uint32_t b)
{
    int r = (int)((a >> 16) & 255) - (int)((b >> 16) & 255);
    int g = (int)((a >> 8) & 255) - (int)((b >> 8) & 255);
    int bl = (int)(a & 255) - (int)(b & 255);
    return r * r + g * g + bl * bl;
}

/* A terminal cell has two inks. Group its four samples by their nearest
 * ink, then draw the matching quadrant glyph. This keeps thin rims intact. */
static void chamber_cell(int x, int y, const uint32_t pixels[4])
{
    uint32_t a = pixels[0], b = a;
    int farthest = 0;
    for (int i = 1; i < 4; i++) {
        int d = colour_distance(a, pixels[i]);
        if (d > farthest) {
            farthest = d;
            b = pixels[i];
        }
    }
    if (!farthest) {
        scr_put(x, y, ' ', 7, a, 0);
        return;
    }
    int mask = 0, count[2] = {0};
    uint32_t rb[2] = {0}, green[2] = {0};
    for (int i = 0; i < 4; i++) {
        uint32_t c = pixels[i];
        int group = !g_ascii && colour_distance(c, b) < colour_distance(c, a);
        mask |= group << i;
        count[group]++;
        rb[group] += c & 0xff00ff;
        green[group] += c & 0xff00;
    }
    uint32_t inks[2] = { INK, INK };
    for (int i = 0; i < 2; i++) {
        if (count[i]) {
            uint32_t r = (rb[i] >> 16) / count[i];
            uint32_t g = (green[i] >> 8) / count[i];
            uint32_t blue = (rb[i] & 0xffff) / count[i];
            inks[i] = RGB(r, g, blue);
        }
    }
    scr_put(x, y, term_block_glyph(mask), inks[1], inks[0], 0);
}

static void draw_chamber(int x, int y, int w, int h, uint64_t elapsed)
{
    if (w < 16 || h < 6)
        return;
    float scale = fminf(w / 18.8f, (2 * h) / 16.4f);
    ChamberFrame frame = chamber_frame(elapsed);
    for (int row = 0; row < h; row++) {
        for (int col = 0; col < w; col++) {
            float u = (col + .5f - .5f * w) / (1.732f * scale);
            float v = (2 * row + .5f - h) / scale + 2.52f;
            float du = .25f / (1.732f * scale);
            uint32_t pixels[] = {
                chamber_pixel(u - du, v, &frame), chamber_pixel(u + du, v, &frame),
                chamber_pixel(u - du, v + 1 / scale, &frame), chamber_pixel(u + du, v + 1 / scale, &frame),
            };
            if (pixels[0] == INK && pixels[1] == INK && pixels[2] == INK && pixels[3] == INK) {
                if (col % 5 == 2 && row % 3 == 1)
                    scr_put(x + col, y + row, glyph(0xb7, '.'), RGB(43, 54, 57), INK, 0);
            } else {
                chamber_cell(x + col, y + row, pixels);
            }
        }
    }
}

/* Six pixel rows packed into three terminal rows. The stepped corners
 * and the blue O share the outlines of the portals in the chamber. */
static void wordmark(int x, int y, bool narrow)
{
    static const char *const bitmap[] = {
        "####   ###  ####  #####  ###  #        ###",
        "#   # #   # #   #   #   #   # #       #   ",
        "#   # #   # #   #   #   #   # #       #   ",
        "####  #   # ####    #   ##### #   ### #   ",
        "#     #   # #  #    #   #   # #       #   ",
        "#      ###  #   #   #   #   # ####     ###",
    };
    static const char *const compact[] = {
        "##   #  ##  ###  #  #      ##",
        "# # # # # #  #  # # #     #  ",
        "##  # # ##   #  ### #  -- #  ",
        "#   # # # #  #  # # #     #  ",
        "#    #  # #  #  # # ###    ##",
        "                             ",
    };
    const char *const *logo = narrow ? compact : bitmap;
    int step = g_ascii ? 1 : 2;
    for (int i = 0; i < 6; i += step) {
        for (int j = 0; logo[i][j]; j++) {
            bool up = logo[i][j] != ' ';
            bool down = !g_ascii && logo[i + 1][j] != ' ';
            if (!up && !down)
                continue;
            int dash = narrow ? 23 : 34, o = narrow ? 4 : 6;
            uint32_t fg = j >= dash ? AMBER : j >= o && j < 2 * o - 1 ? ICE : PAPER;
            uint32_t ch = up && down ? 0x2588 : up ? 0x2580 : 0x2584;
            if (g_ascii)
                scr_put(x + j, y + i, ' ', INK, fg, 0);
            else
                scr_put(x + j, y + i / 2, ch, fg, INK, 0);
        }
    }
}

static int clampi(int value, int lo, int hi)
{
    return value < lo ? lo : value > hi ? hi : value;
}

/* x/y/w enclose every clickable row, including its padding on tall screens. */
UiRows ui_draw_title(const UiList *L, int first, void *launch_time)
{
    uint64_t elapsed = mono_ms() - *(const uint64_t *)launch_time;
    scr_clear(INK);
    int margin = scr_w >= 96 ? 4 : scr_w >= 48 ? 2 : 1;
    int w = scr_w - 2 * margin;
    if (w > 152)
        w = 152;
    int x = (scr_w - w) / 2;
    bool split = w >= 70 && scr_h >= 16;
    bool header = scr_h >= 16;
    int head_y = scr_h >= 21 ? 1 : 0;
    if (header) {
        scr_put(x, head_y, glyph(0x258c, '['), ICE, INK, 0);
        scr_put(x + 1, head_y, glyph(0x2590, ']'), AMBER, INK, 0);
        scr_text(x + 4, head_y, "Main menu", PAPER, INK, AT_BOLD);
        char player[80];
        snprintf(player, sizeof player, "Player / %s", player_name());
        int len = utf8_len(player);
        if (w >= len + 18)
            scr_text(x + w - len, head_y, player, MUTED, INK, 0);
        menu_rule(x, head_y + 1, w);
    }
    int panel_w = split ? clampi(w * 39 / 100, 31, 48) : w;
    int stride = scr_h >= 34 ? 2 : 1;
    int top = header ? head_y + 3 : 0;
    int footer_y = scr_h - 1 - (scr_h >= 22);
    int bottom = footer_y - (header ? 1 : 0);
    bool warning_row = w >= 90 && scr_h >= 24;
    if (warning_row)
        bottom--; /* reserve the line before the probe finishes so the chamber stays still */
    bool big_logo = panel_w >= 29 && scr_h >= 19;
    int logo_h = big_logo ? (g_ascii ? 7 : 5) : 2;
    bool detail = bottom - top >= logo_h + L->n * stride + 2 && panel_w >= 31;
    int group_h = logo_h + L->n * stride + (detail ? 2 : 0);
    int spare = bottom - top - group_h;
    int logo_y = top + (spare > 0 ? spare / 2 : 0);
    bool has_scene = split || spare >= 6;
    if (split) {
        int art_x = x + panel_w + 1;
        draw_chamber(art_x, top - 1, x + w - art_x, bottom - top + 1, elapsed);
    } else if (has_scene) {
        draw_chamber(x, top, w, spare, elapsed);
        logo_y = top + spare;
    }
    if (big_logo) {
        wordmark(x, logo_y, panel_w < 42);
        if (!g_ascii)
            scr_text(x, logo_y + 3, "First-person portal puzzles", MUTED, INK, 0);
    } else
        scr_text(x, logo_y, "PORTAL-C", ICE, INK, AT_BOLD);
    if (!has_scene) {
        /* In a short or narrow window the title still has room for two
         * opening rims and a cube between them on a single unused line. */
        int sx = header ? x + 15 : x + 9;
        int end = x + w;
        int player_w = 9 + utf8_len(player_name());
        if (header && w >= player_w + 18)
            end -= player_w + 2;
        int span = clampi(end - sx, 0, 21);
        int y = header ? head_y : logo_y;
        if (span >= 8) {
            ChamberFrame frame = chamber_frame(elapsed);
            scr_put(sx, y, frame.radius[0] > .55f ? '(' : '.', ICE, INK, AT_BOLD);
            scr_put(sx + span - 1, y, frame.radius[1] > .55f ? ')' : '.', AMBER, INK, AT_BOLD);
            if (frame.show_cube) {
                float pos = unit((frame.cube.lo.x - frame.cube.lo.y + 6.9f) / 13.8f);
                scr_put(sx + 1 + (int)((span - 3) * pos), y, glyph(0x25a0, '#'), PAPER, INK, AT_BOLD);
            }
        }
    }
    int menu_y = logo_y + logo_h;
    int rows = clampi((bottom - menu_y) / stride, 1, L->n);
    first = ui_first_row(L, first, rows);
    for (int r = 0; r < rows; r++) {
        const UiItem *item = &L->items[first + r];
        bool sel = first + r == L->sel;
        uint32_t bg = sel ? ICE : INK;
        int row = menu_y + r * stride;
        if (sel) {
            scr_fill(x, row, panel_w, 1, ' ', INK, bg);
            scr_put(x + 1, row, glyph(0x25b8, '>'), INK, bg, AT_BOLD);
        }
        char label[128];
        snprintf(label, sizeof label, "%.*s", panel_w - 4, item->label);
        scr_text(x + 3, row, label, sel ? INK : PAPER, bg, sel ? AT_BOLD : 0);
    }
    if (detail)
        scr_text(x, menu_y + rows * stride + 1, L->items[L->sel].detail, MUTED, INK, 0);
    if (header)
        menu_rule(x, footer_y - 1, w);
    if (warning_row && !input_using_gamepad() && input_key_release_status() == KEY_RELEASE_UNCONFIRMED) {
        int y = footer_y - 2;
        int label = scr_text(x, y, " KEYBOARD WARNING ", INK, AMBER, AT_BOLD);
        scr_text(x + label + 2, y, "Key releases not detected. Press B or Backspace to stop moving.", PAPER, INK, 0);
    }
    int key_end;
    if (input_using_gamepad()) {
        key_end = scr_text(x, footer_y, "D-pad  Move    A  Select", PAPER, INK, AT_BOLD);
    } else if (w >= 32) {
        scr_text(x, footer_y, (!g_ascii && w >= 48) ? " ↑/↓ " : " W/S ", PAPER, RULE, AT_BOLD);
        scr_text(x + 6, footer_y, "Move", MUTED, INK, 0);
        scr_text(x + 13, footer_y, " Enter ", PAPER, RULE, AT_BOLD);
        scr_text(x + 21, footer_y, "Select", MUTED, INK, 0);
        key_end = 27;
    } else {
        key_end = scr_text(x, footer_y, "W/S move  Enter", MUTED, INK, 0);
    }
    if (w >= 95 && !input_using_gamepad()) {
        const char *extra = g_mouse ? "Click to select   Ctrl-Z suspend   Ctrl-C quit" : "Ctrl-Z suspend   Ctrl-C quit";
        key_end += 4 + scr_text(x + key_end + 4, footer_y, extra, MUTED, INK, 0);
    }
    char status[128];
    const char *pad = input_joystick();
    snprintf(status, sizeof status, "%s%s[%s] %s", pad ? pad : "", pad ? "   " : "", ui_hint("C", "R3"),
             g_truecolor ? "24-bit" : "256");
    int len = utf8_len(status);
    if (w >= key_end + len + 3)
        scr_text(x + w - len, footer_y, status, MUTED, INK, 0);
    return (UiRows){ x, menu_y, panel_w, rows, stride, first };
}
