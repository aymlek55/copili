/*
 * Backup job engine: one worker thread copies the selected files to a sink and
 * keeps the progress state that the web UI polls.
 */
#include "pkgbk.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#ifdef PKGBK_HOST
/* Benchmark-only: simulate a console disk of a given read speed, so the effect
 * of overlapping the source read with the destination write can be measured
 * on a PC. Unset by default; never compiled into the console build. */
static void bench_throttle_read(size_t n) {
    static long rate = -2;
    if (rate == -2) {
        const char *e = getenv("PKGBK_BENCH_READ_BPS");
        rate = (e && atol(e) > 0) ? atol(e) : -1;
    }
    if (rate > 0 && n > 0) {
        uint64_t us = ((uint64_t)n * 1000000ULL) / (uint64_t)rate;
        usleep((useconds_t)(us > 2000000ULL ? 2000000ULL : us));
    }
}
#endif

enum { TS_PENDING, TS_RUNNING, TS_VERIFYING, TS_DONE, TS_SKIPPED, TS_FAILED, TS_CANCELLED, TS_NOTRUN };
static const char *const TS_NAME[] = {"pending", "running",   "verifying", "done",
                                      "skipped", "failed",    "cancelled", "not_run"};

enum { JS_IDLE, JS_RUNNING, JS_DONE, JS_ERRORS, JS_CANCELLED, JS_FAILED };
static const char *const JS_NAME[] = {"idle", "running", "done", "done_with_errors", "cancelled", "failed"};

#define SMP 12
#define LOG_N 60
#define LOG_W 220

typedef struct {
    task_t   t;
    int      state;
    uint64_t done;
    uint32_t crc;
    int      have_crc;
    int      verified;
    uint64_t ms;
    char     err[240];
} jtask_t;

static struct {
    int      state;
    int      cancel;
    job_cfg  cfg;
    char     dest[320];
    jtask_t *tasks;
    int      n;
    uint64_t total, done_bytes, moved;
    int      cur, nok, nskip, nfail;
    uint64_t t_start, t_end;
    uint64_t smp_t[SMP], smp_b[SMP];
    int      smp_head, smp_n;
    double   speed;
    char     msg[500];
    char     log[LOG_N][LOG_W];
    int      log_head, log_n;
} J;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

/* ----------------------------------------------------------------- helpers */
static void jlog(const char *fmt, ...) PK_PRINTF(1, 2);
static void jlog(const char *fmt, ...) {
    char line[LOG_W];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    pk_logf("%s", line);
    pthread_mutex_lock(&g_mu);
    int idx = (J.log_head + J.log_n) % LOG_N;
    if (J.log_n == LOG_N)
        J.log_head = (J.log_head + 1) % LOG_N;
    else
        J.log_n++;
    pk_copy(J.log[idx], LOG_W, line);
    pthread_mutex_unlock(&g_mu);
}

/* caller holds g_mu */
static void speed_sample(uint64_t now) {
    if (J.smp_n) {
        int last = (J.smp_head + J.smp_n - 1) % SMP;
        if (now - J.smp_t[last] < 400)
            return;
    }
    if (J.smp_n == SMP) {
        J.smp_head = (J.smp_head + 1) % SMP;
        J.smp_n--;
    }
    int idx = (J.smp_head + J.smp_n) % SMP;
    J.smp_t[idx] = now;
    J.smp_b[idx] = J.moved;
    J.smp_n++;
    if (J.smp_n >= 2) {
        uint64_t dt = J.smp_t[idx] - J.smp_t[J.smp_head];
        if (dt > 0)
            J.speed = (double)(J.smp_b[idx] - J.smp_b[J.smp_head]) * 1000.0 / (double)dt;
    }
}

static int cancel_requested(void) {
    pthread_mutex_lock(&g_mu);
    int c = J.cancel;
    pthread_mutex_unlock(&g_mu);
    return c;
}

static void set_state(int idx, int st) {
    pthread_mutex_lock(&g_mu);
    J.tasks[idx].state = st;
    pthread_mutex_unlock(&g_mu);
}

/* --------------------------------------------------------------- describing */
void job_describe(const job_cfg *c, char *out, size_t sz) {
    const char *f = c->folder[0] == '/' ? c->folder + 1 : c->folder;
    switch (c->type) {
    case DEST_USB:
        snprintf(out, sz, "USB drive %s%s%s", c->usb, f[0] ? "/" : "", f);
        break;
    case DEST_FTP:
        snprintf(out, sz, "FTP server %s:%d%s%s", c->host, c->port, f[0] ? "/" : "", f);
        break;
    case DEST_HTTP:
        snprintf(out, sz, "HTTP server %s:%d%s (%s)", c->host, c->port, c->url_path, c->method);
        break;
    default:
        snprintf(out, sz, "unknown destination");
    }
}

sink_t *sink_create(const job_cfg *c, char *err, size_t esz) {
    switch (c->type) {
    case DEST_USB:  return fs_sink_new(c, err, esz);
    case DEST_FTP:  return ftp_sink_new(c, err, esz);
    case DEST_HTTP: return http_sink_new(c, err, esz);
    default:
        snprintf(err, esz, "unknown destination type");
        return NULL;
    }
}

/* ------------------------------------------------------------- the worker */
/*
 * Reading the source file and writing it to the sink used to happen strictly
 * one chunk at a time: read, then write, then read the next chunk. Whichever
 * side was slower (the console's internal disk, or the destination) set the
 * pace for the other, so the two never ran at once.
 *
 * This two-slot pipeline lets a small reader thread read the next chunk from
 * the console disk while the worker thread is still writing the previous one
 * to the sink. Only the read side moves to its own thread; sink->write (and
 * everything else a sink does) still runs on the single worker thread exactly
 * as before, so fs/ftp/http sinks need no changes and no thread-safety of
 * their own.
 */
enum { SLOT_EMPTY, SLOT_FULL, SLOT_EOF, SLOT_ERR };

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    uint8_t *data[2];
    size_t   len[2];
    int      state[2];
    int      rd_errno[2];  /* set on SLOT_ERR; 0 means "source ended early" rather than a read() error */
    int      stop;         /* consumer asks the reader to give up (cancel, or a write error) */
    int      fd;
    uint64_t remaining;
} pipe2_t;

static void pipe2_init(pipe2_t *p, int fd, uint64_t size, uint8_t *b0, uint8_t *b1) {
    pthread_mutex_init(&p->mu, NULL);
    pthread_cond_init(&p->cv, NULL);
    p->data[0] = b0;
    p->data[1] = b1;
    p->len[0] = p->len[1] = 0;
    p->state[0] = p->state[1] = SLOT_EMPTY;
    p->rd_errno[0] = p->rd_errno[1] = 0;
    p->stop = 0;
    p->fd = fd;
    p->remaining = size;
}

static void pipe2_destroy(pipe2_t *p) {
    pthread_mutex_destroy(&p->mu);
    pthread_cond_destroy(&p->cv);
}

static void *pipe2_reader(void *arg) {
    pipe2_t *p = arg;
    int slot = 0;
    for (;;) {
        pthread_mutex_lock(&p->mu);
        while (p->state[slot] != SLOT_EMPTY && !p->stop)
            pthread_cond_wait(&p->cv, &p->mu);
        if (p->stop) {
            pthread_mutex_unlock(&p->mu);
            return NULL;
        }
        uint64_t remaining = p->remaining;
        int fd = p->fd;
        pthread_mutex_unlock(&p->mu);

        if (remaining == 0) {
            pthread_mutex_lock(&p->mu);
            p->state[slot] = SLOT_EOF;
            pthread_cond_broadcast(&p->cv);
            pthread_mutex_unlock(&p->mu);
            return NULL;
        }

        size_t want = remaining > PK_CHUNK ? (size_t)PK_CHUNK : (size_t)remaining;
        size_t got = 0;
        int rd_err = 0;
        while (got < want) {
            ssize_t r = read(fd, p->data[slot] + got, want - got);
            if (r < 0) {
                if (errno == EINTR)
                    continue;
                rd_err = errno;
                break;
            }
            if (r == 0)
                break; /* short read, no error: source file is shorter than expected */
            got += (size_t)r;
        }
#ifdef PKGBK_HOST
        bench_throttle_read(got); /* outside the lock: must not hold up the consumer while "reading" */
#endif

        pthread_mutex_lock(&p->mu);
        if (rd_err) {
            p->rd_errno[slot] = rd_err;
            p->state[slot] = SLOT_ERR;
        } else if (got < want) {
            p->rd_errno[slot] = 0;
            p->state[slot] = SLOT_ERR;
        } else {
            p->len[slot] = got;
            p->remaining -= got;
            p->state[slot] = SLOT_FULL;
        }
        pthread_cond_broadcast(&p->cv);
        int stop_now = p->stop || p->state[slot] == SLOT_ERR;
        pthread_mutex_unlock(&p->mu);
        if (stop_now)
            return NULL;
        slot ^= 1;
    }
}

/* Returns 0 ok, -1 file-level error, -2 fatal error, -3 cancelled. */
static int copy_one(sink_t *sink, const job_cfg *cfg, int idx, const task_t *t, uint8_t *bufs[2], char *err,
                    size_t esz) {
    int fd = open(t->path, O_RDONLY);
    if (fd < 0) {
        snprintf(err, esz, "cannot read the source file: %s", strerror(errno));
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) == 0 && (uint64_t)st.st_size != t->size) {
        close(fd);
        snprintf(err, esz, "the file changed since the list was loaded (is the game updating?). Refresh the list.");
        return -1;
    }

    int rc = sink->open(sink, t->rel, t->size, err, esz);
    if (rc) {
        close(fd);
        return rc;
    }

    const int want_crc = cfg->verify && cfg->type == DEST_USB;
    uint32_t crc = 0;
    int result = 0;

    pipe2_t pipe;
    pipe2_init(&pipe, fd, t->size, bufs[0], bufs[1]);
    pthread_t rth;
    int piped = (pthread_create(&rth, NULL, pipe2_reader, &pipe) == 0);

    if (!piped) {
        /* Never expected (a payload-sized thread stack is tiny), but a backup
         * tool should finish the copy rather than fail outright over it: fall
         * back to the old one-buffer-at-a-time loop. */
        uint64_t off = 0;
        while (off < t->size) {
            if (cancel_requested()) {
                result = -3;
                break;
            }
            size_t want = (t->size - off) > PK_CHUNK ? PK_CHUNK : (size_t)(t->size - off);
            ssize_t r = read(fd, bufs[0], want);
            if (r < 0 && errno == EINTR)
                continue;
            if (r < 0) {
                snprintf(err, esz, "read error on the console disk: %s", strerror(errno));
                result = -1;
                break;
            }
            if (r == 0) {
                snprintf(err, esz, "the source file ended early (it is shorter than expected)");
                result = -1;
                break;
            }
            if (want_crc)
                crc = pk_crc32(crc, bufs[0], (size_t)r);
            rc = sink->write(sink, bufs[0], (size_t)r, err, esz);
            if (rc) {
                result = rc;
                break;
            }
            off += (uint64_t)r;

            pthread_mutex_lock(&g_mu);
            J.tasks[idx].done += (uint64_t)r;
            J.done_bytes += (uint64_t)r;
            J.moved += (uint64_t)r;
            speed_sample(pk_now_ms());
            pthread_mutex_unlock(&g_mu);
        }
    } else {
        int slot = 0;
        for (;;) {
            if (cancel_requested()) {
                pthread_mutex_lock(&pipe.mu);
                pipe.stop = 1;
                pthread_cond_broadcast(&pipe.cv);
                pthread_mutex_unlock(&pipe.mu);
                result = -3;
                break;
            }

            pthread_mutex_lock(&pipe.mu);
            while (pipe.state[slot] == SLOT_EMPTY)
                pthread_cond_wait(&pipe.cv, &pipe.mu);
            int st = pipe.state[slot];
            size_t len = pipe.len[slot];
            int rerrno = pipe.rd_errno[slot];
            pthread_mutex_unlock(&pipe.mu);

            if (st == SLOT_EOF)
                break; /* whole file has been read and handed off */
            if (st == SLOT_ERR) {
                if (rerrno)
                    snprintf(err, esz, "read error on the console disk: %s", strerror(rerrno));
                else
                    snprintf(err, esz, "the source file ended early (it is shorter than expected)");
                result = -1;
                break;
            }

            if (want_crc)
                crc = pk_crc32(crc, pipe.data[slot], len);
            rc = sink->write(sink, pipe.data[slot], len, err, esz);

            pthread_mutex_lock(&pipe.mu);
            pipe.state[slot] = SLOT_EMPTY; /* slot is free for the reader again */
            if (rc)
                pipe.stop = 1;
            pthread_cond_broadcast(&pipe.cv);
            pthread_mutex_unlock(&pipe.mu);

            if (rc) {
                result = rc;
                break;
            }

            pthread_mutex_lock(&g_mu);
            J.tasks[idx].done += (uint64_t)len;
            J.done_bytes += (uint64_t)len;
            J.moved += (uint64_t)len;
            speed_sample(pk_now_ms());
            pthread_mutex_unlock(&g_mu);

            slot ^= 1;
        }
        pthread_join(rth, NULL); /* every exit path above leaves the reader about to return */
    }
    pipe2_destroy(&pipe);
    close(fd);

    if (result == 0) {
        rc = sink->close(sink, 1, err, esz);
        if (rc)
            result = rc;
    } else {
        char ignore[64];
        (void)sink->close(sink, 0, ignore, sizeof ignore);
    }

    if (result == 0 && cfg->verify) {
        set_state(idx, TS_VERIFYING);
        rc = sink->verify(sink, t->rel, t->size, crc, want_crc, err, esz);
        if (rc) {
            (void)sink->remove(sink, t->rel); /* never leave a copy that failed verification */
            result = rc;
        } else {
            pthread_mutex_lock(&g_mu);
            J.tasks[idx].verified = 1;
            pthread_mutex_unlock(&g_mu);
        }
    }
    if (result == 0 && want_crc) {
        pthread_mutex_lock(&g_mu);
        J.tasks[idx].crc = crc;
        J.tasks[idx].have_crc = 1;
        pthread_mutex_unlock(&g_mu);
    }
    return result;
}

static void *worker(void *arg) {
    (void)arg;
    char err[400] = "";

    pthread_mutex_lock(&g_mu);
    job_cfg cfg = J.cfg;
    int n = J.n;
    uint64_t total = J.total;
    pthread_mutex_unlock(&g_mu);

    task_t *ts = calloc((size_t)n, sizeof *ts);
    uint8_t *bufs[2] = { malloc(PK_CHUNK), malloc(PK_CHUNK) }; /* double-buffered: one read, one write, at once */
    sink_t *sink = NULL;
    int final_state = JS_DONE;
    int fatal = 0;

    if (!ts || !bufs[0] || !bufs[1]) {
        snprintf(err, sizeof err, "out of memory");
        fatal = 1;
        goto finish;
    }
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < n; i++)
        ts[i] = J.tasks[i].t;
    pthread_mutex_unlock(&g_mu);

    sink = sink_create(&cfg, err, sizeof err);
    if (!sink) {
        fatal = 1;
        goto finish;
    }
    if (sink->preflight(sink, ts, n, total, err, sizeof err) != 0) {
        fatal = 1;
        goto finish;
    }

    for (int i = 0; i < n; i++) {
        const task_t *t = &ts[i];
        char sz[32];
        pk_fmt_size(sz, sizeof sz, t->size);

        pthread_mutex_lock(&g_mu);
        if (J.cancel) {
            for (int k = i; k < n; k++)
                J.tasks[k].state = TS_CANCELLED;
            pthread_mutex_unlock(&g_mu);
            final_state = JS_CANCELLED;
            break;
        }
        J.cur = i;
        J.tasks[i].state = TS_RUNNING;
        uint64_t t0 = pk_now_ms();
        pthread_mutex_unlock(&g_mu);

        if (cfg.skip_existing && sink->exists(sink, t->rel, t->size)) {
            pthread_mutex_lock(&g_mu);
            J.tasks[i].state = TS_SKIPPED;
            J.tasks[i].done = t->size;
            J.done_bytes += t->size;
            J.nskip++;
            pthread_mutex_unlock(&g_mu);
            jlog("Skipped (already at the destination): %s", t->label);
            continue;
        }

        jlog("Copying %s (%s)", t->label, sz);
        err[0] = 0;
        int rc = copy_one(sink, &cfg, i, t, bufs, err, sizeof err);

        pthread_mutex_lock(&g_mu);
        uint64_t took = pk_now_ms() - t0;
        J.tasks[i].ms = took;
        if (rc == 0) {
            J.tasks[i].state = TS_DONE;
            J.nok++;
        } else if (rc == -3) {
            J.done_bytes -= J.tasks[i].done;
            J.tasks[i].done = 0;
            for (int k = i; k < n; k++)
                J.tasks[k].state = TS_CANCELLED;
            final_state = JS_CANCELLED;
        } else {
            J.done_bytes -= J.tasks[i].done;
            J.tasks[i].done = 0;
            J.tasks[i].state = TS_FAILED;
            pk_copy(J.tasks[i].err, sizeof J.tasks[i].err, err);
            J.nfail++;
        }
        pthread_mutex_unlock(&g_mu);

        if (rc == 0) {
            double secs = took ? (double)took / 1000.0 : 0.001;
            char sp[32];
            pk_fmt_size(sp, sizeof sp, (uint64_t)((double)t->size / secs));
            jlog("Done: %s (%s in %.0fs, %s/s%s)", t->label, sz, secs, sp,
                 cfg.verify ? ", verified" : "");
        } else if (rc == -3) {
            jlog("Cancelled while copying %s", t->label);
            break;
        } else {
            jlog("FAILED: %s: %s", t->label, err);
            if (rc == -2) {
                fatal = 1;
                pthread_mutex_lock(&g_mu);
                for (int k = i + 1; k < n; k++) {
                    J.tasks[k].state = TS_NOTRUN;
                    pk_copy(J.tasks[k].err, sizeof J.tasks[k].err, "not attempted: the job was stopped");
                }
                pthread_mutex_unlock(&g_mu);
                break;
            }
        }
    }

finish:
    if (sink)
        sink->destroy(sink);
    free(bufs[0]);
    free(bufs[1]);
    free(ts);

    pthread_mutex_lock(&g_mu);
    J.cur = -1;
    J.t_end = pk_now_ms();
    uint64_t secs = (J.t_end - J.t_start) / 1000;
    char moved[32];
    pk_fmt_size(moved, sizeof moved, J.moved);
    if (fatal) {
        final_state = JS_FAILED;
        if (err[0]) {
            pk_copy(J.msg, sizeof J.msg, err);
        } else {
            pk_copy(J.msg, sizeof J.msg, "The backup stopped because of an error.");
        }
        for (int i = 0; i < J.n; i++)
            if (J.tasks[i].state == TS_PENDING || J.tasks[i].state == TS_RUNNING) {
                J.tasks[i].state = TS_NOTRUN;
                if (!J.tasks[i].err[0])
                    pk_copy(J.tasks[i].err, sizeof J.tasks[i].err, "not attempted: the job was stopped");
            }
    } else if (final_state == JS_CANCELLED) {
        snprintf(J.msg, sizeof J.msg, "Cancelled. %d file(s) were completed before stopping.", J.nok + J.nskip);
    } else if (J.nfail) {
        final_state = JS_ERRORS;
        snprintf(J.msg, sizeof J.msg, "Finished with errors: %d file(s) copied, %d skipped, %d failed.", J.nok,
                 J.nskip, J.nfail);
    } else {
        snprintf(J.msg, sizeof J.msg, "Finished: %d file(s) copied%s (%s in %llum %02llus).", J.nok,
                 J.nskip ? ", the rest were already there" : "", moved, (unsigned long long)(secs / 60),
                 (unsigned long long)(secs % 60));
    }
    J.state = final_state;
    char summary[500];
    pk_copy(summary, sizeof summary, J.msg);
    pthread_mutex_unlock(&g_mu);

    jlog("%s", summary);
    pk_notify(PKGBK_NAME ": %s", summary);
    return NULL;
}

/* ------------------------------------------------------------- public API */
int job_start(const job_cfg *cfg, const task_t *tasks, int n, char *err, size_t esz) {
    if (n <= 0) {
        snprintf(err, esz, "Nothing is selected.");
        return -1;
    }
    pthread_mutex_lock(&g_mu);
    if (J.state == JS_RUNNING) {
        pthread_mutex_unlock(&g_mu);
        snprintf(err, esz, "A backup is already running.");
        return -2;
    }
    free(J.tasks);
    J.tasks = calloc((size_t)n, sizeof *J.tasks);
    if (!J.tasks) {
        J.n = 0;
        pthread_mutex_unlock(&g_mu);
        snprintf(err, esz, "Out of memory.");
        return -1;
    }
    uint64_t total = 0;
    for (int i = 0; i < n; i++) {
        J.tasks[i].t = tasks[i];
        J.tasks[i].state = TS_PENDING;
        total += tasks[i].size;
    }
    J.n = n;
    J.total = total;
    J.done_bytes = J.moved = 0;
    J.cur = -1;
    J.nok = J.nskip = J.nfail = 0;
    J.cfg = *cfg;
    job_describe(cfg, J.dest, sizeof J.dest);
    J.cancel = 0;
    J.msg[0] = 0;
    J.log_head = J.log_n = 0;
    J.smp_head = J.smp_n = 0;
    J.speed = 0;
    J.t_start = pk_now_ms();
    J.t_end = 0;
    J.state = JS_RUNNING;
    speed_sample(J.t_start);

    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&at, 512 * 1024);
    pthread_t th;
    int rc = pthread_create(&th, &at, worker, NULL);
    pthread_attr_destroy(&at);
    if (rc != 0) {
        J.state = JS_IDLE;
        pthread_mutex_unlock(&g_mu);
        snprintf(err, esz, "Could not start the copy thread (error %d).", rc);
        return -1;
    }
    char sz[32], d[320];
    pk_fmt_size(sz, sizeof sz, total);
    pk_copy(d, sizeof d, J.dest);
    pthread_mutex_unlock(&g_mu);

    jlog("Started: %d file(s), %s, to %s", n, sz, d);
    return 0;
}

void job_cancel(void) {
    pthread_mutex_lock(&g_mu);
    if (J.state == JS_RUNNING)
        J.cancel = 1;
    pthread_mutex_unlock(&g_mu);
}

int job_running(void) {
    pthread_mutex_lock(&g_mu);
    int r = J.state == JS_RUNNING;
    pthread_mutex_unlock(&g_mu);
    return r;
}

void job_status_json(sb_t *sb, int with_tasks) {
    pthread_mutex_lock(&g_mu);
    uint64_t now = pk_now_ms();
    uint64_t elapsed = J.state == JS_IDLE ? 0 : ((J.state == JS_RUNNING ? now : J.t_end) - J.t_start);
    /* Speed is only meaningful while bytes are moving: report 0 when idle or stalled (e.g. verifying). */
    double speed = J.speed;
    if (J.state != JS_RUNNING || (J.smp_n && now - J.smp_t[(J.smp_head + J.smp_n - 1) % SMP] > 3000))
        speed = 0;
    long long eta = -1;
    if (J.state == JS_RUNNING && speed > 1.0 && J.total >= J.done_bytes)
        eta = (long long)((double)(J.total - J.done_bytes) / speed);

    sb_puts(sb, "{\"state\":");
    sb_json(sb, JS_NAME[J.state]);
    sb_puts(sb, ",\"dest\":");
    sb_json(sb, J.dest);
    sb_addf(sb, ",\"verify\":%s", J.cfg.verify ? "true" : "false");
    sb_addf(sb, ",\"elapsed_ms\":%llu,\"total_bytes\":%llu,\"done_bytes\":%llu,\"speed\":%.0f,\"eta_s\":%lld",
            (unsigned long long)elapsed, (unsigned long long)J.total, (unsigned long long)J.done_bytes, speed, eta);
    sb_addf(sb, ",\"files_total\":%d,\"files_done\":%d,\"files_skipped\":%d,\"files_failed\":%d,\"current\":%d", J.n,
            J.nok, J.nskip, J.nfail, J.cur);
    sb_puts(sb, ",\"msg\":");
    sb_json(sb, J.msg);

    if (with_tasks) {
        sb_puts(sb, ",\"tasks\":[");
        for (int i = 0; i < J.n; i++) {
            const jtask_t *t = &J.tasks[i];
            if (i)
                sb_puts(sb, ",");
            sb_puts(sb, "{\"label\":");
            sb_json(sb, t->t.label);
            sb_puts(sb, ",\"rel\":");
            sb_json(sb, t->t.rel);
            sb_addf(sb, ",\"kind\":\"%s\",\"size\":%llu,\"done\":%llu,\"state\":",
                    t->t.kind == K_UPDATE ? "update" : (t->t.kind == K_DLC ? "dlc" : "base"),
                    (unsigned long long)t->t.size, (unsigned long long)t->done);
            sb_json(sb, TS_NAME[t->state]);
            sb_puts(sb, ",\"err\":");
            sb_json(sb, t->err);
            sb_addf(sb, ",\"verified\":%s", t->verified ? "true" : "false");
            if (t->have_crc)
                sb_addf(sb, ",\"crc\":\"%08x\"", (unsigned)t->crc);
            sb_puts(sb, "}");
        }
        sb_puts(sb, "],\"log\":[");
        for (int i = 0; i < J.log_n; i++) {
            if (i)
                sb_puts(sb, ",");
            sb_json(sb, J.log[(J.log_head + i) % LOG_N]);
        }
        sb_puts(sb, "]");
    }
    sb_puts(sb, "}");
    pthread_mutex_unlock(&g_mu);
}

/* ---------------------------------------------------------- connection test */
int job_selftest(const job_cfg *cfg, char *msg, size_t msz) {
    if (job_running()) {
        snprintf(msg, msz, "A backup is running right now. Wait for it to finish before testing.");
        return -1;
    }
    char err[300] = "";
    sink_t *s = sink_create(cfg, err, sizeof err);
    if (!s) {
        snprintf(msg, msz, "%s", err);
        return -1;
    }
    static const char payload[] = "copili-selftest\n"; /* 16 bytes */
    const char *name = ".copili-test";
    int rc = s->preflight(s, NULL, 0, 0, err, sizeof err);
    if (!rc)
        rc = s->open(s, name, 16, err, sizeof err);
    if (!rc) {
        rc = s->write(s, payload, 16, err, sizeof err);
        if (rc) {
            char ig[64];
            (void)s->close(s, 0, ig, sizeof ig);
        } else {
            rc = s->close(s, 1, err, sizeof err);
        }
    }
    if (!rc) {
        rc = s->verify(s, name, 16, pk_crc32(0, payload, 16), cfg->type == DEST_USB, err, sizeof err);
        (void)s->remove(s, name);
    }
    s->destroy(s);
    if (rc) {
        snprintf(msg, msz, "%s", err[0] ? err : "The destination test failed.");
        return -1;
    }
    char d[320];
    job_describe(cfg, d, sizeof d);
    snprintf(msg, msz, "Connected to %s. A test file was written and removed, so uploads will work.", d);
    return 0;
}
