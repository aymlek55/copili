/*
 * HTTP destination (plain http://, no TLS).
 *
 * Every file is sent as one request with a known Content-Length:
 *
 *   PUT  <base>/<game>/<file>.pkg      (default: WebDAV, nginx dav, most upload scripts)
 *   POST <base>/<game>/<file>.pkg      (raw body, plus X-File-Name / X-File-Size headers)
 *
 * Before the first file of a folder a MKCOL is attempted so WebDAV servers get their
 * collections; servers that do not know MKCOL answer with an error that is ignored.
 */
#include "pkgbk.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>

typedef struct {
    sink_t   base;
    job_cfg  cfg;
    int      fd;
    uint64_t expect, sent;
    char     auth[400];     /* "Authorization: Basic ...\r\n" or "" */
    char     host_hdr[160];
    char     made_dir[PK_PATH];
} http_sink;

#define HTTP(s) ((http_sink *)(s))

typedef struct {
    int     status;
    int64_t content_length; /* -1 if absent */
    char    text[160];
} http_resp;

static int starts_ci(const char *s, const char *prefix) {
    for (; *prefix; s++, prefix++) {
        int a = (unsigned char)*s, b = (unsigned char)*prefix;
        if (a >= 'A' && a <= 'Z')
            a += 32;
        if (b >= 'A' && b <= 'Z')
            b += 32;
        if (a != b)
            return 0;
    }
    return 1;
}

static int http_build_path(http_sink *h, const char *rel, char *out, size_t sz) {
    char enc[PK_PATH * 3];
    url_encode_path(rel, enc, sizeof enc, 0);
    int n = snprintf(out, sz, "%s/%s", h->cfg.url_path, enc);
    return (n < 0 || (size_t)n >= sz) ? -1 : 0;
}

/* Reads the status line and headers; the body (if any) is left unread. */
static int http_read_head(int fd, http_resp *r) {
    nbuf_t nb;
    nb_init(&nb, fd);
    char line[512];
    memset(r, 0, sizeof *r);
    r->content_length = -1;
    for (;;) {
        if (nb_readline(&nb, line, sizeof line) < 0 || strncmp(line, "HTTP/", 5) != 0)
            return -1;
        const char *sp = strchr(line, ' ');
        if (!sp)
            return -1;
        r->status = atoi(sp + 1);
        const char *sp2 = strchr(sp + 1, ' ');
        pk_copy(r->text, sizeof r->text, sp2 ? sp2 + 1 : "");
        r->content_length = -1;
        for (;;) {
            int n = nb_readline(&nb, line, sizeof line);
            if (n < 0)
                return -1;
            if (n == 0)
                break;
            if (starts_ci(line, "content-length:"))
                r->content_length = (int64_t)strtoll(line + 15, NULL, 10);
        }
        if (r->status >= 200)
            return 0;
        /* 1xx interim response: read the real status line that follows */
    }
}

static const char *http_explain(int status, char *out, size_t sz, const char *text) {
    switch (status) {
    case 401: snprintf(out, sz, "the server wants a username and password (HTTP 401)"); break;
    case 403: snprintf(out, sz, "the server refused access (HTTP 403)"); break;
    case 404: snprintf(out, sz, "upload URL not found (HTTP 404). Check the path"); break;
    case 405: snprintf(out, sz, "the server does not accept this upload method here (HTTP 405). Try POST or check the URL"); break;
    case 409: snprintf(out, sz, "the target folder does not exist on the server (HTTP 409)"); break;
    case 413: snprintf(out, sz, "the server refuses uploads this large (HTTP 413). Raise its upload size limit"); break;
    case 507: snprintf(out, sz, "the server is out of disk space (HTTP 507)"); break;
    case 301: case 302: case 307: case 308:
        snprintf(out, sz, "the server redirected the upload (HTTP %d). Use the final URL", status); break;
    default:
        snprintf(out, sz, "HTTP %d %s", status, text ? text : "");
    }
    return out;
}

static int http_send_head(http_sink *h, int fd, const char *method, const char *path, int64_t clen,
                          const char *extra) {
    char hdr[4096];
    int n = snprintf(hdr, sizeof hdr,
                     "%s %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: copili/" PKGBK_VERSION "\r\n"
                     "Accept: */*\r\nConnection: close\r\n%s",
                     method, path, h->host_hdr, h->auth);
    if (n < 0 || (size_t)n >= sizeof hdr)
        return -1;
    if (clen > 0)
        n += snprintf(hdr + n, sizeof hdr - (size_t)n, "Content-Type: application/octet-stream\r\n");
    if (clen >= 0 && (size_t)n < sizeof hdr)
        n += snprintf(hdr + n, sizeof hdr - (size_t)n, "Content-Length: %llu\r\n", (unsigned long long)clen);
    if (extra && (size_t)n < sizeof hdr)
        n += snprintf(hdr + n, sizeof hdr - (size_t)n, "%s", extra);
    if ((size_t)n + 2 >= sizeof hdr)
        return -1;
    hdr[n++] = '\r';
    hdr[n++] = '\n';
    return net_send_all(fd, hdr, (size_t)n);
}

/* One short request without a body (HEAD / MKCOL / DELETE). Returns the status or -1. */
static int http_simple(http_sink *h, const char *method, const char *path, http_resp *out) {
    char err[96];
    int fd = net_connect(h->cfg.host, h->cfg.port, 8000, err, sizeof err);
    if (fd < 0)
        return -1;
    net_set_timeouts(fd, 15000);
    http_resp r;
    int clen = strcmp(method, "HEAD") == 0 ? -1 : 0;
    int ok = http_send_head(h, fd, method, path, clen, NULL) == 0 && http_read_head(fd, &r) == 0;
    close(fd);
    if (!ok)
        return -1;
    if (out)
        *out = r;
    return r.status;
}

static void http_mkcol_dirs(http_sink *h, const char *dir) {
    if (!dir[0] || !strcmp(dir, h->made_dir))
        return;
    char cur[PK_PATH];
    size_t o = 0;
    const char *p = dir;
    while (*p) {
        const char *e = strchr(p, '/');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len && o + len + 2 < sizeof cur) {
            if (o)
                cur[o++] = '/';
            memcpy(cur + o, p, len);
            o += len;
            cur[o] = 0;
            char path[PK_PATH * 3];
            if (http_build_path(h, cur, path, sizeof path - 2) == 0) {
                strcat(path, "/");
                (void)http_simple(h, "MKCOL", path, NULL); /* any answer is fine */
            }
        }
        if (!e)
            break;
        p = e + 1;
    }
    pk_copy(h->made_dir, sizeof h->made_dir, dir);
}

/* --------------------------------------------------------------- sink hooks */
static int http_preflight(sink_t *s, const task_t *t, int n, uint64_t total, char *err, size_t esz) {
    http_sink *h = HTTP(s);
    (void)t;
    (void)n;
    (void)total;
    char cerr[160];
    int fd = net_connect(h->cfg.host, h->cfg.port, 8000, cerr, sizeof cerr);
    if (fd < 0) {
        snprintf(err, esz, "%s", cerr);
        return -2;
    }
    close(fd);

    /* Any HTTP answer proves a web server is there; 401 proves the credentials are wrong. */
    http_resp r;
    int st = http_simple(h, "HEAD", h->cfg.url_path[0] ? h->cfg.url_path : "/", &r);
    if (st < 0) {
        snprintf(err, esz, "%s:%d did not answer like an HTTP server", h->cfg.host, h->cfg.port);
        return -2;
    }
    if (st == 401) {
        snprintf(err, esz, h->cfg.user[0] ? "HTTP login failed: wrong username or password (HTTP 401)"
                                          : "the server wants a username and password (HTTP 401)");
        return -2;
    }
    return 0;
}

static int http_exists(sink_t *s, const char *rel, uint64_t size) {
    http_sink *h = HTTP(s);
    char path[PK_PATH * 3];
    http_resp r;
    if (http_build_path(h, rel, path, sizeof path) != 0)
        return 0;
    return http_simple(h, "HEAD", path, &r) == 200 && r.content_length >= 0 && (uint64_t)r.content_length == size;
}

static int http_open(sink_t *s, const char *rel, uint64_t size, char *err, size_t esz) {
    http_sink *h = HTTP(s);
    if (!pk_valid_relpath(rel)) {
        snprintf(err, esz, "invalid destination name");
        return -1;
    }
    char path[PK_PATH * 3];
    if (http_build_path(h, rel, path, sizeof path) != 0) {
        snprintf(err, esz, "destination path is too long");
        return -1;
    }
    char dir[PK_PATH];
    pk_copy(dir, sizeof dir, rel);
    char *sl = strrchr(dir, '/');
    if (sl) {
        *sl = 0;
        http_mkcol_dirs(h, dir);
    }

    char cerr[160];
    h->fd = net_connect(h->cfg.host, h->cfg.port, 10000, cerr, sizeof cerr);
    if (h->fd < 0) {
        snprintf(err, esz, "%s", cerr);
        return -2;
    }

    char extra[PK_PATH * 3 + 64] = "";
    if (!strcmp(h->cfg.method, "POST")) {
        char enc[PK_PATH * 3];
        url_encode_path(rel, enc, sizeof enc, 0);
        snprintf(extra, sizeof extra, "X-File-Name: %s\r\nX-File-Size: %llu\r\n", enc, (unsigned long long)size);
    }
    if (http_send_head(h, h->fd, h->cfg.method, path, (int64_t)size, extra) != 0) {
        snprintf(err, esz, "could not send the request to the HTTP server: %s", strerror(errno));
        close(h->fd);
        h->fd = -1;
        return -1;
    }
    h->expect = size;
    h->sent = 0;
    return 0;
}

static int http_write(sink_t *s, const void *buf, size_t n, char *err, size_t esz) {
    http_sink *h = HTTP(s);

    /* A server that rejects the upload (413, 507, 401, ...) usually answers right after the
     * headers. Look for that answer before every chunk so a refused 40 GB upload stops at once. */
    char peek;
    ssize_t pr = recv(h->fd, &peek, 1, MSG_PEEK | MSG_DONTWAIT);
    if (pr > 0 || (pr == 0)) {
        http_resp r;
        net_set_timeouts(h->fd, 3000);
        if (pr > 0 && http_read_head(h->fd, &r) == 0) {
            char why[200];
            snprintf(err, esz, "upload rejected by the server: %s", http_explain(r.status, why, sizeof why, r.text));
        } else {
            snprintf(err, esz, "the HTTP server closed the connection during the upload");
        }
        close(h->fd);
        h->fd = -1;
        return -1;
    }

    if (net_send_all(h->fd, buf, n) != 0) {
        int e = errno;
        /* A server that rejects the upload early (413, 507, ...) answers and hangs up. */
        http_resp r;
        net_set_timeouts(h->fd, 2000);
        if (http_read_head(h->fd, &r) == 0) {
            char why[200];
            snprintf(err, esz, "upload rejected by the server: %s", http_explain(r.status, why, sizeof why, r.text));
        } else {
            snprintf(err, esz, "connection to the HTTP server lost during the upload (%s)", strerror(e));
        }
        close(h->fd);
        h->fd = -1;
        return -1;
    }
    h->sent += n;
    return 0;
}

static int http_close(sink_t *s, int commit, char *err, size_t esz) {
    http_sink *h = HTTP(s);
    if (h->fd < 0)
        return 0;
    int fd = h->fd;
    h->fd = -1;
    if (!commit) {
        close(fd); /* the server sees a short body and discards the upload */
        return 0;
    }
    if (h->sent != h->expect) {
        close(fd);
        snprintf(err, esz, "internal error: sent %llu of %llu bytes", (unsigned long long)h->sent,
                 (unsigned long long)h->expect);
        return -1;
    }
    /* A server may spend a while storing a big upload before it answers. */
    net_set_timeouts(fd, 600000);
    http_resp r;
    int ok = http_read_head(fd, &r);
    close(fd);
    if (ok != 0) {
        snprintf(err, esz, "the HTTP server closed the connection without confirming the upload");
        return -1;
    }
    if (r.status < 200 || r.status >= 300) {
        char why[200];
        snprintf(err, esz, "upload failed: %s", http_explain(r.status, why, sizeof why, r.text));
        return -1;
    }
    return 0;
}

static int http_verify(sink_t *s, const char *rel, uint64_t size, uint32_t crc, int have_crc, char *err,
                       size_t esz) {
    http_sink *h = HTTP(s);
    (void)crc;
    (void)have_crc;
    char path[PK_PATH * 3];
    http_resp r;
    if (http_build_path(h, rel, path, sizeof path) != 0)
        return 0;
    /* Servers that do not answer HEAD for uploaded files simply cannot be verified. */
    if (http_simple(h, "HEAD", path, &r) != 200 || r.content_length < 0)
        return 0;
    if ((uint64_t)r.content_length != size) {
        snprintf(err, esz, "verification failed: the server reports %lld bytes, expected %llu",
                 (long long)r.content_length, (unsigned long long)size);
        return -1;
    }
    return 0;
}

static int http_remove(sink_t *s, const char *rel) {
    http_sink *h = HTTP(s);
    char path[PK_PATH * 3];
    if (http_build_path(h, rel, path, sizeof path) != 0)
        return -1;
    int st = http_simple(h, "DELETE", path, NULL);
    return (st >= 200 && st < 300) ? 0 : -1;
}

static void http_destroy(sink_t *s) {
    http_sink *h = HTTP(s);
    if (h->fd >= 0)
        close(h->fd);
    free(h);
}

sink_t *http_sink_new(const job_cfg *c, char *err, size_t esz) {
    http_sink *h = calloc(1, sizeof *h);
    if (!h) {
        snprintf(err, esz, "out of memory");
        return NULL;
    }
    h->cfg = *c;
    h->fd = -1;
    if (c->port == 80)
        snprintf(h->host_hdr, sizeof h->host_hdr, "%s", c->host);
    else
        snprintf(h->host_hdr, sizeof h->host_hdr, "%s:%d", c->host, c->port);
    if (c->user[0]) {
        char raw[256], b64[360];
        int n = snprintf(raw, sizeof raw, "%s:%s", c->user, c->pass);
        if (n < 0 || (size_t)n >= sizeof raw) {
            snprintf(err, esz, "username/password too long");
            free(h);
            return NULL;
        }
        b64_encode((const uint8_t *)raw, (size_t)n, b64);
        snprintf(h->auth, sizeof h->auth, "Authorization: Basic %s\r\n", b64);
    }
    h->base.preflight = http_preflight;
    h->base.exists = http_exists;
    h->base.open = http_open;
    h->base.write = http_write;
    h->base.close = http_close;
    h->base.verify = http_verify;
    h->base.remove = http_remove;
    h->base.destroy = http_destroy;
    return &h->base;
}
