/*
 * Direct downloads: the browser that has the page open fetches the selected .pkg files from
 * the console, so they end up on that phone or PC instead of on a USB drive or a server.
 *
 * "Download to this device" in the page starts one download session: a random token plus the
 * list of the selected files, resolved from the keys this payload handed out itself (the page
 * never sends a path). Every file then has a link
 *
 *     /dl/<token>/<n>/<file name>
 *
 * which serves the original package byte for byte. A plain link cannot carry the PIN header,
 * so the link works without it: the 128-bit token, which only a page that passed the PIN
 * check can obtain, takes its place. Starting a new session or closing the panel revokes it.
 *
 * Range and If-Range are supported, so a browser (or curl -C -, wget -c) can resume an
 * interrupted download. Chrome may fetch several ranges of one file in parallel, so what has
 * been sent is kept as a set of byte ranges rather than as one counter.
 */
#include "pkgbk.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>

#define DL_MAX_FILES   256
#define DL_MAX_STREAMS 4                       /* transfers at once, so the page itself always gets a connection */
#define DL_SPANS       6
#define DL_CHUNK       (256u * 1024u)
#define DL_IO_MS       30000                   /* a client that takes nothing for this long is dropped */
#define DL_IDLE_MS     (12ull * 3600ull * 1000ull)
#define DL_NAME_MAX    150                     /* keeps /dl/<token>/<n>/<name> inside the request path buffer */

typedef struct {
    uint64_t a, b; /* bytes [a, b) */
} span_t;

typedef struct {
    char     name[DL_NAME_MAX + 8];
    char     path[PK_PATH];
    char     label[320];
    uint64_t size;
    uint64_t mtime;
    kind_t   kind;
    uint64_t prefix;         /* bytes 0 .. prefix-1 have been sent */
    span_t   span[DL_SPANS]; /* sent beyond a gap, waiting for the bytes before them */
    int      nspan;
    int      done;           /* every byte has been sent */
    int      streams;        /* transfers of this file in progress */
} dlfile_t;

static struct {
    int       active;
    uint64_t  gen;          /* changes whenever a session starts or ends */
    char      token[33];
    dlfile_t *f;
    int       n;
    uint64_t  total;        /* sum of the file sizes */
    uint64_t  sent;         /* bytes handed to the network by all transfers of this session */
    uint64_t  last_ms;      /* last activity, for the idle expiry */
    int       cur;          /* transfers of the current session */
    int       live;         /* all running transfers, including leftovers of a closed session */
} D;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

/* ----------------------------------------------------------------- session */
/* caller holds g_mu */
static void drop_locked(void) {
    free(D.f);
    D.f = NULL;
    D.n = 0;
    D.active = 0;
    D.gen++;
    D.cur = 0;
    D.total = D.sent = 0;
    D.token[0] = 0;
}

/* caller holds g_mu */
static void expire_locked(void) {
    if (D.active && D.cur == 0 && pk_now_ms() - D.last_ms > DL_IDLE_MS)
        drop_locked();
}

/* Records that bytes [a, b) of the file went out. Caller holds g_mu. */
static void cover(dlfile_t *f, uint64_t a, uint64_t b) {
    if (b > f->size)
        b = f->size;
    if (b <= a)
        return;
    if (a <= f->prefix) {
        if (b > f->prefix)
            f->prefix = b;
    } else {
        int i = 0;
        while (i < f->nspan) { /* fold in every piece it touches */
            span_t *s = &f->span[i];
            if (s->a <= b && a <= s->b) {
                if (s->a < a)
                    a = s->a;
                if (s->b > b)
                    b = s->b;
                *s = f->span[--f->nspan];
            } else {
                i++;
            }
        }
        int keep = 1;
        if (f->nspan == DL_SPANS) { /* too many separate pieces: forget the smallest, it only delays "sent" */
            int small = -1;         /* -1 = the new piece itself */
            uint64_t smallest = b - a;
            for (i = 0; i < f->nspan; i++) {
                uint64_t l = f->span[i].b - f->span[i].a;
                if (l < smallest) {
                    smallest = l;
                    small = i;
                }
            }
            if (small < 0)
                keep = 0;
            else
                f->span[small] = f->span[--f->nspan];
        }
        if (keep) {
            f->span[f->nspan].a = a;
            f->span[f->nspan].b = b;
            f->nspan++;
        }
    }
    for (int again = 1; again;) { /* pieces that now start inside the prefix join it */
        again = 0;
        for (int i = 0; i < f->nspan; i++) {
            if (f->span[i].a <= f->prefix) {
                if (f->span[i].b > f->prefix)
                    f->prefix = f->span[i].b;
                f->span[i] = f->span[--f->nspan];
                again = 1;
                break;
            }
        }
    }
    if (f->prefix >= f->size) {
        f->prefix = f->size;
        f->nspan = 0;
        f->done = 1;
    }
}

static uint64_t covered(const dlfile_t *f) {
    uint64_t n = f->prefix;
    for (int i = 0; i < f->nspan; i++)
        n += f->span[i].b - f->span[i].a;
    return n > f->size ? f->size : n;
}

int dl_start(const task_t *tasks, int n, char *err, size_t esz) {
    if (n <= 0) {
        snprintf(err, esz, "Nothing is selected.");
        return -1;
    }
    if (n > DL_MAX_FILES) {
        snprintf(err, esz, "That is %d files. Download at most %d at a time.", n, DL_MAX_FILES);
        return -1;
    }
    dlfile_t *f = calloc((size_t)n, sizeof *f);
    if (!f) {
        snprintf(err, esz, "Out of memory.");
        return -1;
    }
    uint64_t total = 0;
    for (int i = 0; i < n; i++) {
        const task_t *t = &tasks[i];
        struct stat st;
        if (stat(t->path, &st) != 0 || !S_ISREG(st.st_mode)) {
            snprintf(err, esz, "%s can no longer be read from the console's storage. Refresh the list and select again.",
                     t->rel);
            free(f);
            return -1;
        }
        if ((uint64_t)st.st_size != t->size) {
            snprintf(err, esz,
                     "%s changed since the list was loaded (is the game updating?). Refresh the list and select again.",
                     t->rel);
            free(f);
            return -1;
        }
        dlfile_t *d = &f[i];
        if (strlen(t->rel) > DL_NAME_MAX) {
            /* absurdly long names are cut, the index keeps them unique */
            char stem[121];
            pk_copy(stem, sizeof stem, t->rel);
            snprintf(d->name, sizeof d->name, "%s-%d.pkg", stem, i + 1);
        } else {
            pk_copy(d->name, sizeof d->name, t->rel);
        }
        pk_copy(d->path, sizeof d->path, t->path);
        pk_copy(d->label, sizeof d->label, t->label);
        d->size = t->size;
        d->mtime = (uint64_t)st.st_mtime;
        d->kind = t->kind;
        total += t->size;
    }

    uint8_t rnd[16];
    if (pk_random(rnd, sizeof rnd) != 0)
        pk_logf("download: no strong random source, the link token is weaker than intended");
    char token[33];
    for (int i = 0; i < 16; i++)
        snprintf(token + i * 2, 3, "%02x", rnd[i]);

    pthread_mutex_lock(&g_mu);
    expire_locked();
    if (D.cur > 0) {
        pthread_mutex_unlock(&g_mu);
        free(f);
        snprintf(err, esz, "A download is in progress. Wait for it to finish, or stop it first.");
        return -2;
    }
    drop_locked();
    D.f = f;
    D.n = n;
    D.total = total;
    D.active = 1;
    pk_copy(D.token, sizeof D.token, token);
    D.last_ms = pk_now_ms();
    pthread_mutex_unlock(&g_mu);
    pk_logf("download: %d files (%llu bytes) ready to be fetched by the browser", n, (unsigned long long)total);
    return 0;
}

void dl_cancel(void) {
    pthread_mutex_lock(&g_mu);
    if (D.active)
        drop_locked();
    pthread_mutex_unlock(&g_mu);
}

int dl_active(void) {
    pthread_mutex_lock(&g_mu);
    expire_locked();
    int n = D.active ? D.cur : 0;
    pthread_mutex_unlock(&g_mu);
    return n;
}

void dl_status_json(sb_t *sb) {
    static const char *const kn[] = {"base", "update", "dlc"};
    pthread_mutex_lock(&g_mu);
    expire_locked();
    if (!D.active) {
        sb_puts(sb, "{\"active\":false}");
        pthread_mutex_unlock(&g_mu);
        return;
    }
    sb_addf(sb, "{\"active\":true,\"id\":%llu,\"streams\":%d,\"total\":%llu,\"sent\":%llu,\"files\":[",
            (unsigned long long)D.gen, D.cur, (unsigned long long)D.total, (unsigned long long)D.sent);
    for (int i = 0; i < D.n; i++) {
        const dlfile_t *f = &D.f[i];
        uint64_t got = covered(f);
        const char *state = f->streams ? "sending" : (f->done ? "sent" : (got ? "partial" : "waiting"));
        char url[PK_PATH];
        snprintf(url, sizeof url, "/dl/%s/%d/%s", D.token, i, f->name); /* names only hold A-Z a-z 0-9 . + - _ */
        if (i)
            sb_puts(sb, ",");
        sb_puts(sb, "{\"name\":");
        sb_json(sb, f->name);
        sb_puts(sb, ",\"label\":");
        sb_json(sb, f->label);
        sb_puts(sb, ",\"url\":");
        sb_json(sb, url);
        sb_addf(sb, ",\"kind\":\"%s\",\"size\":%llu,\"got\":%llu,\"state\":\"%s\"}", kn[f->kind],
                (unsigned long long)f->size, (unsigned long long)got, state);
    }
    sb_puts(sb, "]}");
    pthread_mutex_unlock(&g_mu);
}

/* ------------------------------------------------------------------ serving */
static const char *status_text(int code) {
    switch (code) {
    case 200: return "OK";
    case 206: return "Partial Content";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 416: return "Range Not Satisfiable";
    case 503: return "Service Unavailable";
    default:  return "Internal Server Error";
    }
}

/* A short plain-text answer; the browser shows it in its download list or as a page. */
static void reply(int fd, int code, const char *text, const char *extra) {
    char body[400], hdr[700];
    int bl = snprintf(body, sizeof body, "%s\n", text);
    int hl = snprintf(hdr, sizeof hdr,
                      "HTTP/1.1 %d %s\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: %d\r\n"
                      "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n%s\r\n",
                      code, status_text(code), bl, extra);
    if (hl > 0 && net_send_all(fd, hdr, (size_t)hl) == 0 && bl > 0)
        net_send_all(fd, body, (size_t)bl);
}

static int is_hex(int c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

static int hexval(int c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* "/dl/<32 hex>/<n>/<name>". The name is only checked, never used to find a file. */
static int parse_link(const char *path, char token[33], int *idx, char *name, size_t nsz) {
    if (strncmp(path, "/dl/", 4) != 0)
        return -1;
    const char *p = path + 4;
    for (int i = 0; i < 32; i++) {
        if (!is_hex((unsigned char)p[i]))
            return -1;
        token[i] = p[i];
    }
    token[32] = 0;
    p += 32;
    if (*p++ != '/')
        return -1;
    int v = 0, digits = 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (*p - '0');
        if (++digits > 4)
            return -1;
        p++;
    }
    if (!digits || *p++ != '/')
        return -1;
    *idx = v;
    size_t o = 0;
    for (; *p; p++) {
        int c = (unsigned char)*p;
        if (c == '%') {
            int h = hexval((unsigned char)p[1]), l = h < 0 ? -1 : hexval((unsigned char)p[2]);
            if (h < 0 || l < 0)
                return -1;
            c = h * 16 + l;
            p += 2;
        }
        if (c < 0x20 || c == 0x7f || c == '/' || c == '\\' || o + 1 >= nsz)
            return -1;
        name[o++] = (char)c;
    }
    name[o] = 0;
    return o ? 0 : -1;
}

static int same_token(const char *a, const char *b) {
    unsigned diff = 0;
    for (int i = 0; i < 32; i++)
        diff |= (unsigned)((unsigned char)a[i] ^ (unsigned char)b[i]);
    return diff == 0;
}

/* Reads decimal digits, saturating instead of overflowing. Returns the end, or NULL if there is no digit. */
static const char *read_num(const char *s, uint64_t *out) {
    if (*s < '0' || *s > '9')
        return NULL;
    uint64_t v = 0;
    for (; *s >= '0' && *s <= '9'; s++) {
        unsigned d = (unsigned)(*s - '0');
        v = v > (UINT64_MAX - d) / 10 ? UINT64_MAX : v * 10 + d;
    }
    *out = v;
    return s;
}

/* 0 = no usable Range header (send everything), 1 = one range, a..b inclusive, -1 = cannot be satisfied.
 * Several ranges, odd syntax and "last < first" are ignored, which RFC 7233 allows. */
static int parse_range(const char *h, uint64_t size, uint64_t *a, uint64_t *b) {
    if (!h || !h[0])
        return 0;
    while (*h == ' ')
        h++;
    if (strncmp(h, "bytes=", 6) != 0 && strncmp(h, "Bytes=", 6) != 0 && strncmp(h, "BYTES=", 6) != 0)
        return 0;
    h += 6;
    while (*h == ' ')
        h++;
    uint64_t first = 0, last = 0;
    int has_first = 0, has_last = 0;
    const char *e = read_num(h, &first);
    if (e) {
        has_first = 1;
        h = e;
    }
    if (*h != '-')
        return 0;
    h++;
    e = read_num(h, &last);
    if (e) {
        has_last = 1;
        h = e;
    }
    while (*h == ' ')
        h++;
    if (*h || (!has_first && !has_last))
        return 0;
    if (!has_first) { /* the last N bytes */
        if (last == 0 || size == 0)
            return -1;
        first = last >= size ? 0 : size - last;
        last = size - 1;
    } else {
        if (first >= size)
            return -1;
        if (!has_last || last >= size)
            last = size - 1;
        if (last < first)
            return 0;
    }
    *a = first;
    *b = last;
    return 1;
}

void dl_serve(int fd, const char *method, const char *path, const char *range_hdr, const char *if_range) {
    const int head = strcmp(method, "HEAD") == 0;
    if (!head && strcmp(method, "GET") != 0) {
        reply(fd, 405, "Method not allowed.", "Allow: GET, HEAD\r\n");
        return;
    }
    static const char GONE[] =
        "This download link is no longer valid. Go back to the copili page and start the download again.";

    char token[33], name[DL_NAME_MAX + 8];
    int idx = 0;
    if (parse_link(path, token, &idx, name, sizeof name) != 0) {
        reply(fd, 404, GONE, "");
        return;
    }

    char fpath[PK_PATH];
    uint64_t size, mtime, gen;
    pthread_mutex_lock(&g_mu);
    expire_locked();
    if (!D.active || !same_token(token, D.token) || idx >= D.n || strcmp(D.f[idx].name, name) != 0) {
        pthread_mutex_unlock(&g_mu);
        reply(fd, 404, GONE, "");
        return;
    }
    pk_copy(fpath, sizeof fpath, D.f[idx].path);
    size = D.f[idx].size;
    mtime = D.f[idx].mtime;
    gen = D.gen;
    D.last_ms = pk_now_ms();
    pthread_mutex_unlock(&g_mu);

    int rfd = open(fpath, O_RDONLY);
    if (rfd < 0) {
        pk_logf("download: cannot open %s: %s", name, strerror(errno));
        reply(fd, 500, "The console could not open this file.", "");
        return;
    }
    struct stat st;
    if (fstat(rfd, &st) != 0 || !S_ISREG(st.st_mode) || (uint64_t)st.st_size != size || size == 0) {
        close(rfd);
        reply(fd, 409, "This file changed on the console after the list was made. Refresh the page and select it again.",
              "");
        return;
    }

    char etag[48];
    snprintf(etag, sizeof etag, "\"%llx-%llx\"", (unsigned long long)size, (unsigned long long)mtime);

    uint64_t a = 0, b = size - 1; /* size is not 0: checked above */
    int rr = parse_range(range_hdr, size, &a, &b);
    if (rr != 0 && if_range[0] && strcmp(if_range, etag) != 0) { /* the file is not the one the client started with */
        rr = 0;
        a = 0;
        b = size - 1;
    }
    if (rr < 0) {
        char extra[100];
        snprintf(extra, sizeof extra, "Content-Range: bytes */%llu\r\n", (unsigned long long)size);
        close(rfd);
        reply(fd, 416, "That part of the file does not exist.", extra);
        return;
    }

    const uint64_t len = b - a + 1;
    char hdr[700];
    int hl;
    if (rr > 0)
        hl = snprintf(hdr, sizeof hdr,
                      "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes %llu-%llu/%llu\r\n",
                      (unsigned long long)a, (unsigned long long)b, (unsigned long long)size);
    else
        hl = snprintf(hdr, sizeof hdr, "HTTP/1.1 200 OK\r\n");
    hl += snprintf(hdr + hl, sizeof hdr - (size_t)hl,
                   "Content-Type: application/octet-stream\r\nContent-Length: %llu\r\nAccept-Ranges: bytes\r\n"
                   "ETag: %s\r\nContent-Disposition: attachment; filename=\"%s\"\r\n"
                   "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n",
                   (unsigned long long)len, etag, name);
    if (hl <= 0 || (size_t)hl >= sizeof hdr) {
        close(rfd);
        reply(fd, 500, "Internal error.", "");
        return;
    }
    net_set_timeouts(fd, DL_IO_MS);
    if (head) {
        close(rfd);
        net_send_all(fd, hdr, (size_t)hl);
        return;
    }

    uint8_t *buf = malloc(DL_CHUNK);
    if (!buf || (a && lseek(rfd, (off_t)a, SEEK_SET) == (off_t)-1)) {
        free(buf);
        close(rfd);
        reply(fd, 500, "The console could not read this file.", "");
        return;
    }

    int ok = 0, busy = 0;
    pthread_mutex_lock(&g_mu);
    if (D.active && D.gen == gen) {
        if (D.live < DL_MAX_STREAMS) {
            ok = 1;
            D.live++;
            D.cur++;
            dlfile_t *f = &D.f[idx];
            if (a == 0 && f->streams == 0) { /* the file is fetched from the start again: count it from zero again */
                f->prefix = 0;
                f->nspan = 0;
                f->done = 0;
            }
            f->streams++;
            D.last_ms = pk_now_ms();
        } else {
            busy = 1;
        }
    }
    pthread_mutex_unlock(&g_mu);
    if (!ok) {
        free(buf);
        close(rfd);
        if (busy)
            reply(fd, 503, "Too many downloads at once. Wait for another one to finish, then try again.",
                  "Retry-After: 3\r\n");
        else
            reply(fd, 404, GONE, "");
        return;
    }

    pk_logf("download: %s, bytes %llu-%llu of %llu", name, (unsigned long long)a, (unsigned long long)b,
            (unsigned long long)size);
    uint64_t pos = a;
    const uint64_t end = b + 1;
    if (net_send_all(fd, hdr, (size_t)hl) == 0) {
        while (pos < end && !httpd_stopping()) {
            size_t want = (end - pos) > DL_CHUNK ? DL_CHUNK : (size_t)(end - pos);
            ssize_t r = read(rfd, buf, want);
            if (r < 0 && errno == EINTR)
                continue;
            if (r <= 0) {
                pk_logf("download: %s: read failed at %llu: %s", name, (unsigned long long)pos,
                        r < 0 ? strerror(errno) : "the file is shorter than expected");
                break;
            }
            if (net_send_all(fd, buf, (size_t)r) != 0)
                break; /* the browser went away or stopped reading */
            pthread_mutex_lock(&g_mu);
            int alive = D.active && D.gen == gen;
            if (alive) {
                cover(&D.f[idx], pos, pos + (uint64_t)r);
                D.sent += (uint64_t)r;
                D.last_ms = pk_now_ms();
            }
            pthread_mutex_unlock(&g_mu);
            pos += (uint64_t)r;
            if (!alive)
                break; /* the session was closed or replaced */
        }
    }

    pthread_mutex_lock(&g_mu);
    D.live--;
    if (D.active && D.gen == gen) {
        D.cur--;
        D.f[idx].streams--;
        D.last_ms = pk_now_ms();
    }
    pthread_mutex_unlock(&g_mu);
    free(buf);
    close(rfd);
    pk_logf("download: %s, %llu bytes %s", name, (unsigned long long)(pos - a),
            pos == end ? "sent" : "sent before it stopped");
}
