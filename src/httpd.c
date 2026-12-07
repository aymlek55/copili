/*
 * Tiny HTTP server for the web UI and its JSON API (one short-lived thread per request).
 *
 *   GET  /                 the embedded single-page UI
 *   GET  /api/info         version, whether a PIN is required, how often the web server had to be replaced
 *                          after a network drop
 *   GET  /api/library      installed titles with their base / update / DLC packages  (?refresh=1 rescans)
 *   GET  /api/usb          USB drives that are plugged in
 *   GET  /api/status       progress of the running (or last) backup
 *   POST /api/test         try the destination: connect, log in, write + remove a tiny file
 *   POST /api/start        start a backup of the selected items
 *   POST /api/cancel       stop the running backup
 *   GET  /api/dl           the current download session (links, progress), see dl.c
 *   POST /api/dl/start     prepare the selected items for download to the browser
 *   POST /api/dl/cancel    close the download session
 *   GET  /dl/<token>/<n>/<name>   one package file, for the browser's own download (Range supported)
 *   POST /api/quit         stop the payload
 *
 * Safety: the API only ever refers to packages by the keys it handed out itself, never by
 * path. POST requests need a custom header (a web page on another site cannot send one
 * without a CORS pre-flight, which this server never answers), the Host header must be an
 * IP address (blocks DNS rebinding), and an optional PIN can be compiled in. A download link
 * cannot carry headers, so it is protected by the random token of its session instead.
 */
#include "pkgbk.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <netinet/in.h>

#define MAX_HDR   16384
#define MAX_BODY  (1024 * 1024)
#define MAX_CONNS 24

static int             g_quit;                 /* set by a connection thread (Stop payload), read by the accept loop and downloads */
static pthread_mutex_t g_conn_mu = PTHREAD_MUTEX_INITIALIZER;
static int             g_conns;

static pthread_mutex_t g_lib_mu = PTHREAD_MUTEX_INITIALIZER;
static library_t       g_lib;
static int             g_lib_valid;
static uint64_t        g_lib_ms;
static char            g_lib_err[300];

typedef struct {
    char   method[8];
    char   path[256];
    char   query[128];
    char   host[128];
    char   pin[64];
    char   range[96];
    char   if_range[96];
    int    marker;
    size_t clen;
    char  *body;
    size_t blen;
} req_t;

/* --------------------------------------------------------------- responses */
static const char *status_text(int code) {
    switch (code) {
    case 200: return "OK";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 413: return "Payload Too Large";
    case 431: return "Request Header Fields Too Large";
    case 503: return "Service Unavailable";
    default:  return "Internal Server Error";
    }
}

static void send_resp(int fd, int code, const char *ctype, const char *body, size_t len, int html) {
    char hdr[900];
    int n = snprintf(hdr, sizeof hdr,
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
                     "Referrer-Policy: no-referrer\r\nConnection: close\r\n%s\r\n",
                     code, status_text(code), ctype, len,
                     html ? "X-Frame-Options: DENY\r\nContent-Security-Policy: default-src 'none'; "
                            "style-src 'unsafe-inline'; script-src 'unsafe-inline'; connect-src 'self'; "
                            "img-src data:; base-uri 'none'; form-action 'none'; frame-ancestors 'none'\r\n"
                          : "");
    if (n > 0 && net_send_all(fd, hdr, (size_t)n) == 0 && len)
        net_send_all(fd, body, len);
}

static void send_json(int fd, int code, const sb_t *sb) {
    send_resp(fd, code, "application/json; charset=utf-8", sb->p ? sb->p : "{}", sb->len ? sb->len : 2, 0);
}

static void json_msg(int fd, int code, const char *key, const char *msg, int extra_confirm) {
    sb_t sb;
    sb_init(&sb);
    sb_puts(&sb, "{");
    sb_json(&sb, key);
    sb_puts(&sb, ":");
    sb_json(&sb, msg);
    if (extra_confirm)
        sb_puts(&sb, ",\"needs_confirm\":true");
    sb_puts(&sb, "}");
    send_json(fd, code, &sb);
    sb_free(&sb);
}

static void json_err(int fd, int code, const char *msg) {
    json_msg(fd, code, "error", msg, 0);
}

/* ----------------------------------------------------------------- parsing */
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

/* Returns 0 on success, an HTTP status to answer with, or -1 to just hang up. */
static int read_request(int fd, req_t *rq) {
    char *buf = malloc(MAX_HDR + 1);
    if (!buf)
        return 500;
    size_t len = 0;
    char *end = NULL;
    while (!end) {
        if (len >= MAX_HDR) {
            free(buf);
            return 431;
        }
        ssize_t r = recv(fd, buf + len, MAX_HDR - len, 0);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0) {
            free(buf);
            return -1;
        }
        len += (size_t)r;
        buf[len] = 0;
        end = strstr(buf, "\r\n\r\n");
    }
    size_t hlen = (size_t)(end - buf) + 4;
    *end = 0;

    char *line = buf;
    char *eol = strstr(line, "\r\n");
    if (eol)
        *eol = 0;
    char *sp1 = strchr(line, ' ');
    char *sp2 = sp1 ? strchr(sp1 + 1, ' ') : NULL;
    if (!sp1 || !sp2 || !starts_ci(sp2 + 1, "HTTP/1.")) {
        free(buf);
        return 400;
    }
    *sp1 = 0;
    *sp2 = 0;
    pk_copy(rq->method, sizeof rq->method, line);
    char *target = sp1 + 1;
    char *q = strchr(target, '?');
    if (q) {
        *q = 0;
        pk_copy(rq->query, sizeof rq->query, q + 1);
    }
    pk_copy(rq->path, sizeof rq->path, target);

    line = eol ? eol + 2 : NULL;
    while (line && *line) {
        eol = strstr(line, "\r\n");
        if (eol)
            *eol = 0;
        if (starts_ci(line, "host:")) {
            const char *v = line + 5;
            while (*v == ' ')
                v++;
            pk_copy(rq->host, sizeof rq->host, v);
        } else if (starts_ci(line, "content-length:")) {
            rq->clen = (size_t)strtoull(line + 15, NULL, 10);
        } else if (starts_ci(line, "x-pkgbk:")) {
            rq->marker = 1;
        } else if (starts_ci(line, "x-pin:")) {
            const char *v = line + 6;
            while (*v == ' ')
                v++;
            pk_copy(rq->pin, sizeof rq->pin, v);
        } else if (starts_ci(line, "range:")) {
            const char *v = line + 6;
            while (*v == ' ')
                v++;
            pk_copy(rq->range, sizeof rq->range, v);
        } else if (starts_ci(line, "if-range:")) {
            const char *v = line + 9;
            while (*v == ' ')
                v++;
            pk_copy(rq->if_range, sizeof rq->if_range, v);
        }
        line = eol ? eol + 2 : NULL;
    }

    if (rq->clen > MAX_BODY) {
        free(buf);
        return 413;
    }
    rq->body = malloc(rq->clen + 1);
    if (!rq->body) {
        free(buf);
        return 500;
    }
    size_t have = len > hlen ? len - hlen : 0;
    if (have > rq->clen)
        have = rq->clen;
    memcpy(rq->body, buf + hlen, have);
    free(buf);
    while (have < rq->clen) {
        ssize_t r = recv(fd, rq->body + have, rq->clen - have, 0);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return -1;
        have += (size_t)r;
    }
    rq->body[have] = 0;
    rq->blen = have;
    return 0;
}

static int host_ok(const char *host) {
    if (!host[0])
        return 1; /* HTTP/1.0 clients without a Host header */
    char h[128];
    pk_copy(h, sizeof h, host);
    char *colon = strrchr(h, ':');
    if (colon)
        *colon = 0;
    uint32_t ip;
    return !strcmp(h, "localhost") || net_ipv4(h, &ip);
}

/* ------------------------------------------------------- request -> config */
static int clean_folder(const char *in, int allow_abs, char *out, size_t osz, char *err, size_t esz) {
    char tmp[256];
    if (!pk_safe_text(in) || strlen(in) >= sizeof tmp) {
        snprintf(err, esz, "The folder name contains invalid characters.");
        return -1;
    }
    pk_copy(tmp, sizeof tmp, in);
    char *p = tmp;
    int abs = 0;
    if (allow_abs && *p == '/')
        abs = 1;
    while (*p == '/')
        p++;
    size_t l = strlen(p);
    while (l && p[l - 1] == '/')
        p[--l] = 0;
    if (l && !pk_valid_relpath(p)) {
        snprintf(err, esz, "The folder name '%s' is not valid. Avoid \\ : * ? \" < > | and names ending with a dot or space.", in);
        return -1;
    }
    snprintf(out, osz, "%s%s", abs && l ? "/" : "", p);
    return 0;
}

static int parse_port(const jv *v, int def, char *err, size_t esz) {
    double d = jv_num(v, def);
    if (d < 1 || d > 65535) {
        snprintf(err, esz, "The port must be between 1 and 65535.");
        return -1;
    }
    return (int)d;
}

static int parse_url(const char *url, job_cfg *c, char *err, size_t esz) {
    if (starts_ci(url, "https://")) {
        snprintf(err, esz,
                 "HTTPS is not supported by the payload. Use plain http:// on your home network, "
                 "for example http://192.168.1.50:8080/upload");
        return -1;
    }
    if (!starts_ci(url, "http://")) {
        snprintf(err, esz, "The URL must start with http://, for example http://192.168.1.50:8080/upload");
        return -1;
    }
    const char *p = url + 7;
    const char *slash = strchr(p, '/');
    size_t alen = slash ? (size_t)(slash - p) : strlen(p);
    char auth[160];
    if (alen == 0 || alen >= sizeof auth) {
        snprintf(err, esz, "The URL has no server address.");
        return -1;
    }
    memcpy(auth, p, alen);
    auth[alen] = 0;
    c->port = 80;
    char *colon = strchr(auth, ':');
    if (colon) {
        *colon = 0;
        int port = atoi(colon + 1);
        if (port < 1 || port > 65535) {
            snprintf(err, esz, "The port in the URL is not valid.");
            return -1;
        }
        c->port = port;
    }
    uint32_t ip;
    if (!net_ipv4(auth, &ip)) {
        snprintf(err, esz, "Use the server's IP address in the URL (for example http://192.168.1.50:8080/upload), host names are not resolved.");
        return -1;
    }
    pk_copy(c->host, sizeof c->host, auth);

    const char *path = slash ? slash : "";
    if (!pk_safe_text(path) || strchr(path, '?') || strchr(path, '#')) {
        snprintf(err, esz, "The URL path must not contain query strings or special characters.");
        return -1;
    }
    char enc[300];
    url_encode_path(path, enc, sizeof enc, 1);
    size_t l = strlen(enc);
    while (l && enc[l - 1] == '/')
        enc[--l] = 0;
    /* reject dot segments */
    for (const char *s = enc; *s;) {
        const char *e = strchr(s + 1, '/');
        size_t sl = e ? (size_t)(e - s) : strlen(s);
        if ((sl == 3 && !strncmp(s, "/..", 3)) || (sl == 2 && !strncmp(s, "/.", 2))) {
            snprintf(err, esz, "The URL path must not contain . or .. parts.");
            return -1;
        }
        if (!e)
            break;
        s = e;
    }
    if (strlen(enc) >= sizeof c->url_path) {
        snprintf(err, esz, "The URL path is too long.");
        return -1;
    }
    pk_copy(c->url_path, sizeof c->url_path, enc);
    return 0;
}

static int parse_cfg(const jv *root, job_cfg *c, char *err, size_t esz) {
    memset(c, 0, sizeof *c);
    const jv *d = jv_get(root, "dest");
    if (!d || d->t != JT_OBJ) {
        snprintf(err, esz, "No destination was given.");
        return -1;
    }
    const char *type = jv_str(jv_get(d, "type"), "");
    const char *user = jv_str(jv_get(d, "user"), "");
    const char *pass = jv_str(jv_get(d, "pass"), "");
    if (!pk_safe_text(user) || !pk_safe_text(pass) || strlen(user) >= sizeof c->user ||
        strlen(pass) >= sizeof c->pass) {
        snprintf(err, esz, "The username or password is too long or contains control characters.");
        return -1;
    }

    if (!strcmp(type, "usb")) {
        c->type = DEST_USB;
        pk_copy(c->usb, sizeof c->usb, jv_str(jv_get(d, "usb"), "/mnt/usb0"));
        if (!pk_usb_path_ok(c->usb)) {
            snprintf(err, esz, "Pick one of the detected USB drives (/mnt/usb0 to /mnt/usb7).");
            return -1;
        }
        if (clean_folder(jv_str(jv_get(d, "folder"), ""), 0, c->folder, sizeof c->folder, err, esz))
            return -1;
    } else if (!strcmp(type, "ftp")) {
        c->type = DEST_FTP;
        const char *host = jv_str(jv_get(d, "host"), "");
        uint32_t ip;
        if (!net_ipv4(host, &ip)) {
            snprintf(err, esz, "Enter the FTP server's IP address, for example 192.168.1.50 (host names are not resolved).");
            return -1;
        }
        pk_copy(c->host, sizeof c->host, host);
        c->port = parse_port(jv_get(d, "port"), 21, err, esz);
        if (c->port < 0)
            return -1;
        pk_copy(c->user, sizeof c->user, user);
        pk_copy(c->pass, sizeof c->pass, pass);
        if (clean_folder(jv_str(jv_get(d, "folder"), ""), 1, c->folder, sizeof c->folder, err, esz))
            return -1;
    } else if (!strcmp(type, "http")) {
        c->type = DEST_HTTP;
        if (parse_url(jv_str(jv_get(d, "url"), ""), c, err, esz))
            return -1;
        pk_copy(c->user, sizeof c->user, user);
        pk_copy(c->pass, sizeof c->pass, pass);
        const char *m = jv_str(jv_get(d, "method"), "PUT");
        if (!strcmp(m, "PUT") || !strcmp(m, "POST")) {
            pk_copy(c->method, sizeof c->method, m);
        } else {
            snprintf(err, esz, "The upload method must be PUT or POST.");
            return -1;
        }
    } else {
        snprintf(err, esz, "Choose where to back up to: USB drive, FTP server or HTTP server.");
        return -1;
    }

    const jv *o = jv_get(root, "options");
    c->per_game = jv_bool(jv_get(o, "per_game"), 1);
    c->verify = jv_bool(jv_get(o, "verify"), 1);
    c->skip_existing = jv_bool(jv_get(o, "skip_existing"), 1);
    return 0;
}

/* ------------------------------------------------------------ task building */
static void file_stem(const title_t *t, const item_t *it, char *out, size_t sz) {
    static const char *const kn[] = {"app", "patch", "ac"};
    char base[160];
    if (it->cid[0])
        pk_copy(base, sizeof base, it->cid);
    else if (it->kind == K_DLC)
        snprintf(base, sizeof base, "%s-%s", t->tid, it->label[0] ? it->label : it->file);
    else
        snprintf(base, sizeof base, "%s-%s", t->tid, kn[it->kind]);
    pk_sanitize(base, sizeof base);
    if (it->kind == K_UPDATE) {
        char ver[32];
        pk_copy(ver, sizeof ver, it->ver);
        pk_sanitize(ver, sizeof ver);
        if (it->ver[0])
            snprintf(out, sz, "%s-update-v%s", base, ver);
        else
            snprintf(out, sz, "%s-update", base);
    } else {
        pk_copy(out, sz, base);
    }
}

static int rel_taken(const task_t *ts, int n, const char *rel) {
    for (int i = 0; i < n; i++)
        if (pk_strcasecmp(ts[i].rel, rel) == 0) /* FAT/exFAT are case-insensitive */
            return 1;
    return 0;
}

static int build_tasks(const jv *items, const job_cfg *cfg, task_t **out, int *nout, char *err, size_t esz) {
    *out = NULL;
    *nout = 0;
    if (!items || items->t != JT_ARR) {
        snprintf(err, esz, "Nothing is selected.");
        return -1;
    }
    int cnt = 0;
    for (const jv *k = items->first; k; k = k->next)
        cnt++;
    if (cnt == 0 || cnt > 4000) {
        snprintf(err, esz, cnt ? "Too many files selected at once." : "Nothing is selected.");
        return -1;
    }
    task_t *ts = calloc((size_t)cnt, sizeof *ts);
    if (!ts) {
        snprintf(err, esz, "Out of memory.");
        return -1;
    }
    int n = 0;

    pthread_mutex_lock(&g_lib_mu);
    if (!g_lib_valid) {
        pthread_mutex_unlock(&g_lib_mu);
        free(ts);
        snprintf(err, esz, "The game list is not loaded. Refresh the page and try again.");
        return -1;
    }
    for (const jv *k = items->first; k; k = k->next) {
        const char *key = jv_str(k, "");
        title_t *t = NULL;
        item_t *it = lib_find(&g_lib, key, &t);
        if (!it) {
            snprintf(err, esz, "An item in your selection no longer exists. Refresh the list and select again.");
            goto fail;
        }
        int dup = 0;
        for (int i = 0; i < n; i++)
            if (!strcmp(ts[i].key, it->key))
                dup = 1;
        if (dup)
            continue;
        if (!it->ok) {
            snprintf(err, esz, "%s is not a valid .pkg file and cannot be backed up.", it->file);
            goto fail;
        }

        task_t *tk = &ts[n];
        pk_copy(tk->key, sizeof tk->key, it->key);
        pk_copy(tk->path, sizeof tk->path, it->path);
        tk->size = it->size;
        tk->kind = it->kind;

        char stem[256], folder[96] = "";
        file_stem(t, it, stem, sizeof stem);
        if (cfg->per_game) {
            char name[64];
            pk_copy(name, sizeof name, t->name);
            if (!strcmp(t->name, t->tid)) {
                pk_copy(folder, sizeof folder, t->tid);
            } else {
                pk_sanitize(name, sizeof name);
                snprintf(folder, sizeof folder, "%s_%s", name, t->tid);
            }
        }
        for (int attempt = 1;; attempt++) {
            char suffix[16] = "";
            if (attempt > 1)
                snprintf(suffix, sizeof suffix, "_%d", attempt);
            if (folder[0])
                snprintf(tk->rel, sizeof tk->rel, "%s/%s%s.pkg", folder, stem, suffix);
            else
                snprintf(tk->rel, sizeof tk->rel, "%s%s.pkg", stem, suffix);
            if (!rel_taken(ts, n, tk->rel))
                break;
        }

        const char *game = t->name[0] ? t->name : t->tid;
        if (it->kind == K_BASE)
            snprintf(tk->label, sizeof tk->label, "%s - Base game", game);
        else if (it->kind == K_UPDATE)
            snprintf(tk->label, sizeof tk->label, "%s - Update%s%s", game, it->ver[0] ? " v" : "", it->ver);
        else
            snprintf(tk->label, sizeof tk->label, "%s - DLC: %s", game,
                     it->name[0] ? it->name : (it->label[0] ? it->label : it->file));
        n++;
    }
    pthread_mutex_unlock(&g_lib_mu);

    *out = ts;
    *nout = n;
    return 0;
fail:
    pthread_mutex_unlock(&g_lib_mu);
    free(ts);
    return -1;
}

/* ----------------------------------------------------------------- handlers */
static void load_library_locked(int refresh) {
    if (g_lib_valid && !refresh)
        return;
    lib_free(&g_lib);
    g_lib_valid = 0;
    uint64_t t0 = pk_now_ms();
    if (scan_library(&g_lib, g_lib_err, sizeof g_lib_err) == 0) {
        g_lib_valid = 1;
        g_lib_err[0] = 0;
        g_lib_ms = pk_now_ms() - t0;
        pk_logf("library: %d titles, %d without .pkg, %llu ms", g_lib.n, g_lib.hidden, (unsigned long long)g_lib_ms);
    }
}

static void h_library(int fd, const req_t *rq) {
    static const char *const kn[] = {"base", "update", "dlc"};
    pthread_mutex_lock(&g_lib_mu);
    load_library_locked(strstr(rq->query, "refresh=1") != NULL);
    if (!g_lib_valid) {
        char msg[300];
        pk_copy(msg, sizeof msg, g_lib_err);
        pthread_mutex_unlock(&g_lib_mu);
        json_err(fd, 500, msg);
        return;
    }
    sb_t sb;
    sb_init(&sb);
    sb_addf(&sb, "{\"hidden\":%d,\"scan_ms\":%llu,\"titles\":[", g_lib.hidden, (unsigned long long)g_lib_ms);
    for (int i = 0; i < g_lib.n; i++) {
        const title_t *t = &g_lib.t[i];
        if (i)
            sb_puts(&sb, ",");
        sb_puts(&sb, "{\"tid\":");
        sb_json(&sb, t->tid);
        sb_puts(&sb, ",\"name\":");
        sb_json(&sb, t->name);
        sb_puts(&sb, ",\"storage\":");
        sb_json(&sb, t->storage);
        sb_puts(&sb, ",\"items\":[");
        for (int k = 0; k < t->n; k++) {
            const item_t *it = &t->items[k];
            if (k)
                sb_puts(&sb, ",");
            sb_puts(&sb, "{\"key\":");
            sb_json(&sb, it->key);
            sb_addf(&sb, ",\"kind\":\"%s\",\"file\":", kn[it->kind]);
            sb_json(&sb, it->file);
            sb_puts(&sb, ",\"label\":");
            sb_json(&sb, it->label);
            sb_puts(&sb, ",\"name\":");
            sb_json(&sb, it->name);
            sb_puts(&sb, ",\"ver\":");
            sb_json(&sb, it->ver);
            sb_puts(&sb, ",\"cid\":");
            sb_json(&sb, it->cid);
            sb_addf(&sb, ",\"size\":%llu,\"ok\":%s}", (unsigned long long)it->size, it->ok ? "true" : "false");
        }
        sb_puts(&sb, "]}");
    }
    sb_puts(&sb, "]}");
    pthread_mutex_unlock(&g_lib_mu);
    send_json(fd, 200, &sb);
    sb_free(&sb);
}

static void h_usb(int fd) {
    sb_t sb;
    sb_init(&sb);
    sb_puts(&sb, "{\"drives\":[");
    int first = 1;
    for (int i = 0; i < 8; i++) {
        char logical[32], real[PK_PATH];
        snprintf(logical, sizeof logical, "/mnt/usb%d", i);
        pk_path(real, sizeof real, logical);
        struct stat st;
        if (stat(real, &st) != 0 || !S_ISDIR(st.st_mode))
            continue;
        uint64_t fr = 0, tot = 0;
        int have = pk_free_space(real, &fr, &tot) == 0;
        int fs = pk_fs_kind(real);
        if (!first)
            sb_puts(&sb, ",");
        first = 0;
        sb_addf(&sb, "{\"path\":\"%s\",\"mounted\":%s,\"free\":%lld,\"total\":%lld,\"fs\":\"%s\"}", logical,
                pk_is_mountpoint(real) ? "true" : "false", have ? (long long)fr : -1LL, have ? (long long)tot : -1LL,
                fs == 1 ? "fat" : (fs == 0 ? "other" : "unknown"));
    }
    sb_puts(&sb, "]}");
    send_json(fd, 200, &sb);
    sb_free(&sb);
}

static void h_test(int fd, const req_t *rq) {
    jv *root = json_parse(rq->body, rq->blen);
    char msg[400];
    job_cfg cfg;
    if (!root || parse_cfg(root, &cfg, msg, sizeof msg) != 0) {
        json_err(fd, 400, root ? msg : "Invalid request.");
        json_free(root);
        return;
    }
    json_free(root);
    int rc = job_selftest(&cfg, msg, sizeof msg);
    sb_t sb;
    sb_init(&sb);
    sb_addf(&sb, "{\"ok\":%s,\"message\":", rc == 0 ? "true" : "false");
    sb_json(&sb, msg);
    sb_puts(&sb, "}");
    send_json(fd, 200, &sb);
    sb_free(&sb);
}

static void h_start(int fd, const req_t *rq) {
    jv *root = json_parse(rq->body, rq->blen);
    char msg[400];
    job_cfg cfg;
    if (!root || parse_cfg(root, &cfg, msg, sizeof msg) != 0) {
        json_err(fd, 400, root ? msg : "Invalid request.");
        json_free(root);
        return;
    }
    if (cfg.type == DEST_USB && !jv_bool(jv_get(root, "force"), 0)) {
        char real[PK_PATH];
        pk_path(real, sizeof real, cfg.usb);
        if (!pk_is_mountpoint(real)) {
            json_free(root);
            json_msg(fd, 409, "error",
                     "No USB drive seems to be mounted at that path. Writing there would fill the console's own storage. "
                     "Continue anyway?",
                     1);
            return;
        }
    }
    task_t *tasks = NULL;
    int n = 0;
    if (build_tasks(jv_get(root, "items"), &cfg, &tasks, &n, msg, sizeof msg) != 0) {
        json_free(root);
        json_err(fd, 400, msg);
        return;
    }
    json_free(root);

    int rc = job_start(&cfg, tasks, n, msg, sizeof msg);
    uint64_t total = 0;
    for (int i = 0; i < n; i++)
        total += tasks[i].size;
    free(tasks);
    if (rc == -2) {
        json_err(fd, 409, msg);
    } else if (rc != 0) {
        json_err(fd, 500, msg);
    } else {
        sb_t sb;
        sb_init(&sb);
        sb_addf(&sb, "{\"ok\":true,\"files\":%d,\"bytes\":%llu}", n, (unsigned long long)total);
        send_json(fd, 200, &sb);
        sb_free(&sb);
    }
}

static void send_dl_status(int fd) {
    sb_t sb;
    sb_init(&sb);
    dl_status_json(&sb);
    send_json(fd, 200, &sb);
    sb_free(&sb);
}

/* Prepares the selected packages for the browser to download. Same item keys as /api/start. */
static void h_dl_start(int fd, const req_t *rq) {
    jv *root = json_parse(rq->body, rq->blen);
    char msg[400];
    if (!root) {
        json_err(fd, 400, "Invalid request.");
        return;
    }
    job_cfg cfg;
    memset(&cfg, 0, sizeof cfg); /* per_game = 0: the browser gets one flat list of files */
    task_t *tasks = NULL;
    int n = 0;
    if (build_tasks(jv_get(root, "items"), &cfg, &tasks, &n, msg, sizeof msg) != 0) {
        json_free(root);
        json_err(fd, 400, msg);
        return;
    }
    json_free(root);
    int rc = dl_start(tasks, n, msg, sizeof msg);
    free(tasks);
    if (rc == -2)
        json_err(fd, 409, msg);
    else if (rc != 0)
        json_err(fd, 400, msg);
    else
        send_dl_status(fd);
}

/* ------------------------------------------------------------------ routing */
static void route(int fd, req_t *rq) {
    if (!host_ok(rq->host)) {
        json_err(fd, 403, "Open this page using the console's IP address, for example http://192.168.1.20:8088");
        return;
    }
    const int is_get = !strcmp(rq->method, "GET");
    const int is_post = !strcmp(rq->method, "POST");

    if (is_get && !strcmp(rq->path, "/")) {
        send_resp(fd, 200, "text/html; charset=utf-8", (const char *)web_index_html, web_index_html_len, 1);
        return;
    }
    if (is_get && !strcmp(rq->path, "/favicon.ico")) {
        send_resp(fd, 204, "image/x-icon", "", 0, 0);
        return;
    }
    if (!strncmp(rq->path, "/dl/", 4)) { /* the session token is the credential, see dl.c */
        dl_serve(fd, rq->method, rq->path, rq->range, rq->if_range);
        return;
    }
    if (strncmp(rq->path, "/api/", 5) != 0) {
        json_err(fd, 404, "Not found.");
        return;
    }
    if (!is_get && !is_post) {
        json_err(fd, 405, "Method not allowed.");
        return;
    }

    if (is_get && !strcmp(rq->path, "/api/info")) {
        sb_t sb;
        sb_init(&sb);
        int restarts = 0;
        char why[120];
        httpd_net_info(&restarts, why, sizeof why);
        sb_addf(&sb, "{\"version\":\"%s\",\"pin_required\":%s,\"running\":%s,\"restarts\":%d,\"restart_why\":",
                PKGBK_VERSION, PKGBK_PIN[0] ? "true" : "false", job_running() ? "true" : "false", restarts);
        sb_json(&sb, why);
        sb_puts(&sb, "}");
        send_json(fd, 200, &sb);
        sb_free(&sb);
        return;
    }

    if (PKGBK_PIN[0] && strcmp(rq->pin, PKGBK_PIN) != 0) {
        usleep(300000); /* slows down guessing */
        json_err(fd, 401, "Enter the PIN.");
        return;
    }
    if (is_post && !rq->marker) {
        json_err(fd, 403, "Missing X-PKGBK header.");
        return;
    }

    if (is_get && !strcmp(rq->path, "/api/library"))
        h_library(fd, rq);
    else if (is_get && !strcmp(rq->path, "/api/usb"))
        h_usb(fd);
    else if (is_get && !strcmp(rq->path, "/api/status")) {
        sb_t sb;
        sb_init(&sb);
        job_status_json(&sb, 1);
        send_json(fd, 200, &sb);
        sb_free(&sb);
    } else if (is_get && !strcmp(rq->path, "/api/dl"))
        send_dl_status(fd);
    else if (is_post && !strcmp(rq->path, "/api/test"))
        h_test(fd, rq);
    else if (is_post && !strcmp(rq->path, "/api/start"))
        h_start(fd, rq);
    else if (is_post && !strcmp(rq->path, "/api/dl/start"))
        h_dl_start(fd, rq);
    else if (is_post && !strcmp(rq->path, "/api/dl/cancel")) {
        dl_cancel();
        json_msg(fd, 200, "status", "closed", 0);
    } else if (is_post && !strcmp(rq->path, "/api/cancel")) {
        job_cancel();
        json_msg(fd, 200, "status", "cancelling", 0);
    } else if (is_post && !strcmp(rq->path, "/api/quit")) {
        if (job_running()) {
            json_err(fd, 409, "A backup is running. Cancel it first.");
            return;
        }
        if (dl_active()) {
            json_err(fd, 409, "A download is in progress. Stop it first.");
            return;
        }
        json_msg(fd, 200, "status", "bye", 0);
        __atomic_store_n(&g_quit, 1, __ATOMIC_RELEASE);
    } else
        json_err(fd, 404, "Not found.");
}

typedef struct {
    int fd;
} conn_t;

static void *conn_main(void *arg) {
    conn_t *c = arg;
    int fd = c->fd;
    free(c);
    net_set_timeouts(fd, 15000);
    req_t rq;
    memset(&rq, 0, sizeof rq);
    int e = read_request(fd, &rq);
    if (e > 0)
        json_err(fd, e, "Bad request.");
    else if (e == 0)
        route(fd, &rq);
    free(rq.body);
    close(fd);
    pthread_mutex_lock(&g_conn_mu);
    g_conns--;
    pthread_mutex_unlock(&g_conn_mu);
    return NULL;
}

/* ---------------------------------------------------------------- staying reachable
 *
 * The console's network can drop (Wi-Fi lost, cable pulled, router restarted) and come back, maybe with
 * another address, while a copy carries on. The listening socket does not always survive that, and a server
 * that only ever waits on the one socket it opened would never answer again. So the accept loop below also
 *   - looks at the console's own address every couple of seconds (lost, back, changed),
 *   - now and then connects to the server itself to see that it still answers, and
 *   - opens a fresh listening socket when the address changed or the server stopped answering.
 * Open connections and the copy are not touched by any of this. */
#ifndef PKGBK_WATCH_MS
#define PKGBK_WATCH_MS 2000      /* how often the address is looked at */
#endif
#define PROBE_EVERY   3          /* every third look the server connects to itself */
#define PROBE_FAILS   2          /* rounds in a row that must fail before the socket is replaced */
#define MIN_REBUILD   3000       /* never replace the socket more often than this (ms) */
#define PROBE_MS      500        /* connecting to oneself takes microseconds; the loop waits no longer than this */
#define NOTIFY_GAP    30000      /* at most one on-screen note per this many ms */

static int      g_port;
static int      g_lfd;               /* the listening socket, -1 while there is none (set by httpd_run) */
static uint64_t g_reopen_at;     /* when the next try to listen again is due, while there is no socket */
static char     g_pending_why[120];
static char     g_pending_ip[32];
static uint64_t g_last_notify;
static char     g_last_notify_ip[32];

static pthread_mutex_t g_net_mu = PTHREAD_MUTEX_INITIALIZER;
static int             g_restarts;
static char            g_restart_why[120];

typedef struct {
    int      up;                 /* the console has an address */
    char     ip[32];
    int      seen;               /* looks in a row that disagree with up / ip */
    int      looks;
    int      bad;                /* probe rounds in a row that failed */
    int      trust_loop;         /* a probe of this kind has worked since the socket was opened */
    int      trust_lan;
    uint64_t last_rebuild;
} netw_t;

#ifdef PKGBK_HOST
/* Tests: SIGUSR1 swaps the listening socket for something that is not a socket, SIGUSR2 makes the next
 * probe results fail (PKGBK_T_PROBE_FAILS of them, 6 unless the test says otherwise). Neither can happen
 * in the loop's own thread, so the handlers only set a flag. */
static volatile sig_atomic_t g_test_break, g_test_probe_fail;
static int g_test_fail_n = 6;
static int g_test_lan_dead;      /* PKGBK_T_LAN_PROBE=dead: connecting to the console's own address never works */
static void test_sig1(int n) { (void)n; g_test_break = 1; }
static void test_sig2(int n) { (void)n; g_test_probe_fail = g_test_fail_n; }
#endif

void httpd_net_info(int *restarts, char *why, size_t sz) {
    pthread_mutex_lock(&g_net_mu);
    *restarts = g_restarts;
    pk_copy(why, sz, g_restart_why);
    pthread_mutex_unlock(&g_net_mu);
}

static int open_listener(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(fd, 64) != 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    /* accept() must never block the loop that does the watching. Sockets that accept() hands out inherit
     * this flag on some systems (BSD does); the loop clears it again on every one of them. */
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    return fd;
}

int httpd_listen(int port) {
    g_port = port;
    return open_listener(port);
}

void httpd_quit(void) {
    __atomic_store_n(&g_quit, 1, __ATOMIC_RELEASE);
}

int httpd_stopping(void) {
    return __atomic_load_n(&g_quit, __ATOMIC_ACQUIRE);
}

/* The same news is shown at most once per NOTIFY_GAP, but a new address is always worth showing: it is the
 * one thing the person needs to carry on. */
static void announce(const char *why, const char *ip) {
    pk_logf("web server: %s", why);
    uint64_t now = pk_now_ms();
    if (g_last_notify && now - g_last_notify < NOTIFY_GAP && strcmp(ip, g_last_notify_ip) == 0)
        return;
    g_last_notify = now;
    pk_copy(g_last_notify_ip, sizeof g_last_notify_ip, ip);
    if (ip[0])
        pk_notify(PKGBK_NAME ": %s. Open http://%s:%d", why, ip, g_port);
    else
        pk_notify(PKGBK_NAME ": %s.", why);
}

/* (Re)opens the listening socket. The reason that made it necessary is recorded once that worked. */
static void reopen(netw_t *w) {
    int fd = open_listener(g_port);
    if (fd < 0) {
        pk_logf("web server: cannot listen on port %d: %s (trying again)", g_port, strerror(errno));
        g_reopen_at = pk_now_ms() + 1000;
        return;
    }
    g_lfd = fd;
    g_reopen_at = 0;
    w->last_rebuild = pk_now_ms();
    if (g_pending_why[0]) {
        pthread_mutex_lock(&g_net_mu);
        g_restarts++;
        pk_copy(g_restart_why, sizeof g_restart_why, g_pending_why);
        pthread_mutex_unlock(&g_net_mu);
        announce(g_pending_why, g_pending_ip);
        g_pending_why[0] = 0;
    }
}

/* Replaces the listening socket. Returns 0 when it was too soon after the last time to try again. */
static int rebuild(netw_t *w, const char *why, const char *ip) {
    if (w->last_rebuild && pk_now_ms() - w->last_rebuild < MIN_REBUILD)
        return 0;
    if (g_lfd >= 0) {
        close(g_lfd);
        g_lfd = -1;
    }
    w->bad = 0;
    w->trust_loop = w->trust_lan = 0;
    pk_copy(g_pending_why, sizeof g_pending_why, why);
    pk_copy(g_pending_ip, sizeof g_pending_ip, ip);
    reopen(w);
    return 1;
}

static int probe_once(const char *ip) {
#ifdef PKGBK_HOST
    if (g_test_lan_dead && strcmp(ip, "127.0.0.1") != 0)
        return 0;
#endif
    int r = net_probe(ip, g_port, PROBE_MS);
#ifdef PKGBK_HOST
    if (g_test_probe_fail > 0 && r == 1) {
        g_test_probe_fail--;
        r = 0;
    }
#endif
    return r;
}

/* One look at the network and, every few looks, at the server itself. */
static void watch(netw_t *w) {
    char ip[32] = "";
    int up = net_local_ip(ip, sizeof ip) == 0;

    /* 1. The console's address. Two looks in a row must agree before anything is done about it. */
    int differs = up != w->up || (up && strcmp(ip, w->ip) != 0);
    if (!differs) {
        w->seen = 0;
    } else if (++w->seen >= 2) {
        w->seen = 0;
        if (!up) {
            /* Nothing can reach the server now, and nothing is lost by leaving it as it is. */
            pk_logf("network: the console has no address at the moment");
            w->up = 0;
            w->ip[0] = 0;
        } else {
            const char *why = w->up ? "the console's address changed" : "the network came back";
            w->up = 1;
            pk_copy(w->ip, sizeof w->ip, ip);
            if (rebuild(w, why, ip))
                return;
            w->up = 0; /* too soon: look at it again next time */
        }
    }

    /* 2. Does the server answer? A kind of probe counts only if it has worked since the socket was opened,
     *    so a console on which connecting to itself never works cannot cause restarts over nothing. */
    if (g_lfd < 0 || ++w->looks % PROBE_EVERY != 0)
        return;
    int bad = 0, good = 0, r;
    r = probe_once("127.0.0.1");
    if (r == 1) {
        w->trust_loop = 1;
        good = 1;
    } else if (r == 0 && w->trust_loop) {
        bad = 1;
    }
    if (w->up) {
        r = probe_once(w->ip);
        if (r == 1) {
            w->trust_lan = 1;
            good = 1;
        } else if (r == 0 && w->trust_lan) {
            bad = 1;
        }
    }
    if (bad) {
        if (++w->bad >= PROBE_FAILS)
            rebuild(w, "the web page had stopped answering", w->up ? w->ip : "");
    } else if (good) {
        w->bad = 0;
    }
}

static void accept_one(netw_t *w) {
    int c = accept(g_lfd, NULL, NULL);
    if (c < 0) {
        switch (errno) {
        case EINTR:
        case EAGAIN:
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
        case EWOULDBLOCK:
#endif
        case ECONNABORTED:
        case EPROTO:
            break; /* a connection that went away before it was picked up */
        case EMFILE:
        case ENFILE:
        case ENOBUFS:
        case ENOMEM:
            usleep(100000); /* out of resources: a pause beats a busy loop */
            break;
        default: {
            char why[120];
            snprintf(why, sizeof why, "the server socket failed (%s)", strerror(errno));
            if (!rebuild(w, why, w->up ? w->ip : ""))
                usleep(100000);
        }
        }
        return;
    }
    fcntl(c, F_SETFL, fcntl(c, F_GETFL, 0) & ~O_NONBLOCK);
    net_nosigpipe(c);

    pthread_mutex_lock(&g_conn_mu);
    int busy = g_conns >= MAX_CONNS;
    if (!busy)
        g_conns++;
    pthread_mutex_unlock(&g_conn_mu);
    if (busy) {
        json_err(c, 503, "Too many connections.");
        close(c);
        return;
    }

    conn_t *ct = malloc(sizeof *ct);
    pthread_attr_t at;
    pthread_t th;
    int ok = 0;
    if (ct) {
        ct->fd = c;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&at, 384 * 1024);
        ok = pthread_create(&th, &at, conn_main, ct) == 0;
        pthread_attr_destroy(&at);
    }
    if (!ok) {
        free(ct);
        close(c);
        pthread_mutex_lock(&g_conn_mu);
        g_conns--;
        pthread_mutex_unlock(&g_conn_mu);
    }
}

void httpd_run(int lfd) {
    netw_t w;
    memset(&w, 0, sizeof w);
    g_lfd = lfd;
    w.last_rebuild = 0;
    w.up = net_local_ip(w.ip, sizeof w.ip) == 0;
    if (!w.up)
        w.ip[0] = 0;
    int watch_ms = PKGBK_WATCH_MS;
#ifdef PKGBK_HOST
    const char *tw = getenv("PKGBK_T_WATCH");
    if (tw && atoi(tw) > 0)
        watch_ms = atoi(tw);
    const char *tf = getenv("PKGBK_T_PROBE_FAILS");
    if (tf && atoi(tf) > 0)
        g_test_fail_n = atoi(tf);
    const char *tl = getenv("PKGBK_T_LAN_PROBE");
    g_test_lan_dead = tl && strcmp(tl, "dead") == 0;
    signal(SIGUSR1, test_sig1);
    signal(SIGUSR2, test_sig2);
#endif
    uint64_t next_watch = pk_now_ms() + (uint64_t)watch_ms;
    int wait_us = watch_ms < 500 ? watch_ms * 1000 : 500000; /* how long to wait for a visitor before looking again */

    while (!httpd_stopping()) {
#ifdef PKGBK_HOST
        if (g_test_break) {
            g_test_break = 0;
            int nul = open("/dev/null", O_RDONLY);
            if (nul >= 0 && g_lfd >= 0) {
                dup2(nul, g_lfd); /* the same fd number now refers to a file: accept() will say ENOTSOCK */
                close(nul);
            }
        }
#endif
        if (g_lfd >= 0) {
            fd_set rf;
            FD_ZERO(&rf);
            FD_SET(g_lfd, &rf);
            struct timeval tv = {0, wait_us};
            int r = select(g_lfd + 1, &rf, NULL, NULL, &tv);
            if (r > 0) {
                accept_one(&w);
            } else if (r < 0 && errno != EINTR) {
                char why[120];
                snprintf(why, sizeof why, "the server socket failed (%s)", strerror(errno));
                if (!rebuild(&w, why, w.up ? w.ip : ""))
                    usleep(100000);
            }
        } else {
            usleep(200000);
            if (pk_now_ms() >= g_reopen_at)
                reopen(&w);
        }
        if (pk_now_ms() >= next_watch) {
            watch(&w);
            next_watch = pk_now_ms() + (uint64_t)watch_ms;
        }
    }
    if (g_lfd >= 0)
        close(g_lfd);
    g_lfd = -1;
}
