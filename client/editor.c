/*
 * editor.c - top-down level editor: paint cells with keyboard or mouse,
 * save atomically into ~/.portal-c/levels and test-play in first person
 * without leaving the editor.
 *
 * System calls: stat (overwrite check) + file I/O through level.c/util.c
 */
#include "editor.h"
#include "level.h"
#include "play.h"
#include "ui.h"
#include "menu_style.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum { B_PAD = 100, B_START, B_CUBE, B_START2, B_PCUBE };

typedef struct {
    int tile;
    const char *name;
} Brush;

static const Brush BRUSHES[] = {
    { T_WALL, "Wall" },   { T_METAL, "Metal" }, { T_MESH, "Grate" }, { T_ACID, "Acid" },
    { T_EXIT, "Exit" },   { T_BUTTON, "Button" }, { T_DOOR, "Door" }, { B_PAD, "Pad" },
    { T_COIN, "Coin" },   { B_START, "Start" }, { B_CUBE, "Cube" },
    /* co-op: more door colours and a start for the second player (keys = their map characters) */
    { T_BUTTON2, "CyanBtn" }, { T_DOOR2, "CyanDoor" }, { T_BUTTON3, "YelBtn" }, { T_DOOR3, "YelDoor" },
    { B_START2, "Start2" }, { T_BRIDGE, "Bridge" }, { T_CLAMP, "Clamp" }, { T_EYE, "Eye" },
    /* white floors and ceilings take rifts; the up pad's ceiling is white (keys = their map characters) */
    { T_FLOOR_W, "WhiteFloor" }, { T_CEIL_W, "WhiteCeil" }, { T_SHAFT, "Shaft" }, { T_PAD_UP, "UpPad" },
    /* a cube that is as big as it is far away, and the button only a big one presses */
    { B_PCUBE, "PerspCube" }, { T_HEAVY, "HeavyBtn" }, { T_PIT, "Gap" },
    { T_EMPTY, "Erase" }, /* stays last */
};
#define NBRUSH ((int)(sizeof BRUSHES / sizeof *BRUSHES))
static const char BRUSH_KEYS[NBRUSH + 1] = "1234567890-cCyYTHWIouOAPkg=";
static const uint32_t ARROW_U[4] = { 0x2192, 0x2193, 0x2190, 0x2191 }; /* E S W N */
static const char ARROW_A[4] = { '>', 'v', '<', '^' };
static const int PAD_OF_FACE[4] = { T_PAD_E, T_PAD_S, T_PAD_W, T_PAD_N };

static int face_of_pad(int t)
{
    return t == T_PAD_E ? 0 : t == T_PAD_S ? 1 : t == T_PAD_W ? 2 : 3;
}

static bool is_solid(int t)
{
    return t == T_WALL || t == T_METAL || t == T_MESH || tile_door(t) >= 0 || t == T_EXIT;
}

static int cube_at(const Level *lv, int x, int y)
{
    for (int i = 0; i < lv->ncube; i++)
        if (lv->cx[i] == x && lv->cy[i] == y)
            return i;
    return -1;
}

static void remove_cube(Level *lv, int i)
{
    lv->cx[i] = lv->cx[lv->ncube - 1];
    lv->cy[i] = lv->cy[lv->ncube - 1];
    lv->ckind[i] = lv->ckind[lv->ncube - 1];
    lv->ncube--;
}

static bool paint(Level *lv, int x, int y, int brush, int pad_face)
{
    if (x < 0 || y < 0 || x >= lv->w || y >= lv->h)
        return false;
    int tile = BRUSHES[brush].tile, ci = cube_at(lv, x, y);
    if (tile == B_START) {
        if (lv->two && x == lv->tx && y == lv->ty)
            lv->two = false;
        if (ci >= 0)
            remove_cube(lv, ci);
        if (is_solid(lv->t[y][x]))
            lv->t[y][x] = T_EMPTY;
        lv->sx = x;
        lv->sy = y;
        return true;
    }
    if (tile == B_START2) { /* a second start makes it a co-op chamber; painting it again takes it away */
        if (x == lv->sx && y == lv->sy)
            return false;
        if (lv->two && x == lv->tx && y == lv->ty) {
            lv->two = false;
            return true;
        }
        if (ci >= 0)
            remove_cube(lv, ci);
        if (is_solid(lv->t[y][x]))
            lv->t[y][x] = T_EMPTY;
        lv->two = true;
        lv->tx = x;
        lv->ty = y;
        return true;
    }
    if (tile == B_CUBE || tile == B_PCUBE) {
        if (ci >= 0 && lv->ckind[ci] != (tile == B_PCUBE)) { /* the other kind of cube was here */
            lv->ckind[ci] = tile == B_PCUBE;
            return true;
        }
        if (ci >= 0 || (x == lv->sx && y == lv->sy) || (lv->two && x == lv->tx && y == lv->ty) ||
            lv->ncube >= MAX_CUBES)
            return false;
        if (is_solid(lv->t[y][x]))
            lv->t[y][x] = T_EMPTY;
        lv->cx[lv->ncube] = x;
        lv->cy[lv->ncube] = y;
        lv->ckind[lv->ncube] = tile == B_PCUBE;
        lv->ncube++;
        return true;
    }
    if (tile == B_PAD)
        tile = PAD_OF_FACE[pad_face & 3];
    if (ci >= 0 && (is_solid(tile) || tile == T_EMPTY))
        remove_cube(lv, ci);
    if (lv->two && x == lv->tx && y == lv->ty && (is_solid(tile) || tile == T_EMPTY)) {
        lv->two = false;
        if (lv->t[y][x] == tile)
            return true;
    }
    if (lv->t[y][x] == tile)
        return ci >= 0;
    lv->t[y][x] = (uint8_t)tile;
    return true;
}

static void resize(Level *lv, int w, int h)
{
    Level old = *lv;
    for (int y = 0; y < LV_MAX_H; y++)
        for (int x = 0; x < LV_MAX_W; x++)
            lv->t[y][x] = (x < old.w && y < old.h) ? old.t[y][x] : T_EMPTY;
    lv->w = w;
    lv->h = h;
    if (lv->sx >= w)
        lv->sx = w - 2;
    if (lv->sy >= h)
        lv->sy = h - 2;
    if (lv->two && (lv->tx >= w || lv->ty >= h))
        lv->two = false;
    for (int i = lv->ncube - 1; i >= 0; i--)
        if (lv->cx[i] >= w || lv->cy[i] >= h)
            remove_cube(lv, i);
}

static bool parse_size(const char *s, int *w, int *h)
{
    if (sscanf(s, "%dx%d", w, h) != 2 && sscanf(s, "%d %d", w, h) != 2)
        return false;
    return *w >= 5 && *h >= 5 && *w <= LV_MAX_W && *h <= LV_MAX_H;
}

static bool choose_path(char *path, size_t cap)
{
    char name[48] = "my_level";
    if (!ui_prompt("SAVE LEVEL", "File name (saved in ~/.portal-c/levels):", name, sizeof name))
        return false;
    char clean[48];
    size_t n = 0;
    for (size_t i = 0; name[i] && n + 1 < sizeof clean; i++) {
        char c = name[i];
        if (isalnum((unsigned char)c) || c == '-' || c == '_')
            clean[n++] = c;
        else if (c == ' ')
            clean[n++] = '_';
    }
    clean[n] = '\0';
    if (!n)
        return false;
    snprintf(path, cap, "%s/%s.lvl", custom_dir(), clean);
    struct stat st;
    if (stat(path, &st) == 0 && !ui_confirm("SAVE LEVEL", "A level with that name exists. Overwrite?"))
        return false;
    return true;
}

static void validate(const Level *lv, char *msg, size_t cap)
{
    bool exit = false;
    for (int y = 0; y < lv->h; y++)
        for (int x = 0; x < lv->w; x++)
            if (lv->t[y][x] == T_EXIT)
                exit = true;
    msg[0] = '\0';
    if (!exit)
        snprintf(msg, cap, "warning: no exit door (E)");
    else if (is_solid(lv->t[lv->sy][lv->sx]) || (lv->two && is_solid(lv->t[lv->ty][lv->tx])))
        snprintf(msg, cap, "warning: a start is inside a wall");
    else if (lv->two)
        snprintf(msg, cap, "(co-op chamber: listed under Co-op escape > Host a game)");
}

/* one map cell = two terminal columns */
static void draw_cell(const Level *lv, int x, int y, int sx, int sy)
{
    uint32_t a = ' ', b = ' ', fg = C_TEXT, bg = 235;
    uint8_t at = 0;
    int t = lv->t[y][x];
    switch (t) {
    case T_WALL: bg = ((x + y) & 1) ? 252 : 250; break;
    case T_METAL: bg = ((x + y) & 1) ? 240 : 239; break;
    case T_MESH: fg = 67; a = b = glyph(0x253C, '+'); break;
    case T_ACID: bg = 28; fg = 82; a = b = glyph(0x2248, '~'); break;
    case T_EXIT: bg = 35; fg = 16; at = AT_BOLD; a = 'E'; b = 'X'; break;
    case T_BUTTON: fg = 196; at = AT_BOLD; a = '('; b = ')'; break;
    case T_DOOR: bg = 130; fg = 214; a = b = '|'; break;
    case T_BUTTON2: fg = 45; at = AT_BOLD; a = '('; b = ')'; break;
    case T_DOOR2: bg = 31; fg = 51; a = b = '|'; break;
    case T_BUTTON3: fg = 226; at = AT_BOLD; a = '('; b = ')'; break;
    case T_DOOR3: bg = 142; fg = 226; a = b = '|'; break;
    case T_COIN: fg = C_GOLD; at = AT_BOLD; a = b = '*'; break;
    case T_BRIDGE: bg = 28; fg = 255; at = AT_BOLD; a = b = '='; break; /* deck over acid */
    case T_CLAMP: bg = 255; fg = 16; at = AT_BOLD; a = '>'; b = '<'; break;
    case T_EYE: bg = 255; fg = 161; at = AT_BOLD; a = '<'; b = '>'; break; /* an eye: looks at the bridges */
    case T_HEAVY: bg = 52; fg = 196; at = AT_BOLD; a = '{'; b = '}'; break;
    case T_PIT: bg = 16; fg = 178; at = AT_BOLD; a = '\\'; b = '/'; break; /* a hole in the floor */
    case T_FLOOR_W: bg = 248; fg = 16; a = b = glyph(0x2581, 'o'); break; /* white below */
    case T_CEIL_W: fg = 252; a = b = glyph(0x2594, 'u'); break;          /* white above */
    case T_SHAFT: bg = 248; fg = 255; at = AT_BOLD; a = b = glyph(0x2195, 'O'); break;
    case T_PAD_UP: bg = 178; fg = 16; at = AT_BOLD; a = b = glyph(0x25B2, 'A'); break;
    case T_PAD_N: case T_PAD_E: case T_PAD_S: case T_PAD_W: {
        int f = face_of_pad(t);
        bg = 178;
        fg = 16;
        at = AT_BOLD;
        a = b = glyph(ARROW_U[f], (uint32_t)ARROW_A[f]);
        break;
    }
    }
    if (cube_at(lv, x, y) >= 0) {
        bool persp = lv->ckind[cube_at(lv, x, y)] != 0; /* white with a frame in a frame: no size of its own */
        a = '[';
        b = ']';
        fg = 232;
        bg = persp ? 255 : 179;
        at = AT_BOLD;
    }
    if (x == lv->sx && y == lv->sy) {
        a = glyph(0x25CF, '@');
        b = glyph(ARROW_U[lv->sface & 3], (uint32_t)ARROW_A[lv->sface & 3]);
        fg = 231;
        at = AT_BOLD;
    } else if (lv->two && x == lv->tx && y == lv->ty) { /* the second player, in its colour */
        a = glyph(0x25CF, '2');
        b = glyph(ARROW_U[lv->tface & 3], (uint32_t)ARROW_A[lv->tface & 3]);
        fg = 177;
        at = AT_BOLD;
    }
    scr_put(sx, sy, a, fg, bg, at);
    scr_put(sx + 1, sy, b, fg, bg, at);
}

void editor_run(const char *path_in)
{
    Level *lv = malloc(sizeof *lv);
    if (!lv)
        return;
    char path[PATH_CAP + 64] = "", err[128];
    if (path_in) {
        if (level_load(path_in, lv, err, sizeof err) < 0) {
            const char *l[] = { err };
            ui_message("EDITOR", l, 1);
            free(lv);
            return;
        }
        snprintf(path, sizeof path, "%s", path_in);
    } else {
        char size[16] = "24x14";
        int w, h;
        if (!ui_prompt("NEW LEVEL", "Size as WIDTHxHEIGHT (max 64x48):", size, sizeof size) || !parse_size(size, &w, &h)) {
            free(lv);
            return;
        }
        level_blank(lv, w, h);
    }

    int cx = lv->sx, cy = lv->sy, brush = 0, anim = 0, pad_face = 0;
    bool dirty = false, mouse_paint = false, mouse_erase = false;
    char status[200] = "Space/click paints, F rotates pads & start, T test-plays in 3D, Ctrl-S saves";
    input_flush();

    for (;;) {
        anim++;
        int vh = scr_h - 3, vw = scr_w / 2;
        int camx = lv->w <= vw ? 0 : (cx - vw / 2 < 0 ? 0 : cx - vw / 2 > lv->w - vw ? lv->w - vw : cx - vw / 2);
        int camy = lv->h <= vh ? 0 : (cy - vh / 2 < 0 ? 0 : cy - vh / 2 > lv->h - vh ? lv->h - vh : cy - vh / 2);
        int offx = lv->w <= vw ? (scr_w - lv->w * 2) / 2 : (scr_w - vw * 2) / 2;
        int offy = lv->h <= vh ? 1 + (vh - lv->h) / 2 : 1;
        scr_clear(INK);
        for (int y = camy; y < lv->h && y - camy < vh; y++)
            for (int x = camx; x < lv->w && x - camx < vw; x++)
                draw_cell(lv, x, y, offx + (x - camx) * 2, offy + (y - camy));
        int csx = offx + (cx - camx) * 2, csy = offy + (cy - camy);
        if ((anim / 8) & 1) {
            scr_put(csx, csy, '[', INK, AMBER, AT_BOLD);
            scr_put(csx + 1, csy, ']', INK, AMBER, AT_BOLD);
        } else {
            scr_setbg(csx, csy, AMBER);
            scr_setbg(csx + 1, csy, AMBER);
        }
        scr_fill(0, 0, scr_w, 1, ' ', INK, PAPER);
        char top[220];
        const char *slash = path[0] ? strrchr(path, '/') : NULL;
        const char *fname = path[0] ? (slash ? slash + 1 : path) : "(unsaved)";
        snprintf(top, sizeof top, " PORTAL-C / EDITOR  %s%s   \"%s\"  %dx%d  par %ds  cubes %d  cursor %d,%d", fname,
                 dirty ? " *" : "", lv->name, lv->w, lv->h, lv->par, lv->ncube, cx, cy);
        scr_text(0, 0, top, INK, PAPER, AT_BOLD);
        scr_fill(0, scr_h - 2, scr_w, 2, ' ', PAPER, SLATE);
        char labs[NBRUSH][24];
        for (int i = 0; i < NBRUSH; i++) {
            if (BRUSHES[i].tile == B_PAD)
                snprintf(labs[i], sizeof labs[i], "%c Pad%c", BRUSH_KEYS[i], ARROW_A[pad_face]);
            else
                snprintf(labs[i], sizeof labs[i], "%c %s", BRUSH_KEYS[i], BRUSHES[i].name);
        }
        /* more brushes than fit: the bar scrolls so that the chosen one shows */
        int first = 0, room = scr_w - 4;
        for (int w = 0, i = brush; i >= 0; i--) {
            w += (int)strlen(labs[i]) + 1;
            if (w > room) {
                first = i + 1;
                break;
            }
        }
        int px = 1;
        if (first > 0)
            px += scr_text(px, scr_h - 2, "<", MUTED, SLATE, 0) + 1;
        for (int i = first; i < NBRUSH; i++) {
            if (px + (int)strlen(labs[i]) > scr_w - 2) {
                scr_text(scr_w - 2, scr_h - 2, ">", MUTED, SLATE, 0);
                break;
            }
            uint32_t bg = i == brush ? ICE : SLATE, fg = i == brush ? INK : PAPER;
            px += scr_text(px, scr_h - 2, labs[i], fg, bg, i == brush ? AT_BOLD : 0) + 1;
        }
        scr_text(1, scr_h - 1, status, MUTED, SLATE, 0);
        scr_flush();

        Event ev;
        if (!ui_get(&ev, 50))
            continue;
        if (ev.type == EV_MOUSE) {
            int mx = camx + (ev.mx - offx) / 2, my = camy + (ev.my - offy);
            bool in = ev.mx >= offx && mx >= 0 && my >= 0 && mx < lv->w && my < lv->h && ev.my < scr_h - 2 && ev.my > 0;
            if (ev.mb == MB_WUP && ev.down) {
                brush = (brush + NBRUSH - 1) % NBRUSH;
                continue;
            }
            if (ev.mb == MB_WDOWN && ev.down) {
                brush = (brush + 1) % NBRUSH;
                continue;
            }
            if (!ev.motion) {
                mouse_paint = ev.down && ev.mb == MB_LEFT;
                mouse_erase = ev.down && ev.mb == MB_RIGHT;
            }
            if (in) {
                cx = mx;
                cy = my;
                if (mouse_paint && ev.down)
                    dirty |= paint(lv, cx, cy, brush, pad_face);
                else if (mouse_erase && ev.down)
                    dirty |= paint(lv, cx, cy, NBRUSH - 1, pad_face);
            }
            continue;
        }
        if (ev.type != EV_KEY)
            continue;
        int k = ev.key;
        const char *bk = (k > 0 && k < 128) ? strchr(BRUSH_KEYS, k) : NULL;
        if (bk) {
            brush = (int)(bk - BRUSH_KEYS);
        } else if (k == K_LEFT || k == 'a') {
            cx = cx > 0 ? cx - 1 : 0;
        } else if (k == K_RIGHT || k == 'd') {
            cx = cx < lv->w - 1 ? cx + 1 : cx;
        } else if (k == K_UP || k == 'w') {
            cy = cy > 0 ? cy - 1 : 0;
        } else if (k == K_DOWN || k == 's') {
            cy = cy < lv->h - 1 ? cy + 1 : cy;
        } else if (k == K_TAB || k == ']') {
            brush = (brush + 1) % NBRUSH;
        } else if (k == K_BTAB || k == '[') {
            brush = (brush + NBRUSH - 1) % NBRUSH;
        } else if (k == ' ' || k == K_ENTER) {
            dirty |= paint(lv, cx, cy, brush, pad_face);
        } else if (k == 'x' || k == K_DEL || k == K_BS) {
            dirty |= paint(lv, cx, cy, NBRUSH - 1, pad_face);
        } else if (k == 'f') { /* rotate: start facing, the pad under the cursor, or the pad brush */
            int t = lv->t[cy][cx];
            if (cx == lv->sx && cy == lv->sy) {
                lv->sface = (lv->sface + 1) & 3;
                dirty = true;
            } else if (lv->two && cx == lv->tx && cy == lv->ty) {
                lv->tface = (lv->tface + 1) & 3;
                dirty = true;
            } else if (t >= T_PAD_N && t <= T_PAD_W) {
                lv->t[cy][cx] = (uint8_t)PAD_OF_FACE[(face_of_pad(t) + 1) & 3];
                dirty = true;
            } else {
                pad_face = (pad_face + 1) & 3;
            }
        } else if (k == 'n' || k == 'i') {
            bool name = k == 'n';
            char buf[sizeof lv->hint];
            char *value = name ? lv->name : lv->hint;
            size_t cap = name ? sizeof lv->name : sizeof lv->hint;
            snprintf(buf, cap, "%s", value);
            if (ui_prompt(name ? "LEVEL NAME" : "HINT",
                          name ? "Name shown in menus and the HUD:" : "One line of advice for the player:", buf, cap)) {
                snprintf(value, cap, "%s", buf);
                dirty = true;
            }
        } else if (k == 'p') {
            char buf[16];
            snprintf(buf, sizeof buf, "%d", lv->par);
            if (ui_prompt("PAR TIME", "Par time in seconds:", buf, sizeof buf) && atoi(buf) > 0) {
                lv->par = atoi(buf);
                dirty = true;
            }
        } else if (k == 'r') {
            char buf[16];
            int w, h;
            snprintf(buf, sizeof buf, "%dx%d", lv->w, lv->h);
            if (ui_prompt("RESIZE", "New size as WIDTHxHEIGHT:", buf, sizeof buf)) {
                if (parse_size(buf, &w, &h)) {
                    resize(lv, w, h);
                    cx = cx < w ? cx : w - 1;
                    cy = cy < h ? cy : h - 1;
                    dirty = true;
                } else {
                    snprintf(status, sizeof status, "Invalid size (5x5 .. %dx%d).", LV_MAX_W, LV_MAX_H);
                }
            }
        } else if (k == 't') {
            PlayOpts o = { .lv = lv, .mode = PM_TEST };
            play_level(&o);
        } else if (k == 19) { /* Ctrl-S */
            if (!path[0] && !choose_path(path, sizeof path)) {
                snprintf(status, sizeof status, "Save cancelled.");
                continue;
            }
            char warn[96];
            validate(lv, warn, sizeof warn);
            if (level_save(path, lv) == 0) {
                dirty = false;
                snprintf(status, sizeof status, "Saved %s  %s", fname[0] == '(' ? path : fname, warn);
            } else {
                snprintf(status, sizeof status, "Could not save %s", path);
            }
        } else if (k == K_ESC || k == 'q') {
            if (!dirty || ui_confirm("EDITOR", "Leave without saving your changes?"))
                break;
        }
    }
    free(lv);
}
