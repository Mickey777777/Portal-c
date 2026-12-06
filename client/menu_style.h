/* Colour and line treatment shared by the title and chamber selector. */
#ifndef PORTAL_MENU_STYLE_H
#define PORTAL_MENU_STYLE_H

#include "term.h"

typedef struct { int x, w, top, bottom, footer; } MenuFrame;
MenuFrame menu_frame(const char *title, const char *status, const char *footer);
void menu_text(int x, int y, int w, const char *s, uint32_t fg, uint32_t bg, int attr);
size_t menu_line_bytes(const char *s, int w);
int menu_wrap(int x, int y, int w, int rows, const char *s, uint32_t fg, uint32_t bg);
void menu_pixel_text(int x, int y, const char *s, int scale, uint32_t fg, uint32_t bg);

#define BLUEPRINT RGB(19, 35, 47)
#define GRID      RGB(40, 61, 73)
#define SLATE     RGB(39, 49, 59)
#define STEEL     RGB(102, 128, 143)
#define INK     RGB(17, 21, 27)
#define PAPER   RGB(229, 235, 231)
#define MUTED   RGB(155, 171, 178)
#define RULE    RGB(65, 78, 87)
#define ICE     RGB(111, 214, 249)
#define AMBER   RGB(255, 159, 83)

static inline void menu_rule(int x, int y, int w)
{
    scr_fill(x, y, w, 1, glyph(0x2500, '-'), RULE, INK);
}

#endif
