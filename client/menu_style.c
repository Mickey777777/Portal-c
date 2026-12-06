#include "menu_style.h"

#include <stdio.h>
#include <string.h>

/* term.c renders one code point per cell. Preserve that boundary when a
 * filename, server address or level hint reaches the edge of its column. */
static size_t span(const char *s, int cols, size_t bytes)
{
    size_t n = 0;
    while (s[n] && cols-- > 0) {
        size_t end = n + 1;
        while (((unsigned char)s[end] & 0xc0) == 0x80)
            end++;
        if (end > bytes)
            break;
        n = end;
    }
    return n;
}

void menu_text(int x, int y, int w, const char *s, uint32_t fg, uint32_t bg, int attr)
{
    char buf[1024];
    size_t n = span(s, w, sizeof buf - 1);
    memcpy(buf, s, n);
    buf[n] = 0;
    scr_text(x, y, buf, fg, bg, attr);
}

size_t menu_line_bytes(const char *s, int w)
{
    size_t n = span(s, w, 1023);
    if (s[n] && s[n] != ' ') {
        size_t word = n;
        while (word && s[word - 1] != ' ') word--;
        if (word) n = word;
    }
    return n;
}

int menu_wrap(int x, int y, int w, int rows, const char *s, uint32_t fg, uint32_t bg)
{
    int r = 0;
    while (*s && r < rows && w > 0) {
        char line[1024];
        size_t n = menu_line_bytes(s, w);
        if (!n) break;
        memcpy(line, s, n);
        line[n] = 0;
        scr_text(x, y + r++, line, fg, bg, 0);
        s += n;
        while (*s == ' ') s++;
    }
    return r;
}

MenuFrame menu_frame(const char *title, const char *status, const char *footer)
{
    scr_clear(INK);
    int x = scr_w >= 96 ? scr_w / 22 : scr_w >= 48 ? 2 : 1;
    int w = scr_w - 2 * x, hy = scr_h >= 24, fy = scr_h - 1 - hy;
    char head[160];
    snprintf(head, sizeof head, "%s%s", w >= 42 ? "PORTAL-C  /  " : "", title);
    menu_text(x, hy, w, head, PAPER, INK, AT_BOLD);
    int sw = status ? utf8_len(status) : 0;
    if (sw && utf8_len(head) + sw + 2 <= w)
        scr_text(x + w - sw, hy, status, ICE, INK, AT_BOLD);
    if (scr_h >= 14) {
        menu_rule(x, hy + 1, w);
        menu_rule(x, fy - 1, w);
    }
    if (footer)
        menu_text(x, fy, w, footer, MUTED, INK, 0);
    return (MenuFrame){ x, w, hy + (scr_h >= 14 ? 3 : 1), fy - (scr_h >= 14 ? 2 : 1), fy };
}

/* Three by five pixel type for section titles, chamber numbers and timers. */
void menu_pixel_text(int x, int y, const char *s, int scale, uint32_t fg, uint32_t bg)
{
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789:-. /+";
    static const unsigned char rows[][5] = {
        {2,5,7,5,5},{6,5,6,5,6},{3,4,4,4,3},{6,5,5,5,6},{7,4,6,4,7},{7,4,6,4,4},
        {3,4,5,5,3},{5,5,7,5,5},{7,2,2,2,7},{1,1,1,5,2},{5,5,6,5,5},{4,4,4,4,7},
        {5,7,7,5,5},{5,7,7,7,5},{2,5,5,5,2},{6,5,6,4,4},{2,5,5,7,3},{6,5,6,5,5},
        {3,4,2,1,6},{7,2,2,2,2},{5,5,5,5,7},{5,5,5,5,2},{5,5,7,7,5},{5,5,2,5,5},
        {5,5,2,2,2},{7,1,2,4,7},{7,5,5,5,7},{2,6,2,2,7},{7,1,7,4,7},{7,1,7,1,7},
        {5,5,7,1,1},{7,4,7,1,7},{7,4,7,5,7},{7,1,1,2,2},{7,5,7,5,7},{7,5,7,1,7},
        {0,2,0,2,0},{0,0,7,0,0},{0,0,0,0,2},{0,0,0,0,0},{1,1,2,4,4},{0,2,7,2,0}
    };
    for (; *s; s++, x += 4 * scale) {
        const char *letter = strchr(alphabet, *s);
        if (!letter) continue;
        const unsigned char *bits = rows[letter - alphabet];
        for (int r = 0; r < 5 * scale; r += 2)
            for (int j = 0; j < 3; j++) {
                int bit = 4 >> j;
                bool up = bits[r / scale] & bit;
                bool down = r + 1 < 5 * scale && (bits[(r + 1) / scale] & bit);
                if (g_ascii && (up || down))
                    scr_fill(x + j * scale, y + r / 2, scale, 1, '#', fg, bg);
                else if (up || down)
                    scr_fill(x + j * scale, y + r / 2, scale, 1, term_block_glyph((up ? 3 : 0) | (down ? 12 : 0)), fg, bg);
            }
    }
}
