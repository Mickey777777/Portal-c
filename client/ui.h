/*
 * ui.h - menus, dialogs and shared drawing helpers.
 */
#ifndef RIFT_UI_H
#define RIFT_UI_H

#include "input.h"
#include "term.h"

/* palette (xterm-256) */
enum {
    C_BG = 234,
    C_PANEL = 236,
    C_TEXT = 252,
    C_DIM = 244,
    C_BLUE = 33,
    C_BLUE2 = 39,
    C_ORANGE = 208,
    C_ORANGE2 = 214,
    C_GOOD = 77,
    C_BAD = 203,
    C_GOLD = 220,
    C_SEL = 24,
};

typedef struct {
    char label[128];
    char detail[96]; /* optional right-hand column; empty when absent */
    bool locked;
} UiItem;

/* Visible list rows, shared by the renderer and mouse hit testing. */
typedef struct {
    int x, y, w, rows, stride, first;
} UiRows;

typedef struct UiList {
    const char *title;
    const char *subtitle;
    const UiItem *items;
    int n, sel;
    const char *footer, *pad_footer;
    const char *keys;     /* extra accepted keys, returned in .key */
    int key;              /* out: K_ENTER or one of .keys */
    /* for a list that changes while it is shown: called before every frame, may
     * replace items/n/sel/subtitle; returning false closes the list (-1, key 0) */
    bool (*tick)(struct UiList *L, void *arg);
    void *tick_arg;
    UiRows (*draw)(const struct UiList *L, int first, void *arg);
    void *draw_arg;
} UiList;

typedef enum { UI_SIZE_READY, UI_SIZE_CHANGED, UI_SIZE_SMALL } UiSize;
UiSize ui_check_size(int min_cols, int min_rows); /* draws the resize notice while too small */
bool ui_wait_for_size(void);   /* true when the caller should redraw */
void ui_check_keyboard(void);  /* explain fallback controls once, before interactive play */
bool ui_get(Event *ev, int timeout_ms);     /* key releases and focus reports filtered out */
bool ui_get_raw(Event *ev, int timeout_ms); /* everything, incl. releases */
static inline const char *ui_hint(const char *keyboard, const char *gamepad)
{
    return input_using_gamepad() ? gamepad : keyboard;
}

void ui_notice(const char *title, const char *const *lines, int n, const char *footer);
typedef const char *const *(*UiGuideLines)(int *n);
void ui_guide(const char *title, UiGuideLines lines);
int  ui_list(UiList *L);

int    ui_first_row(const UiList *L, int first, int rows);
UiRows ui_draw_title(const UiList *L, int first, void *launch_time);
bool ui_prompt(const char *title, const char *label, char *buf, size_t cap);
bool ui_confirm(const char *title, const char *msg);
void ui_message_one(const char *title, const char *line);
void ui_message(const char *title, const char *const *lines, int n);
void ui_panel(int x, int y, int w, int h, const char *title, uint32_t fg);

#endif
