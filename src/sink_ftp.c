/*
 * FTP destination (plain FTP, passive mode, binary).
 *
 * Each file is uploaded as "<name>.part" and renamed once the server confirms the
 * transfer, so a dropped connection never leaves a half file under the real name.
 * The data connection always goes to the address the user typed rather than the one
 * the server advertises in its PASV reply, which keeps NAT'd / Docker servers working.
 */
#include "pkgbk.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>

typedef struct {
    sink_t   base;
    job_cfg  cfg;
    int      ctl;
    nbuf_t   nb;
    int      data;
    char     tmp[PK_PATH];
    char     fin[PK_PATH];
    uint64_t expect, sent;
    char     last_dir[PK_PATH];
    char     stale[PK_PATH]; /* .part file of a failed upload that still has to be deleted */
    char     reply[512]; /* last reply: "550 Permission denied" */
} ftp_sink;

#define FTP(s) ((ftp_sink *)(s))

/* After the last byte the server may need a long time to flush a huge file before it answers
 * (NAS boxes with big write caches take minutes), so the final reply gets a generous timeout. */
#define FTP_FINAL_REPLY_MS (10 * 60 * 1000)

/* ---------------------------------------------------------------- protocol */
/* Reads one (possibly multi-line) reply. Returns the code, or -1 on a network error. */
static int ftp_reply(ftp_sink *f) {
    char line[512];
    int code = -1, multi = 0;
    f->reply[0] = 0;
    for (;;) {
        if (nb_readline(&f->nb, line, sizeof line) < 0)
            return -1;
        int has_code = line[0] >= '0' && line[0] <= '9' && line[1] >= '0' && line[1] <= '9' &&
                       line[2] >= '0' && line[2] <= '9';
        if (code < 0) {
            if (!has_code)
                continue; /* banner noise before the first coded line */
            code = (line[0] - '0') * 100 + (line[1] - '0') * 10 + (line[2] - '0');
            snprintf(f->reply, sizeof f->reply, "%.3s %s", line, line[3] ? line + 4 : "");
            if (line[3] == '-') {
                multi = 1;
                continue;
            }
            return code;
        }
        if (multi && has_code && line[3] != '-' &&
            (line[0] - '0') * 100 + (line[1] - '0') * 10 + (line[2] - '0') == code)
            return code;
    }
}

static int ftp_cmd(ftp_sink *f, const char *fmt, ...) PK_PRINTF(2, 3);
static int ftp_cmd(ftp_sink *f, const char *fmt, ...) {
    char buf[PK_PATH + 64];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf - 2, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof buf - 2)
        return -1;
    buf[n++] = '\r';
    buf[n++] = '\n';
    if (f->ctl < 0 || net_send_all(f->ctl, buf, (size_t)n) != 0)
        return -1;
    return ftp_reply(f);
}

/* A reply that may or may not arrive (after an aborted transfer). */
static int ftp_try_reply(ftp_sink *f, int ms) {
    if (f->ctl < 0)
        return -1;
    net_set_timeouts(f->ctl, ms);
    int c = ftp_reply(f);
    net_set_timeouts(f->ctl, 30000);
    return c;
}

static void ftp_drop_ctl(ftp_sink *f) {
    if (f->ctl >= 0)
        close(f->ctl);
    f->ctl = -1;
    f->last_dir[0] = 0;
}

static void ftp_close_data(ftp_sink *f) {
    if (f->data >= 0)
        close(f->data);
    f->data = -1;
}

static int ftp_connect(ftp_sink *f, char *err, size_t esz) {
    ftp_drop_ctl(f);
    int fd = net_connect(f->cfg.host, f->cfg.port, 10000, err, esz);
    if (fd < 0)
        return -2;
    f->ctl = fd;
    nb_init(&f->nb, fd);
    net_set_timeouts(fd, 15000); /* greetings can lag (reverse DNS), but not forever */

    int code = ftp_reply(f);
    if (code == 120)
        code = ftp_reply(f);
    if (code != 220) {
        snprintf(err, esz, "%s:%d does not look like an FTP server (greeting: %s)", f->cfg.host, f->cfg.port,
                 code < 0 ? "none" : f->reply);
        ftp_drop_ctl(f);
        return -2;
    }

    const char *user = f->cfg.user[0] ? f->cfg.user : "anonymous";
    const char *pass = f->cfg.user[0] ? f->cfg.pass : (f->cfg.pass[0] ? f->cfg.pass : "copili@localhost");
    code = ftp_cmd(f, "USER %s", user);
    if (code == 331 || code == 332)
        code = ftp_cmd(f, "PASS %s", pass);
    if (code != 230 && code != 202) {
        snprintf(err, esz, "FTP login failed: %s", code < 0 ? "connection closed" : f->reply);
        ftp_drop_ctl(f);
        return -2;
    }
    code = ftp_cmd(f, "TYPE I");
    if (code != 200) {
        snprintf(err, esz, "FTP server rejected binary mode: %s", code < 0 ? "connection closed" : f->reply);
        ftp_drop_ctl(f);
        return -2;
    }
    net_set_timeouts(fd, 30000);
    return 0;
}

/* Makes sure the control connection is alive, reconnecting if the server dropped it. */
static int ftp_ensure(ftp_sink *f, char *err, size_t esz) {
    if (f->ctl >= 0) {
        int c = ftp_cmd(f, "NOOP");
        if (c >= 200 && c < 300)
            return 0;
        ftp_drop_ctl(f);
    }
    return ftp_connect(f, err, esz);
}

/* Deletes the leftover of an upload that failed while the connection was unusable. */
static void ftp_cleanup_stale(ftp_sink *f) {
    if (f->stale[0] && f->ctl >= 0) {
        (void)ftp_cmd(f, "DELE %s", f->stale);
        f->stale[0] = 0;
    }
}

static int ftp_remote(ftp_sink *f, const char *rel, char *out, size_t sz) {
    int n = f->cfg.folder[0] ? snprintf(out, sz, "%s/%s", f->cfg.folder, rel) : snprintf(out, sz, "%s", rel);
    return (n < 0 || (size_t)n >= sz) ? -1 : 0;
}

/* MKD every directory level; "already exists" and other refusals are ignored because the
 * following STOR reports any real problem. */
static void ftp_mkdirs(ftp_sink *f, const char *dir) {
    if (!dir[0] || !strcmp(dir, f->last_dir))
        return;
    char cur[PK_PATH];
    size_t o = 0;
    const char *p = dir;
    if (*p == '/') {
        cur[o++] = '/';
        p++;
    }
    while (*p) {
        const char *e = strchr(p, '/');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len && o + len + 2 < sizeof cur) {
            if (o && cur[o - 1] != '/')
                cur[o++] = '/';
            memcpy(cur + o, p, len);
            o += len;
            cur[o] = 0;
            if (ftp_cmd(f, "MKD %s", cur) < 0)
                return;
        }
        if (!e)
            break;
        p = e + 1;
    }
    pk_copy(f->last_dir, sizeof f->last_dir, dir);
}

static int ftp_parse_pasv(const char *text, int *port) {
    for (const char *p = text; *p; p++) {
        if (*p < '0' || *p > '9')
            continue;
        int v[6], n = 0;
        const char *q = p;
        while (n < 6) {
            if (*q < '0' || *q > '9')
                break;
            int x = 0;
            while (*q >= '0' && *q <= '9') {
                x = x * 10 + (*q - '0');
                if (x > 255)
                    return 0;
                q++;
            }
            v[n++] = x;
            if (n < 6) {
                if (*q != ',')
                    break;
                q++;
            }
        }
        if (n == 6) {
            *port = v[4] * 256 + v[5];
            return 1;
        }
    }
    return 0;
}

static int ftp_size(ftp_sink *f, const char *path, uint64_t *size) {
    int c = ftp_cmd(f, "SIZE %s", path);
    if (c != 213)
        return c < 0 ? -1 : 0;
    *size = (uint64_t)strtoull(f->reply + 4, NULL, 10);
    return 1;
}

/* The control connection died after the last byte went out (routers and servers drop idle control
 * connections during multi-hour uploads). Reconnect and ask whether the server holds the whole
 * file; if it does the upload counts as finished instead of being repeated from scratch. */
static int ftp_confirm_by_size(ftp_sink *f, const char *path, uint64_t expect) {
    char e[96];
    if (ftp_connect(f, e, sizeof e) != 0)
        return 0;
    for (int i = 0; i < 6; i++) {
        uint64_t have = 0;
        if (ftp_size(f, path, &have) != 1 || have > expect)
            return 0; /* no SIZE support, connection lost again, or the file is bigger than it should be */
        if (have == expect)
            return 1;
        usleep(500000); /* the server may still be writing the tail */
    }
    return 0;
}

/* --------------------------------------------------------------- sink hooks */
static int ftp_preflight(sink_t *s, const task_t *t, int n, uint64_t total, char *err, size_t esz) {
    ftp_sink *f = FTP(s);
    (void)t;
    (void)n;
    (void)total;
    int rc = ftp_connect(f, err, esz);
    if (rc)
        return rc;
    if (f->cfg.folder[0])
        ftp_mkdirs(f, f->cfg.folder);
    return 0;
}

static int ftp_exists(sink_t *s, const char *rel, uint64_t size) {
    ftp_sink *f = FTP(s);
    char path[PK_PATH], err[64];
    if (ftp_remote(f, rel, path, sizeof path) != 0 || ftp_ensure(f, err, sizeof err) != 0)
        return 0;
    uint64_t have = 0;
    return ftp_size(f, path, &have) == 1 && have == size;
}

static int ftp_open(sink_t *s, const char *rel, uint64_t size, char *err, size_t esz) {
    ftp_sink *f = FTP(s);
    if (!pk_valid_relpath(rel)) {
        snprintf(err, esz, "invalid destination name");
        return -1;
    }
    if (ftp_remote(f, rel, f->fin, sizeof f->fin) != 0 ||
        snprintf(f->tmp, sizeof f->tmp, "%s.part", f->fin) >= (int)sizeof f->tmp) {
        snprintf(err, esz, "destination path is too long");
        return -1;
    }
    int rc = ftp_ensure(f, err, esz);
    if (rc)
        return rc;
    ftp_cleanup_stale(f);

    char dir[PK_PATH];
    pk_copy(dir, sizeof dir, f->fin);
    char *sl = strrchr(dir, '/');
    if (sl && sl != dir) {
        *sl = 0;
        ftp_mkdirs(f, dir);
    }

    int code = ftp_cmd(f, "PASV");
    int port = 0;
    if (code != 227 || !ftp_parse_pasv(f->reply, &port)) {
        snprintf(err, esz, "FTP server does not support passive mode: %s", code < 0 ? "connection closed" : f->reply);
        if (code < 0)
            ftp_drop_ctl(f);
        return -1;
    }
    char derr[160];
    f->data = net_connect(f->cfg.host, port, 10000, derr, sizeof derr);
    if (f->data < 0) {
        snprintf(err, esz, "FTP data connection failed (passive port %d blocked by a firewall?): %s", port, derr);
        return -1;
    }
    code = ftp_cmd(f, "STOR %s", f->tmp);
    if (code != 150 && code != 125) {
        snprintf(err, esz, "FTP server refused the upload: %s", code < 0 ? "connection closed" : f->reply);
        ftp_close_data(f);
        if (code < 0)
            ftp_drop_ctl(f);
        return -1;
    }
    f->expect = size;
    f->sent = 0;
    return 0;
}

static int ftp_write(sink_t *s, const void *buf, size_t n, char *err, size_t esz) {
    ftp_sink *f = FTP(s);
    if (net_send_all(f->data, buf, n) != 0) {
        int e = errno;
        ftp_close_data(f);
        int c = ftp_try_reply(f, 2000);
        if (c > 0)
            snprintf(err, esz, "upload interrupted, the server said: %s", f->reply);
        else
            snprintf(err, esz, "connection to the FTP server lost during the upload (%s)", strerror(e));
        pk_copy(f->stale, sizeof f->stale, f->tmp);
        ftp_drop_ctl(f);
        return -1;
    }
    f->sent += n;
    return 0;
}

static int ftp_close(sink_t *s, int commit, char *err, size_t esz) {
    ftp_sink *f = FTP(s);
    if (f->data < 0 && f->ctl < 0)
        return 0;

    if (!commit) {
        int had_data = f->data >= 0;
        ftp_close_data(f);
        if (had_data && ftp_try_reply(f, 5000) < 0)
            ftp_drop_ctl(f);
        if (f->ctl >= 0)
            (void)ftp_cmd(f, "DELE %s", f->tmp);
        else
            pk_copy(f->stale, sizeof f->stale, f->tmp);
        return 0;
    }

    ftp_close_data(f);
    int code = ftp_try_reply(f, FTP_FINAL_REPLY_MS);
    if (code < 0 && f->sent == f->expect && ftp_confirm_by_size(f, f->tmp, f->expect))
        code = 226; /* control connection lost, but the server holds the complete file */
    if (code != 226 && code != 250) {
        snprintf(err, esz, "the FTP server did not confirm the upload: %s", code < 0 ? "connection closed" : f->reply);
        if (code < 0) {
            pk_copy(f->stale, sizeof f->stale, f->tmp);
            ftp_drop_ctl(f);
        } else {
            (void)ftp_cmd(f, "DELE %s", f->tmp);
        }
        return -1;
    }
    if (f->sent != f->expect) {
        snprintf(err, esz, "internal error: sent %llu of %llu bytes", (unsigned long long)f->sent,
                 (unsigned long long)f->expect);
        (void)ftp_cmd(f, "DELE %s", f->tmp);
        return -1;
    }

    code = ftp_cmd(f, "RNFR %s", f->tmp);
    if (code == 350)
        code = ftp_cmd(f, "RNTO %s", f->fin);
    if (code == 550 || code == 553) { /* target may already exist */
        (void)ftp_cmd(f, "DELE %s", f->fin);
        code = ftp_cmd(f, "RNFR %s", f->tmp);
        if (code == 350)
            code = ftp_cmd(f, "RNTO %s", f->fin);
    }
    if (code < 200 || code >= 300) {
        snprintf(err, esz, "uploaded as '%s' but the server would not rename it: %s", f->tmp,
                 code < 0 ? "connection closed" : f->reply);
        if (code < 0)
            ftp_drop_ctl(f);
        return -1;
    }
    return 0;
}

static int ftp_verify(sink_t *s, const char *rel, uint64_t size, uint32_t crc, int have_crc, char *err, size_t esz) {
    ftp_sink *f = FTP(s);
    (void)crc;
    (void)have_crc;
    char path[PK_PATH];
    if (ftp_remote(f, rel, path, sizeof path) != 0)
        return 0;
    if (ftp_ensure(f, err, esz) != 0)
        return -1;
    uint64_t have = 0;
    int r = ftp_size(f, path, &have);
    if (r < 0) {
        ftp_drop_ctl(f);
        snprintf(err, esz, "could not verify: connection to the FTP server closed");
        return -1;
    }
    if (r == 0)
        return 0; /* server has no SIZE command: nothing to compare */
    if (have != size) {
        snprintf(err, esz, "verification failed: the server reports %llu bytes, expected %llu",
                 (unsigned long long)have, (unsigned long long)size);
        return -1;
    }
    return 0;
}

static int ftp_remove(sink_t *s, const char *rel) {
    ftp_sink *f = FTP(s);
    char path[PK_PATH];
    if (ftp_remote(f, rel, path, sizeof path) != 0 || f->ctl < 0)
        return -1;
    int c = ftp_cmd(f, "DELE %s", path);
    return (c >= 200 && c < 300) ? 0 : -1;
}

static void ftp_destroy(sink_t *s) {
    ftp_sink *f = FTP(s);
    ftp_close_data(f);
    if (f->stale[0] && f->ctl < 0) {
        char e[96];
        (void)ftp_connect(f, e, sizeof e); /* best effort: reconnect just to remove the leftover */
    }
    ftp_cleanup_stale(f);
    if (f->ctl >= 0) {
        (void)ftp_cmd(f, "QUIT");
        ftp_drop_ctl(f);
    }
    free(f);
}

sink_t *ftp_sink_new(const job_cfg *c, char *err, size_t esz) {
    ftp_sink *f = calloc(1, sizeof *f);
    if (!f) {
        snprintf(err, esz, "out of memory");
        return NULL;
    }
    f->cfg = *c;
    f->ctl = -1;
    f->data = -1;
    f->base.preflight = ftp_preflight;
    f->base.exists = ftp_exists;
    f->base.open = ftp_open;
    f->base.write = ftp_write;
    f->base.close = ftp_close;
    f->base.verify = ftp_verify;
    f->base.remove = ftp_remove;
    f->base.destroy = ftp_destroy;
    return &f->base;
}
