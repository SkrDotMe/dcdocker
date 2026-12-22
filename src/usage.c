#include "usage.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "docker.h"
#include "term.h"

typedef struct {
    char *id, *name;
    Req *req;
    Buf buf;
    CpuPrev prev;
    Reading now;
    bool any;         /* at least one sample has arrived */
    double smooth;    /* averaged CPU, for a calm sort order */
    bool seen;
} Meter;

enum { BY_CPU, BY_MEM, HIDDEN };

static Meter **meters; /* pointers, because requests refer to them */
static int nmeters, cap;
static int order;
static bool changed;
static int64_t sorted_at;
static double host_cpus, host_mem;
static int px, py, pw, ph, prows; /* as last drawn; ph is 0 if it was not */

/* ---- reading the stats API ---- */

Reading stats_read(const Json *j, CpuPrev *prev)
{
    const Json *cpu = json_get(j, "cpu_stats"), *mem = json_get(j, "memory_stats");
    const Json *usage = json_get(cpu, "cpu_usage"), *ms = json_get(mem, "stats");
    double total = json_num(json_get(usage, "total_usage"), 0);
    double sys = json_num(json_get(cpu, "system_cpu_usage"), 0);
    Reading r = {.ncpu = json_num(json_get(cpu, "online_cpus"), 0)};
    if (r.ncpu <= 0) { /* old daemons */
        const Json *per = json_get(usage, "percpu_usage");
        for (const Json *c = per ? per->child : NULL; c; c = c->next)
            r.ncpu++;
    }
    if (r.ncpu <= 0)
        r.ncpu = 1;
    r.have_cpu = prev->system > 0 && sys > prev->system;
    if (r.have_cpu && total >= prev->total)
        r.cpu = (total - prev->total) / (sys - prev->system) * r.ncpu * 100;
    prev->total = total;
    prev->system = sys;

    /* Like "docker stats", leave the reclaimable page cache out. */
    r.mem = json_num(json_get(mem, "usage"), 0);
    r.limit = json_num(json_get(mem, "limit"), 0);
    double cache = json_num(json_get(ms, "total_inactive_file"),
                            json_num(json_get(ms, "inactive_file"), 0));
    if (cache < r.mem)
        r.mem -= cache;
    return r;
}

/* ---- meters ---- */

static void sort(void);

static void on_data(Req *r, const char *p, size_t n)
{
    Meter *m = r->ctx;
    Json *j;
    bool first = !m->now.have_cpu;
    buf_add(&m->buf, p, n);
    while ((j = json_next_line(&m->buf, "cpu_stats"))) {
        Reading v = stats_read(j, &m->prev);
        json_free(j);
        if (!v.have_cpu) { /* first sample of a stream: keep the old value */
            v.cpu = m->now.cpu;
            v.have_cpu = m->now.have_cpu;
        } else {
            m->smooth = m->now.have_cpu ? m->smooth * 0.7 + v.cpu * 0.3 : v.cpu;
        }
        m->now = v;
        m->any = true;
        changed = true;
    }
    /* Not at every sample, or the rows would jump around too much. */
    if ((first && m->now.have_cpu) || now_ms() - sorted_at >= 2000)
        sort();
}

static void on_done(Req *r)
{
    ((Meter *)r->ctx)->req = NULL; /* usage_end reopens it if needed */
}

static void meter_open(Meter *m)
{
    Buf path = {0};
    buf_str(&path, "/containers/");
    buf_uri(&path, m->id);
    buf_str(&path, "/stats?stream=1");
    buf_reset(&m->buf);
    m->prev = (CpuPrev){0};
    m->req = req_new("GET", path.p, NULL, on_data, on_done);
    m->req->ctx = m;
    buf_free(&path);
}

static void meter_free(Meter *m)
{
    req_cancel(m->req);
    buf_free(&m->buf);
    free(m->id);
    free(m->name);
    free(m);
}

void usage_set_host(double ncpu, double mem)
{
    host_cpus = ncpu;
    host_mem = mem;
    changed = true;
}

void usage_begin(void)
{
    for (int i = 0; i < nmeters; i++)
        meters[i]->seen = false;
}

void usage_add(const char *id, const char *name)
{
    for (int i = 0; i < nmeters; i++) {
        Meter *m = meters[i];
        if (strcmp(m->id, id))
            continue;
        m->seen = true;
        if (strcmp(m->name, name)) { /* docker rename */
            free(m->name);
            m->name = xstrdup(name);
        }
        return;
    }
    if (nmeters == cap) {
        cap = cap ? cap * 2 : 16;
        meters = xrealloc(meters, (size_t)cap * sizeof *meters);
    }
    Meter *m = xcalloc(1, sizeof *m);
    m->id = xstrdup(id);
    m->name = xstrdup(name);
    m->seen = true;
    meters[nmeters++] = m;
}

/* Rounded, so that idle containers do not keep changing places. */
static int rank(const Meter *m, bool mem)
{
    return (int)(mem ? m->now.mem / (1 << 20) : m->smooth * 2);
}

static int cmp(const void *pa, const void *pb)
{
    const Meter *a = *(Meter *const *)pa, *b = *(Meter *const *)pb;
    bool mem = order == BY_MEM;
    int d = rank(b, mem) - rank(a, mem);
    if (!d)
        d = rank(b, !mem) - rank(a, !mem);
    return d ? d : strcmp(a->name, b->name);
}

static void sort(void)
{
    if (nmeters)
        qsort(meters, (size_t)nmeters, sizeof *meters, cmp);
    sorted_at = now_ms();
    changed = true;
}

void usage_end(void)
{
    int n = 0;
    for (int i = 0; i < nmeters; i++) {
        Meter *m = meters[i];
        if (!m->seen) {
            meter_free(m);
            continue;
        }
        if (!m->req)
            meter_open(m);
        meters[n++] = m;
    }
    nmeters = n;
    sort();
}

void usage_pause(void)
{
    for (int i = 0; i < nmeters; i++) {
        req_cancel(meters[i]->req);
        meters[i]->req = NULL;
    }
}

bool usage_changed(void)
{
    bool c = changed;
    changed = false;
    return c;
}

const char *usage_cycle(void)
{
    static const char *const text[] = {
        "Usage panel: sorted by CPU", "Usage panel: sorted by memory", "Usage panel: hidden",
    };
    order = (order + 1) % 3;
    if (order != HIDDEN)
        sort();
    return text[order];
}

/* ---- drawing ---- */

bool usage_wanted(int avail, int w)
{
    return order != HIDDEN && avail >= 22 && w >= 50;
}

int usage_height(int avail, int w)
{
    ph = 0;
    if (!usage_wanted(avail, w) || !nmeters)
        return 0;
    return clampi(nmeters, 1, clampi(avail / 4, 4, 12)) + 2;
}

static void bar(int x, int y, int w, double part, Style st)
{
    int e = clampi((int)(part * w * 8 + 0.5), 0, w * 8); /* eighths of a cell */
    for (; e >= 8; e -= 8)
        scr_put(x++, y, 0x2588, st);
    if (e)
        scr_put(x, y, 0x2590 - (uint32_t)e, st);
}

static void text_right(int x, int y, int w, const char *s, Style st)
{
    scr_text(x + w - clampi(text_width(s), 0, w), y, w, s, st);
}

void usage_draw(int x, int y, int w, int h, const char *selected)
{
    static const Style frame = {.attr = A_DIM}, cpu = {.fg = COL(2)}, mem = {.fg = COL(6)};
    double sum_cpu = 0, sum_mem = 0, max_cpu = 10, max_mem = 1;
    int names = 8;
    px = x;
    py = y;
    pw = w;
    ph = h;
    for (int i = 0; i < nmeters; i++) {
        const Meter *m = meters[i];
        sum_cpu += m->now.cpu;
        sum_mem += m->now.mem;
        if (m->now.cpu > max_cpu) /* at least 10 %, so that idling looks idle */
            max_cpu = m->now.cpu;
        if (m->now.mem > max_mem)
            max_mem = m->now.mem;
        if (text_width(m->name) > names)
            names = text_width(m->name);
    }

    char t[128], a[32], b[32];
    scr_box(x, y, w, h, frame);
    int used = scr_text(x + 2, y, w - 4, order == BY_CPU ? "Usage by CPU" : "Usage by memory",
                        (Style){.fg = C_FOCUS, .attr = A_BOLD});
    human(sum_mem, true, a, sizeof a);
    human(host_mem, true, b, sizeof b);
    if (host_mem > 0 && host_cpus > 0)
        snprintf(t, sizeof t, " total %.0f%% of %.0f%%, %s of %s ", sum_cpu, host_cpus * 100, a, b);
    else
        snprintf(t, sizeof t, " total %.0f%%, %s ", sum_cpu, a);
    if (used + text_width(t) + 6 <= w)
        scr_text(x + w - 2 - text_width(t), y, w, t, frame);

    /* name, then a number and a bar for both CPU and memory */
    enum { NUM = 7 };
    int iw = w - 4, rows = h - 2;
    names = clampi(names, 8, iw / 3);
    int bw = (iw - names - 2 * (NUM + 3)) / 2;
    int cx = x + 2 + names + 2, mx = cx + NUM + 1 + bw + 2;
    prows = nmeters > rows ? rows - 1 : nmeters;
    for (int i = 0; i < prows; i++) {
        const Meter *m = meters[i];
        int ry = y + 1 + i;
        Style st = {.attr = selected && !strcmp(selected, m->id) ? A_BOLD | A_UNDER : 0};
        scr_text(x + 2, ry, names, m->name, st);
        if (!m->any) {
            scr_text(cx, ry, NUM, "...", frame);
            continue;
        }
        if (m->now.have_cpu) {
            snprintf(t, sizeof t, "%.1f%%", m->now.cpu);
            text_right(cx, ry, NUM, t, (Style){0});
            bar(cx + NUM + 1, ry, bw, m->now.cpu / max_cpu, cpu);
        } else {
            text_right(cx, ry, NUM, "...", frame);
        }
        /* red: more than 90 % of the memory that the container may use */
        bool full = m->now.limit > 0 && m->now.mem > 0.9 * m->now.limit;
        human(m->now.mem, true, t, sizeof t);
        text_right(mx, ry, NUM, t, (Style){.fg = full ? COL(1) : 0});
        bar(mx + NUM + 1, ry, bw, m->now.mem / max_mem, full ? (Style){.fg = COL(1)} : mem);
    }
    if (prows < nmeters) {
        sum_cpu = sum_mem = 0;
        for (int i = prows; i < nmeters; i++) {
            sum_cpu += meters[i]->now.cpu;
            sum_mem += meters[i]->now.mem;
        }
        int ry = y + 1 + prows;
        snprintf(t, sizeof t, "+ %d more", nmeters - prows);
        scr_text(x + 2, ry, names, t, frame);
        snprintf(t, sizeof t, "%.1f%%", sum_cpu);
        text_right(cx, ry, NUM, t, frame);
        human(sum_mem, true, t, sizeof t);
        text_right(mx, ry, NUM, t, frame);
    }
}

bool usage_hit(int x, int y)
{
    return ph > 0 && x >= px && x < px + pw && y >= py && y < py + ph;
}

const char *usage_id_at(int x, int y)
{
    int i = y - py - 1;
    return usage_hit(x, y) && i >= 0 && i < prows && i < nmeters ? meters[i]->id : NULL;
}
