/*
 * term.h - raw-mode terminal + double-buffered cell renderer (256 / 24-bit colour).
 */
#ifndef RIFT_TERM_H
#define RIFT_TERM_H

#include "common.h"

enum {
    AT_BOLD = 1,
    AT_DIM = 2,
    AT_UL = 4,
};

/* Colours < 256 are xterm palette indexes; RGB() values carry a flag bit. */
#define RGB_FLAG 0x1000000u
#define RGB(r, g, b) (RGB_FLAG | ((uint32_t)(r) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(b))

typedef struct {
    uint32_t ch;     /* unicode code point, always 1 column wide */
    uint32_t fg, bg; /* palette index or RGB()                    */
    uint8_t at;
} Cell;

enum { TERM_MIN_COLS = 170, TERM_MIN_ROWS = 50 };
extern int term_cols, term_rows; /* reported window size, before renderer limits */
extern int scr_w, scr_h;
extern bool g_ascii;     /* --ascii: never emit non-ASCII glyphs     */
extern bool g_mouse;     /* --no-mouse disables mouse reporting      */
extern bool g_truecolor; /* emit 24-bit colour (else nearest 256)    */

int      term_init(void);
void     term_restore(void);
void     term_suspend(void);
bool     term_check_resize(void);
void     term_key_reports(bool on); /* key press/release reporting (kitty protocol, win32-input-mode) */
bool     term_frame_ready(void);   /* flow control: may the next frame be sent?   */
void     term_frame_ack(void);     /* the terminal answered a status report       */
int      term_ack_fd(void);        /* eventfd that becomes readable on every ack   */
int      term_link_capacity(void); /* bytes per second the terminal can display, 0 = no limit noticed */
int      term_link_delivery(void); /* bytes per second delivered while frames were queueing (since the last call) */
int      term_link_rtt(void);      /* smoothed time from sending a frame to its answer, ms */
int      term_flow_window(void);   /* frames currently allowed in flight             */
int      term_frame_bytes(void);   /* size of the last frame sent                    */
int      term_rgb256(uint32_t rgb);  /* nearest xterm-256 palette index */
void     term_cursor_report(int row, int col); /* answer to a cursor position request (input thread) */
void     term_mode_report(int mode, int value); /* answer to a mode request (input thread)           */
void     term_cell_report(int h, int w);        /* answer to CSI 16 t: a cell in pixels (input thread) */
/* a mouse report's coordinates as they came (1-based, cells or pixels) -> 0-based cells with fractions;
 * false: they are no place in the window (pixels while cells are expected) - the report is to be dropped */
bool     term_mouse_pos(int x, int y, float *fx, float *fy);
const char *term_caps(void);       /* what the terminal turned out to support        */
void     term_ask_after_esc(void); /* a lone ESC arrived: have the terminal say something (input thread) */
uint32_t term_pal_rgb(int idx);         /* xterm-256 palette entry -> 0xRRGGBB            */
int      term_block_mask(uint32_t ch);  /* 2x2 coverage of a block glyph (1 TL, 2 TR, 4 BL, 8 BR), -1 = none */
uint32_t term_block_glyph(int mask);    /* block glyph with that coverage                 */

void     scr_clear(uint32_t bg);
void     scr_put(int x, int y, uint32_t ch, uint32_t fg, uint32_t bg, uint8_t at);
void     scr_setbg(int x, int y, uint32_t bg);
uint32_t scr_getbg(int x, int y);
int      scr_text(int x, int y, const char *s, uint32_t fg, uint32_t bg, uint8_t at);
int      scr_textc(int y, const char *s, uint32_t fg, uint32_t bg, uint8_t at);
void     scr_fill(int x, int y, int w, int h, uint32_t ch, uint32_t fg, uint32_t bg);
void     scr_box(int x, int y, int w, int h, uint32_t fg, uint32_t bg);
void     scr_flush(void);
void     scr_invalidate(void);

int      utf8_len(const char *s);
uint32_t glyph(uint32_t uni, uint32_t ascii);

#endif
