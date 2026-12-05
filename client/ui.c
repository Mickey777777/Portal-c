/*
 * ui.c - list menus, text prompts, message boxes, logo and backdrop.
 */
#include "ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Wrapper around input_get that handles app-wide keys and resizes. */
bool ui_get_raw(Event *ev, int timeout_ms)
{
    if (!input_get(ev, timeout_ms))
        return false;
    if (ev->type == EV_KEY && ev->key == 3 && ev->act != 3) { /* Ctrl-C */
        input_stop();
        term_restore();
        exit(0);
    }
    if (ev->type == EV_KEY && ev->key == 26 && ev->act != 3) { /* Ctrl-Z */
        term_suspend();
        return false;
    }
    return true;
}

bool ui_get(Event *ev, int timeout_ms)
{
    term_check_resize();
    if (!ui_get_raw(ev, timeout_ms))
        return false;
    return !(ev->type == EV_KEY && ev->act == 3);
}

/* Rift particles drifting from the blue edge to the orange edge. */
void ui_background(int anim)
{
    scr_clear(C_BG);
    for (int y = 1; y < scr_h - 1; y += 2) {
        unsigned h = (unsigned)y * 2654435761u;
        int speed = 1 + (int)(h >> 29);
        int x = (int)((h >> 8) % (unsigned)scr_w + (unsigned)(anim * speed / 3)) % scr_w;
        uint32_t fg = x < scr_w / 2 ? 25 : 130;
        scr_put(x, y, glyph(0x00B7, '.'), fg, C_BG, 0);
    }
    for (int y = 0; y < scr_h; y++) {
        scr_put(0, y, ' ', 0, (y + anim / 6) % 4 ? C_BLUE : C_BLUE2, 0);
        scr_put(scr_w - 1, y, ' ', 0, (y + anim / 6) % 4 ? C_ORANGE : C_ORANGE2, 0);
    }
}

static const char *LOGO[3] = {
    "█▀█ █▀█ █▀█ ▀█▀ █▀█ █         ",
    "█▀▀ █ █ ██▀  █  █▀█ █   ▄▄ █▀▀",
    "▀   ▀▀▀ ▀ ▀  ▀  ▀ ▀ ▀▀▀    ▀▀▀",
};

/* Logo drawn with doubled half-block "pixels"; PORTAL in blue, -c in orange. */
void ui_logo(int y, int anim)
{
    int cols = utf8_len(LOGO[0]);
    int x0 = (scr_w - cols * 2) / 2;
    for (int r = 0; r < 3; r++) {
        const char *s = LOGO[r];
        int col = 0;
        while (*s) {
            const unsigned char *u = (const unsigned char *)s;
            uint32_t c;
            if (u[0] < 0x80) {
                c = u[0];
                s += 1;
            } else {
                c = ((uint32_t)(u[0] & 0x0F) << 12) | ((uint32_t)(u[1] & 0x3F) << 6) | (u[2] & 0x3F);
                s += 3;
            }
            bool left = col < 23;
            int shade = ((col + anim / 4) % 12) < 2;
            uint32_t fg = left ? (shade ? 117 : C_BLUE2) : (shade ? 223 : C_ORANGE2);
            if (g_ascii)
                c = c == ' ' ? ' ' : '#';
            scr_put(x0 + col * 2, y + r, c, fg, C_BG, AT_BOLD);
            scr_put(x0 + col * 2 + 1, y + r, c, fg, C_BG, AT_BOLD);
            col++;
        }
    }
}

void ui_panel(int x, int y, int w, int h, const char *title, uint32_t fg)
{
    scr_box(x, y, w, h, fg, C_PANEL);
    if (title && *title) {
        char t[96];
        snprintf(t, sizeof t, " %s ", title);
        int tx = x + (w - utf8_len(t)) / 2;
        scr_text(tx, y, t, 231, C_PANEL, AT_BOLD);
    }
}

void ui_footer(const char *text)
{
    scr_fill(0, scr_h - 1, scr_w, 1, ' ', C_DIM, C_PANEL);
    scr_text(2, scr_h - 1, text, C_DIM, C_PANEL, 0);
}

int ui_list(UiList *L)
{
    int anim = 0, top = 0;
    if (L->sel < 0 || L->sel >= L->n)
        L->sel = 0;
    for (;;) {
        if (L->tick) {
            if (!L->tick(L, L->tick_arg)) {
                L->key = 0;
                return -1;
            }
            if (L->sel < 0 || L->sel >= L->n)
                L->sel = 0;
        }
        ui_background(anim++);
        int y0 = 1;
        if (scr_h >= 22) {
            ui_logo(1, anim);
            y0 = 5;
        }
        scr_textc(y0, L->title, 231, C_BG, AT_BOLD);
        if (L->subtitle)
            scr_textc(y0 + 1, L->subtitle, C_DIM, C_BG, 0);
        int w = scr_w - 6 < 76 ? scr_w - 6 : 76;
        int x = (scr_w - w) / 2;
        int py = y0 + 3;
        int ph = scr_h - py - 2;
        if (ph > L->n + 2)
            ph = (L->n > 1 ? L->n : 1) + 2;
        if (ph < 3)
            ph = 3;
        int rows = ph - 2;
        if (L->sel < top)
            top = L->sel;
        if (L->sel >= top + rows)
            top = L->sel - rows + 1;
        ui_panel(x, py, w, ph, NULL, 240);
        if (L->n == 0)
            scr_text(x + 3, py + 1, "(empty)", C_DIM, C_PANEL, 0);
        for (int r = 0; r < rows && top + r < L->n; r++) {
            int i = top + r;
            bool sel = i == L->sel;
            const UiItem *item = &L->items[i];
            bool lock = item->locked;
            uint32_t bg = sel ? C_SEL : C_PANEL;
            uint32_t fg = lock ? 241 : sel ? 231 : C_TEXT;
            scr_fill(x + 1, py + 1 + r, w - 2, 1, ' ', fg, bg);
            if (sel)
                scr_put(x + 2, py + 1 + r, glyph(0x25B6, '>'), C_ORANGE2, bg, AT_BOLD);
            char lab[128];
            snprintf(lab, sizeof lab, "%s%s", lock ? "[locked] " : "", item->label);
            int dl = utf8_len(item->detail);
            int room = w - 8 - (dl ? dl + 2 : 0);
            if (room < 8)
                room = 8;
            if ((int)strlen(lab) > room) { /* labels are ASCII: cut and mark */
                lab[room - 1] = '~';
                lab[room] = '\0';
            }
            scr_text(x + 4, py + 1 + r, lab, fg, bg, sel ? AT_BOLD : 0);
            if (dl)
                scr_text(x + w - 3 - dl, py + 1 + r, item->detail, sel ? 153 : C_DIM, bg, 0);
        }
        if (top > 0)
            scr_put(x + w - 2, py, glyph(0x25B2, '^'), C_DIM, C_PANEL, 0);
        if (top + rows < L->n)
            scr_put(x + w - 2, py + ph - 1, glyph(0x25BC, 'v'), C_DIM, C_PANEL, 0);
        ui_footer(L->footer ? L->footer : "Up/Down select   Enter open   Esc back");
        scr_flush();

        Event ev;
        if (!ui_get(&ev, 60))
            continue;
        if (ev.type == EV_MOUSE) {
            int r = ev.my - py - 1;
            bool inside = r >= 0 && r < rows && ev.mx > x && ev.mx < x + w - 1 && top + r < L->n;
            if (ev.mb == MB_WUP && L->sel > 0)
                L->sel--;
            else if (ev.mb == MB_WDOWN && L->sel < L->n - 1)
                L->sel++;
            else if (inside && ev.motion && ev.mb == MB_NONE)
                L->sel = top + r;
            else if (inside && ev.down && !ev.motion && ev.mb == MB_LEFT) {
                L->sel = top + r;
                L->key = K_ENTER;
                return L->sel;
            }
            continue;
        }
        if (ev.type != EV_KEY)
            continue;
        int k = ev.key;
        if (k == K_UP || k == 'k' || k == 'w')
            L->sel = L->sel > 0 ? L->sel - 1 : L->n - 1;
        else if (k == K_DOWN || k == 'j' || k == 's')
            L->sel = L->sel < L->n - 1 ? L->sel + 1 : 0;
        else if (k == K_PGUP)
            L->sel = L->sel - rows > 0 ? L->sel - rows : 0;
        else if (k == K_PGDN)
            L->sel = L->sel + rows < L->n - 1 ? L->sel + rows : L->n - 1;
        else if (k == K_HOME)
            L->sel = 0;
        else if (k == K_END)
            L->sel = L->n - 1;
        else if ((k == K_ENTER || k == ' ') && L->n > 0) {
            L->key = K_ENTER;
            return L->sel;
        } else if (k == K_ESC || k == K_BS || k == K_LEFT)
            return -1;
        else if (L->keys && k < 128 && k > 0) {
            int lk = (k >= 'A' && k <= 'Z') ? k + 32 : k;
            if (strchr(L->keys, lk) || (k == K_DEL && strchr(L->keys, 'd'))) {
                L->key = lk;
                return L->sel;
            }
        } else if (L->keys && k == K_DEL && strchr(L->keys, 'd')) {
            L->key = 'd';
            return L->sel;
        }
        if (L->sel < 0)
            L->sel = 0;
    }
}

static void dialog_frame(int w, int h, const char *title, int *x, int *y)
{
    *x = (scr_w - w) / 2;
    *y = (scr_h - h) / 2;
    ui_panel(*x, *y, w, h, title, C_ORANGE2);
}

bool ui_prompt(const char *title, const char *label, char *buf, size_t cap)
{
    size_t len = strlen(buf);
    int anim = 0;
    for (;;) {
        ui_background(anim++);
        int w = scr_w - 4 < 60 ? scr_w - 4 : 60, x, y;
        dialog_frame(w, 7, title, &x, &y);
        scr_text(x + 2, y + 2, label, C_TEXT, C_PANEL, 0);
        scr_fill(x + 2, y + 3, w - 4, 1, ' ', 231, 238);
        int vis = w - 6;
        const char *shown = buf + (len > (size_t)vis ? len - (size_t)vis : 0);
        int n = scr_text(x + 3, y + 3, shown, 231, 238, 0);
        if ((anim / 15) & 1)
            scr_put(x + 3 + n, y + 3, glyph(0x2588, '_'), C_ORANGE2, 238, 0);
        scr_text(x + 2, y + 5, "Enter = OK    Esc = cancel", C_DIM, C_PANEL, 0);
        scr_flush();
        Event ev;
        if (!ui_get(&ev, 60) || ev.type != EV_KEY)
            continue;
        if (ev.key == K_ENTER)
            return true;
        if (ev.key == K_ESC)
            return false;
        if (ev.key == K_BS) {
            if (len)
                buf[--len] = '\0';
        } else if (ev.key >= 32 && ev.key < 127 && len + 1 < cap) {
            buf[len++] = (char)ev.key;
            buf[len] = '\0';
        }
    }
}

bool ui_confirm(const char *title, const char *msg)
{
    int anim = 0;
    for (;;) {
        ui_background(anim++);
        int w = utf8_len(msg) + 8, x, y;
        if (w < 34)
            w = 34;
        if (w > scr_w - 2)
            w = scr_w - 2;
        dialog_frame(w, 6, title, &x, &y);
        scr_text(x + 3, y + 2, msg, C_TEXT, C_PANEL, 0);
        scr_text(x + 3, y + 4, "[Y] yes    [N] no", C_ORANGE2, C_PANEL, AT_BOLD);
        scr_flush();
        Event ev;
        if (!ui_get(&ev, 60) || ev.type != EV_KEY)
            continue;
        if (ev.key == 'y' || ev.key == 'Y')
            return true;
        if (ev.key == 'n' || ev.key == 'N' || ev.key == K_ESC)
            return false;
    }
}

void ui_message_one(const char *title, const char *line)
{
    const char *l[] = { line };
    ui_message(title, l, 1);
}

void ui_message(const char *title, const char *const *lines, int n)
{
    int anim = 0;
    input_flush();
    for (;;) {
        ui_background(anim++);
        int w = 20;
        for (int i = 0; i < n; i++)
            if (utf8_len(lines[i]) + 6 > w)
                w = utf8_len(lines[i]) + 6;
        if (w > scr_w - 2)
            w = scr_w - 2;
        int h = n + 5, x, y;
        if (h > scr_h)
            h = scr_h;
        dialog_frame(w, h, title, &x, &y);
        for (int i = 0; i < n && i < h - 4; i++)
            scr_text(x + 3, y + 2 + i, lines[i], C_TEXT, C_PANEL, 0);
        scr_text(x + 3, y + h - 2, "press any key", C_DIM, C_PANEL, 0);
        scr_flush();
        Event ev;
        if (ui_get(&ev, 60) && (ev.type == EV_KEY || (ev.type == EV_MOUSE && ev.down && !ev.motion)))
            return;
    }
}
