#include "util.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void oom(void)
{
    fputs("out of memory\n", stderr);
    exit(1);
}

void *xrealloc(void *p, size_t n)
{
    p = realloc(p, n ? n : 1);
    if (!p)
        oom();
    return p;
}

void *xcalloc(size_t n, size_t size)
{
    void *p = calloc(n ? n : 1, size ? size : 1);
    if (!p)
        oom();
    return p;
}

char *xstrdup(const char *s)
{
    if (!s)
        s = "";
    size_t n = strlen(s) + 1;
    return memcpy(xrealloc(NULL, n), s, n);
}

int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

int clampi(int v, int lo, int hi)
{
    return v > hi ? (hi < lo ? lo : hi) : v < lo ? lo : v;
}

void human(double v, bool binary, char *out, size_t n)
{
    static const char *const si[] = {"B", "kB", "MB", "GB", "TB", "PB"};
    static const char *const bi[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB"};
    double k = binary ? 1024 : 1000;
    int i = 0;
    while (v >= k && i < 5) {
        v /= k;
        i++;
    }
    snprintf(out, n, i && v < 100 ? "%.1f%s" : "%.0f%s", v, (binary ? bi : si)[i]);
}

/* ---- Buf ---- */

static void buf_reserve(Buf *b, size_t extra)
{
    size_t need = b->len + extra + 1;
    if (need <= b->cap)
        return;
    size_t cap = b->cap ? b->cap : 64;
    while (cap < need)
        cap *= 2;
    b->p = xrealloc(b->p, cap);
    b->cap = cap;
}

void buf_add(Buf *b, const void *data, size_t n)
{
    buf_reserve(b, n);
    if (n)
        memcpy(b->p + b->len, data, n);
    b->len += n;
    b->p[b->len] = 0;
}

void buf_str(Buf *b, const char *s)
{
    buf_add(b, s, strlen(s));
}

void buf_fmt(Buf *b, const char *fmt, ...)
{
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n > 0) {
        buf_reserve(b, (size_t)n);
        vsnprintf(b->p + b->len, (size_t)n + 1, fmt, ap2);
        b->len += (size_t)n;
    }
    va_end(ap2);
}

void buf_uri(Buf *b, const char *s)
{
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (isalnum(c) || strchr("-._~/:@", c))
            buf_add(b, s, 1);
        else
            buf_fmt(b, "%%%02X", c);
    }
}

void buf_json(Buf *b, const char *s)
{
    buf_str(b, "\"");
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\')
            buf_fmt(b, "\\%c", c);
        else if (c < 0x20)
            buf_fmt(b, "\\u%04x", c);
        else
            buf_add(b, s, 1);
    }
    buf_str(b, "\"");
}

void buf_consume(Buf *b, size_t n)
{
    if (n >= b->len) {
        buf_reset(b);
        return;
    }
    memmove(b->p, b->p + n, b->len - n + 1);
    b->len -= n;
}

void buf_reset(Buf *b)
{
    b->len = 0;
    if (b->p)
        b->p[0] = 0;
}

void buf_free(Buf *b)
{
    free(b->p);
    memset(b, 0, sizeof *b);
}

/* ---- JSON ---- */

#define MAX_DEPTH 128

typedef struct {
    const char *p;
    int depth;
} Parser;

static void skip_ws(Parser *s)
{
    while (*s->p == ' ' || *s->p == '\t' || *s->p == '\n' || *s->p == '\r')
        s->p++;
}

static int hex4(const char *p)
{
    int v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        int d;
        if (c >= '0' && c <= '9')
            d = c - '0';
        else if (c >= 'a' && c <= 'f')
            d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F')
            d = c - 'A' + 10;
        else
            return -1; /* also stops at the terminating NUL */
        v = v * 16 + d;
    }
    return v;
}

static void add_utf8(Buf *b, unsigned cp)
{
    char u[4];
    size_t n;
    if (cp < 0x80) {
        u[0] = (char)cp;
        n = 1;
    } else if (cp < 0x800) {
        u[0] = (char)(0xC0 | cp >> 6);
        u[1] = (char)(0x80 | (cp & 63));
        n = 2;
    } else if (cp < 0x10000) {
        u[0] = (char)(0xE0 | cp >> 12);
        u[1] = (char)(0x80 | (cp >> 6 & 63));
        u[2] = (char)(0x80 | (cp & 63));
        n = 3;
    } else {
        u[0] = (char)(0xF0 | cp >> 18);
        u[1] = (char)(0x80 | (cp >> 12 & 63));
        u[2] = (char)(0x80 | (cp >> 6 & 63));
        u[3] = (char)(0x80 | (cp & 63));
        n = 4;
    }
    buf_add(b, u, n);
}

/* Returns a malloc'd string, or NULL on error. */
static char *parse_string(Parser *s)
{
    Buf b = {0};
    if (*s->p != '"')
        return NULL;
    s->p++;
    buf_add(&b, "", 0);
    for (;;) {
        size_t run = strcspn(s->p, "\"\\");
        buf_add(&b, s->p, run);
        s->p += run;
        if (*s->p == '"') {
            s->p++;
            return b.p;
        }
        if (*s->p != '\\')
            break;
        char c = s->p[1];
        static const char from[] = "\"\\/bfnrt", to[] = "\"\\/\b\f\n\r\t";
        const char *m;
        if (c == 'u') {
            int u = hex4(s->p + 2);
            if (u < 0)
                break;
            s->p += 6;
            unsigned cp = (unsigned)u;
            if (cp >= 0xD800 && cp < 0xDC00 && s->p[0] == '\\' && s->p[1] == 'u') {
                int lo = hex4(s->p + 2);
                if (lo >= 0xDC00 && lo < 0xE000) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + ((unsigned)lo - 0xDC00);
                    s->p += 6;
                }
            }
            if (cp >= 0xD800 && cp < 0xE000)
                cp = 0xFFFD;
            if (cp) /* an embedded NUL would cut the C string short */
                add_utf8(&b, cp);
        } else if (c && (m = strchr(from, c))) {
            buf_add(&b, &to[m - from], 1);
            s->p += 2;
        } else {
            break;
        }
    }
    buf_free(&b);
    return NULL;
}

static Json *parse_value(Parser *s)
{
    skip_ws(s);
    Json *j = xcalloc(1, sizeof *j);
    char c = *s->p;
    if (c == '{' || c == '[') {
        char close = c == '{' ? '}' : ']';
        Json **tail = &j->child;
        j->type = c == '{' ? J_OBJ : J_ARR;
        if (++s->depth > MAX_DEPTH)
            goto fail;
        s->p++;
        skip_ws(s);
        if (*s->p == close) {
            s->p++;
            s->depth--;
            return j;
        }
        for (;;) {
            char *key = NULL;
            if (j->type == J_OBJ) {
                skip_ws(s);
                if (!(key = parse_string(s)))
                    goto fail;
                skip_ws(s);
                if (*s->p != ':') {
                    free(key);
                    goto fail;
                }
                s->p++;
            }
            Json *v = parse_value(s);
            if (!v) {
                free(key);
                goto fail;
            }
            v->key = key;
            *tail = v;
            tail = &v->next;
            skip_ws(s);
            if (*s->p == ',') {
                s->p++;
                continue;
            }
            if (*s->p != close)
                goto fail;
            s->p++;
            s->depth--;
            return j;
        }
    }
    if (c == '"') {
        j->type = J_STR;
        if (!(j->str = parse_string(s)))
            goto fail;
        return j;
    }
    if (!strncmp(s->p, "true", 4) || !strncmp(s->p, "false", 5)) {
        j->type = J_BOOL;
        j->num = c == 't';
        s->p += c == 't' ? 4 : 5;
        return j;
    }
    if (!strncmp(s->p, "null", 4)) {
        s->p += 4;
        return j;
    }
    if (c == '-' || isdigit((unsigned char)c)) {
        size_t n = strspn(s->p, "+-0123456789.eE");
        Buf b = {0};
        buf_add(&b, s->p, n);
        j->type = J_NUM;
        j->str = b.p;
        j->num = strtod(b.p, NULL);
        s->p += n;
        return j;
    }
fail:
    json_free(j);
    return NULL;
}

Json *json_parse(const char *text)
{
    if (!text)
        return NULL;
    Parser s = {text, 0};
    return parse_value(&s);
}

void json_free(Json *j)
{
    while (j) {
        Json *next = j->next;
        json_free(j->child);
        free(j->str);
        free(j->key);
        free(j);
        j = next;
    }
}

Json *json_get(const Json *obj, const char *key)
{
    if (!obj || obj->type != J_OBJ)
        return NULL;
    for (Json *c = obj->child; c; c = c->next)
        if (!strcmp(c->key, key))
            return c;
    return NULL;
}

const char *json_str(const Json *j, const char *def)
{
    return j && j->type == J_STR ? j->str : def;
}

double json_num(const Json *j, double def)
{
    return j && (j->type == J_NUM || j->type == J_BOOL) ? j->num : def;
}

Json *json_next_line(Buf *b, const char *key)
{
    char *nl;
    while (b->len && (nl = memchr(b->p, '\n', b->len))) {
        size_t k = (size_t)(nl - b->p) + 1;
        *nl = 0;
        Json *j = json_parse(b->p);
        buf_consume(b, k);
        if (json_get(j, key))
            return j;
        json_free(j);
    }
    return NULL;
}
