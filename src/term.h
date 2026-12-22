/* Terminal handling without curses: raw mode, a diffed cell buffer, text with
 * embedded ANSI colours, and key/mouse decoding. A UTF-8 terminal is assumed. */
#ifndef TERM_H
#define TERM_H

#include <stdbool.h>
#include <stdint.h>

#include "util.h"

/* Colours: 0 = terminal default, otherwise COL(palette index) or RGB(value). */
#define COL(n) (0x01000000u | (uint32_t)(n))
#define RGB(v) (0x02000000u | (uint32_t)(v))
/* Colours that only a theme tells apart: the panel in use, the selected row,
 * and the selected row while the right-hand side has the focus. */
#define C_FOCUS 0x03000000u
#define C_SEL 0x03000001u
#define C_SEL2 0x03000002u
enum { A_BOLD = 1, A_DIM = 2, A_ITALIC = 4, A_UNDER = 8, A_REV = 16 };

typedef struct {
    uint32_t fg, bg;
    uint8_t attr;
} Style;

enum {
    K_NONE = 0x110000, /* above all Unicode code points */
    K_UP, K_DOWN, K_LEFT, K_RIGHT, K_HOME, K_END, K_PGUP, K_PGDN, K_DEL,
    K_BTAB, K_F1, K_CLICK, K_WHEELUP, K_WHEELDOWN
};
#define CTRL(c) ((c) & 31)

typedef struct {
    int key;
    int x, y;    /* mouse events, zero-based */
    bool pasted; /* part of a bracketed paste */
} Event;

extern int term_w, term_h;
extern bool term_mouse; /* set before term_init */

struct dk_theme;
/* Bits is 0, 4, 8 or 24. Background: paint that of the theme. */
void term_theme(const struct dk_theme *t, int bits, bool background);

bool term_init(void);    /* false if stdin/stdout is not a terminal */
void term_suspend(void); /* leave the full-screen view, stay in raw mode */
void term_resume(void);
void term_restore(void); /* safe to call more than once */
void term_resize(void);  /* re-read the window size */

void scr_clear(void);
void scr_put(int x, int y, uint32_t cp, Style st);
void scr_fill(int x, int y, int w, int h, Style st);
/* One line, cut with "…" when it does not fit. Returns the columns used. */
int scr_text(int x, int y, int w, const char *s, Style st);
void scr_box(int x, int y, int w, int h, Style st);
void scr_flush(void);

/* Text width in columns, ignoring escape sequences. */
int text_width(const char *s);
/* Wrap s to w columns and return the number of rows. Rows [skip, skip+rows)
 * are drawn at x,y; pass rows = 0 to only measure. */
int text_wrap(const char *s, int w, int x, int y, int skip, int rows, Style base);

bool term_read(void); /* read available input; false on end of file */
bool term_event(Event *e, bool flush); /* flush: a lone ESC is the Esc key */
bool term_input_pending(void);         /* an incomplete sequence is buffered */
void term_take_input(Buf *to);         /* move unread input somewhere else */

#endif
