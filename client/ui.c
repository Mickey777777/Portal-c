/*
 * ui.c - list menus, text prompts, message boxes, logo and backdrop.
 */
#include "ui.h"
#include "menu_style.h"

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

static void resize_notice(int min_cols, int min_rows)
{
    char current[48], required[48];
    if (scr_w < 54 || scr_h < 14) {
        snprintf(required, sizeof required, "%dx%d minimum", min_cols, min_rows);
        snprintf(current, sizeof current, "%dx%d current", term_cols, term_rows);
        scr_clear(INK);
        int y = scr_h > 3 ? (scr_h - 3) / 2 : 0;
        if (scr_h >= 3)
            menu_text(0, y++, scr_w, "Resize terminal", AMBER, INK, AT_BOLD);
        menu_text(0, y++, scr_w, required, PAPER, INK, AT_BOLD);
        menu_text(0, y, scr_w, current, ICE, INK, 0);
    } else {
        MenuFrame frame = menu_frame("DISPLAY", NULL, "Ctrl-C  Quit");
        int w = 50, x = (scr_w - w) / 2, y = (frame.top + frame.bottom - 6) / 2;
        snprintf(current, sizeof current, "Current    %d columns x %d rows", term_cols, term_rows);
        snprintf(required, sizeof required, "Minimum    %d columns x %d rows", min_cols, min_rows);
        scr_fill(x, y, w, 1, ' ', INK, PAPER);
        scr_put(x, y, ' ', INK, AMBER, 0);
        scr_text(x + 2, y, "RESIZE TERMINAL", INK, PAPER, AT_BOLD);
        scr_fill(x, y + 1, w, 6, ' ', PAPER, SLATE);
        scr_text(x + 2, y + 2, current, AMBER, SLATE, 0);
        scr_text(x + 2, y + 3, required, PAPER, SLATE, AT_BOLD);
        scr_text(x + 2, y + 5, "Enlarge the window or reduce the font size.", MUTED, SLATE, 0);
    }
    scr_flush();
}

UiSize ui_check_size(int min_cols, int min_rows)
{
    static bool showing_notice;
    bool changed = term_check_resize();
    if (term_cols < min_cols || term_rows < min_rows) {
        if (!showing_notice || changed)
            resize_notice(min_cols, min_rows);
        showing_notice = true;
        return UI_SIZE_SMALL;
    }
    showing_notice = false;
    return changed ? UI_SIZE_CHANGED : UI_SIZE_READY;
}

bool ui_wait_for_size(void)
{
    UiSize size = ui_check_size(TERM_MIN_COLS, TERM_MIN_ROWS);
    if (size != UI_SIZE_SMALL)
        return size == UI_SIZE_CHANGED;
    Event ignored;
    do {
        ui_get_raw(&ignored, 50); /* keep Ctrl-C and Ctrl-Z available */
    } while (ui_check_size(TERM_MIN_COLS, TERM_MIN_ROWS) == UI_SIZE_SMALL);
    input_flush();
    return true;
}

bool ui_get(Event *ev, int timeout_ms)
{
    if (ui_wait_for_size())
        return false;
    bool got = ui_get_raw(ev, timeout_ms);
    return !ui_wait_for_size() && got &&
           !(ev->type == EV_KEY && (ev->act == 3 || ev->key == K_FOCUS_IN || ev->key == K_FOCUS_OUT));
}

void ui_panel(int x, int y, int w, int h, const char *title, uint32_t fg)
{
    scr_fill(x, y, w, h, ' ', PAPER, SLATE);
    scr_fill(x, y, w, 1, ' ', INK, PAPER);
    scr_put(x, y, ' ', INK, fg, 0);
    if (title)
        menu_text(x + 2, y, w - 3, title, INK, PAPER, AT_BOLD);
}

int ui_first_row(const UiList *L, int first, int rows)
{
    if (first > L->n - rows)
        first = L->n - rows;
    if (first < 0)
        first = 0;
    if (L->sel < first)
        return L->sel;
    if (L->sel >= first + rows)
        return L->sel - rows + 1;
    return first;
}

int ui_list(UiList *L)
{
    int top = 0;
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
        UiRows area = L->draw(L, top, L->draw_arg);
        top = area.first;
        int rows = area.rows;
        scr_flush();

        Event ev;
        if (!ui_get(&ev, 60))
            continue;
        if (ev.type == EV_MOUSE) {
            int dy = ev.my - area.y;
            int r = dy / area.stride;
            bool inside = dy >= 0 && r < rows && ev.mx >= area.x && ev.mx < area.x + area.w && top + r < L->n;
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
        if (k == K_ESC || k == K_BS || k == K_LEFT)
            return -1;
        if (!L->n)
            continue;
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
        } else if (L->keys && k < 128 && k > 0) {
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

typedef struct { int x, y, w, h; } DialogBody;

static int dialog_width(void)
{
    int w = scr_w - (scr_w >= 48 ? 6 : 2);
    return w < 88 ? w : 88;
}

/* The light title plate and inset text field follow the collection cards.
 * Return the actual body bounds so wrapping and drawing use the same width. */
static DialogBody dialog(const char *title, const char *footer, int needed)
{
    MenuFrame frame = menu_frame(title, NULL, footer);
    int w = dialog_width(), x = (scr_w - w) / 2, available = frame.bottom - frame.top + 1;
    int cap = available >= 12 && w >= 4 * (int)strlen(title) + 4 ? 5 : 1;
    int pad = available >= 10 ? 1 : 0;
    int h = needed + 2 * pad + cap;
    if (h > available) h = available;
    int y = frame.top + (available - h) / 2;
    scr_fill(x, y, w, cap, ' ', INK, PAPER);
    if (cap == 5)
        menu_pixel_text(x + 2, y + 1, title, 1, INK, PAPER);
    else
        menu_text(x + 1, y, w - 2, title, INK, PAPER, AT_BOLD);
    scr_fill(x, y + cap, w, h - cap, ' ', PAPER, SLATE);
    return (DialogBody){ x + 2, y + cap + pad, w - 4, h - cap - 2 * pad };
}

/* One line on a narrow terminal can occupy several rows. Measure and paint
 * with the same iterator, including empty lines and long unbroken paths. */
static int document_rows(const char *const *lines, int n, DialogBody body, int offset, bool paint, bool guide)
{
    int row = 0;
    for (int i = 0; i < n; i++) {
        const char *s = lines[i];
        bool heading = guide && *s == '!';
        uint32_t fg = heading ? ICE : guide && *s == '~' ? MUTED : PAPER;
        if (guide && (*s == '!' || *s == '~')) s++;
        do {
            size_t bytes = menu_line_bytes(s, body.w);
            if (paint && row >= offset && row - offset < body.h) {
                char line[1024];
                memcpy(line, s, bytes);
                line[bytes] = 0;
                scr_text(body.x, body.y + row - offset, line, fg, SLATE, heading ? AT_BOLD : 0);
            }
            row++;
            s += bytes;
            while (*s == ' ') s++;
        } while (*s);
    }
    return row;
}

static int notice(const char *title, const char *const *lines, int n, const char *footer, int offset, bool guide)
{
    int count = document_rows(lines, n, (DialogBody){ .w = dialog_width() - 4 }, 0, false, guide);
    DialogBody b = dialog(title, footer, count);
    int last = count > b.h ? count - b.h : 0;
    if (offset > last) offset = last;
    document_rows(lines, n, b, offset, true, guide);
    return last;
}

void ui_notice(const char *title, const char *const *lines, int n, const char *footer)
{
    notice(title, lines, n, footer, 0, false);
}

void ui_check_keyboard(void)
{
    static bool acknowledged;
    const char *const checking[] = { "Checking whether the terminal reports key releases..." };
    const char *const warning[] = {
        "This terminal has not reported key releases.",
        "Movement can continue briefly after you let go of a key.",
        "Press B or Backspace to stop immediately.",
        "",
        "!Windows  /  Windows Terminal 1.25+",
        "Open the menu next to + and select your WSL2 profile (e.g. Ubuntu).",
        "In the game folder, run ./portal-c.",
        "",
        "!macOS  /  iTerm2 3.5.6+ or kitty 0.20.0+",
        "Run ssh user@host using your Linux username and server address.",
        "On that server, run ./portal-c from the game folder."
    };
    while (!acknowledged) {
        KeyReleaseStatus status = input_key_release_status();
        if (status == KEY_RELEASE_DETECTED || input_using_gamepad())
            return;
        bool warn = status == KEY_RELEASE_UNCONFIRMED;
        if (warn)
            notice("KEYBOARD WARNING", warning, sizeof warning / sizeof warning[0],
                   "Enter / Space  Continue", 0, true);
        else
            ui_notice("KEYBOARD", checking, 1, NULL);
        scr_flush();
        Event ev;
        if (ui_get(&ev, 50) && warn && ev.type == EV_KEY && ev.act != 2 &&
            (ev.key == K_ENTER || ev.key == ' ')) {
            acknowledged = true;
            input_flush();
        }
    }
}

bool ui_prompt(const char *title, const char *label, char *buf, size_t cap)
{
    term_text_input(true);
    size_t len = strlen(buf);
    bool accepted;
    for (;;) {
        int rows = document_rows(&label, 1, (DialogBody){ .w = dialog_width() - 4 }, 0, false, false);
        const char *footer = ui_hint("Enter confirm   Esc cancel", "Type with keyboard   Enter confirm   Start cancel");
        DialogBody b = dialog(title, footer, rows + 2);
        int input_y = b.y + b.h - 1;
        menu_wrap(b.x, b.y, b.w, b.h - 1, label, MUTED, SLATE);
        scr_fill(b.x, input_y, b.w, 1, ' ', INK, ICE);
        int visible = b.w - 3;
        const char *tail = buf + (len > (size_t)visible ? len - (size_t)visible : 0);
        int end = scr_text(b.x + 1, input_y, tail, INK, ICE, AT_BOLD);
        scr_put(b.x + 1 + end, input_y, glyph(0x258c, '_'), INK, ICE, 0);
        scr_flush();
        Event ev;
        if (!ui_get(&ev, 60) || ev.type != EV_KEY) continue;
        if (ev.key == K_ENTER || ev.key == K_ESC) {
            accepted = ev.key == K_ENTER;
            break;
        }
        if (ev.key == K_BS) {
            if (len) buf[--len] = 0;
        } else if (ev.key >= 32 && ev.key < 127 && len + 1 < cap) {
            buf[len++] = (char)ev.key;
            buf[len] = 0;
        }
    }
    term_text_input(false);
    return accepted;
}

bool ui_confirm(const char *title, const char *msg)
{
    for (;;) {
        ui_notice(title, &msg, 1, ui_hint("Y yes   N no   Esc cancel", "Keyboard Y to confirm   Start cancel"));
        scr_flush();
        Event ev;
        if (!ui_get(&ev, 60) || ev.type != EV_KEY) continue;
        if (ev.key == 'y' || ev.key == 'Y') return true;
        if (ev.key == 'n' || ev.key == 'N' || ev.key == K_ESC) return false;
    }
}

static void read_notice(const char *title, const char *const *lines, int n, UiGuideLines guide)
{
    int offset = 0;
    input_flush();
    for (;;) {
        if (guide)
            lines = guide(&n);
        int last = notice(title, lines, n, ui_hint("Press any key to return", "Press a button to return"),
                          offset, guide != NULL);
        if (last) {
            int fy = scr_h - 1 - (scr_h >= 24);
            scr_fill(0, fy, scr_w, 1, ' ', MUTED, INK);
            menu_text(1, fy, scr_w - 2, ui_hint("Up/Down scroll   Esc back", "Right stick up/down scroll   Start back"), MUTED, INK, 0);
        }
        if (offset > last) offset = last;
        scr_flush();
        Event ev;
        if (!ui_get(&ev, 60)) continue;
        if (last && ev.type == EV_KEY && (ev.key == K_UP || ev.key == K_DOWN)) {
            if (ev.key == K_UP && offset > 0) offset--;
            if (ev.key == K_DOWN && offset < last) offset++;
        } else if (ev.type == EV_KEY || (ev.type == EV_MOUSE && ev.down && !ev.motion))
            return;
    }
}

void ui_message(const char *title, const char *const *lines, int n)
{
    read_notice(title, lines, n, NULL);
}

void ui_message_one(const char *title, const char *line)
{
    ui_message(title, &line, 1);
}

void ui_guide(const char *title, UiGuideLines lines)
{
    read_notice(title, NULL, 0, lines);
}
