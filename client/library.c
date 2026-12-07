/* The same selector, cutaway and detail plate across the game menus. */
#include "library.h"
#include "menu_style.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const LibraryPage *page;
    LibraryCard card;
    bool gamepad;
    int loaded, map_w, map_h;
    uint32_t *pixels;
} Library;

typedef struct {
    int tile;
    float height;
    bool spawn, cube;
} MapTile;

static MapTile map_tile(const Level *lv, int x, int y)
{
    int t = lv->t[y][x];
    MapTile cell = { .tile = t };
    if (t == T_WALL || t == T_METAL)
        cell.height = (x == lv->w - 1 || y == lv->h - 1) ? .42f : 1.38f;
    else if (t == T_EXIT || tile_door(t) >= 0)
        cell.height = 1.35f;
    else if (t == T_MESH)
        cell.height = .82f;
    cell.spawn = (x == lv->sx && y == lv->sy) || (lv->two && x == lv->tx && y == lv->ty);
    if (cell.spawn)
        cell.height = .27f;
    for (int i = 0; i < lv->ncube; i++)
        if (lv->cx[i] == x && lv->cy[i] == y) {
            cell.cube = true;
            cell.height = .60f;
            break;
        }
    return cell;
}

static uint32_t map_colour(MapTile cell, int x, int y, float u, float v, int face)
{
    int t = cell.tile;
    if (cell.spawn)
        return face ? RGB(41, 139, 177) : ICE;
    if (cell.cube)
        return face ? STEEL : PAPER;
    if (t == T_EXIT)
        return face ? RGB(229, 123, 61) : RGB(255, 206, 134);
    if (t == T_WALL || t == T_METAL) {
        if (face == 1)
            return t == T_WALL ? RGB(103, 139, 157) : RGB(53, 72, 87);
        if (face == 2)
            return t == T_WALL ? RGB(131, 161, 172) : RGB(67, 86, 98);
        if (u < .045f || v < .045f)
            return t == T_WALL ? RGB(157, 180, 187) : STEEL;
        return t == T_WALL ? RGB(211, 226, 224) : RGB(93, 117, 132);
    }
    if (t == T_MESH)
        return (face || u < .18f || v < .18f) ? STEEL : RGB(49, 72, 84);
    int channel = tile_door(t);
    if (channel < 0)
        channel = tile_button(t);
    if (channel >= 0) {
        static const uint32_t colours[] = { RGB(232, 116, 104), ICE, RGB(236, 201, 101) };
        return colours[channel];
    }
    if (t == T_ACID)
        return (u + v < .32f) ? RGB(153, 210, 117) : RGB(77, 129, 110);
    if (t == T_COIN || t == T_CLAMP || t == T_BRIDGE)
        return AMBER;
    if (tile_white_floor(t) || tile_white_ceil(t) || (t >= T_PAD_N && t <= T_PAD_W))
        return RGB(116, 174, 185);
    if (u < .055f || v < .055f)
        return RGB(48, 72, 86);
    return (x + y) % 2 ? RGB(70, 96, 111) : RGB(75, 103, 116);
}

/* For screen (u,v), x - .68y = u and .32x + .58y - z = v.
 * Walk the few cells between the camera-facing roof plane and the slab. */
static uint32_t map_pixel(const Level *lv, float u, float v)
{
    const float ky = 1 / .7976f, kx = .68f * ky;
    float y0 = (v - .32f * u) * ky, x0 = u + .68f * y0;
    float z = 1.5f;
    int x = (int)floorf(x0 + kx * z), y = (int)floorf(y0 + ky * z);
    int face = 0;
    while (z >= -.30f) {
        float zx = (x - x0) / kx, zy = (y - y0) / ky;
        float next = fmaxf(zx, zy);
        if (x >= 0 && x < lv->w && y >= 0 && y < lv->h) {
            MapTile tile = map_tile(lv, x, y);
            if (tile.height >= next) {
                if (z < 0)
                    return face == 1 ? RULE : STEEL;
                float hit = fminf(z, tile.height);
                return map_colour(tile, x, y, x0 + kx * hit - x, y0 + ky * hit - y,
                                  tile.height > z ? face : 0);
            }
        }
        if (zx >= zy) x--;
        if (zy >= zx) y--;
        face = zx >= zy ? 1 : 2;
        z = next;
    }
    return BLUEPRINT;
}

static void floorplan(Library *c, int x, int y, int w, int h)
{
    const Level *lv = &c->card.level;
    if (c->map_w != w || c->map_h != h) {
        uint32_t *p = realloc(c->pixels, (size_t)w * h * 2 * sizeof *p);
        if (!p)
            return;
        c->pixels = p;
        c->map_w = w;
        c->map_h = h;
        float width = lv->w + .68f * lv->h;
        float height = .32f * lv->w + .58f * lv->h + 1.8f;
        float scale = fminf((w - 2.f) / width, (2.f * h - 1.f) / height);
        for (int r = 0; r < 2 * h; r++)
            for (int j = 0; j < w; j++) {
                float u = (j + .5f - w * .5f) / scale + (lv->w - .68f * lv->h) * .5f;
                float v = (r + .5f - h) / scale + (height - 3.f) * .5f;
                p[r * w + j] = map_pixel(lv, u, v);
            }
    }
    for (int r = 0; r < h; r++)
        for (int j = 0; j < w; j++) {
            uint32_t a = c->pixels[2 * r * w + j], b = c->pixels[(2 * r + 1) * w + j];
            if (a == BLUEPRINT && b == BLUEPRINT) {
                if (r % 3 == 1 && j % 6 == 1)
                    scr_put(x + j, y + r, glyph(0xb7, '.'), GRID, BLUEPRINT, 0);
            } else if (g_ascii || a == b)
                scr_put(x + j, y + r, ' ', PAPER, a == BLUEPRINT ? b : a, 0);
            else
                scr_put(x + j, y + r, 0x2580, a, b, 0);
        }
}

static const char *const section_names[] = { "CAMPAIGN", "CUSTOM", "CO-OP", "REPLAYS", "RECORDS" };
static const char *const card_labels[] = { "TEST CHAMBER", "LEVEL EDITOR", "CO-OP ESCAPE", "RUN RECORDING", "CHAMBER RECORD" };

bool library_load_level(LibraryCard *card, const char *path)
{
    char err[128];
    card->has_map = level_load(path, &card->level, err, sizeof err) == 0;
    if (!card->has_map) {
        card->caption = "Map unavailable";
        snprintf(card->note, sizeof card->note, "%s", err);
    }
    return card->has_map;
}

static void draw_card(Library *view, int index, int x, int y, int w, int h)
{
    const LibraryCard *card = &view->card;
    LibraryKind kind = view->page->kind;
    int inset = w >= 48 ? 3 : 1, inner = w - 2 * inset;
    char number[16];
    if (kind == LIB_CUSTOM && index == 0)
        snprintf(number, sizeof number, "+");
    else
        snprintf(number, sizeof number, "%02d", index + (kind != LIB_CUSTOM));
    int scale = h >= 39 && w >= 92 ? 4 : 2;
    bool big = index >= 0 && h >= 18 && w >= (int)strlen(number) * 4 * scale + 21;
    int head_h = big ? 5 * scale / 2 + 2 : 3;
    scr_fill(x, y, w, head_h, ' ', INK, PAPER);
    int tx = x + inset;
    if (big) {
        menu_pixel_text(tx, y + 1, number, scale, INK, PAPER);
        tx += (int)strlen(number) * 4 * scale + 2;
    }
    int space = x + w - inset - tx;
    menu_text(tx, y + (big ? 1 : 0), space, card_labels[kind], RULE, PAPER, 0);
    menu_text(tx, y + (big ? head_h / 2 : 1), space, card->title, INK, PAPER, AT_BOLD);
    menu_text(tx, y + head_h - (big ? 2 : 1), space, card->status, RULE, PAPER, 0);

    int facts = (card->label[0] || card->label[1]) ? 3 : 0;
    int note = *card->note ? (h >= 23 ? 3 : h >= 14 ? 2 : !card->has_map ? 1 : 0) : 0;
    int py = y + head_h, ph = h - head_h - facts - note;
    scr_fill(x, py, w, ph, ' ', PAPER, BLUEPRINT);
    if (card->has_map && ph >= 3) {
        floorplan(view, x + 1, py, w - 2, ph - 1);
        int ly = py + ph - 1;
        scr_put(x + inset, ly, glyph(0x25a0, '#'), ICE, BLUEPRINT, 0);
        scr_text(x + inset + 2, ly, "Start", PAPER, BLUEPRINT, 0);
        if (kind != LIB_CUSTOM || index != 0) {
            scr_put(x + inset + 10, ly, glyph(0x25a0, '#'), AMBER, BLUEPRINT, 0);
            scr_text(x + inset + 12, ly, "Exit", PAPER, BLUEPRINT, 0);
        }
        char dim[32];
        snprintf(dim, sizeof dim, "%d x %d", card->level.w, card->level.h);
        if (w >= 31)
            scr_text(x + w - inset - (int)strlen(dim), ly, dim, MUTED, BLUEPRINT, 0);
    } else if (ph > 0) {
        for (int r = 1; r < ph; r += 3)
            for (int j = 2; j < w; j += 6)
                scr_put(x + j, py + r, glyph(0xb7, '.'), GRID, BLUEPRINT, 0);
        int cy = py + ph / 2, length = (int)strlen(card->feature);
        int zoom = length && inner >= length * 8 && ph >= 9 ? 2 : 1;
        if (length && length * 4 * zoom <= inner && ph >= 5) {
            int tw = (length * 4 - 1) * zoom;
            int ty = cy - (zoom == 2 ? 3 : 2);
            scr_fill(x + (w - tw) / 2, ty, tw, (5 * zoom + 1) / 2, ' ', PAPER, BLUEPRINT);
            menu_pixel_text(x + (w - tw) / 2, ty, card->feature, zoom, ICE, BLUEPRINT);
            cy = ty + (5 * zoom + 1) / 2 + 1;
        }
        if (card->caption && cy < py + ph) {
            int len = utf8_len(card->caption);
            int left = len < inner ? (w - len) / 2 : inset;
            menu_text(x + left, cy, w - left - inset, card->caption, MUTED, BLUEPRINT, 0);
        }
    }
    int sy = py + ph;
    scr_fill(x, sy, w, facts + note, ' ', PAPER, SLATE);
    for (int i = 0; i < 2; i++) {
        if (!card->label[i]) continue;
        int offset = i ? w / 2 : inset;
        int room = (i ? w - inset : w / 2 - 1) - offset;
        menu_text(x + offset, sy, room, card->label[i], MUTED, SLATE, 0);
        menu_text(x + offset, sy + 1, room, card->value[i], i ? ICE : PAPER, SLATE, AT_BOLD);
    }
    menu_wrap(x + inset, sy + facts, inner, note, card->note, MUTED, SLATE);
}

static UiRows draw_library(const UiList *list, int first, void *arg)
{
    Library *view = arg;
    const LibraryPage *page = view->page;
    int index = list->n ? list->sel : -1;
    if (view->loaded != index || list->tick || view->gamepad != input_using_gamepad()) {
        view->card = (LibraryCard){0};
        view->loaded = index;
        view->gamepad = input_using_gamepad();
        view->map_w = 0;
        if (index >= 0) {
            snprintf(view->card.title, sizeof view->card.title, "%s", list->items[index].label);
            page->inspect(&view->card, index, list, page->data);
        } else {
            snprintf(view->card.title, sizeof view->card.title, "%s", page->empty);
            snprintf(view->card.note, sizeof view->card.note, "%s", page->empty_note);
            snprintf(view->card.feature, sizeof view->card.feature, "%s", page->kind == LIB_RECORDS ? "--:--" : "00:00");
            view->card.caption = page->kind == LIB_RECORDS ? "Best time" : "Recorded time";
        }
    }
    const UiItem *item = index >= 0 ? &list->items[index] : NULL;
    char notice[88];
    const char *footer = item ? ui_hint(list->footer, list->pad_footer) : ui_hint("Esc  Back", "Start  Back");
    if (item && item->locked) {
        snprintf(notice, sizeof notice, scr_w >= 46 ? "Clear chamber %02d to unlock    %s" : "Locked / clear %02d",
                 index, ui_hint("Esc  Back", "Start  Back"));
        footer = notice;
    }
    MenuFrame f = menu_frame(list->title, list->subtitle, footer);
    if (page->kind == LIB_CAMPAIGN) {
        if (f.w >= 76) {
            int bx = f.x + f.w - (int)strlen(list->subtitle) - 14, by = scr_h >= 24;
            scr_fill(bx, by, 12, 1, ' ', PAPER, SLATE);
            scr_fill(bx, by, (int)((int64_t)12 * page->cleared / list->n), 1, ' ', PAPER, ICE);
        }
        if (page->cleared && f.w >= 65)
            scr_text(f.x + f.w - 11, f.footer, "* Under par", AMBER, INK, 0);
    }
    int h = f.bottom - f.top + 1;
    if (!item) {
        if (h >= 9 && f.w >= 28) {
            int cw = f.w < 72 ? f.w : 72, ch = h < 19 ? h : 19;
            draw_card(view, -1, f.x + (f.w - cw) / 2, f.top + (h - ch) / 2, cw, ch);
        } else {
            menu_text(f.x, f.top, f.w, page->empty, PAPER, INK, AT_BOLD);
            menu_wrap(f.x, f.top + 2, f.w, h - 2, page->empty_note, MUTED, INK);
        }
        return (UiRows){ .stride = 1 };
    }
    bool wide = f.w >= 66 && scr_h >= 17;
    bool stacked = !wide && f.w >= 28 && h >= 22;
    int gap = f.w >= 100 ? 4 : 2;
    int list_w = wide ? f.w * 42 / 100 : f.w;
    int card_w = wide ? f.w - list_w - gap : f.w;
    int card_h = h, card_y = f.top, list_bottom = f.bottom;
    if (wide && h > card_w / 3 + 19) {
        card_h = card_w / 3 + 19;
        card_y += (h - card_h) / 2;
    } else if (stacked) {
        card_h = h - 12 < 26 ? h - 12 : 26;
        card_y = f.bottom - card_h + 1;
        list_bottom = card_y - 2;
    }
    int y = f.top;
    if (!wide && !stacked && h >= 10)
        list_bottom -= 3;
    int list_h = list_bottom - y + 1;
    const char *name = section_names[page->kind];
    bool wordmark = wide && !g_ascii && 4 * (int)strlen(name) <= list_w && list_h >= 23;
    bool headings = list_h >= 9;
    int head_rows = (headings ? 2 : 0) + (wordmark ? 5 : 0);
    int stride = list_h >= 38 ? 3 : list_h >= 22 ? 2 : 1;
    int count = list->n;
    if (wide && count <= (list_h - head_rows) / stride)
        y += (list_h - head_rows - count * stride) / 2;
    if (wordmark) {
        menu_pixel_text(f.x, y, name, 1, PAPER, INK);
        y += 5;
    }
    if (headings) {
        menu_text(f.x, y, list_w, page->heading, MUTED, INK, AT_BOLD);
        if (page->column && list_w >= 30 && list->n)
            scr_text(f.x + list_w - utf8_len(page->column) - 1, y, page->column, MUTED, INK, 0);
        y += 2;
    }
    int rows = (list_bottom - y + 1) / stride;
    if (rows < 1) rows = 1;
    if (rows > list->n) rows = list->n;
    first = rows ? ui_first_row(list, first, rows) : 0;
    for (int r = 0; r < rows; r++) {
        int i = first + r, ry = y + r * stride;
        const UiItem *row = &list->items[i];
        bool active = i == index;
        uint32_t bg = active ? ICE : INK, fg = active ? INK : row->locked ? MUTED : PAPER;
        scr_fill(f.x, ry, list_w, 1, ' ', fg, bg);
        char num[16];
        if (page->kind == LIB_CUSTOM && !i)
            snprintf(num, sizeof num, " +");
        else
            snprintf(num, sizeof num, "%02d", i + (page->kind != LIB_CUSTOM));
        scr_text(f.x + 1, ry, num, active ? INK : STEEL, bg, 0);
        int offset = 2 + (int)strlen(num);
        const char *detail = row->locked ? "Locked" : row->detail;
        int dw = list_w >= 30 ? utf8_len(detail) : 0;
        if (dw > list_w / 2 - 2) dw = list_w / 2 - 2;
        menu_text(f.x + offset, ry, list_w - offset - dw - 2, row->label, fg, bg, active ? AT_BOLD : 0);
        if (dw)
            menu_text(f.x + list_w - dw - 1, ry, dw, detail, active ? INK : MUTED, bg, 0);
        else if (row->locked)
            scr_put(f.x + list_w - 1, ry, glyph(0xd7, 'x'), fg, bg, 0);
    }
    if (wide || stacked)
        draw_card(view, index, wide ? f.x + list_w + gap : f.x, card_y, card_w, card_h);
    else {
        int sy = y + (rows ? rows * stride : 1) + 1;
        if (sy <= f.bottom) {
            const LibraryCard *card = &view->card;
            char line[320];
            if (card->label[0] || card->label[1]) {
                snprintf(line, sizeof line, "%s %s   %s %s", card->label[0] ? card->label[0] : "",
                         card->value[0], card->label[1] ? card->label[1] : "", card->value[1]);
                sy += menu_wrap(f.x, sy, list_w, f.bottom - sy + 1, line, ICE, INK);
            }
            menu_wrap(f.x, sy, list_w, f.bottom - sy + 1, card->note, MUTED, INK);
        }
    }
    return (UiRows){ f.x, y, list_w, rows, stride, first };
}

int library_select(UiList *list, const LibraryPage *page)
{
    Library view = { .page = page, .loaded = -2 };
    list->draw = draw_library;
    list->draw_arg = &view;
    int result;
    do {
        result = ui_list(list);
    } while (result >= 0 && list->items[result].locked);
    free(view.pixels);
    list->draw = NULL;
    list->draw_arg = NULL;
    return result;
}
