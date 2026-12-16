/* Memory helpers, a growable byte buffer and a small JSON parser. */
#ifndef UTIL_H
#define UTIL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void *xrealloc(void *p, size_t n);
void *xcalloc(size_t n, size_t size);
char *xstrdup(const char *s); /* NULL is treated as "" */
int64_t now_ms(void);         /* monotonic clock */
int clampi(int v, int lo, int hi); /* lo wins if hi < lo */
void human(double bytes, bool binary, char *out, size_t n); /* "1.2GiB", "1.3GB" */

/* p is always NUL-terminated once anything has been added. */
typedef struct {
    char *p;
    size_t len, cap;
} Buf;

void buf_add(Buf *b, const void *data, size_t n);
void buf_str(Buf *b, const char *s);
void buf_fmt(Buf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void buf_uri(Buf *b, const char *s);  /* percent-encoded path component */
void buf_json(Buf *b, const char *s); /* quoted JSON string */
void buf_consume(Buf *b, size_t n);   /* drop n bytes from the front */
void buf_reset(Buf *b);
void buf_free(Buf *b);

typedef enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } JType;

typedef struct Json {
    JType type;
    double num;         /* J_NUM, J_BOOL */
    char *str;          /* J_STR: decoded text, J_NUM: original text */
    char *key;          /* set when the parent is an object */
    struct Json *child; /* first element of an array or object */
    struct Json *next;
} Json;

/* text must be NUL-terminated. Returns NULL on malformed input. */
Json *json_parse(const char *text);
void json_free(Json *j);

/* Cut the next complete line off a stream of JSON objects and parse it. Lines
 * without the given key are skipped. Returns NULL when no line is left. */
Json *json_next_line(Buf *stream, const char *key);

/* These accept NULL and wrong types, so lookups can be chained. */
Json *json_get(const Json *obj, const char *key);
const char *json_str(const Json *j, const char *def);
double json_num(const Json *j, double def);

#endif
