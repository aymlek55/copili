/*
 * copili by Ailuxy - shared declarations.
 *
 * Copies the original .pkg files of installed (fake-signed) games, updates and
 * DLC from the console to a USB drive, an FTP server or an HTTP server, driven
 * by a small web UI served from the console itself. Nothing is converted or
 * rebuilt: every backup is a byte-for-byte copy of a .pkg that is already on
 * the console's disk.
 */
#ifndef PKGBK_H
#define PKGBK_H

#include <stddef.h>
#include <stdint.h>

/* The name shown to the user: console notifications, error messages. The file and folder
 * names that carry it are lower case ("copili"). The page has its own copy in web/index.html. */
#define PKGBK_NAME    "copili by Ailuxy"
#define PKGBK_VERSION "1.2.0"

#ifndef PKGBK_HTTP_PORT
#define PKGBK_HTTP_PORT 8088
#endif

/* Optional access PIN for the web UI / API. Build with PIN=1234 (see Makefile.ps4). */
#ifndef PKGBK_PIN
#define PKGBK_PIN ""
#endif

/* statvfs() gives free-space checks and drive sizes. It is on by default for host
 * builds; on the console it is opt-in (STATVFS=1) because not every payload SDK
 * ships it. Without it the copy still stops cleanly on "no space left". */
#ifndef PKGBK_HAVE_STATVFS
#  if defined(__ORBIS__)
#    define PKGBK_HAVE_STATVFS 0
#  else
#    define PKGBK_HAVE_STATVFS 1
#  endif
#endif

#define PK_PATH  640
#define PK_NAME  160
#define PK_CHUNK (1024u * 1024u)

#define PK_PRINTF(a, b) __attribute__((format(printf, a, b)))

/* ------------------------------------------------------------------ util.c */
void        pk_init(void);
void        pk_copy(char *dst, size_t sz, const char *src);
void        pk_logf(const char *fmt, ...) PK_PRINTF(1, 2);
void        pk_notify(const char *fmt, ...) PK_PRINTF(1, 2);
uint64_t    pk_now_ms(void);
const char *pk_root(void);                        /* "" on the console */
void        pk_path(char *out, size_t sz, const char *logical);
int         pk_mkdir_p(const char *path);
void        pk_sanitize(char *s, size_t maxlen);  /* make a file-name-safe token, in place */
int         pk_safe_text(const char *s);          /* 1 if free of control characters */
int         pk_valid_relpath(const char *rel);    /* 1 if a safe relative path */
int         pk_usb_path_ok(const char *p);        /* exactly /mnt/usb0 .. /mnt/usb7 */
size_t      pk_strnlen(const char *s, size_t max);
int         pk_strcasecmp(const char *a, const char *b);
uint32_t    pk_crc32(uint32_t crc, const void *buf, size_t n);
void        pk_fmt_size(char *out, size_t sz, uint64_t bytes);
int         pk_free_space(const char *path, uint64_t *free_b, uint64_t *total_b); /* 0 ok, -1 unknown */
int         pk_fs_kind(const char *path);         /* 1 = FAT (4 GiB file limit), 0 = other, -1 = unknown */
int         pk_is_mountpoint(const char *path);   /* 1 if a different device than its parent directory */
int         pk_random(void *buf, size_t n);       /* unpredictable bytes; 0 = from the system generator */

typedef struct {
    char  *p;
    size_t len, cap;
    int    oom;
} sb_t;
void sb_init(sb_t *b);
void sb_free(sb_t *b);
void sb_add(sb_t *b, const char *s, size_t n);
void sb_puts(sb_t *b, const char *s);
void sb_addf(sb_t *b, const char *fmt, ...) PK_PRINTF(2, 3);
void sb_json(sb_t *b, const char *s);             /* appends a quoted, escaped JSON string */

/* ------------------------------------------------------------------- net.c */
typedef struct {
    int  fd;
    int  pos, len;
    char buf[4096];
} nbuf_t;

int  net_ipv4(const char *s, uint32_t *be);
void net_ipv4_str(uint32_t be, char *out, size_t sz);
int  net_connect(const char *host, int port, int timeout_ms, char *err, size_t esz);
int  net_local_ip(char *out, size_t sz);        /* 0 = ok, -1 = the console has no address (network down) */
int  net_probe(const char *ip, int port, int timeout_ms); /* 1 = answered, 0 = refused / no answer, -1 = cannot tell */
void net_set_timeouts(int fd, int ms);
void net_nosigpipe(int fd);
int  net_send_all(int fd, const void *buf, size_t n);
void nb_init(nbuf_t *b, int fd);
int  nb_readline(nbuf_t *b, char *out, size_t sz);
void b64_encode(const uint8_t *in, size_t n, char *out);
void url_encode_path(const char *in, char *out, size_t sz, int keep_percent);

/* -------------------------------------------------------------------- sfo.c */
typedef struct {
    char title[PK_NAME];
    char title_id[16];
    char content_id[48];
    char category[8];
    char app_ver[16];
    char version[16];
} sfo_info;

int sfo_parse(const uint8_t *b, size_t n, sfo_info *out);

/* ----------------------------------------------------------------- pkgfile.c */
typedef struct {
    char     content_id[48];
    int      have_sfo;
    sfo_info sfo;
} pkg_meta;

/* 0 = valid PKG header (meta filled as far as possible), -1 = unreadable / not a PKG */
int pkg_read_meta(const char *path, pkg_meta *m);

/* ------------------------------------------------------------------- scan.c */
typedef enum { K_BASE = 0, K_UPDATE = 1, K_DLC = 2 } kind_t;

typedef struct {
    kind_t   kind;
    char     key[256];       /* stable id used by the UI, never a path */
    char     path[PK_PATH];  /* real source path */
    char     file[96];
    char     label[96];      /* DLC entitlement folder name */
    char     name[96];       /* title stored inside the package (DLC name, ...) */
    char     ver[24];
    char     cid[48];
    uint64_t size;
    int      ok;             /* 1 = valid PKG header */
} item_t;

typedef struct {
    char     tid[16];
    char     name[PK_NAME];
    char     storage[8];     /* "int", "ext0", "ext1" */
    item_t  *items;
    int      n, cap;
} title_t;

typedef struct {
    title_t *t;
    int      n, cap;
    int      hidden;         /* installed titles that have no .pkg on disk (not backed up by this tool) */
} library_t;

int     scan_library(library_t *lib, char *err, size_t esz);
void    lib_free(library_t *lib);
item_t *lib_find(library_t *lib, const char *key, title_t **title_out);

/* ------------------------------------------------------------------- json.c */
typedef enum { JT_NULL, JT_BOOL, JT_NUM, JT_STR, JT_ARR, JT_OBJ } jt_t;
typedef struct jv {
    jt_t       t;
    double     n;
    int        b;
    char      *s;
    char      *key;
    struct jv *first, *next;
} jv;

jv         *json_parse(const char *s, size_t len);
void        json_free(jv *v);
const jv   *jv_get(const jv *obj, const char *key);
const char *jv_str(const jv *v, const char *def);
double      jv_num(const jv *v, double def);
int         jv_bool(const jv *v, int def);

/* -------------------------------------------------------- jobs and sinks */
typedef struct {
    char     key[256];
    char     path[PK_PATH];      /* source file */
    char     rel[PK_PATH];       /* destination path relative to the backup root */
    char     label[320];
    uint64_t size;
    kind_t   kind;               /* base game, update or DLC: lets the UI colour the progress bar */
} task_t;

enum { DEST_USB = 0, DEST_FTP = 1, DEST_HTTP = 2 };

typedef struct {
    int  type;
    char usb[32];         /* /mnt/usb0 */
    char folder[128];     /* folder inside the USB drive / FTP login directory */
    char host[128];
    int  port;
    char user[96];
    char pass[128];
    char url_path[256];   /* HTTP base path, already URL-encoded, no trailing slash */
    char method[8];       /* PUT or POST */
    int  per_game;        /* one sub-folder per game */
    int  verify;          /* USB: read back + CRC32, FTP/HTTP: compare the size on the server */
    int  skip_existing;   /* skip files already at the destination with the same size */
} job_cfg;

typedef struct sink sink_t;
struct sink {
    /* Return 0 on success, -1 for an error that only affects the current file
     * (the job carries on with the next one) and -2 for a fatal error such as an
     * unreachable server or a full drive (the job stops). */
    int  (*preflight)(sink_t *s, const task_t *t, int n, uint64_t total, char *err, size_t esz);
    int  (*exists)(sink_t *s, const char *rel, uint64_t size);       /* 1 = same size already there */
    int  (*open)(sink_t *s, const char *rel, uint64_t size, char *err, size_t esz);
    int  (*write)(sink_t *s, const void *buf, size_t n, char *err, size_t esz);
    int  (*close)(sink_t *s, int commit, char *err, size_t esz);
    int  (*verify)(sink_t *s, const char *rel, uint64_t size, uint32_t crc, int have_crc, char *err, size_t esz);
    int  (*remove)(sink_t *s, const char *rel);                      /* best effort */
    void (*destroy)(sink_t *s);
};

sink_t *sink_create(const job_cfg *c, char *err, size_t esz);
sink_t *fs_sink_new(const job_cfg *c, char *err, size_t esz);
sink_t *ftp_sink_new(const job_cfg *c, char *err, size_t esz);
sink_t *http_sink_new(const job_cfg *c, char *err, size_t esz);

/* -------------------------------------------------------------------- job.c */
void job_describe(const job_cfg *c, char *out, size_t sz);
/* 0 = started (a copy of tasks is taken), -1 = error, -2 = a job is already running. */
int  job_start(const job_cfg *cfg, const task_t *tasks, int ntasks, char *err, size_t esz);
void job_cancel(void);
int  job_running(void);
void job_status_json(sb_t *sb, int with_tasks);
/* Connects / logs in / writes and removes a tiny test file. 0 = ok. */
int  job_selftest(const job_cfg *cfg, char *msg, size_t msz);

/* ---------------------------------------------------------------------- dl.c */
/* Direct download of the selected packages to the browser (see dl.c). */
int  dl_start(const task_t *tasks, int n, char *err, size_t esz);  /* 0 = ready, -1 = error, -2 = a transfer is running */
void dl_cancel(void);
int  dl_active(void);                    /* transfers running right now */
void dl_status_json(sb_t *sb);
/* Answers GET / HEAD /dl/<token>/<n>/<name>; range and if_range are the raw header values ("" if absent). */
void dl_serve(int fd, const char *method, const char *path, const char *range, const char *if_range);

/* ----------------------------------------------------------------- httpd.c */
int  httpd_listen(int port);
void httpd_run(int listen_fd);
void httpd_quit(void);
int  httpd_stopping(void);               /* 1 once the payload is shutting down */
void httpd_net_info(int *restarts, char *why, size_t sz); /* how often the server socket was replaced, and why last */

/* Embedded web UI (generated by tools/embed.py into web_index.c). */
extern const unsigned char web_index_html[];
extern const unsigned int  web_index_html_len;

#endif /* PKGBK_H */
