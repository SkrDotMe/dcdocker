#include "docker.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define MAX_HEADER (64u << 10)
#define MAX_BODY (64u << 20)

static char sock_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
static Req *reqs;

static bool set_path(const char *p)
{
    if (strlen(p) >= sizeof sock_path)
        return false;
    strcpy(sock_path, p);
    return true;
}

const char *docker_init(const char *path, char *err, size_t errn)
{
    if (!path || !*path)
        path = getenv("DOCKER_HOST");
    if (path && *path) {
        if (!strncmp(path, "unix://", 7))
            path += 7;
        if (path[0] != '/') {
            snprintf(err, errn, "only Unix sockets are supported, not \"%s\"", path);
            return NULL;
        }
        if (!set_path(path)) {
            snprintf(err, errn, "socket path is too long");
            return NULL;
        }
        return sock_path;
    }
    const char *home = getenv("HOME"), *run = getenv("XDG_RUNTIME_DIR");
    char cand[3][512] = {"/var/run/docker.sock", "", ""};
    if (run && *run)
        snprintf(cand[1], sizeof cand[1], "%s/docker.sock", run);
    if (home && *home)
        snprintf(cand[2], sizeof cand[2], "%s/.docker/desktop/docker.sock", home);
    for (int i = 0; i < 3; i++)
        if (cand[i][0] && access(cand[i], F_OK) == 0 && set_path(cand[i]))
            return sock_path;
    set_path(cand[0]);
    return sock_path;
}

int docker_connect(char *err, size_t errn)
{
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    memcpy(a.sun_path, sock_path, sizeof a.sun_path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd >= 0 && connect(fd, (struct sockaddr *)&a, sizeof a) == 0)
        return fd;
    int e = errno;
    if (fd >= 0)
        close(fd);
    snprintf(err, errn, "%s: %s", sock_path, strerror(e));
    return -1;
}

Req *req_new(const char *method, const char *path, const char *json,
             void (*on_data)(Req *, const char *, size_t), void (*on_done)(Req *))
{
    Req *r = xcalloc(1, sizeof *r);
    r->on_data = on_data;
    r->on_done = on_done;
    r->remain = -1;
    r->fd = docker_connect(r->err, sizeof r->err);
    if (r->fd >= 0)
        fcntl(r->fd, F_SETFL, fcntl(r->fd, F_GETFL) | O_NONBLOCK);
    buf_fmt(&r->out, "%s %s HTTP/1.1\r\nHost: docker\r\nConnection: close\r\n", method, path);
    if (json)
        buf_fmt(&r->out, "Content-Type: application/json\r\nContent-Length: %zu\r\n\r\n%s",
                strlen(json), json);
    else if (!strcmp(method, "POST"))
        buf_str(&r->out, "Content-Length: 0\r\n\r\n");
    else
        buf_str(&r->out, "\r\n");
    r->next = reqs;
    reqs = r;
    return r;
}

void req_cancel(Req *r)
{
    if (!r)
        return;
    if (r->fd >= 0)
        close(r->fd);
    r->fd = -1;
    r->dead = true;
}

static void finish(Req *r, const char *err)
{
    if (r->dead)
        return;
    if (err && !r->err[0])
        snprintf(r->err, sizeof r->err, "%s", err);
    if (r->fd >= 0)
        close(r->fd);
    r->fd = -1;
    r->done = true;
    if (r->on_done)
        r->on_done(r);
    r->dead = true;
}

static void deliver(Req *r, const char *p, size_t n)
{
    if (!n)
        return;
    if (r->on_data && r->status < 300)
        r->on_data(r, p, n);
    else if (r->body.len + n > MAX_BODY)
        finish(r, "response is too large");
    else
        buf_add(&r->body, p, n);
}

/* Chunked decoder states: the size line, the data, the CRLF after the data,
 * and the trailer lines that follow the last chunk. */
enum { C_SIZE, C_DATA, C_CRLF, C_TRAILER };

static void feed_chunked(Req *r, const char *p, size_t n)
{
    while (n && !r->dead) {
        if (r->cstate == C_DATA) {
            size_t k = r->cleft < n ? (size_t)r->cleft : n;
            deliver(r, p, k);
            p += k;
            n -= k;
            r->cleft -= k;
            if (!r->cleft)
                r->cstate = C_CRLF;
            continue;
        }
        const char *nl = memchr(p, '\n', n);
        size_t k = nl ? (size_t)(nl - p) + 1 : n;
        buf_add(&r->cline, p, k);
        p += k;
        n -= k;
        if (r->cline.len > 4096) {
            finish(r, "malformed chunked response");
            return;
        }
        if (!nl)
            return;
        bool empty = r->cline.p[0] == '\r' || r->cline.p[0] == '\n';
        if (r->cstate == C_CRLF) {
            r->cstate = C_SIZE;
        } else if (r->cstate == C_TRAILER) {
            if (empty)
                finish(r, NULL);
        } else {
            char *end;
            r->cleft = strtoull(r->cline.p, &end, 16);
            if (end == r->cline.p) {
                finish(r, "malformed chunked response");
                return;
            }
            r->cstate = r->cleft ? C_DATA : C_TRAILER;
        }
        buf_reset(&r->cline);
    }
}

static void feed_body(Req *r, const char *p, size_t n)
{
    if (r->chunked) {
        feed_chunked(r, p, n);
        return;
    }
    if (r->remain >= 0 && (long long)n > r->remain)
        n = (size_t)r->remain;
    deliver(r, p, n);
    if (r->remain >= 0 && !(r->remain -= (long long)n))
        finish(r, NULL);
}

static void parse_header(Req *r)
{
    char *save = NULL;
    char *line = strtok_r(r->hdr.p, "\r\n", &save);
    if (!line || sscanf(line, "HTTP/%*d.%*d %d", &r->status) != 1) {
        finish(r, "not an HTTP response");
        return;
    }
    while ((line = strtok_r(NULL, "\r\n", &save))) {
        char *v = strchr(line, ':');
        if (!v)
            continue;
        *v++ = 0;
        v += strspn(v, " \t");
        if (!strcasecmp(line, "Content-Length"))
            r->remain = strtoll(v, NULL, 10);
        else if (!strcasecmp(line, "Transfer-Encoding") && strcasestr(v, "chunked"))
            r->chunked = true;
    }
    if (r->status == 204 || r->status == 304)
        r->remain = 0;
    if (r->remain < -1)
        r->remain = -1;
}

static void feed(Req *r, const char *p, size_t n)
{
    if (r->in_body) {
        feed_body(r, p, n);
        return;
    }
    buf_add(&r->hdr, p, n);
    char *end = strstr(r->hdr.p, "\r\n\r\n");
    if (!end) {
        if (r->hdr.len > MAX_HEADER)
            finish(r, "response header is too large");
        return;
    }
    size_t hlen = (size_t)(end - r->hdr.p) + 4;
    Buf rest = {0};
    buf_add(&rest, r->hdr.p + hlen, r->hdr.len - hlen);
    *end = 0;
    parse_header(r);
    r->in_body = true;
    if (!r->dead && !r->chunked && r->remain == 0)
        finish(r, NULL);
    else if (!r->dead && rest.len)
        feed_body(r, rest.p, rest.len);
    buf_free(&rest);
}

static void req_io(Req *r, int revents)
{
    if (r->fd < 0) {
        finish(r, NULL);
        return;
    }
    if ((revents & POLLOUT) && r->off < r->out.len) {
        ssize_t n = send(r->fd, r->out.p + r->off, r->out.len - r->off, MSG_NOSIGNAL);
        if (n > 0)
            r->off += (size_t)n;
        else if (n < 0 && errno != EAGAIN && errno != EINTR)
            r->off = r->out.len; /* the daemon may still have sent an answer */
    }
    if (!(revents & (POLLIN | POLLHUP | POLLERR)))
        return;
    /* Bounded, so that one very chatty log cannot freeze the interface. */
    static char tmp[65536];
    for (int i = 0; i < 4 && !r->dead; i++) {
        ssize_t n = read(r->fd, tmp, sizeof tmp);
        if (n > 0) {
            feed(r, tmp, (size_t)n);
        } else if (n == 0) {
            bool cut = !r->in_body || r->chunked || r->remain > 0;
            finish(r, cut ? "connection closed by the daemon" : NULL);
        } else if (errno == EINTR) {
            continue;
        } else {
            if (errno != EAGAIN)
                finish(r, strerror(errno));
            return;
        }
    }
}

static short wanted(const Req *r)
{
    return r->off < r->out.len ? POLLIN | POLLOUT : POLLIN;
}

void req_wait(Req *r, int timeout_ms)
{
    int64_t end = now_ms() + timeout_ms;
    while (!r->done && !r->dead) {
        struct pollfd p = {r->fd, wanted(r), 0};
        int64_t left = end - now_ms();
        if (left <= 0)
            finish(r, "timed out");
        else if (r->fd < 0 || poll(&p, 1, (int)left) > 0)
            req_io(r, p.revents);
    }
}

void req_error(const Req *r, char *out, size_t n)
{
    if (r->err[0] && !r->body.len) {
        snprintf(out, n, "%s", r->err);
        return;
    }
    Json *j = json_parse(r->body.p);
    const char *m = json_str(json_get(j, "message"), NULL);
    if (m)
        snprintf(out, n, "%s", m);
    else
        snprintf(out, n, "HTTP %d", r->status);
    json_free(j);
}

int reqs_fill(struct pollfd **fds, int *cap, int n)
{
    for (Req *r = reqs; r; r = r->next) {
        if (n >= *cap) {
            *cap = *cap ? *cap * 2 : 16;
            *fds = xrealloc(*fds, (size_t)*cap * sizeof **fds);
        }
        /* poll ignores negative descriptors */
        (*fds)[n++] = (struct pollfd){r->dead ? -1 : r->fd, wanted(r), 0};
    }
    return n;
}

void reqs_handle(const struct pollfd *fds, int start, int n)
{
    /* Callbacks may prepend new requests, so find the first one polled. */
    int total = 0;
    for (Req *r = reqs; r; r = r->next)
        total++;
    Req *r = reqs;
    for (int skip = total - (n - start); skip > 0 && r; skip--)
        r = r->next;
    for (int i = start; i < n && r; i++, r = r->next)
        if (!r->dead && (r->fd < 0 || fds[i].revents))
            req_io(r, fds[i].revents);
}

bool reqs_failed_pending(void)
{
    for (Req *r = reqs; r; r = r->next)
        if (!r->dead && r->fd < 0)
            return true;
    return false;
}

void reqs_reap(void)
{
    for (Req **pp = &reqs; *pp;) {
        Req *r = *pp;
        if (!r->dead) {
            pp = &r->next;
            continue;
        }
        *pp = r->next;
        buf_free(&r->body);
        buf_free(&r->out);
        buf_free(&r->hdr);
        buf_free(&r->cline);
        free(r->label);
        free(r);
    }
}
