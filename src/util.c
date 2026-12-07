/* Utilities: logging, notifications, paths, strings, CRC32, string builder. */
#include "pkgbk.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>

#if PKGBK_HAVE_STATVFS
#  include <sys/statvfs.h>
#endif

/* File system type detection needs statfs(). It is always available on the host;
 * on the console it is opt-in (FATCHECK=1) for the same reason as statvfs. Without it a
 * FAT32 drive is still caught when the write reaches the 4 GiB limit (EFBIG). */
#if defined(__ORBIS__)
#  ifdef PKGBK_FATCHECK
#    define PK_HAVE_FATCHECK 1
#  endif
#elif defined(__linux__) || defined(__FreeBSD__)
#  define PK_HAVE_FATCHECK 1
#endif

#ifdef PK_HAVE_FATCHECK
#  if defined(__linux__)
#    include <sys/vfs.h>
#  else
#    include <sys/param.h>
#    include <sys/mount.h>
#  endif
#endif

/* ------------------------------------------------------- on-screen notification */
#if defined(__ORBIS__) && defined(PKGBK_NOTIFY)
typedef struct {
    int           type;
    int           req_id;
    int           priority;
    int           msg_id;
    int           target_id;
    int           user_id;
    int           unk1;
    int           unk2;
    int           app_id;
    int           error_num;
    int           unk3;
    unsigned char use_icon_image_uri;
    char          message[1024];
    char          icon_uri[1024];
    char          unk[1024];
} pk_notify_req_t;

/* C name differs from the library symbol so it cannot clash with an SDK header. */
extern int pk_sce_notify(int device, void *req, size_t size, int blocking)
    __asm__("sceKernelSendNotificationRequest");
#endif

void pk_logf(const char *fmt, ...) {
    char buf[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[copili] %s\n", buf);
    fflush(stderr);
}

void pk_notify(const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    pk_logf("notify: %s", msg);
#if defined(__ORBIS__) && defined(PKGBK_NOTIFY)
    pk_notify_req_t req;
    memset(&req, 0, sizeof req);
    /* Same call as the SDK's hello_world sample: everything zero except the message. */
    req.type = 0;
    req.use_icon_image_uri = 0;
    pk_copy(req.message, sizeof req.message, msg);
    pk_sce_notify(0, &req, sizeof req, 0);
#endif
}

/* ------------------------------------------------------------------ basics */
static uint32_t g_crc_tab[8][256];

/* CRC-32 (IEEE, same as zlib/PKZIP) using slicing-by-8: the console's CPU is slow and
 * the checksum runs in the same thread as the copy, so a byte-wise loop would cost speed. */
void pk_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        g_crc_tab[0][i] = c;
    }
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = g_crc_tab[0][i];
        for (int k = 1; k < 8; k++) {
            c = g_crc_tab[0][c & 0xFF] ^ (c >> 8);
            g_crc_tab[k][i] = c;
        }
    }
}

uint32_t pk_crc32(uint32_t crc, const void *buf, size_t n) {
    const uint8_t *p = buf;
    crc = ~crc;
    while (n >= 8) {
        uint32_t a = crc ^ ((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
        uint32_t b = (uint32_t)p[4] | ((uint32_t)p[5] << 8) | ((uint32_t)p[6] << 16) | ((uint32_t)p[7] << 24);
        crc = g_crc_tab[7][a & 0xFF] ^ g_crc_tab[6][(a >> 8) & 0xFF] ^ g_crc_tab[5][(a >> 16) & 0xFF] ^
              g_crc_tab[4][a >> 24] ^ g_crc_tab[3][b & 0xFF] ^ g_crc_tab[2][(b >> 8) & 0xFF] ^
              g_crc_tab[1][(b >> 16) & 0xFF] ^ g_crc_tab[0][b >> 24];
        p += 8;
        n -= 8;
    }
    while (n--)
        crc = g_crc_tab[0][(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

void pk_copy(char *dst, size_t sz, const char *src) {
    if (!sz)
        return;
    size_t n = src ? strlen(src) : 0;
    if (n >= sz)
        n = sz - 1;
    if (n)
        memcpy(dst, src, n);
    dst[n] = 0;
}

size_t pk_strnlen(const char *s, size_t max) {
    size_t n = 0;
    while (n < max && s[n])
        n++;
    return n;
}

int pk_strcasecmp(const char *a, const char *b) {
    for (;; a++, b++) {
        int x = (unsigned char)*a, y = (unsigned char)*b;
        if (x >= 'A' && x <= 'Z')
            x += 32;
        if (y >= 'A' && y <= 'Z')
            y += 32;
        if (x != y)
            return x - y;
        if (!x)
            return 0;
    }
}

uint64_t pk_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* Unpredictable bytes for the download link token. The console's C library seeds arc4random from
 * the kernel; the PC build reads /dev/urandom. The clock is stirred in on top, so that even a
 * source that fails never hands out the same bytes twice. Returns 0 if the real generator worked. */
int pk_random(void *buf, size_t n) {
    uint8_t *p = buf;
    int good = 0;
#if defined(__ORBIS__)
    arc4random_buf(buf, n);
    good = 1;
#else
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        size_t got = 0;
        while (got < n) {
            ssize_t r = read(fd, p + got, n - got);
            if (r < 0 && errno == EINTR)
                continue;
            if (r <= 0)
                break;
            got += (size_t)r;
        }
        close(fd);
        good = got == n;
    }
#endif
    static uint64_t counter;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t x = ((uint64_t)ts.tv_sec << 30) ^ (uint64_t)ts.tv_nsec ^ (uint64_t)(uintptr_t)&ts ^
                 (++counter * 0x9E3779B97F4A7C15ull);
    if (!x)
        x = 0x2545F4914F6CDD1Dull;
    for (size_t i = 0; i < n; i++) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        p[i] ^= (uint8_t)(x >> 24);
    }
    return good ? 0 : -1;
}

void pk_fmt_size(char *out, size_t sz, uint64_t b) {
    static const char *const unit[] = {"B", "KB", "MB", "GB", "TB"};
    double v = (double)b;
    int i = 0;
    while (v >= 1024.0 && i < 4) {
        v /= 1024.0;
        i++;
    }
    if (i == 0)
        snprintf(out, sz, "%llu B", (unsigned long long)b);
    else
        snprintf(out, sz, "%.1f %s", v, unit[i]);
}

/* ------------------------------------------------------------------- paths */
const char *pk_root(void) {
#ifdef PKGBK_HOST
    const char *r = getenv("PKGBK_ROOT");
    return r ? r : "";
#else
    return "";
#endif
}

void pk_path(char *out, size_t sz, const char *logical) {
    snprintf(out, sz, "%s%s", pk_root(), logical);
}

int pk_mkdir_p(const char *path) {
    char tmp[PK_PATH];
    size_t n = strlen(path);
    if (n == 0 || n >= sizeof tmp)
        return -1;
    memcpy(tmp, path, n + 1);
    for (size_t i = 1; i < n; i++) {
        if (tmp[i] == '/') {
            tmp[i] = 0;
            (void)mkdir(tmp, 0777); /* errors surface on the final mkdir */
            tmp[i] = '/';
        }
    }
    if (mkdir(tmp, 0777) != 0 && errno != EEXIST)
        return -1;
    return 0;
}

void pk_sanitize(char *s, size_t maxlen) {
    size_t o = 0;
    int last_us = 0;
    for (size_t i = 0; s[i] && o + 1 < maxlen; i++) {
        unsigned char c = (unsigned char)s[i];
        int ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                 c == '.' || c == '-' || c == '+';
        char out = ok ? (char)c : '_';
        if (out == '_') {
            if (last_us || o == 0)
                continue;
            last_us = 1;
        } else {
            last_us = 0;
            if (out == '.' && o == 0)
                continue;
        }
        s[o++] = out;
    }
    while (o > 0 && (s[o - 1] == '_' || s[o - 1] == '.'))
        o--;
    s[o] = 0;
    if (!o)
        pk_copy(s, maxlen, "unnamed");
}

int pk_safe_text(const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (*p < 0x20 || *p == 0x7f)
            return 0;
    return 1;
}

int pk_valid_relpath(const char *rel) {
    size_t n = strlen(rel);
    if (n == 0 || n >= PK_PATH - 64 || rel[0] == '/')
        return 0;
    const char *seg = rel;
    for (const char *p = rel;; p++) {
        if (*p == '/' || *p == 0) {
            size_t sl = (size_t)(p - seg);
            if (sl == 0)
                return 0;
            if (sl == 1 && seg[0] == '.')
                return 0;
            if (sl == 2 && seg[0] == '.' && seg[1] == '.')
                return 0;
            if (seg[sl - 1] == ' ' || seg[sl - 1] == '.')
                return 0;
            if (*p == 0)
                break;
            seg = p + 1;
        } else {
            unsigned char c = (unsigned char)*p;
            if (c < 0x20 || c == 0x7f || strchr("\\:*?\"<>|", c))
                return 0;
        }
    }
    return 1;
}

int pk_usb_path_ok(const char *p) {
    return strlen(p) == 9 && strncmp(p, "/mnt/usb", 8) == 0 && p[8] >= '0' && p[8] <= '7';
}

int pk_free_space(const char *path, uint64_t *free_b, uint64_t *total_b) {
#if PKGBK_HAVE_STATVFS
    struct statvfs sv;
    if (statvfs(path, &sv) != 0)
        return -1;
    uint64_t fs = sv.f_frsize ? (uint64_t)sv.f_frsize : (uint64_t)sv.f_bsize;
    if (free_b)
        *free_b = (uint64_t)sv.f_bavail * fs;
    if (total_b)
        *total_b = (uint64_t)sv.f_blocks * fs;
    return 0;
#else
    (void)path;
    (void)free_b;
    (void)total_b;
    return -1;
#endif
}

int pk_fs_kind(const char *path) {
#ifdef PK_HAVE_FATCHECK
    struct statfs sfs;
    if (statfs(path, &sfs) != 0)
        return -1;
#  if defined(__linux__)
    return sfs.f_type == 0x4d44 ? 1 : 0; /* MSDOS_SUPER_MAGIC (FAT12/16/32) */
#  else
    return strcmp(sfs.f_fstypename, "msdosfs") == 0 ? 1 : 0;
#  endif
#else
    (void)path;
    return -1;
#endif
}

int pk_is_mountpoint(const char *path) {
#ifdef PKGBK_HOST
    /* Host tests use plain directories. A ".nomount" file inside simulates an empty slot. */
    char probe[PK_PATH];
    struct stat st;
    snprintf(probe, sizeof probe, "%s/.nomount", path);
    return stat(probe, &st) != 0;
#else
    char parent[PK_PATH];
    pk_copy(parent, sizeof parent, path);
    char *slash = strrchr(parent, '/');
    if (!slash || slash == parent)
        return 0;
    *slash = 0;
    struct stat a, b;
    if (stat(path, &a) != 0 || stat(parent, &b) != 0)
        return 0;
    return a.st_dev != b.st_dev;
#endif
}

/* ---------------------------------------------------------- string builder */
void sb_init(sb_t *b) {
    b->p = NULL;
    b->len = b->cap = 0;
    b->oom = 0;
}

void sb_free(sb_t *b) {
    free(b->p);
    sb_init(b);
}

static int sb_grow(sb_t *b, size_t add) {
    if (b->oom)
        return -1;
    size_t need = b->len + add + 1;
    if (need <= b->cap)
        return 0;
    size_t nc = b->cap ? b->cap : 256;
    while (nc < need)
        nc *= 2;
    char *np = realloc(b->p, nc);
    if (!np) {
        b->oom = 1;
        return -1;
    }
    b->p = np;
    b->cap = nc;
    return 0;
}

void sb_add(sb_t *b, const char *s, size_t n) {
    if (sb_grow(b, n))
        return;
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = 0;
}

void sb_puts(sb_t *b, const char *s) {
    sb_add(b, s, strlen(s));
}

void sb_addf(sb_t *b, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n > 0 && sb_grow(b, (size_t)n) == 0) {
        vsnprintf(b->p + b->len, (size_t)n + 1, fmt, ap2);
        b->len += (size_t)n;
    }
    va_end(ap2);
}

void sb_json(sb_t *b, const char *s) {
    sb_add(b, "\"", 1);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
        case '"':  sb_add(b, "\\\"", 2); break;
        case '\\': sb_add(b, "\\\\", 2); break;
        case '\n': sb_add(b, "\\n", 2); break;
        case '\r': sb_add(b, "\\r", 2); break;
        case '\t': sb_add(b, "\\t", 2); break;
        default:
            if (*p < 0x20)
                sb_addf(b, "\\u%04x", (unsigned)*p);
            else
                sb_add(b, (const char *)p, 1);
        }
    }
    sb_add(b, "\"", 1);
}
