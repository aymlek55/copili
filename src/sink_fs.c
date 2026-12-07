/*
 * USB / local-folder destination.
 *
 * Files are written to "<name>.part" and renamed to their final name only after the
 * last byte is on the drive, so an interrupted or cancelled copy never leaves a
 * truncated file that looks like a finished backup.
 */
#include "pkgbk.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

typedef struct {
    sink_t   base;
    job_cfg  cfg;
    char     root[PK_PATH];
    int      fd;
    char     tmp[PK_PATH];
    char     fin[PK_PATH];
    uint64_t expect, written;
} fs_sink;

#define FS(s) ((fs_sink *)(s))
#define FOUR_GIB (4ull * 1024 * 1024 * 1024)

static int write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (w == 0) {
            errno = EIO;
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static int path_join(char *out, size_t sz, const char *a, const char *b) {
    int n = snprintf(out, sz, "%s/%s", a, b);
    return (n < 0 || (size_t)n >= sz) ? -1 : 0;
}

static int fs_exists(sink_t *s, const char *rel, uint64_t size) {
    char path[PK_PATH];
    struct stat st;
    if (path_join(path, sizeof path, FS(s)->root, rel) != 0)
        return 0;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && (uint64_t)st.st_size == size;
}

static int fs_preflight(sink_t *s, const task_t *t, int n, uint64_t total, char *err, size_t esz) {
    fs_sink *f = FS(s);
    (void)total;

    char usb[PK_PATH];
    pk_path(usb, sizeof usb, f->cfg.usb);
    struct stat st;
    if (stat(usb, &st) != 0 || !S_ISDIR(st.st_mode)) {
        snprintf(err, esz, "No USB drive found at %s. Plug the drive in and press refresh.", f->cfg.usb);
        return -2;
    }

    int rn = f->cfg.folder[0] ? snprintf(f->root, sizeof f->root, "%s/%s", usb, f->cfg.folder)
                              : snprintf(f->root, sizeof f->root, "%s", usb);
    if (rn < 0 || (size_t)rn >= sizeof f->root - 80) {
        snprintf(err, esz, "The folder name is too long.");
        return -2;
    }
    if (pk_mkdir_p(f->root) != 0) {
        snprintf(err, esz, "Cannot create the folder '%s' on the USB drive: %s", f->cfg.folder, strerror(errno));
        return -2;
    }

    /* Prove the drive is writable before spending minutes copying. */
    char probe[PK_PATH];
    if (path_join(probe, sizeof probe, f->root, ".copili-write-test") != 0) {
        snprintf(err, esz, "The folder name is too long.");
        return -2;
    }
    int fd = open(probe, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0 || write(fd, "x", 1) != 1) {
        snprintf(err, esz, "The USB drive is not writable: %s", strerror(errno));
        if (fd >= 0) {
            close(fd);
            unlink(probe);
        }
        return -2;
    }
    close(fd);
    unlink(probe);

    /* FAT32 cannot hold a file of 4 GiB or more; catch it now, not after an hour. */
    if (pk_fs_kind(f->root) == 1) {
        int big = 0;
        for (int i = 0; i < n; i++)
            if (t[i].size >= FOUR_GIB)
                big++;
        if (big) {
            snprintf(err, esz,
                     "The USB drive is formatted as FAT32, which cannot store files of 4 GB or more "
                     "(%d of the selected files are bigger). Reformat it as exFAT and try again.",
                     big);
            return -2;
        }
    }

    uint64_t freeb, totb, need = 0;
    if (pk_free_space(f->root, &freeb, &totb) == 0) {
        for (int i = 0; i < n; i++)
            if (!(f->cfg.skip_existing && fs_exists(s, t[i].rel, t[i].size)))
                need += t[i].size;
        if (need > freeb) {
            char a[32], b[32];
            pk_fmt_size(a, sizeof a, need);
            pk_fmt_size(b, sizeof b, freeb);
            snprintf(err, esz, "Not enough free space on the USB drive: %s needed, %s available.", a, b);
            return -2;
        }
    }
    return 0;
}

static int fs_open(sink_t *s, const char *rel, uint64_t size, char *err, size_t esz) {
    fs_sink *f = FS(s);
    if (!pk_valid_relpath(rel)) {
        snprintf(err, esz, "invalid destination name");
        return -1;
    }
    if (snprintf(f->fin, sizeof f->fin, "%s/%s", f->root, rel) >= (int)sizeof f->fin - 8) {
        snprintf(err, esz, "destination path is too long");
        return -1;
    }
    if (snprintf(f->tmp, sizeof f->tmp, "%s.part", f->fin) >= (int)sizeof f->tmp) {
        snprintf(err, esz, "destination path is too long");
        return -1;
    }

    char dir[PK_PATH];
    pk_copy(dir, sizeof dir, f->fin);
    char *sl = strrchr(dir, '/');
    if (sl) {
        *sl = 0;
        if (pk_mkdir_p(dir) != 0) {
            snprintf(err, esz, "cannot create folder on the USB drive: %s", strerror(errno));
            return -1;
        }
    }
    f->fd = open(f->tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (f->fd < 0) {
        snprintf(err, esz, "cannot create the file on the USB drive: %s", strerror(errno));
        return -1;
    }
    f->expect = size;
    f->written = 0;
    return 0;
}

static int fs_fail(char *err, size_t esz) {
    int e = errno;
    if (e == ENOSPC) {
        snprintf(err, esz, "No space left on the USB drive.");
        return -2;
    }
    if (e == EFBIG) {
        snprintf(err, esz,
                 "File too large for this drive's file system (FAT32 stops at 4 GB). Reformat the drive as exFAT.");
        return -1;
    }
    snprintf(err, esz, "write to the USB drive failed: %s", strerror(e));
    return -1;
}

#ifdef PKGBK_HOST
/* Benchmark-only: simulate a destination drive of a given write speed, so the
 * effect of overlapping the source read with the destination write can be
 * measured on a PC. Unset by default; never compiled into the console build. */
static void bench_throttle_write(size_t n) {
    static long rate = -2;
    if (rate == -2) {
        const char *e = getenv("PKGBK_BENCH_WRITE_BPS");
        rate = (e && atol(e) > 0) ? atol(e) : -1;
    }
    if (rate > 0 && n > 0) {
        uint64_t us = ((uint64_t)n * 1000000ULL) / (uint64_t)rate;
        usleep((useconds_t)(us > 2000000ULL ? 2000000ULL : us));
    }
}
#endif

static int fs_write(sink_t *s, const void *buf, size_t n, char *err, size_t esz) {
    fs_sink *f = FS(s);
#ifdef PKGBK_HOST
    bench_throttle_write(n);
    /* Test hook: flip one byte of the first chunk so verification can be exercised. */
    const char *fault = getenv("PKGBK_FAULT");
    if (fault && !strcmp(fault, "slow"))
        usleep(30000); /* ~30 MB/s: gives tests time to cancel mid-file */
    if (fault && !strcmp(fault, "corrupt") && f->written == 0 && n > 2048) {
        uint8_t bad = ((const uint8_t *)buf)[1000] ^ 0xFF;
        if (write_all(f->fd, buf, 1000) || write_all(f->fd, &bad, 1) ||
            write_all(f->fd, (const uint8_t *)buf + 1001, n - 1001))
            return fs_fail(err, esz);
        f->written += n;
        return 0;
    }
#endif
    if (write_all(f->fd, buf, n) != 0)
        return fs_fail(err, esz);
    f->written += n;
    return 0;
}

static int fs_close(sink_t *s, int commit, char *err, size_t esz) {
    fs_sink *f = FS(s);
    if (f->fd < 0)
        return 0;
    int fd = f->fd;
    f->fd = -1;
    if (!commit) {
        close(fd);
        unlink(f->tmp);
        return 0;
    }
    if (f->written != f->expect) {
        close(fd);
        unlink(f->tmp);
        snprintf(err, esz, "internal error: wrote %llu of %llu bytes", (unsigned long long)f->written,
                 (unsigned long long)f->expect);
        return -1;
    }
    if (fsync(fd) != 0) {
        int e = errno;
        close(fd);
        unlink(f->tmp);
        errno = e;
        return fs_fail(err, esz);
    }
    if (close(fd) != 0) {
        unlink(f->tmp);
        return fs_fail(err, esz);
    }
    if (rename(f->tmp, f->fin) != 0) {
        snprintf(err, esz, "cannot move the finished file into place: %s", strerror(errno));
        unlink(f->tmp);
        return -1;
    }
    return 0;
}

static int fs_verify(sink_t *s, const char *rel, uint64_t size, uint32_t crc, int have_crc, char *err,
                     size_t esz) {
    char path[PK_PATH];
    if (path_join(path, sizeof path, FS(s)->root, rel) != 0) {
        snprintf(err, esz, "verification: destination path is too long");
        return -1;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        snprintf(err, esz, "verification: cannot reopen the copy: %s", strerror(errno));
        return -1;
    }
    uint8_t *buf = malloc(PK_CHUNK);
    if (!buf) {
        close(fd);
        snprintf(err, esz, "out of memory");
        return -1;
    }
    uint64_t total = 0;
    uint32_t c = 0;
    for (;;) {
        ssize_t r = read(fd, buf, PK_CHUNK);
#ifdef PKGBK_HOST
        if (r > 0)
            bench_throttle_write((size_t)r); /* same simulated drive, so the same rate */
#endif
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0) {
            snprintf(err, esz, "verification: read error on the USB drive: %s", strerror(errno));
            free(buf);
            close(fd);
            return -1;
        }
        if (r == 0)
            break;
        if (have_crc)
            c = pk_crc32(c, buf, (size_t)r);
        total += (uint64_t)r;
    }
    free(buf);
    close(fd);
    if (total != size) {
        snprintf(err, esz, "verification failed: the copy is %llu bytes, expected %llu", (unsigned long long)total,
                 (unsigned long long)size);
        return -1;
    }
    if (have_crc && c != crc) {
        snprintf(err, esz, "verification failed: checksum of the copy differs from the original");
        return -1;
    }
    return 0;
}

static int fs_remove(sink_t *s, const char *rel) {
    char path[PK_PATH];
    if (path_join(path, sizeof path, FS(s)->root, rel) != 0)
        return -1;
    return unlink(path);
}

static void fs_destroy(sink_t *s) {
    fs_sink *f = FS(s);
    if (f->fd >= 0) {
        close(f->fd);
        unlink(f->tmp);
    }
    free(f);
}

sink_t *fs_sink_new(const job_cfg *c, char *err, size_t esz) {
    if (!pk_usb_path_ok(c->usb)) {
        snprintf(err, esz, "invalid USB path");
        return NULL;
    }
    fs_sink *f = calloc(1, sizeof *f);
    if (!f) {
        snprintf(err, esz, "out of memory");
        return NULL;
    }
    f->cfg = *c;
    f->fd = -1;
    f->base.preflight = fs_preflight;
    f->base.exists = fs_exists;
    f->base.open = fs_open;
    f->base.write = fs_write;
    f->base.close = fs_close;
    f->base.verify = fs_verify;
    f->base.remove = fs_remove;
    f->base.destroy = fs_destroy;
    return &f->base;
}
