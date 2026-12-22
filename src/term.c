#include "term.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#define DCKIT_IMPLEMENTATION
#include "dckit.h"
#include "util.h"

typedef struct {
    uint32_t cp;
    Style st;
    uint8_t w; /* 0: right half of a wide character */
} Cell;

int term_w, term_h;
bool term_mouse = true;

static const struct dk_theme *theme; /* NULL: the 16 colours of the terminal */
static int bits = 4;
static bool paint;
static struct termios saved;
static bool raw, fullscreen;
static Cell *cur, *prev;
static bool redraw_all;
static Buf out, in;

static void write_all(const char *p, size_t n)
{
    while (n) {
        ssize_t k = write(STDOUT_FILENO, p, n);
        if (k > 0) {
            p += k;
            n -= (size_t)k;
        } else if (k < 0 && errno == EAGAIN) {
            struct pollfd f = {STDOUT_FILENO, POLLOUT, 0};
            poll(&f, 1, 100);
        } else if (k < 0 && errno != EINTR) {
            return;
        }
    }
}

static void write_str(const char *s)
{
    write_all(s, strlen(s));
}

void term_resize(void)
{
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) < 0 || !ws.ws_col || !ws.ws_row) {
        ws.ws_col = 80;
        ws.ws_row = 24;
    }
    term_w = ws.ws_col;
    term_h = ws.ws_row;
    size_t n = (size_t)term_w * (size_t)term_h;
    free(cur);
    free(prev);
    cur = xcalloc(n, sizeof *cur);
    prev = xcalloc(n, sizeof *prev);
    redraw_all = true;
}

void term_resume(void)
{
    /* alternate screen, hidden cursor, clicks + wheel, bracketed paste */
    write_str("\x1b[?1049h\x1b[?25l\x1b[?2004h");
    if (term_mouse)
        write_str("\x1b[?1000h\x1b[?1006h");
    fullscreen = true;
    term_resize();
}

void term_suspend(void)
{
    if (fullscreen)
        write_str("\x1b[0m\x1b[?2004l\x1b[?1006l\x1b[?1000l\x1b[?25h\x1b[?1049l");
    fullscreen = false;
}

void term_restore(void)
{
    term_suspend();
    if (raw)
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved);
    raw = false;
}

bool term_init(void)
{
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO) || tcgetattr(STDIN_FILENO, &saved) < 0)
        return false;
    struct termios t = saved;
    cfmakeraw(&t);
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &t) < 0)
        return false;
    raw = true;
    atexit(term_restore);
    term_resume();
    return true;
}

/* ---- text decoding ---- */

/* Own table instead of wcwidth(), which depends on the locale. Combining
 * characters have width 0 and are left out when drawing. */
static int cp_width(uint32_t c)
{
    static const struct { uint32_t lo, hi; } zero[] = {
        {0x0300, 0x036F}, {0x0483, 0x0489}, {0x0591, 0x05BD}, {0x0610, 0x061A},
        {0x064B, 0x065F}, {0x0E34, 0x0E3A}, {0x0E47, 0x0E4E}, {0x1AB0, 0x1AFF},
        {0x1DC0, 0x1DFF}, {0x200B, 0x200F}, {0x2028, 0x202E}, {0x2060, 0x206F},
        {0x20D0, 0x20FF}, {0xFE00, 0xFE0F}, {0xFE20, 0xFE2F}, {0xFEFF, 0xFEFF},
        {0x1F3FB, 0x1F3FF}, {0xE0000, 0xE0FFF},
    }, wide[] = {
        {0x1100, 0x115F}, {0x231A, 0x231B}, {0x23E9, 0x23EC}, {0x23F0, 0x23F0},
        {0x23F3, 0x23F3}, {0x25FD, 0x25FE}, {0x2614, 0x2615}, {0x2648, 0x2653},
        {0x267F, 0x267F}, {0x2693, 0x2693}, {0x26A1, 0x26A1}, {0x26AA, 0x26AB},
        {0x26BD, 0x26BE}, {0x26C4, 0x26C5}, {0x26CE, 0x26CE}, {0x26D4, 0x26D4},
        {0x26EA, 0x26EA}, {0x26F2, 0x26F3}, {0x26F5, 0x26F5}, {0x26FA, 0x26FA},
        {0x26FD, 0x26FD}, {0x2705, 0x2705}, {0x270A, 0x270B}, {0x2728, 0x2728},
        {0x274C, 0x274C}, {0x274E, 0x274E}, {0x2753, 0x2755}, {0x2757, 0x2757},
        {0x2795, 0x2797}, {0x27B0, 0x27B0}, {0x27BF, 0x27BF}, {0x2B1B, 0x2B1C},
        {0x2B50, 0x2B50}, {0x2B55, 0x2B55}, {0x2E80, 0x303E}, {0x3041, 0xA4CF},
        {0xA960, 0xA97F}, {0xAC00, 0xD7A3}, {0xF900, 0xFAFF}, {0xFE30, 0xFE6F},
        {0xFF00, 0xFF60}, {0xFFE0, 0xFFE6}, {0x1F004, 0x1F004}, {0x1F0CF, 0x1F0CF},
        {0x1F18E, 0x1F18E}, {0x1F191, 0x1F19A}, {0x1F200, 0x1F265}, {0x1F300, 0x1F320},
        {0x1F32D, 0x1F335}, {0x1F337, 0x1F37C}, {0x1F37E, 0x1F393}, {0x1F3A0, 0x1F3CA},
        {0x1F3CF, 0x1F3D3}, {0x1F3E0, 0x1F3F0}, {0x1F3F4, 0x1F3F4}, {0x1F3F8, 0x1F43E},
        {0x1F440, 0x1F440}, {0x1F442, 0x1F4FC}, {0x1F4FF, 0x1F53D}, {0x1F54B, 0x1F54E},
        {0x1F550, 0x1F567}, {0x1F57A, 0x1F57A}, {0x1F595, 0x1F596}, {0x1F5A4, 0x1F5A4},
        {0x1F5FB, 0x1F64F}, {0x1F680, 0x1F6C5}, {0x1F6CC, 0x1F6CC}, {0x1F6D0, 0x1F6D2},
        {0x1F6D5, 0x1F6D7}, {0x1F6DC, 0x1F6DF}, {0x1F6EB, 0x1F6EC}, {0x1F6F4, 0x1F6FC},
        {0x1F7E0, 0x1F7EB}, {0x1F90C, 0x1F93A}, {0x1F93C, 0x1F945}, {0x1F947, 0x1F9FF},
        {0x1FA70, 0x1FAFF}, {0x20000, 0x3FFFD},
    };
    if (c < 0x300)
        return 1;
    for (size_t i = 0; i < sizeof zero / sizeof *zero; i++)
        if (c >= zero[i].lo && c <= zero[i].hi)
            return 0;
    if (c < 0x1100)
        return 1;
    for (size_t i = 0; i < sizeof wide / sizeof *wide; i++)
        if (c >= wide[i].lo && c <= wide[i].hi)
            return 2;
    return 1;
}

/* Decode one code point. Invalid bytes become U+FFFD one at a time. */
static uint32_t utf8_next(const char **s)
{
    const unsigned char *p = (const unsigned char *)*s;
    int n = p[0] < 0x80 ? 0 : p[0] >= 0xC2 && p[0] < 0xE0 ? 1
          : p[0] >= 0xE0 && p[0] < 0xF0 ? 2 : p[0] >= 0xF0 && p[0] < 0xF5 ? 3 : -1;
    static const uint32_t min[] = {0, 0x80, 0x800, 0x10000};
    if (n == 0) {
        (*s)++;
        return p[0];
    }
    if (n > 0) {
        uint32_t c = p[0] & (0x3Fu >> n);
        int i = 1;
        for (; i <= n && (p[i] & 0xC0) == 0x80; i++)
            c = c << 6 | (p[i] & 0x3F);
        if (i > n && c >= min[n] && c <= 0x10FFFF && (c < 0xD800 || c > 0xDFFF)) {
            *s += n + 1;
            return c;
        }
    }
    (*s)++;
    return 0xFFFD;
}

/* Apply an SGR sequence; p points at the parameters, end at the final 'm'. */
static void apply_sgr(const char *p, const char *end, Style *st, Style base)
{
    int v[32], n = 0;
    while (n < 32) {
        int x = 0;
        while (p < end && *p >= '0' && *p <= '9') {
            if (x < 100000)
                x = x * 10 + (*p - '0');
            p++;
        }
        v[n++] = x;
        if (p >= end || (*p != ';' && *p != ':'))
            break;
        p++;
    }
    for (int i = 0; i < n; i++) {
        int c = v[i];
        if (c == 0)
            *st = base;
        else if (c == 1)
            st->attr |= A_BOLD;
        else if (c == 2)
            st->attr |= A_DIM;
        else if (c == 3)
            st->attr |= A_ITALIC;
        else if (c == 4)
            st->attr |= A_UNDER;
        else if (c == 7)
            st->attr |= A_REV;
        else if (c == 22)
            st->attr &= (uint8_t)~(A_BOLD | A_DIM);
        else if (c == 23)
            st->attr &= (uint8_t)~A_ITALIC;
        else if (c == 24)
            st->attr &= (uint8_t)~A_UNDER;
        else if (c == 27)
            st->attr &= (uint8_t)~A_REV;
        else if (c >= 30 && c <= 37)
            st->fg = COL(c - 30);
        else if (c >= 40 && c <= 47)
            st->bg = COL(c - 40);
        else if (c >= 90 && c <= 97)
            st->fg = COL(c - 90 + 8);
        else if (c >= 100 && c <= 107)
            st->bg = COL(c - 100 + 8);
        else if (c == 39)
            st->fg = base.fg;
        else if (c == 49)
            st->bg = base.bg;
        else if (c == 38 || c == 48) {
            uint32_t col;
            if (i + 2 < n && v[i + 1] == 5) {
                col = COL(v[i + 2] & 255);
                i += 2;
            } else if (i + 4 < n && v[i + 1] == 2) {
                col = RGB((v[i + 2] & 255) << 16 | (v[i + 3] & 255) << 8 | (v[i + 4] & 255));
                i += 4;
            } else {
                return;
            }
            *(c == 38 ? &st->fg : &st->bg) = col;
        }
    }
}

/* Next printable code point (or '\t'), 0 at the end. Colour sequences change
 * st, and every other escape or control character is dropped, so container
 * output can never control the real terminal. */
static uint32_t text_next(const char **s, Style *st, Style base)
{
    for (;;) {
        const char *p = *s;
        if (!*p)
            return 0;
        if (*p == 0x1b) {
            p++;
            if (*p == '[') {
                const char *arg = ++p;
                while (*p >= 0x20 && *p < 0x40)
                    p++;
                if (*p == 'm')
                    apply_sgr(arg, p, st, base);
                if (*p >= 0x40)
                    p++;
            } else if (*p == ']' || *p == 'P' || *p == '_' || *p == '^') {
                while (*p && *p != 7 && !(p[0] == 0x1b && p[1] == '\\'))
                    p++;
                if (*p)
                    p += *p == 7 ? 1 : 2;
            } else {
                while (*p >= 0x20 && *p < 0x30)
                    p++;
                if (*p >= 0x30)
                    p++;
            }
            *s = p;
            continue;
        }
        uint32_t c = utf8_next(s);
        if (c == '\t' || (c >= 0x20 && c < 0x7f) || c >= 0xa0)
            return c;
    }
}

int text_width(const char *s)
{
    Style st = {0};
    int w = 0;
    uint32_t c;
    while ((c = text_next(&s, &st, st)))
        w += c == '\t' ? 8 - w % 8 : cp_width(c);
    return w;
}

int text_wrap(const char *s, int w, int x, int y, int skip, int rows, Style base)
{
    Style st = base;
    int row = 0, col = 0;
    uint32_t c;
    if (w < 2)
        w = 2;
    while ((c = text_next(&s, &st, base))) {
        int n = 1, cw = 1;
        if (c == '\t') {
            n = 8 - col % 8;
            if (n > w - col)
                n = w - col;
            c = ' ';
        } else if (!(cw = cp_width(c))) {
            continue;
        }
        if (col + cw > w) {
            row++;
            col = 0;
        }
        for (; n > 0; n--, col += cw)
            if (row >= skip && row - skip < rows)
                scr_put(x + col, y + row - skip, c, st);
    }
    return row + 1;
}

/* ---- screen ---- */

void scr_clear(void)
{
    scr_fill(0, 0, term_w, term_h, (Style){0});
}

void scr_put(int x, int y, uint32_t cp, Style st)
{
    if (x < 0 || y < 0 || x >= term_w || y >= term_h)
        return;
    Cell *c = &cur[y * term_w + x];
    int w = cp_width(cp);
    if (w == 2 && x + 1 >= term_w) {
        cp = ' ';
        w = 1;
    }
    /* Do not leave half of an overwritten wide character behind. */
    if (c->w == 0 && x > 0)
        c[-1] = (Cell){' ', c[-1].st, 1};
    if (c->w == 2 && x + 1 < term_w)
        c[1] = (Cell){' ', c[1].st, 1};
    *c = (Cell){cp, st, (uint8_t)(w == 2 ? 2 : 1)};
    if (w == 2) {
        if (c[1].w == 2 && x + 2 < term_w)
            c[2] = (Cell){' ', c[2].st, 1};
        c[1] = (Cell){0, st, 0};
    }
}

void scr_fill(int x, int y, int w, int h, Style st)
{
    for (int j = y; j < y + h && j < term_h; j++)
        for (int i = x; i < x + w && i < term_w; i++)
            cur[j * term_w + i] = (Cell){' ', st, 1};
}

int scr_text(int x, int y, int w, const char *s, Style base)
{
    if (w <= 0)
        return 0;
    Style st = base;
    bool cut = text_width(s) > w;
    int lim = cut ? w - 1 : w, col = 0;
    uint32_t c;
    while ((c = text_next(&s, &st, base))) {
        int cw = c == '\t' ? 1 : cp_width(c);
        if (!cw)
            continue;
        if (col + cw > lim)
            break;
        scr_put(x + col, y, c == '\t' ? ' ' : c, st);
        col += cw;
    }
    if (cut)
        scr_put(x + col++, y, 0x2026, base);
    return col;
}

void scr_box(int x, int y, int w, int h, Style st)
{
    for (int i = x + 1; i < x + w - 1; i++) {
        scr_put(i, y, 0x2500, st);
        scr_put(i, y + h - 1, 0x2500, st);
    }
    for (int j = y + 1; j < y + h - 1; j++) {
        scr_put(x, j, 0x2502, st);
        scr_put(x + w - 1, j, 0x2502, st);
    }
    scr_put(x, y, 0x256D, st);
    scr_put(x + w - 1, y, 0x256E, st);
    scr_put(x, y + h - 1, 0x2570, st);
    scr_put(x + w - 1, y + h - 1, 0x256F, st);
}

static void emit_color(uint32_t c, int base)
{
    unsigned v = c & 0xFFFFFF;
    if (!c)
        return;
    if (c >> 24 == 2)
        buf_fmt(&out, ";%d;2;%u;%u;%u", base + 8, v >> 16, v >> 8 & 255, v & 255);
    else if (v < 8)
        buf_fmt(&out, ";%u", (unsigned)base + v);
    else if (v < 16)
        buf_fmt(&out, ";%u", (unsigned)base + 60 + v - 8);
    else
        buf_fmt(&out, ";%d;5;%u", base + 8, v);
}

void term_theme(const struct dk_theme *t, int depth, bool background)
{
    theme = t && t->kind != DK_DEFAULT && t->kind != DK_TERMINAL && depth >= 8 ? t : NULL;
    bits = depth;
    paint = background;
    redraw_all = true;
}

/* A palette colour in the theme. Containers use them in their output too. */
static uint32_t theme_color(unsigned n, bool bg)
{
    static const uint8_t role[8] = {DK_DIM, DK_BAD, DK_GOOD, DK_WARN, DK_S3, DK_S4, DK_S1, DK_TEXT};
    const uint32_t *c = theme->c;
    if (n == 15)
        return c[DK_BRIGHT];
    if (bg && n % 8 == 0)
        return c[n ? DK_LINE : DK_PANEL];
    n %= 8;
    /* the series are made for charts: too pale for text on white */
    if (theme->kind == DK_LIGHT && n >= 4 && n <= 6)
        return dk_mix(c[role[n]], c[DK_BRIGHT], 0.4);
    return c[role[n]];
}

static void emit_theme(uint32_t rgb, bool bg)
{
    char b[32];
    buf_fmt(&out, "\x1b[%sm", dk_sgr(b, sizeof b, rgb, bg, bits));
}

static void emit_style_attr(uint8_t attr)
{
    buf_str(&out, "\x1b[0");
    if (attr & A_BOLD)
        buf_str(&out, ";1");
    if (attr & A_DIM)
        buf_str(&out, ";2");
    if (attr & A_ITALIC)
        buf_str(&out, ";3");
    if (attr & A_UNDER)
        buf_str(&out, ";4");
    if (attr & A_REV)
        buf_str(&out, ";7");
}

/* Text and background go in sequences of their own, because tmux passes over
 * those longer than 64 bytes. */
static void emit_themed(Style s)
{
    const uint32_t *c = theme->c;
    bool dim = s.attr & A_DIM && !s.fg, plain = s.fg >> 24 == 1 && (s.fg & 255) < 16;
    if (dim)
        s.attr &= (uint8_t)~A_DIM;
    emit_style_attr(s.attr);
    buf_str(&out, "m");
    if (!s.fg)
        emit_theme(c[s.bg == C_SEL ? DK_SEL_FG : s.bg == COL(7) || s.bg == COL(15) ? DK_BG
                   : dim ? DK_DIM : s.attr & A_BOLD ? DK_BRIGHT : DK_TEXT], false);
    else if (s.fg == C_FOCUS)
        emit_theme(c[DK_ACCENT], false);
    else if (s.fg == COL(0) && s.bg)
        emit_theme(c[theme->kind == DK_LIGHT ? DK_BRIGHT : DK_BG], false);
    else if (plain)
        emit_theme(theme_color(s.fg & 255, false), false);
    else {
        buf_str(&out, "\x1b[39");
        emit_color(s.fg, 30);
        buf_str(&out, "m");
    }
    if (!s.bg) {
        if (paint)
            emit_theme(c[DK_BG], true);
    } else if (s.bg == C_SEL || s.bg == C_SEL2)
        emit_theme(c[s.bg == C_SEL ? DK_SEL_BG : DK_LINE], true);
    else if (s.bg >> 24 == 1 && (s.bg & 255) < 16)
        emit_theme(theme_color(s.bg & 255, true), true);
    else {
        buf_str(&out, "\x1b[49");
        emit_color(s.bg, 40);
        buf_str(&out, "m");
    }
}

static void emit_style(Style s)
{
    if (theme) {
        emit_themed(s);
        return;
    }
    if (!bits) { /* no colours: show the selected row in another way */
        s.attr |= s.bg == C_SEL2 ? A_UNDER : s.bg ? A_REV : 0;
        s.fg = s.bg = 0;
    }
    emit_style_attr(s.attr);
    emit_color(s.fg == C_FOCUS ? COL(2) : s.fg, 30);
    emit_color(s.bg == C_SEL ? COL(4) : s.bg == C_SEL2 ? COL(8) : s.bg, 40);
    buf_str(&out, "m");
}

static void emit_cp(uint32_t c)
{
    char u[5] = {0};
    if (c < 0x80) {
        u[0] = (char)c;
    } else if (c < 0x800) {
        u[0] = (char)(0xC0 | c >> 6);
        u[1] = (char)(0x80 | (c & 63));
    } else if (c < 0x10000) {
        u[0] = (char)(0xE0 | c >> 12);
        u[1] = (char)(0x80 | (c >> 6 & 63));
        u[2] = (char)(0x80 | (c & 63));
    } else {
        u[0] = (char)(0xF0 | c >> 18);
        u[1] = (char)(0x80 | (c >> 12 & 63));
        u[2] = (char)(0x80 | (c >> 6 & 63));
        u[3] = (char)(0x80 | (c & 63));
    }
    buf_str(&out, u);
}

static bool style_eq(Style a, Style b)
{
    return a.fg == b.fg && a.bg == b.bg && a.attr == b.attr;
}

static bool cell_eq(const Cell *a, const Cell *b)
{
    return a->cp == b->cp && a->w == b->w && style_eq(a->st, b->st);
}

void scr_flush(void)
{
    Style st = {0};
    bool plain = !theme; /* the style after a reset is the empty one */
    buf_reset(&out);
    buf_str(&out, redraw_all ? "\x1b[0m\x1b[2J" : "\x1b[0m");
    size_t empty = out.len;
    for (int y = 0; y < term_h; y++) {
        int at = -1; /* column where the terminal cursor is, if on this row */
        for (int x = 0; x < term_w; x++) {
            size_t i = (size_t)y * (size_t)term_w + (size_t)x;
            if (!cur[i].w)
                continue;
            bool same = cell_eq(&cur[i], &prev[i]) &&
                        (cur[i].w < 2 || cell_eq(&cur[i + 1], &prev[i + 1]));
            if (same && !redraw_all)
                continue;
            if (at != x)
                buf_fmt(&out, "\x1b[%d;%dH", y + 1, x + 1);
            if (!plain || !style_eq(st, cur[i].st)) {
                plain = true;
                st = cur[i].st;
                emit_style(st);
            }
            emit_cp(cur[i].cp);
            at = x + cur[i].w;
        }
    }
    if (out.len > empty || redraw_all)
        write_all(out.p, out.len);
    memcpy(prev, cur, (size_t)term_w * (size_t)term_h * sizeof *cur);
    redraw_all = false;
}

/* ---- input ---- */

bool term_read(void)
{
    char tmp[4096];
    ssize_t n = read(STDIN_FILENO, tmp, sizeof tmp);
    if (n > 0)
        buf_add(&in, tmp, (size_t)n);
    return n > 0 || (n < 0 && (errno == EINTR || errno == EAGAIN));
}

bool term_input_pending(void)
{
    return in.len > 0;
}

void term_take_input(Buf *to)
{
    buf_add(to, in.p, in.len);
    buf_reset(&in);
}

/* Decode ESC [ ... Returns bytes used, or 0 if the sequence is incomplete. */
static size_t parse_csi(const char *p, size_t len, Event *e, bool *paste)
{
    size_t i = 2;
    while (i < len && p[i] >= 0x20 && p[i] < 0x40)
        i++;
    if (i >= len)
        return 0;
    char fin = p[i];
    int a = 0, b = 0, c = 0;
    if (p[2] == '<' && (fin == 'M' || fin == 'm')) {
        if (sscanf(p + 3, "%d;%d;%d", &a, &b, &c) == 3 && fin == 'M') {
            e->key = a == 64 ? K_WHEELUP : a == 65 ? K_WHEELDOWN : a == 0 ? K_CLICK : K_NONE;
            e->x = b - 1;
            e->y = c - 1;
        }
        return i + 1;
    }
    switch (fin) {
    case 'A': e->key = K_UP; break;
    case 'B': e->key = K_DOWN; break;
    case 'C': e->key = K_RIGHT; break;
    case 'D': e->key = K_LEFT; break;
    case 'H': e->key = K_HOME; break;
    case 'F': e->key = K_END; break;
    case 'Z': e->key = K_BTAB; break;
    case 'P': e->key = K_F1; break;
    case '~':
        a = atoi(p + 2);
        e->key = a == 1 || a == 7 ? K_HOME : a == 4 || a == 8 ? K_END
               : a == 5 ? K_PGUP : a == 6 ? K_PGDN : a == 3 ? K_DEL : a == 11 ? K_F1 : K_NONE;
        if (a == 200 || a == 201)
            *paste = a == 200;
        break;
    }
    return i + 1;
}

bool term_event(Event *e, bool flush)
{
    static bool paste;
    *e = (Event){.key = K_NONE, .pasted = paste};
    if (!in.len)
        return false;
    const char *p = in.p;
    unsigned char c = (unsigned char)p[0];
    size_t used = 1;
    if (c == 0x1b) {
        if (in.len >= 2 && p[1] == '[') {
            used = parse_csi(p, in.len, e, &paste);
        } else if (in.len >= 2 && p[1] == 'O') {
            used = in.len >= 3 ? parse_csi(p, in.len, e, &paste) : 0;
        } else {
            /* Alt+key looks the same as Esc and a quick key after it. Only the
             * latter means something here, so the key is left for next time. */
            used = in.len >= 2 || flush;
            e->key = 0x1b;
        }
        if (!used) {
            if (!flush)
                return false;
            used = in.len; /* a sequence that never completed */
            e->key = K_NONE;
        }
    } else if (c >= 0x80) {
        size_t need = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
        if (in.len < need && !flush)
            return false;
        const char *q = p;
        e->key = (int)utf8_next(&q);
        used = (size_t)(q - p);
    } else {
        e->key = c == 8 ? 127 : c;
    }
    buf_consume(&in, used);
    return true;
}
