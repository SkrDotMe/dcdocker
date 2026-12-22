/* dcdocker - a small Docker terminal UI that needs nothing but libc.
 *
 * One thread, one poll() loop. Everything the daemon sends arrives through
 * callbacks from docker.c, and the screen is redrawn when something changed. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "dckit.h"
#include "docker.h"
#include "term.h"
#include "usage.h"
#include "util.h"

#define VERSION "0.1.0"
#define LOG_TAIL "1000"
#define MAX_LINES 10000
#define MAX_LINE_LEN 16384
#define HISTORY 512

/* ---- state ---- */

enum { P_PROJ, P_CONT, P_IMG, P_VOL, P_NET, NP };
enum { T_LOGS, T_STATS, T_ENV, T_CONFIG, T_TOP }; /* container tabs */

static const char *const tab_names[NP][6] = {
    {"Containers"}, {"Logs", "Stats", "Env", "Config", "Top"}, {"Config", "History"},
    {"Config"}, {"Config"},
};
static const char *const list_paths[NP] = {
    NULL, "/containers/json?all=1", "/images/json", "/volumes", "/networks",
};

typedef struct {
    char *id;      /* what the API wants */
    char *name;
    char *state;   /* containers: raw state; others: "" */
    char *status;  /* containers: "Up 3 minutes (healthy)" */
    char *info;    /* dim text after the name */
    char *project; /* Compose project or "" */
} Item;

typedef struct {
    const char *title;
    Item *v;
    int n;
    int *vis; /* indexes into v that pass the filter */
    int nvis, sel, top;
    char filter[64];
    bool loading;
    bool stale;      /* changed while it was being loaded */
    int64_t due;     /* when to load it again */
    int64_t sent;    /* when the latest request was sent */
    int x, y, w, h; /* as last drawn, for the mouse */
} Panel;

static Panel panels[NP] = {
    {.title = "Projects"}, {.title = "Containers"}, {.title = "Images"},
    {.title = "Volumes"}, {.title = "Networks"},
};
static int cur = P_CONT;
static bool in_main;      /* the right-hand side has the focus */
static bool hide_stopped;
static int tab_sel[NP];

typedef struct {
    char *s;
    int rows, width; /* cached height when wrapped to width */
} Line;

typedef struct {
    double cpu, mem;
} Sample;

/* What the right-hand side shows. */
static struct {
    int kind, tab;
    char *id, *state;
    Line *line;
    int n, cap;
    int scroll, total, page; /* in screen rows */
    bool follow;
    Req *req;
    bool ended, ok;   /* the request finished / it was successful */
    bool retry;       /* a stream that may be reopened without a state change */
    int64_t end_time;
    bool tty;
    Buf part[2];      /* unfinished line for stdout and stderr */
    bool cr[2];
    unsigned char fh[8]; /* log frame header being read */
    unsigned fhn, fleft;
    int fstream;
    Buf sbuf;         /* unfinished stats object */
    Sample hist[HISTORY];
    int nhist;
    CpuPrev prev;
    char stat[6][128];
} M;

static int64_t main_due;   /* when to load the new selection, 0 = never */
static Req *events;        /* the event stream of the daemon */
static bool events_live;   /* it is open, so changes are noticed without polling */
static int64_t events_due; /* when to try to open it again */
static Buf events_buf;
static bool dirty = true;
static bool quit;

static char msg[256];
static bool msg_err;
static int64_t msg_until;

enum { MODE_NORMAL, MODE_CONFIRM, MODE_FILTER, MODE_HELP, MODE_THEME };
static int mode;

enum { V_START, V_STOP, V_RESTART, V_PAUSE, V_UNPAUSE, V_KILL, V_REMOVE, V_PRUNE };
static const char *const verb_names[] = {
    "start", "stop", "restart", "pause", "unpause", "kill", "remove", "prune",
};

/* The action waiting for y/n. It has its own copies, because the lists can be
 * replaced while the question is on the screen. */
static struct {
    int panel, verb;
    char *id, *name;
    bool force;
    char text[256];
} pending;

static struct dk_config shared; /* settings of all dc programs */
static int theme, theme_was, color_bits;

static const char *sock;
static char version[64];
static double api_version;
static int sig_pipe[2];

static const Style S_NORMAL = {0}, S_DIM = {.attr = A_DIM}, S_BOLD = {.attr = A_BOLD},
                   S_FOCUS = {.fg = C_FOCUS, .attr = A_BOLD}, S_RED = {.fg = COL(1)},
                   S_GREEN = {.fg = COL(2)}, S_YELLOW = {.fg = COL(3)},
                   S_CYAN = {.fg = COL(6)};

static void __attribute__((format(printf, 2, 3))) message(bool err, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    msg_err = err;
    msg_until = now_ms() + (err ? 8000 : 4000);
    dirty = true;
}

/* ---- right-hand side: lines ---- */

static void line_push(const char *s)
{
    if (M.n >= MAX_LINES) {
        int drop = MAX_LINES / 10, rows = 0;
        for (int i = 0; i < drop; i++) {
            rows += M.line[i].rows;
            free(M.line[i].s);
        }
        memmove(M.line, M.line + drop, (size_t)(M.n - drop) * sizeof *M.line);
        M.n -= drop;
        M.scroll = M.scroll > rows ? M.scroll - rows : 0;
    }
    if (M.n >= M.cap) {
        M.cap = M.cap ? M.cap * 2 : 256;
        M.line = xrealloc(M.line, (size_t)M.cap * sizeof *M.line);
    }
    M.line[M.n++] = (Line){xstrdup(s), 0, 0};
    dirty = true;
}

static void __attribute__((format(printf, 1, 2))) line_fmt(const char *fmt, ...)
{
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    line_push(b);
}

static void lines_clear(void)
{
    for (int i = 0; i < M.n; i++)
        free(M.line[i].s);
    M.n = 0;
    dirty = true;
}

/* ---- right-hand side: logs ---- */

static void log_text(int stream, const char *p, size_t n)
{
    Buf *b = &M.part[stream];
    while (n) {
        if (M.cr[stream]) { /* "\r\n" ends the line, a lone "\r" restarts it */
            M.cr[stream] = false;
            if (*p != '\n')
                buf_reset(b);
        }
        size_t k = 0;
        while (k < n && p[k] != '\n' && p[k] != '\r' && p[k])
            k++;
        buf_add(b, p, k);
        bool nl = k < n && p[k] == '\n';
        if (nl || b->len > MAX_LINE_LEN) {
            line_push(b->p);
            buf_reset(b);
        }
        if (k < n && p[k] == '\r')
            M.cr[stream] = true;
        k += k < n;
        p += k;
        n -= k;
    }
    dirty = true;
}

/* Without a TTY every piece of output has an 8-byte header: the stream number,
 * three zero bytes and the length in big-endian order. */
static void on_log_data(Req *r, const char *p, size_t n)
{
    (void)r;
    if (M.tty) {
        log_text(0, p, n);
        return;
    }
    while (n) {
        if (M.fleft) {
            size_t k = M.fleft < n ? M.fleft : n;
            log_text(M.fstream, p, k);
            M.fleft -= (unsigned)k;
            p += k;
            n -= k;
            continue;
        }
        M.fh[M.fhn++] = (unsigned char)*p++;
        n--;
        if (M.fhn == 8) {
            M.fhn = 0;
            M.fstream = M.fh[0] == 2;
            M.fleft = (unsigned)M.fh[4] << 24 | (unsigned)M.fh[5] << 16 |
                      (unsigned)M.fh[6] << 8 | M.fh[7];
        }
    }
}

/* ---- right-hand side: stats ---- */

static void stats_sample(const Json *j)
{
    Reading v = stats_read(j, &M.prev);
    double rx = 0, tx = 0, rd = 0, wr = 0;
    const Json *nets = json_get(j, "networks");
    for (const Json *c = nets ? nets->child : NULL; c; c = c->next) {
        rx += json_num(json_get(c, "rx_bytes"), 0);
        tx += json_num(json_get(c, "tx_bytes"), 0);
    }
    const Json *io = json_get(json_get(j, "blkio_stats"), "io_service_bytes_recursive");
    for (const Json *c = io ? io->child : NULL; c; c = c->next) {
        const char *op = json_str(json_get(c, "op"), "");
        double bytes = json_num(json_get(c, "value"), 0);
        if (*op == 'r' || *op == 'R')
            rd += bytes;
        else if (*op == 'w' || *op == 'W')
            wr += bytes;
    }

    char a[32], b[32];
    if (v.have_cpu)
        snprintf(M.stat[0], sizeof *M.stat, "%.2f%%  (%.0f CPUs)", v.cpu, v.ncpu);
    else
        snprintf(M.stat[0], sizeof *M.stat, "measuring...");
    human(v.mem, true, a, sizeof a);
    human(v.limit, true, b, sizeof b);
    snprintf(M.stat[1], sizeof *M.stat, "%s / %s  (%.1f%%)", a, b,
             v.limit > 0 ? v.mem / v.limit * 100 : 0);
    human(rx, false, a, sizeof a);
    human(tx, false, b, sizeof b);
    snprintf(M.stat[2], sizeof *M.stat, "%s in / %s out", a, b);
    human(rd, false, a, sizeof a);
    human(wr, false, b, sizeof b);
    snprintf(M.stat[3], sizeof *M.stat, "%s read / %s written", a, b);
    snprintf(M.stat[4], sizeof *M.stat, "%.0f",
             json_num(json_get(json_get(j, "pids_stats"), "current"), 0));

    if (v.have_cpu) {
        if (M.nhist == HISTORY)
            memmove(M.hist, M.hist + 1, --M.nhist * sizeof *M.hist);
        M.hist[M.nhist++] = (Sample){v.cpu, v.mem};
    }
    dirty = true;
}

static void on_stats_data(Req *r, const char *p, size_t n)
{
    (void)r;
    buf_add(&M.sbuf, p, n);
    Json *j;
    while ((j = json_next_line(&M.sbuf, "cpu_stats"))) {
        stats_sample(j);
        json_free(j);
    }
}

/* ---- right-hand side: structured data ---- */

/* Print JSON in a YAML-like layout, with coloured keys. */
static void print_json(const Json *j, int depth)
{
    for (const Json *c = j->child; c; c = c->next) {
        Buf b = {0};
        buf_fmt(&b, "%*s", depth * 2, "");
        if (c->key)
            buf_fmt(&b, "\x1b[36m%s:\x1b[0m ", c->key);
        else
            buf_str(&b, "- ");
        if ((c->type == J_OBJ || c->type == J_ARR) && c->child) {
            line_push(b.p);
            print_json(c, depth + 1);
        } else {
            if (c->type == J_OBJ || c->type == J_ARR)
                buf_str(&b, c->type == J_OBJ ? "{}" : "[]");
            else if (c->type == J_BOOL)
                buf_str(&b, c->num != 0 ? "\x1b[33mtrue" : "\x1b[33mfalse");
            else if (c->type == J_NULL)
                buf_str(&b, "\x1b[2mnull");
            else if (c->type == J_NUM)
                buf_fmt(&b, "\x1b[33m%s", c->str);
            else
                for (const char *s = *c->str ? c->str : "\"\""; *s; s++) {
                    if (*s == '\n')
                        buf_str(&b, "\\n");
                    else
                        buf_add(&b, s, 1);
                }
            line_push(b.p);
        }
        buf_free(&b);
    }
}

static void print_env(const Json *inspect)
{
    const Json *env = json_get(json_get(inspect, "Config"), "Env");
    if (!env || !env->child) {
        line_push("No environment variables.");
        return;
    }
    for (const Json *c = env->child; c; c = c->next) {
        const char *s = json_str(c, ""), *eq = strchr(s, '=');
        int k = eq ? (int)(eq - s) : (int)strlen(s);
        Buf b = {0};
        buf_fmt(&b, "\x1b[36m%.*s\x1b[0m%s", k, s, eq ? eq : "");
        line_push(b.p);
        buf_free(&b);
    }
}

static void print_top(const Json *j)
{
    enum { MAXCOL = 32 };
    int w[MAXCOL] = {0};
    const Json *titles = json_get(j, "Titles"), *procs = json_get(j, "Processes");
    const Json *rows = procs ? procs->child : NULL;
    for (const Json *r = titles; r; r = r == titles ? rows : r->next) {
        int i = 0;
        for (const Json *c = r->child; c && i < MAXCOL; c = c->next, i++) {
            int k = text_width(json_str(c, ""));
            if (k > w[i])
                w[i] = k;
        }
    }
    for (const Json *r = titles; r; r = r == titles ? rows : r->next) {
        Buf b = {0};
        int i = 0;
        buf_str(&b, r == titles ? "\x1b[1m" : "");
        for (const Json *c = r->child; c && i < MAXCOL; c = c->next, i++) {
            const char *s = json_str(c, "");
            buf_str(&b, s);
            if (c->next)
                buf_fmt(&b, "%*s", w[i] - text_width(s) + 2, "");
        }
        line_push(b.p);
        buf_free(&b);
    }
}

static void print_history(const Json *j)
{
    for (const Json *c = j->child; c; c = c->next) {
        char size[32];
        human(json_num(json_get(c, "Size"), 0), false, size, sizeof size);
        Buf b = {0};
        buf_fmt(&b, "\x1b[33m%8s\x1b[0m  ", size);
        for (const char *s = json_str(json_get(c, "CreatedBy"), ""); *s; s++)
            buf_add(&b, *s == '\n' || *s == '\t' ? " " : s, 1);
        line_push(b.p);
        buf_free(&b);
    }
}

/* ---- right-hand side: loading ---- */

static Item *cur_item(void)
{
    Panel *p = &panels[cur];
    return p->nvis ? &p->v[p->vis[p->sel]] : NULL;
}

static void main_ended(Req *r)
{
    char e[256];
    M.req = NULL;
    M.ended = true;
    M.end_time = now_ms();
    M.ok = !r->err[0] && r->status >= 200 && r->status < 300;
    M.retry = M.ok || r->err[0]; /* not when the daemon itself said no */
    if (!M.ok) {
        req_error(r, e, sizeof e);
        line_fmt("\x1b[31m%s\x1b[0m", e);
    }
    dirty = true;
}

static void on_text_done(Req *r)
{
    main_ended(r);
    if (!M.ok)
        return;
    Json *j = json_parse(r->body.p);
    lines_clear();
    if (!j)
        line_push("\x1b[31mThe daemon sent something that is not JSON.\x1b[0m");
    else if (M.kind == P_CONT && M.tab == T_ENV)
        print_env(j);
    else if (M.kind == P_CONT && M.tab == T_TOP)
        print_top(j);
    else if (M.kind == P_IMG && M.tab == 1)
        print_history(j);
    else
        print_json(j, 0);
    json_free(j);
}

/* The log format depends on Config.Tty, so the container is inspected first. */
static void on_log_inspect(Req *r)
{
    if (r->err[0] || r->status != 200) {
        main_ended(r);
        return;
    }
    Json *j = json_parse(r->body.p);
    M.tty = json_num(json_get(json_get(j, "Config"), "Tty"), 0) != 0;
    json_free(j);
    Buf b = {0};
    buf_str(&b, "/containers/");
    buf_uri(&b, M.id);
    buf_str(&b, "/logs?follow=1&stdout=1&stderr=1&tail=" LOG_TAIL);
    M.req = req_new("GET", b.p, NULL, on_log_data, main_ended);
    buf_free(&b);
}

static void main_close(void)
{
    req_cancel(M.req);
    M.req = NULL;
    main_due = 0;
}

static bool is_running(const char *state)
{
    return !strcmp(state, "running") || !strcmp(state, "paused");
}

static void print_project(const char *name)
{
    Panel *p = &panels[P_CONT];
    lines_clear();
    for (int i = 0; i < p->n; i++) {
        Item *it = &p->v[i];
        if (strcmp(it->project, name))
            continue;
        line_fmt("\x1b[%sm%-11s\x1b[0m %s  \x1b[2m%s  %s\x1b[0m",
                 is_running(it->state) ? "32" : "31", it->state, it->name, it->status, it->info);
    }
}

static void main_request(void)
{
    static const char *const sub[NP][6] = {
        {0}, {0, "/stats?stream=1", "/json", "/json", "/top"}, {"/json", "/history"}, {""}, {""},
    };
    static const char *const base[NP] = {
        0, "/containers/", "/images/", "/volumes/", "/networks/",
    };
    Buf b = {0};
    buf_str(&b, base[M.kind]);
    buf_uri(&b, M.id);
    M.ended = false;
    if (M.kind == P_CONT && M.tab == T_LOGS) {
        buf_str(&b, "/json");
        M.req = req_new("GET", b.p, NULL, NULL, on_log_inspect);
    } else {
        bool stats = M.kind == P_CONT && M.tab == T_STATS;
        buf_str(&b, sub[M.kind][M.tab]);
        M.req = req_new("GET", b.p, NULL, stats ? on_stats_data : NULL,
                        stats ? main_ended : on_text_done);
    }
    buf_free(&b);
}

/* Show the current selection from scratch. */
static void main_open(void)
{
    main_close();
    lines_clear();
    M.kind = cur;
    M.tab = tab_sel[cur];
    M.scroll = 0;
    M.follow = cur == P_CONT && M.tab == T_LOGS;
    M.tty = M.cr[0] = M.cr[1] = false;
    M.fhn = M.fleft = 0;
    M.nhist = 0;
    M.prev = (CpuPrev){0};
    memset(M.stat, 0, sizeof M.stat);
    buf_reset(&M.part[0]);
    buf_reset(&M.part[1]);
    buf_reset(&M.sbuf);
    free(M.id);
    free(M.state);
    M.id = M.state = NULL;
    M.ended = true;
    M.ok = M.retry = false;
    M.end_time = now_ms();

    Item *it = cur_item();
    if (!it)
        return;
    M.id = xstrdup(it->id);
    M.state = xstrdup(it->state);
    if (M.kind == P_PROJ)
        print_project(it->id);
    else if (M.kind == P_CONT && (M.tab == T_STATS || M.tab == T_TOP) && !is_running(it->state))
        line_fmt("The container is not running (%s).", it->state);
    else
        main_request();
}

/* Called when the container list has been loaded: follow state changes. */
static void main_update(void)
{
    Item *it = cur_item();
    if (!it || !M.id || M.kind != cur || strcmp(M.id, it->id) || main_due)
        return;
    if (cur == P_PROJ) {
        print_project(it->id);
        return;
    }
    if (cur != P_CONT)
        return;
    bool changed = strcmp(M.state, it->state) != 0;
    if (M.tab == T_LOGS || M.tab == T_STATS) {
        /* These streams end when the container stops. Reconnect when it runs
         * again, but after an error only when something has changed. A list
         * that was requested before the end does not tell that yet. */
        if (M.ended && !strcmp(it->state, "running") && (M.retry || changed) &&
            panels[P_CONT].sent > M.end_time)
            main_open();
    } else if (changed) {
        main_open();
    }
}

/* When to load the process list again, or 0 if it is not on the screen. */
static int64_t top_due(void)
{
    Item *it = cur_item();
    bool shown = cur == P_CONT && M.kind == cur && M.tab == T_TOP && it && M.id &&
                 !strcmp(M.id, it->id) && !main_due;
    return shown && M.ended && M.ok ? M.end_time + 2000 : 0;
}

/* ---- lists ---- */

static void schedule_main(int delay)
{
    main_due = now_ms() + delay;
    dirty = true;
}

static void update_vis(Panel *p)
{
    char *keep = p->nvis ? xstrdup(p->v[p->vis[p->sel]].id) : NULL;
    p->vis = xrealloc(p->vis, (size_t)(p->n + 1) * sizeof *p->vis);
    p->nvis = 0;
    int sel = -1;
    for (int i = 0; i < p->n; i++) {
        Item *it = &p->v[i];
        if (p->filter[0] && !strcasestr(it->name, p->filter) &&
            !strcasestr(it->project, p->filter))
            continue;
        if (p == &panels[P_CONT] && hide_stopped && !is_running(it->state))
            continue;
        if (keep && !strcmp(it->id, keep))
            sel = p->nvis;
        p->vis[p->nvis++] = i;
    }
    p->sel = sel >= 0 ? sel : clampi(p->sel, 0, p->nvis - 1);
    if (p == &panels[cur] && (sel < 0) && (keep || p->nvis))
        schedule_main(0);
    free(keep);
    dirty = true;
}

static void set_items(Panel *p, Item *v, int n)
{
    /* Remember the selection across the swap: update_vis reads it from p->v. */
    char *keep = p->nvis ? xstrdup(p->v[p->vis[p->sel]].id) : NULL;
    for (int i = 0; i < p->n; i++) {
        Item *it = &p->v[i];
        free(it->id);
        free(it->name);
        free(it->state);
        free(it->status);
        free(it->info);
        free(it->project);
    }
    free(p->v);
    p->v = v;
    p->n = n;
    int old = p->sel;
    p->nvis = 0;
    if (keep) {
        /* Point the selection at the same id before filtering. */
        for (int i = 0; i < n; i++)
            if (!strcmp(v[i].id, keep)) {
                p->vis[0] = i;
                p->nvis = 1;
                p->sel = 0;
                break;
            }
    }
    bool gone = keep && !p->nvis;
    update_vis(p);
    if (gone) {
        p->sel = clampi(old, 0, p->nvis - 1);
        if (p == &panels[cur])
            schedule_main(0);
    }
    free(keep);
}

static int cmp_item(const void *a, const void *b)
{
    const Item *x = a, *y = b;
    /* Compose projects first, then standalone containers and other items. */
    if (!*x->project != !*y->project)
        return !*x->project - !*y->project;
    int c = strcmp(x->project, y->project);
    if (!c)
        c = (x->name[0] == '<') - (y->name[0] == '<'); /* untagged images last */
    return c ? c : strcmp(x->name, y->name);
}

static char *port_list(const Json *ports)
{
    Buf b = {0};
    buf_add(&b, "", 0);
    for (const Json *c = ports ? ports->child : NULL; c; c = c->next) {
        char one[64];
        int pub = (int)json_num(json_get(c, "PublicPort"), 0);
        if (!pub)
            continue;
        snprintf(one, sizeof one, "%d>%d/%s ", pub,
                 (int)json_num(json_get(c, "PrivatePort"), 0), json_str(json_get(c, "Type"), "?"));
        if (!strstr(b.p, one)) /* the same port on IPv4 and IPv6 */
            buf_str(&b, one);
    }
    return b.p;
}

static Item *add_item(Item **v, int *n)
{
    if (*n % 64 == 0)
        *v = xrealloc(*v, (size_t)(*n + 64) * sizeof **v);
    Item *it = &(*v)[(*n)++];
    memset(it, 0, sizeof *it);
    return it;
}

static void finish_item(Item *it)
{
    char **f[] = {&it->id, &it->name, &it->state, &it->status, &it->info, &it->project};
    for (size_t i = 0; i < sizeof f / sizeof *f; i++)
        if (!*f[i])
            *f[i] = xstrdup("");
}

static void update_projects(void)
{
    Panel *c = &panels[P_CONT];
    Item *v = NULL;
    int n = 0;
    for (int i = 0; i < c->n;) { /* sorted by project */
        const char *name = c->v[i].project;
        int up = 0, total = 0;
        for (; i < c->n && !strcmp(c->v[i].project, name); i++, total++)
            up += is_running(c->v[i].state);
        if (!*name)
            continue;
        Item *it = add_item(&v, &n);
        char s[32];
        snprintf(s, sizeof s, "%d/%d running", up, total);
        it->id = xstrdup(name);
        it->name = xstrdup(name);
        it->info = xstrdup(s);
        it->state = xstrdup(up ? "running" : "exited");
        finish_item(it);
    }
    set_items(&panels[P_PROJ], v, n);
}

static int left_width(void)
{
    return clampi(term_w / 3, 20, 60);
}

/* Keep the usage panel in step with the container list. */
static void sync_usage(void)
{
    Panel *p = &panels[P_CONT];
    usage_begin();
    if (usage_wanted(term_h - 1, term_w - left_width()))
        for (int i = 0; i < p->n; i++)
            if (is_running(p->v[i].state))
                usage_add(p->v[i].id, p->v[i].name);
    usage_end();
}

/* Something changed: load the list soon, but join bursts of changes. */
static void touch(int p)
{
    Panel *l = &panels[p];
    int64_t now = now_ms(), t = now + 150;
    if (t < l->sent + 500)
        t = l->sent + 500;
    l->stale = l->loading;
    if (t < l->due)
        l->due = t;
}

/* The next load after a finished one. Events tell about changes, so it is only
 * for what they do not cover, such as the text "Up 5 minutes". Listing is
 * surprisingly heavy for the daemon, so a slow answer makes the pause longer. */
static void schedule_list(int p)
{
    Panel *l = &panels[p];
    int64_t now = now_ms();
    if (!events_live)
        l->due = now + (p == P_CONT ? 2000 : 10000);
    else if (p == P_CONT)
        l->due = now + clampi((int)(now - l->sent) * 200, 5000, 30000);
    else
        l->due = now + 60000;
    if (l->stale)
        touch(p);
}

static void on_list(Req *r)
{
    Panel *p = &panels[r->tag];
    char e[256];
    p->loading = false;
    schedule_list(r->tag);
    if (r->err[0] || r->status != 200) {
        req_error(r, e, sizeof e);
        message(true, "%s", e);
        return;
    }
    Json *root = json_parse(r->body.p);
    const Json *list = r->tag == P_VOL ? json_get(root, "Volumes") : root;
    if (!root) {
        message(true, "The daemon sent a malformed list of %s", p->title);
        return;
    }
    Item *v = NULL;
    int n = 0;
    for (const Json *c = list ? list->child : NULL; c; c = c->next) {
        const char *id = json_str(json_get(c, "Id"), "");
        if (r->tag == P_CONT) {
            const Json *names = json_get(c, "Names"), *lab = json_get(c, "Labels");
            const char *name = json_str(names ? names->child : NULL, id);
            Item *it = add_item(&v, &n);
            it->id = xstrdup(id);
            it->name = xstrdup(name + (*name == '/'));
            it->state = xstrdup(json_str(json_get(c, "State"), "?"));
            it->status = xstrdup(json_str(json_get(c, "Status"), ""));
            it->project = xstrdup(json_str(json_get(lab, "com.docker.compose.project"), ""));
            it->info = port_list(json_get(c, "Ports"));
            finish_item(it);
        } else if (r->tag == P_IMG) {
            const Json *tags = json_get(c, "RepoTags");
            const Json *t = tags ? tags->child : NULL;
            char size[32];
            human(json_num(json_get(c, "Size"), 0), false, size, sizeof size);
            do { /* one row for each tag, like "docker images" */
                const char *tag = json_str(t, "<none>:<none>");
                bool none = !strcmp(tag, "<none>:<none>");
                Item *it = add_item(&v, &n);
                it->id = xstrdup(none ? id : tag);
                if (none) {
                    char s[32];
                    snprintf(s, sizeof s, "<none> %.12s", strncmp(id, "sha256:", 7) ? id : id + 7);
                    it->name = xstrdup(s);
                } else {
                    it->name = xstrdup(tag);
                }
                it->info = xstrdup(size);
                finish_item(it);
            } while (t && (t = t->next));
        } else {
            const char *name = json_str(json_get(c, "Name"), "");
            Item *it = add_item(&v, &n);
            it->id = xstrdup(r->tag == P_VOL ? name : id);
            it->name = xstrdup(name);
            it->info = xstrdup(json_str(json_get(c, "Driver"), ""));
            finish_item(it);
        }
    }
    json_free(root);
    if (n)
        qsort(v, (size_t)n, sizeof *v, cmp_item);
    set_items(p, v, n);
    if (r->tag == P_CONT) {
        update_projects();
        main_update();
        sync_usage();
    }
}

static void refresh(int p)
{
    Panel *l = &panels[p];
    if (!list_paths[p])
        return;
    l->stale = l->loading;
    if (l->loading)
        return;
    l->loading = true;
    l->sent = now_ms();
    req_new("GET", list_paths[p], NULL, NULL, on_list)->tag = p;
}

static void refresh_all(void)
{
    for (int i = 0; i < NP; i++)
        refresh(i);
}

static void on_version(Req *r)
{
    if (r->err[0] || r->status != 200)
        return;
    Json *j = json_parse(r->body.p);
    snprintf(version, sizeof version, "%s", json_str(json_get(j, "Version"), ""));
    api_version = strtod(json_str(json_get(j, "ApiVersion"), "0"), NULL);
    json_free(j);
    dirty = true;
}

static void on_info(Req *r)
{
    if (r->err[0] || r->status != 200)
        return;
    Json *j = json_parse(r->body.p);
    usage_set_host(json_num(json_get(j, "NCPU"), 0), json_num(json_get(j, "MemTotal"), 0));
    json_free(j);
}

static void ask_daemon_info(void)
{
    req_new("GET", "/version", NULL, NULL, on_version);
    req_new("GET", "/info", NULL, NULL, on_info);
}

/* ---- events ---- */

static void on_event(Req *r, const char *p, size_t n)
{
    (void)r;
    /* Container events that do not change the list. Some are caused by health
     * checks or by this program itself, so they would come all the time. */
    static const char *const ignore[] = {
        "exec_", "top", "attach", "detach", "resize", "export", "archive-path", "extract-to-dir",
    };
    static const char *const types[NP] = {NULL, "container", "image", "volume", "network"};
    Json *j;
    buf_add(&events_buf, p, n);
    while ((j = json_next_line(&events_buf, "Type"))) {
        const char *type = json_str(json_get(j, "Type"), "");
        const char *action = json_str(json_get(j, "Action"), "");
        bool skip = !strcmp(type, "volume") ? strstr(action, "mount") != NULL
                  : !strcmp(type, "network") && strstr(action, "connect") != NULL;
        if (!strcmp(type, "container"))
            for (size_t i = 0; i < sizeof ignore / sizeof *ignore; i++)
                skip |= !strncmp(action, ignore[i], strlen(ignore[i]));
        for (int i = 0; i < NP && !skip; i++)
            if (types[i] && !strcmp(type, types[i]))
                touch(i);
        json_free(j);
    }
}

static void on_events_done(Req *r)
{
    (void)r;
    events = NULL;
    events_due = now_ms() + 2000;
    if (!version[0])
        ask_daemon_info();
}

/* Keep the stream open. While it is closed, the lists are polled instead. */
static void check_events(int64_t now)
{
    if (!events && now >= events_due) {
        buf_reset(&events_buf);
        events = req_new("GET", "/events", NULL, on_event, on_events_done);
    }
    bool live = events && events->status == 200;
    if (live == events_live)
        return;
    events_live = live;
    if (live)
        ask_daemon_info(); /* it may be a different version after a restart */
    for (int i = 0; i < NP; i++)
        touch(i); /* something may have happened while nobody was listening */
}

/* ---- actions ---- */

static void on_action(Req *r)
{
    char e[256];
    if (r->err[0] || (r->status >= 300 && r->status != 304)) {
        req_error(r, e, sizeof e);
        message(true, "%s: %s", r->label, e);
    } else {
        Json *j = json_parse(r->body.p);
        const Json *space = json_get(j, "SpaceReclaimed");
        if (space) {
            human(json_num(space, 0), false, e, sizeof e);
            message(false, "%s: done, %s freed", r->label, e);
        } else {
            message(false, "%s: done", r->label);
        }
        json_free(j);
    }
    /* Usually an event has already told about the change. This is for failed
     * actions, which often mean that the list was out of date. */
    touch(r->tag);
    touch(P_CONT);
}

static void send_action(int panel, int verb, const char *id, const char *name, bool force)
{
    static const char *const base[NP] = {
        0, "/containers/", "/images/", "/volumes/", "/networks/",
    };
    Buf path = {0}, label = {0};
    buf_str(&path, base[panel]);
    if (verb == V_PRUNE) {
        buf_str(&path, "prune");
        buf_fmt(&label, "prune %s", panels[panel].title);
    } else {
        buf_uri(&path, id);
        if (verb != V_REMOVE)
            buf_fmt(&path, "/%s", verb_names[verb]);
        else if (force)
            buf_str(&path, "?force=1");
        buf_fmt(&label, "%s %s", verb_names[verb], name);
    }
    Req *r = req_new(verb == V_REMOVE ? "DELETE" : "POST", path.p, NULL, NULL, on_action);
    r->label = label.p;
    r->tag = panel;
    message(false, "%s...", label.p);
    buf_free(&path);
}

static void run_action(int panel, int verb, const char *id, const char *name, bool force)
{
    if (panel != P_PROJ) {
        send_action(panel, verb, id, name, force);
        return;
    }
    Panel *c = &panels[P_CONT];
    for (int i = 0; i < c->n; i++)
        if (!strcmp(c->v[i].project, id))
            send_action(P_CONT, verb, c->v[i].id, c->v[i].name, false);
}

static void ask(int verb, const Item *it, bool force, const char *text)
{
    free(pending.id);
    free(pending.name);
    pending.panel = cur;
    pending.verb = verb;
    pending.id = xstrdup(it ? it->id : "");
    pending.name = xstrdup(it ? it->name : "");
    pending.force = force;
    snprintf(pending.text, sizeof pending.text, "%s", text);
    mode = MODE_CONFIRM;
    dirty = true;
}

static void action_key(int key)
{
    Item *it = cur_item();
    char t[256];
    bool cont = cur == P_CONT;
    if (key == 'b') {
        if (cur == P_PROJ)
            return;
        /* Before API 1.42 pruning volumes also removed the named ones. */
        const char *what = cont ? "all stopped containers"
                         : cur == P_IMG ? "dangling (untagged, unused) images"
                         : cur == P_NET ? "all unused networks"
                         : api_version >= 1.42 ? "unused anonymous volumes and their data"
                         : "ALL unused volumes, named ones too, and their data";
        snprintf(t, sizeof t, "Remove %s?", what);
        ask(V_PRUNE, NULL, false, t);
        return;
    }
    if (!it)
        return;
    if (key == 'd') {
        if (cur == P_PROJ)
            return;
        bool up = cont && (is_running(it->state) || !strcmp(it->state, "restarting"));
        static const char *const kind[] = {"", "container", "image", "volume", "network"};
        snprintf(t, sizeof t, "Remove %s %s?%s", kind[cur], it->name,
                 up ? " It is RUNNING and will be killed."
                 : cur == P_VOL ? " Its data will be lost." : "");
        ask(V_REMOVE, it, up, t);
        return;
    }
    if (!cont && cur != P_PROJ)
        return;
    if (key == 'K') {
        if (cont) {
            snprintf(t, sizeof t, "Kill container %s?", it->name);
            ask(V_KILL, it, false, t);
        }
        return;
    }
    if (key == 'p') {
        if (cont)
            run_action(cur, strcmp(it->state, "paused") ? V_PAUSE : V_UNPAUSE, it->id, it->name,
                       false);
        return;
    }
    run_action(cur, key == 'u' ? V_START : key == 's' ? V_STOP : V_RESTART, it->id, it->name,
               false);
}

/* ---- shell in a container ---- */

static void resize_exec(const char *eid)
{
    Buf b = {0};
    buf_fmt(&b, "/exec/%s/resize?h=%d&w=%d", eid, term_h, term_w);
    req_wait(req_new("POST", b.p, NULL, NULL, NULL), 2000);
    buf_free(&b);
}

/* Copy bytes both ways until the daemon closes the connection. Returns whether
 * the user typed anything. */
static bool shell_pump(int fd, const char *eid)
{
    Buf out = {0};
    bool eof = false, typed = false;
    static char tmp[32768];
    term_take_input(&out); /* typed ahead: meant for the shell, not for us */
    typed = out.len > 0;
    while (!quit) {
        struct pollfd f[3] = {
            {eof || out.len > 65536 ? -1 : STDIN_FILENO, POLLIN, 0},
            {sig_pipe[0], POLLIN, 0},
            {fd, (short)(out.len ? POLLIN | POLLOUT : POLLIN), 0},
        };
        if (poll(f, 3, -1) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (f[1].revents) {
            ssize_t n = read(sig_pipe[0], tmp, sizeof tmp);
            if (n > 0 && memchr(tmp, 'q', (size_t)n))
                quit = true;
            term_resize();
            resize_exec(eid);
        }
        if (f[0].revents) {
            ssize_t n = read(STDIN_FILENO, tmp, sizeof tmp);
            if (n > 0) {
                buf_add(&out, tmp, (size_t)n);
                typed = true;
            } else if (n == 0 || errno != EINTR) {
                eof = true;
                shutdown(fd, SHUT_WR);
            }
        }
        if (out.len) {
            ssize_t n = send(fd, out.p, out.len, MSG_NOSIGNAL);
            if (n > 0)
                buf_consume(&out, (size_t)n);
            else if (n < 0 && errno != EAGAIN && errno != EINTR)
                buf_reset(&out);
        }
        if (f[2].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = read(fd, tmp, sizeof tmp);
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR))
                break;
            for (ssize_t off = 0; off < n;) {
                ssize_t k = write(STDOUT_FILENO, tmp + off, (size_t)(n - off));
                if (k > 0)
                    off += k;
                else if (errno != EINTR && errno != EAGAIN)
                    break;
            }
        }
    }
    buf_free(&out);
    return typed;
}

/* Start the exec on a raw connection. Returns the fd, or -1 with err filled. */
static int shell_start(const char *eid, char *err, size_t errn)
{
    static const char body[] = "{\"Detach\":false,\"Tty\":true}";
    int fd = docker_connect(err, errn);
    if (fd < 0)
        return -1;
    Buf b = {0};
    buf_fmt(&b,
            "POST /exec/%s/start HTTP/1.1\r\nHost: docker\r\nContent-Type: application/json\r\n"
            "Connection: Upgrade\r\nUpgrade: tcp\r\nContent-Length: %zu\r\n\r\n%s",
            eid, sizeof body - 1, body);
    bool ok = send(fd, b.p, b.len, MSG_NOSIGNAL) == (ssize_t)b.len;
    buf_reset(&b);
    /* Read the header a byte at a time, so that no shell output is swallowed. */
    while (ok && (b.len < 4 || memcmp(b.p + b.len - 4, "\r\n\r\n", 4))) {
        struct pollfd p = {fd, POLLIN, 0};
        char c;
        ok = b.len < 16384 && poll(&p, 1, 10000) > 0 && read(fd, &c, 1) == 1;
        if (ok)
            buf_add(&b, &c, 1);
    }
    int status = 0;
    if (ok && b.len)
        sscanf(b.p, "HTTP/%*d.%*d %d", &status);
    buf_free(&b);
    if (status == 101 || status == 200) {
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
        return fd;
    }
    snprintf(err, errn, status ? "cannot start a shell (HTTP %d)" : "no answer from the daemon",
             status);
    close(fd);
    return -1;
}

static void run_shell(void)
{
    Item *it = cur_item();
    if (cur != P_CONT || !it)
        return;
    if (strcmp(it->state, "running")) {
        message(true, "%s is not running", it->name);
        return;
    }
    char err[256], *name = xstrdup(it->name);
    const char *term = getenv("TERM");
    Buf path = {0}, body = {0}, env = {0};
    buf_str(&path, "/containers/");
    buf_uri(&path, it->id);
    buf_str(&path, "/exec");
    buf_fmt(&env, "TERM=%s", term && *term ? term : "xterm");
    buf_fmt(&body, "{\"AttachStdin\":true,\"AttachStdout\":true,\"AttachStderr\":true,"
                   "\"Tty\":true,\"ConsoleSize\":[%d,%d],\"Env\":[", term_h, term_w);
    buf_json(&body, env.p);
    buf_str(&body, "],\"Cmd\":[\"/bin/sh\",\"-c\",\"if command -v bash >/dev/null 2>&1; "
                   "then exec bash; else exec sh; fi\"]}");
    Req *r = req_new("POST", path.p, body.p, NULL, NULL);
    req_wait(r, 10000);
    if (r->status != 201) {
        req_error(r, err, sizeof err);
        message(true, "shell in %s: %s", name, err);
    } else {
        Json *j = json_parse(r->body.p);
        const char *eid = json_str(json_get(j, "Id"), "");
        int fd = shell_start(eid, err, sizeof err);
        if (fd < 0) {
            message(true, "shell in %s: %s", name, err);
        } else {
            main_close();
            usage_pause(); /* nobody would read the streams meanwhile */
            term_suspend();
            printf("\r\n[dcdocker] shell in %s - exit with \"exit\" or Ctrl-D\r\n", name);
            fflush(stdout);
            resize_exec(eid);
            bool typed = shell_pump(fd, eid);
            close(fd);
            term_resume();

            buf_reset(&path);
            buf_fmt(&path, "/exec/%s/json", eid);
            Req *q = req_new("GET", path.p, NULL, NULL, NULL);
            req_wait(q, 2000);
            Json *res = json_parse(q->body.p);
            int code = (int)json_num(json_get(res, "ExitCode"), 0);
            json_free(res);
            /* Otherwise this can be the status of the user's last command. */
            if (!typed && (code == 126 || code == 127))
                message(true, "%s has no working /bin/sh (exit code %d)", name, code);
            schedule_main(0);
            refresh_all(); /* also reopens the streams of the usage panel */
        }
        json_free(j);
    }
    buf_free(&path);
    buf_free(&body);
    buf_free(&env);
    free(name);
}

/* ---- drawing ---- */

static void draw_panel(int idx, int x, int y, int w, int h)
{
    Panel *p = &panels[idx];
    bool focus = idx == cur && !in_main;
    Style bs = focus ? S_FOCUS : idx == cur ? (Style){.fg = C_FOCUS} : S_DIM;
    char t[160];
    p->x = x;
    p->y = y;
    p->w = w;
    p->h = h;
    int len = snprintf(t, sizeof t, " %d %s %d", idx + 1, p->title, p->nvis);
    if (p->nvis != p->n)
        len += snprintf(t + len, sizeof t - (size_t)len, "/%d", p->n);
    snprintf(t + len, sizeof t - (size_t)len, p->filter[0] ? " [%s] " : " %s", p->filter);
    if (h == 1) {
        scr_text(x, y, w, t, bs);
        return;
    }
    scr_box(x, y, w, h, bs);
    scr_text(x + 1, y, w - 2, t, bs);

    int rows = h - 2, iw = w - 2;
    if (p->sel < p->top)
        p->top = p->sel;
    if (p->sel >= p->top + rows)
        p->top = p->sel - rows + 1;
    p->top = clampi(p->top, 0, p->nvis - rows);
    for (int i = 0; i < rows && p->top + i < p->nvis; i++) {
        const Item *it = &p->v[p->vis[p->top + i]];
        bool sel = p->top + i == p->sel;
        uint32_t bg = sel && idx == cur ? (focus ? C_SEL : C_SEL2) : 0;
        Style base = {.bg = bg, .attr = sel && idx == cur ? A_BOLD : 0};
        int ry = y + 1 + i, cx = x + 1, left = iw;
        scr_fill(cx, ry, iw, 1, base);
        if (idx == P_CONT || idx == P_PROJ) {
            Style s = base;
            bool bad = strstr(it->status, "(unhealthy)") || !strcmp(it->state, "dead");
            s.fg = bad ? COL(1) : !strcmp(it->state, "running") ? COL(2)
                 : !strcmp(it->state, "exited") ? COL(1) : COL(3);
            /* filled dot: running, hollow: not running */
            scr_put(cx + 1, ry, is_running(it->state) ? 0x25CF : 0x25CB, s);
            if (bad)
                scr_put(cx + 1, ry, '!', s);
            cx += 3;
            left -= 3;
        } else {
            cx++;
            left--;
        }
        int iwid = text_width(it->info);
        if (iwid > left / 2)
            iwid = left / 2;
        scr_text(cx, ry, left - iwid - 1, it->name, base);
        Style d = base;
        if (!bg)
            d.attr |= A_DIM;
        scr_text(x + w - 1 - iwid, ry, iwid, it->info, d);
    }
    if (!p->nvis && rows > 0)
        scr_text(x + 2, y + 1, iw - 1, p->loading && !p->v ? "loading..." : "none", S_DIM);
}

static void draw_graph(int x, int y, int w, int h, const char *title, bool mem, Style st)
{
    double max = 0;
    int first = M.nhist > w ? M.nhist - w : 0;
    for (int i = first; i < M.nhist; i++) {
        double v = mem ? M.hist[i].mem : M.hist[i].cpu;
        if (v > max)
            max = v;
    }
    char top[32], t[96];
    if (mem)
        human(max, true, top, sizeof top);
    else
        snprintf(top, sizeof top, "%.2f%%", max);
    snprintf(t, sizeof t, "%s (highest %s)", title, top);
    scr_text(x, y, w, t, S_BOLD);
    h--;
    for (int i = first; i < M.nhist && h > 0; i++) {
        double v = mem ? M.hist[i].mem : M.hist[i].cpu;
        int e = max > 0 ? (int)(v / max * h * 8 + 0.5) : 0; /* eighths of a cell */
        for (int r = 0; r < h; r++) {
            int k = clampi(e - r * 8, 0, 8);
            if (k)
                scr_put(x + w - (M.nhist - i), y + h - r, 0x2580 + (uint32_t)k, st);
        }
    }
}

static void draw_stats(int x, int y, int w, int h)
{
    static const char *const names[] = {"CPU", "Memory", "Network", "Disk", "Processes"};
    if (!M.stat[0][0]) {
        scr_text(x, y, w, "Waiting for the first sample...", S_DIM);
        return;
    }
    for (int i = 0; i < 5 && i < h; i++) {
        scr_text(x, y + i, 10, names[i], S_CYAN);
        scr_text(x + 11, y + i, w - 11, M.stat[i], S_NORMAL);
    }
    int gh = (h - 7) / 2;
    if (gh >= 3) {
        draw_graph(x, y + 6, w, gh, "CPU", false, S_GREEN);
        draw_graph(x, y + 7 + gh, w, gh, "Memory", true, S_CYAN);
    }
}

static void draw_main(int x, int y, int w, int h)
{
    Style bs = in_main ? S_FOCUS : S_DIM;
    scr_box(x, y, w, h, bs);
    int cx = x + 2;
    for (int i = 0; i < 6 && tab_names[cur][i]; i++) {
        bool on = i == tab_sel[cur];
        if (i)
            cx += scr_text(cx, y, x + w - 1 - cx, " - ", bs);
        cx += scr_text(cx, y, x + w - 1 - cx, tab_names[cur][i],
                       on ? (Style){.fg = C_FOCUS, .attr = A_BOLD | A_UNDER} : S_NORMAL);
    }
    Item *it = cur_item();
    if (it && cx + 6 < x + w) {
        char t[256];
        snprintf(t, sizeof t, " %s%s%s ", it->name, *it->status ? ": " : "", it->status);
        int tw = text_width(t), room = x + w - 2 - cx - 2;
        if (tw > room)
            tw = room;
        scr_text(x + w - 2 - tw, y, tw, t, bs);
    }
    x += 1;
    y += 1;
    w -= 2;
    h -= 2;
    M.page = h;
    /* The old selection stays visible until the new one is loaded. */
    if (M.kind == P_CONT && M.tab == T_STATS && !M.n) {
        if (M.id)
            draw_stats(x + 1, y, w - 2, h);
        return;
    }

    /* Unfinished log lines, such as prompts, are shown after the others. */
    const char *tail[2];
    int nt = 0;
    for (int i = 0; i < 2; i++)
        if (M.part[i].len)
            tail[nt++] = M.part[i].p;

    M.total = 0;
    for (int i = 0; i < M.n; i++) {
        Line *l = &M.line[i];
        if (l->width != w) {
            l->rows = text_wrap(l->s, w, 0, 0, 0, 0, S_NORMAL);
            l->width = w;
        }
        M.total += l->rows;
    }
    int trows[2] = {0, 0};
    for (int i = 0; i < nt; i++)
        M.total += trows[i] = text_wrap(tail[i], w, 0, 0, 0, 0, S_NORMAL);
    int max = M.total > h ? M.total - h : 0;
    M.scroll = M.follow ? max : clampi(M.scroll, 0, max);

    int row = 0; /* position of the line in the whole text */
    for (int i = 0; i < M.n + nt && row < M.scroll + h; i++) {
        const char *s = i < M.n ? M.line[i].s : tail[i - M.n];
        int rows = i < M.n ? M.line[i].rows : trows[i - M.n];
        if (row + rows > M.scroll) {
            int skip = M.scroll > row ? M.scroll - row : 0, at = row + skip - M.scroll;
            text_wrap(s, w, x, y + at, skip, h - at, S_NORMAL);
        }
        row += rows;
    }
    if (!M.total && M.id && !main_due) {
        bool logs = M.kind == P_CONT && M.tab == T_LOGS;
        scr_text(x + 1, y, w - 2, logs ? "No output yet." : "Loading...", S_DIM);
    }
    if (M.total > h) {
        char t[48];
        int n = snprintf(t, sizeof t, " %d%%%s ", max ? (int)(100.0 * M.scroll / max) : 100,
                         M.follow ? " following" : "");
        scr_text(x + w - n - 1, y + h, n, t, bs);
    }
}

static const char *const help[] = {
    "Up/Down, k/j     select, or scroll when the right side has the focus",
    "Left/Right, h/l  previous/next panel (also Tab, Shift-Tab, 1-5)",
    "Enter / Esc      move to the right side / back",
    "[ and ]          previous/next tab on the right side",
    "PgUp/PgDn        scroll the right side (also Ctrl-U, Ctrl-D, wheel)",
    "g / G            go to the start / end (logs follow at the end)",
    "/                filter the list, Esc clears the filter",
    "",
    "u s r            start, stop, restart container or whole project",
    "p / K            pause or unpause / kill container",
    "E                open a shell in the container",
    "d                remove the selected item (asks first)",
    "b                prune: remove everything unused (asks first)",
    "e                hide or show stopped containers",
    "m                usage panel: by CPU, by memory, hidden",
    "t                choose a colour theme",
    "R                refresh now",
    "?, F1            this help",
    "q, Ctrl-C        quit",
};

static void draw_popup(const char *title, const char *const *lines, int n, Style st)
{
    int w = text_width(title) + 4;
    for (int i = 0; i < n; i++)
        if (text_width(lines[i]) + 4 > w)
            w = text_width(lines[i]) + 4;
    w = clampi(w, 10, term_w - 2);
    int rows = 0;
    for (int i = 0; i < n; i++)
        rows += text_wrap(lines[i], w - 4, 0, 0, 0, 0, S_NORMAL);
    int h = clampi(rows + 2, 3, term_h);
    int x = (term_w - w) / 2, y = (term_h - h) / 2;
    scr_fill(x, y, w, h, S_NORMAL);
    scr_box(x, y, w, h, st);
    scr_text(x + 2, y, w - 4, title, st);
    for (int i = 0, r = 0; i < n && r < h - 2; i++)
        r += text_wrap(lines[i], w - 4, x + 2, y + 1 + r, 0, h - 2 - r, S_NORMAL);
}

static void draw_status(int y)
{
    char t[512];
    if (mode == MODE_FILTER) {
        int n = scr_text(0, y, term_w, " Filter: ", S_FOCUS);
        n += scr_text(n, y, term_w - n, panels[cur].filter, S_BOLD);
        scr_put(n, y, ' ', (Style){.attr = A_REV});
        scr_text(n + 2, y, term_w - n - 2, "Enter: keep  Esc: clear", S_DIM);
        return;
    }
    if (mode == MODE_THEME) {
        int n = scr_text(0, y, term_w, " Theme: ", S_FOCUS);
        n += scr_text(n, y, term_w - n, dk_theme_get(theme)->name, S_BOLD);
        scr_text(n + 2, y, term_w - n - 2, "arrows: choose  Enter: keep  Esc: cancel", S_DIM);
        return;
    }
    int right = snprintf(t, sizeof t, "%s%s  dcdocker " VERSION " ", version[0] ? "Docker " : "",
                         version);
    if (msg[0]) {
        scr_text(1, y, term_w - 1, msg, msg_err ? S_RED : S_YELLOW);
        return;
    }
    if (right < term_w / 2)
        scr_text(term_w - right, y, right, t, S_DIM);
    else
        right = 0;
    static const char *const keys[NP] = {
        "u start  s stop  r restart", "u start  s stop  r restart  p pause  E shell  d remove",
        "d remove  b prune", "d remove  b prune", "d remove  b prune",
    };
    snprintf(t, sizeof t, "? help  q quit  / filter  [ ] tab  %s", keys[cur]);
    scr_text(1, y, term_w - right - 2, t, S_DIM);
}

static void draw(void)
{
    scr_clear();
    if (term_w < 40 || term_h < 10) {
        scr_text(0, 0, term_w, "The window is too small", S_RED);
        scr_flush();
        return;
    }
    int lw = left_width(), avail = term_h - 1, h[NP], used = 0;
    if (avail >= 22) {
        /* Projects take what they need, containers get a double share. */
        h[P_PROJ] = clampi(panels[P_PROJ].nvis + 2, 3, 6);
        int rest = avail - h[P_PROJ], share = rest / 5;
        h[P_IMG] = h[P_VOL] = h[P_NET] = share;
        h[P_CONT] = rest - 3 * share;
    } else {
        for (int i = 0; i < NP; i++)
            h[i] = i == cur ? avail - (NP - 1) : 1;
    }
    for (int i = 0; i < NP; i++) {
        draw_panel(i, 0, used, lw, h[i]);
        used += h[i];
    }
    int uh = usage_height(avail, term_w - lw);
    draw_main(lw, 0, term_w - lw, avail - uh);
    if (uh) {
        const Item *it = cur == P_CONT ? cur_item() : NULL;
        usage_draw(lw, avail - uh, term_w - lw, uh, it ? it->id : NULL);
    }
    draw_status(term_h - 1);
    if (mode == MODE_CONFIRM) {
        const char *l[] = {pending.text, "", "y: yes   any other key: no"};
        draw_popup(" Confirm ", l, 3, S_RED);
    } else if (mode == MODE_HELP) {
        draw_popup(" Keys ", help, sizeof help / sizeof *help, S_FOCUS);
    }
    scr_flush();
}

/* ---- input ---- */

static void select_row(int to)
{
    Panel *p = &panels[cur];
    to = clampi(to, 0, p->nvis - 1);
    if (to == p->sel)
        return;
    p->sel = to;
    schedule_main(80); /* do not load every row that is only passed by */
}

static void select_panel(int to)
{
    in_main = false;
    dirty = true;
    if (to == cur)
        return;
    cur = to;
    schedule_main(0);
}

static void scroll_to(int to)
{
    int max = M.total > M.page ? M.total - M.page : 0;
    M.scroll = clampi(to, 0, max);
    M.follow = M.scroll == max && M.kind == P_CONT && M.tab == T_LOGS;
    dirty = true;
}

static void select_tab(int d)
{
    int n = 0;
    while (n < 6 && tab_names[cur][n])
        n++;
    tab_sel[cur] = (tab_sel[cur] + d + n) % n;
    schedule_main(0);
}

static void set_filter(const char *s)
{
    Panel *p = &panels[cur];
    snprintf(p->filter, sizeof p->filter, "%s", s);
    update_vis(p);
}

/* Select a container by id, also when a filter hides it now. */
static void select_container(const char *id)
{
    Panel *p = &panels[P_CONT];
    select_panel(P_CONT);
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < p->nvis; i++)
            if (!strcmp(p->v[p->vis[i]].id, id)) {
                select_row(i);
                return;
            }
        set_filter("");
    }
}

static void mouse(const Event *e)
{
    int wheel = e->key == K_WHEELUP ? -1 : e->key == K_WHEELDOWN ? 1 : 0;
    for (int i = 0; i < NP; i++) {
        Panel *p = &panels[i];
        if (e->x < p->x || e->x >= p->x + p->w || e->y < p->y || e->y >= p->y + p->h)
            continue;
        select_panel(i);
        if (wheel)
            select_row(p->sel + wheel);
        else if (e->y > p->y && e->y < p->y + p->h - 1 && p->top + e->y - p->y - 1 < p->nvis)
            select_row(p->top + e->y - p->y - 1);
        return;
    }
    if (usage_hit(e->x, e->y)) {
        const char *id = usage_id_at(e->x, e->y);
        if (id && !wheel)
            select_container(id);
        return;
    }
    if (wheel) {
        scroll_to(M.scroll + wheel * 3);
    } else if (e->y < term_h - 1) {
        in_main = true;
        dirty = true;
    }
}

static void filter_key(int k)
{
    char b[sizeof panels[0].filter];
    size_t n = strlen(strcpy(b, panels[cur].filter));
    if (k == '\r' || k == '\n') {
        mode = MODE_NORMAL;
    } else if (k == 0x1b || k == CTRL('c')) {
        mode = MODE_NORMAL;
        set_filter("");
    } else if (k == 127) {
        while (n && (b[n - 1] & 0xC0) == 0x80)
            n--;
        b[n ? n - 1 : 0] = 0;
        set_filter(b);
    } else if (k >= 0x20 && k < 0x80 && n + 1 < sizeof b) {
        /* Docker names are ASCII, so nothing else needs to be accepted. */
        b[n] = (char)k;
        b[n + 1] = 0;
        set_filter(b);
    }
    dirty = true;
}

static void show_theme(int i)
{
    theme = i;
    term_theme(dk_theme_get(i), color_bits, shared.background != 0);
    dirty = true;
}

static void theme_key(int k)
{
    int n = dk_theme_count();
    char path[4096], how[100];
    switch (k) {
    case 't': case 'j': case K_DOWN: case K_RIGHT: show_theme((theme + 1) % n); break;
    case 'T': case 'k': case K_UP: case K_LEFT: show_theme((theme + n - 1) % n); break;
    case '\r': {
        mode = MODE_NORMAL;
        dk_own_path(path, sizeof path, "dcdocker");
        bool bad = dk_save_theme(path, dk_theme_get(theme)->name, how, sizeof how);
        message(bad, "Theme %s, %s", dk_theme_get(theme)->name, how);
        break;
    }
    case 'q': case 0x1b: case CTRL('c'):
        mode = MODE_NORMAL;
        show_theme(theme_was);
        break;
    }
}

static void handle_key(const Event *e)
{
    int k = e->key;
    if (k == K_NONE)
        return;
    if (mode == MODE_FILTER) {
        filter_key(k);
        return;
    }
    if (e->pasted) /* pasted text must never trigger actions */
        return;
    if (mode == MODE_CONFIRM) {
        if (k == K_WHEELUP || k == K_WHEELDOWN)
            return;
        mode = MODE_NORMAL;
        dirty = true;
        if (k == 'y' || k == 'Y')
            run_action(pending.panel, pending.verb, pending.id, pending.name, pending.force);
        return;
    }
    if (mode == MODE_THEME) {
        theme_key(k);
        return;
    }
    if (mode == MODE_HELP) {
        mode = MODE_NORMAL;
        dirty = true;
        return;
    }
    int step = k == K_UP || k == 'k' ? -1 : k == K_DOWN || k == 'j' ? 1 : 0;
    if (step) {
        if (in_main)
            scroll_to(M.scroll + step);
        else
            select_row(panels[cur].sel + step);
        return;
    }
    switch (k) {
    case 'q': case CTRL('c'): quit = true; break;
    case K_CLICK: case K_WHEELUP: case K_WHEELDOWN: mouse(e); break;
    case K_LEFT: case 'h': case K_BTAB: select_panel((cur + NP - 1) % NP); break;
    case K_RIGHT: case 'l': case '\t': select_panel((cur + 1) % NP); break;
    case '1': case '2': case '3': case '4': case '5': select_panel(k - '1'); break;
    case '\r': in_main = true; dirty = true; break;
    case 0x1b:
        if (in_main)
            in_main = false;
        else if (panels[cur].filter[0])
            set_filter("");
        dirty = true;
        break;
    case '[': select_tab(-1); break;
    case ']': select_tab(1); break;
    case K_PGUP: case CTRL('u'): scroll_to(M.scroll - (M.page - 1)); break;
    case K_PGDN: case CTRL('d'): scroll_to(M.scroll + (M.page - 1)); break;
    case 'g': case K_HOME:
        if (in_main)
            scroll_to(0);
        else
            select_row(0);
        break;
    case 'G': case K_END:
        if (in_main)
            scroll_to(M.total);
        else
            select_row(panels[cur].nvis - 1);
        break;
    case '/': in_main = false; mode = MODE_FILTER; set_filter(""); break;
    case 't': theme_was = theme; mode = MODE_THEME; dirty = true; break;
    case '?': case K_F1: mode = MODE_HELP; dirty = true; break;
    case 'R': refresh_all(); break;
    case 'e':
        hide_stopped = !hide_stopped;
        update_vis(&panels[P_CONT]);
        message(false, "Stopped containers are %s", hide_stopped ? "hidden" : "shown");
        break;
    case 'm':
        message(false, "%s", usage_cycle());
        sync_usage();
        break;
    case 'E': run_shell(); break;
    case 'u': case 's': case 'r': case 'p': case 'K': case 'd': case 'b': action_key(k); break;
    }
}

/* ---- main ---- */

static void on_signal(int s)
{
    int e = errno;
    char c = s == SIGWINCH ? 'w' : 'q';
    if (write(sig_pipe[1], &c, 1) < 0) {
        /* the pipe is full, so the main loop is going to wake up anyway */
    }
    errno = e;
}

/* The names of the themes, in lines of at most 78 columns. */
static void theme_names(FILE *f)
{
    int col = 0;
    for (int i = 0; i < dk_theme_count(); i++) {
        const char *name = dk_theme_get(i)->name;
        int n = (int)strlen(name) + 2;
        if (col + n > 76)
            col = 0;
        fprintf(f, "%s%s%s", col ? " " : i ? "\n  " : "  ", name, i + 1 < dk_theme_count() ? "," : "\n");
        col += n;
    }
}

static void usage(FILE *f)
{
    fputs("usage: dcdocker [-H socket] [--theme NAME]\n\n"
          "  -H, --host PATH   Docker socket (default: $DOCKER_HOST, then\n"
          "                    /var/run/docker.sock and the rootless locations)\n"
          "      --theme NAME  colour theme, for this time\n"
          "  -v, --version     print the version\n"
          "  -h, --help        print this help\n\n"
          "Press ? inside the program for the keys, and t to choose a theme:\n", f);
    theme_names(f);
}

static void timers(int64_t now)
{
    check_events(now);
    for (int i = 0; i < NP; i++)
        if (list_paths[i] && !panels[i].loading && now >= panels[i].due)
            refresh(i);
    if (main_due && now >= main_due)
        main_open();
    int64_t top = top_due();
    if (top && now >= top)
        main_request(); /* keeps the scroll position */
    if (msg[0] && now >= msg_until) {
        msg[0] = 0;
        dirty = true;
    }
}

static void sooner(int64_t *wake, int64_t t)
{
    if (t < *wake)
        *wake = t;
}

/* When the main loop has something to do even if nothing happens. */
static int64_t next_wake(int64_t now, int64_t last_draw)
{
    int64_t wake = now + 60000;
    if (!events)
        sooner(&wake, events_due);
    for (int i = 0; i < NP; i++)
        if (list_paths[i] && !panels[i].loading)
            sooner(&wake, panels[i].due);
    if (main_due)
        sooner(&wake, main_due);
    if (top_due())
        sooner(&wake, top_due());
    if (msg[0])
        sooner(&wake, msg_until);
    if (dirty)
        sooner(&wake, last_draw + 33);
    if (term_input_pending())
        sooner(&wake, now + 30);
    return reqs_failed_pending() || wake < now ? now : wake;
}

int main(int argc, char **argv)
{
    const char *host = NULL;
    char err[256], path[4096], name[64];
    int asked = -1;
    dk_load(&shared);
    for (int i = 1; i < argc; i++) {
        if ((!strcmp(argv[i], "-H") || !strcmp(argv[i], "--host")) && i + 1 < argc) {
            host = argv[++i];
        } else if (!strcmp(argv[i], "--theme") && i + 1 < argc) {
            if ((asked = dk_theme_find(argv[++i])) < 0) {
                fprintf(stderr, "dcdocker: there is no theme called %s, see --help\n", argv[i]);
                return 2;
            }
        } else if (!strcmp(argv[i], "-v") || !strcmp(argv[i], "--version")) {
            puts("dcdocker " VERSION);
            return 0;
        } else {
            bool ok = !strcmp(argv[i], "-h") || !strcmp(argv[i], "--help");
            usage(ok ? stdout : stderr);
            return ok ? 0 : 2;
        }
    }
    if (!(sock = docker_init(host, err, sizeof err))) {
        fprintf(stderr, "dcdocker: %s\n", err);
        return 1;
    }
    int fd = docker_connect(err, sizeof err);
    if (fd < 0) {
        int e = errno;
        fprintf(stderr, "dcdocker: cannot connect to Docker: %s\n", err);
        if (e == EACCES)
            fputs("You may not use this socket. Run with sudo, or join the \"docker\" group\n"
                  "(note that its members effectively have root rights).\n", stderr);
        else
            fputs("Is the Docker daemon running? Use -H to give another socket.\n", stderr);
        return 1;
    }
    close(fd);

    if (pipe2(sig_pipe, O_CLOEXEC | O_NONBLOCK) < 0) {
        perror("dcdocker: pipe");
        return 1;
    }
    struct sigaction sa = {.sa_handler = on_signal, .sa_flags = SA_RESTART};
    sigemptyset(&sa.sa_mask);
    static const int sigs[] = {SIGWINCH, SIGTERM, SIGINT, SIGHUP};
    for (size_t i = 0; i < sizeof sigs / sizeof *sigs; i++)
        sigaction(sigs[i], &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    dk_own_path(path, sizeof path, "dcdocker");
    int own = dk_get(path, "theme", name, sizeof name) ? dk_theme_find(name) : -1;
    color_bits = dk_color_bits();
    if (color_bits && shared.color >= 0) /* NO_COLOR goes before the settings */
        color_bits = shared.color;
    term_mouse = shared.mouse != 0;
    show_theme(asked >= 0 ? asked : own >= 0 ? own : shared.theme >= 0 ? shared.theme : 0);
    if (!term_init()) {
        fputs("dcdocker: this program needs a terminal\n", stderr);
        return 1;
    }

    struct pollfd *fds = NULL;
    int cap = 0;
    int64_t last_draw = 0;
    while (!quit) {
        int64_t now = now_ms();
        timers(now);
        dirty |= usage_changed();
        if (dirty && now - last_draw >= 33) {
            dirty = false; /* at most about 30 frames a second */
            draw();
            last_draw = now;
        }
        if (cap < 16)
            fds = xrealloc(fds, (size_t)(cap = 16) * sizeof *fds);
        fds[0] = (struct pollfd){STDIN_FILENO, POLLIN, 0};
        fds[1] = (struct pollfd){sig_pipe[0], POLLIN, 0};
        int n = reqs_fill(&fds, &cap, 2);
        int got = poll(fds, (nfds_t)n, (int)(next_wake(now, last_draw) - now));
        if (got < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (fds[1].revents) {
            char c[64];
            ssize_t k = read(sig_pipe[0], c, sizeof c);
            if (k > 0 && memchr(c, 'q', (size_t)k))
                break;
            term_resize();
            sync_usage();
            dirty = true;
        }
        reqs_handle(fds, 2, n);
        if (fds[0].revents && !term_read())
            break;
        Event e;
        while (!quit && term_event(&e, !fds[0].revents))
            handle_key(&e);
        reqs_reap();
    }
    term_restore();
    free(fds);
    return 0;
}
