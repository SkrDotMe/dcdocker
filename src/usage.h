/* The small panel that compares the CPU and memory use of all running
 * containers. It keeps one stats stream open for each of them. */
#ifndef USAGE_H
#define USAGE_H

#include "util.h"

/* Previous CPU counters. Zero them when a new stream begins. */
typedef struct {
    double total, system;
} CpuPrev;

typedef struct {
    bool have_cpu; /* CPU use needs two samples */
    double cpu;    /* percent, 100 = one full CPU */
    double ncpu;
    double mem, limit; /* bytes */
} Reading;

/* Interpret one object from the stats API, the way "docker stats" does. */
Reading stats_read(const Json *stats, CpuPrev *prev);

void usage_set_host(double ncpu, double mem);

/* Tell which containers are running: begin, add each, end. Streams are opened
 * and closed to match. */
void usage_begin(void);
void usage_add(const char *id, const char *name);
void usage_end(void);
void usage_pause(void); /* close the streams until the next usage_end */

bool usage_changed(void); /* new data since the last call? */
const char *usage_cycle(void); /* by CPU, by memory, hidden; returns a message */

/* Is there room for the panel, and is it switched on? */
bool usage_wanted(int avail, int w);
int usage_height(int avail, int w); /* 0: do not draw */
void usage_draw(int x, int y, int w, int h, const char *selected_id);
bool usage_hit(int x, int y);       /* was the panel drawn here? */
const char *usage_id_at(int x, int y); /* container on that row, or NULL */

#endif
