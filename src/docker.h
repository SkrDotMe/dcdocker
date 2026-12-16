/* Non-blocking HTTP/1.1 client for the Docker Engine API over a Unix socket. */
#ifndef DOCKER_H
#define DOCKER_H

#include <poll.h>

#include "util.h"

typedef struct Req Req;
struct Req {
    /* results, valid in the callbacks */
    int status;    /* HTTP status, 0 if there was no response */
    Buf body;      /* whole body (for streams: only error bodies) */
    char err[160]; /* transport error, "" if none */
    bool done;

    /* free for the caller */
    int tag;
    void *ctx;
    char *label; /* freed with the request */

    /* internal */
    int fd;
    bool dead, in_body, chunked;
    Buf out, hdr;
    size_t off;
    long long remain; /* bytes left of Content-Length, -1 if unknown */
    int cstate;
    unsigned long long cleft;
    Buf cline;
    void (*on_data)(Req *, const char *, size_t);
    void (*on_done)(Req *);
    Req *next;
};

/* Pick the socket: explicit path, $DOCKER_HOST, then the usual locations.
 * Returns NULL and fills err if the setting is not a Unix socket. */
const char *docker_init(const char *explicit_path, char *err, size_t errn);

/* Blocking connect. Returns a blocking fd, or -1 with err filled. */
int docker_connect(char *err, size_t errn);

/* Never fails directly: errors arrive through on_done. With on_data the body
 * is delivered piece by piece instead of being collected. */
Req *req_new(const char *method, const char *path, const char *json,
             void (*on_data)(Req *, const char *, size_t), void (*on_done)(Req *));
void req_cancel(Req *r); /* no more callbacks; NULL is fine */
void req_wait(Req *r, int timeout_ms);

/* Human-readable failure text for a finished request. */
void req_error(const Req *r, char *out, size_t n);

/* Event loop integration. reqs_fill appends to *fds from index n and returns
 * the new count; reqs_handle must get the same array and start index. */
int reqs_fill(struct pollfd **fds, int *cap, int n);
void reqs_handle(const struct pollfd *fds, int start, int n);
bool reqs_failed_pending(void); /* some request is waiting to report an error */
void reqs_reap(void);           /* free finished requests */

#endif
