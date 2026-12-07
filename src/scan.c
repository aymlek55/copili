/*
 * Finds the installed packages on the console:
 *
 *   /user/app/<TITLE_ID>/<file>.pkg             base game   (normally app.pkg)
 *   /user/patch/<TITLE_ID>/<file>.pkg           update      (normally patch.pkg)
 *   /user/addcont/<TITLE_ID>/<label>/<file>.pkg DLC / add-on, one folder per entitlement
 *
 * The same layout is also looked for on extended storage (/mnt/ext0, /mnt/ext1).
 * A fake-signed package stays on the console as the original .pkg file it was
 * installed from, so a backup is a straight copy of those files. Games that were
 * installed from a disc or from the PlayStation Store have no such file and are
 * counted as "hidden" so the UI can explain why they are missing.
 */
#include "pkgbk.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

typedef struct {
    const char *tag;
    const char *prefix;
} root_t;

static const root_t g_roots[] = {
    {"int", ""},
    {"ext0", "/mnt/ext0"},
    {"ext1", "/mnt/ext1"},
};

typedef void (*dir_cb)(const char *name, const char *full, int is_dir, void *ctx);

static void each_entry(const char *dir, dir_cb cb, void *ctx) {
    DIR *d = opendir(dir);
    if (!d)
        return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        char full[PK_PATH];
        if (snprintf(full, sizeof full, "%s/%s", dir, e->d_name) >= (int)sizeof full)
            continue;
        struct stat st;
        if (stat(full, &st) != 0)
            continue;
        cb(e->d_name, full, S_ISDIR(st.st_mode), ctx);
    }
    closedir(d);
}

/* Title ids look like CUSA12345, PCAS00012, ITEM00001: four capitals, five capitals/digits. */
static int is_tid(const char *s) {
    if (strlen(s) != 9)
        return 0;
    for (int i = 0; i < 4; i++)
        if (s[i] < 'A' || s[i] > 'Z')
            return 0;
    for (int i = 4; i < 9; i++)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'A' && s[i] <= 'Z')))
            return 0;
    return 1;
}

static int has_pkg_ext(const char *n) {
    size_t l = strlen(n);
    return l > 4 && pk_strcasecmp(n + l - 4, ".pkg") == 0;
}

static int has_pkg_magic(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;
    unsigned char m[4];
    ssize_t r = read(fd, m, sizeof m);
    close(fd);
    return r == 4 && memcmp(m, "\x7f" "CNT", 4) == 0;
}

static title_t *get_title(library_t *lib, const char *stor, const char *tid) {
    for (int i = 0; i < lib->n; i++)
        if (!strcmp(lib->t[i].tid, tid) && !strcmp(lib->t[i].storage, stor))
            return &lib->t[i];
    if (lib->n == lib->cap) {
        int nc = lib->cap ? lib->cap * 2 : 32;
        title_t *np = realloc(lib->t, (size_t)nc * sizeof *np);
        if (!np)
            return NULL;
        lib->t = np;
        lib->cap = nc;
    }
    title_t *t = &lib->t[lib->n++];
    memset(t, 0, sizeof *t);
    pk_copy(t->tid, sizeof t->tid, tid);
    pk_copy(t->storage, sizeof t->storage, stor);
    return t;
}

typedef struct {
    library_t  *lib;
    const char *stor;
} tid_ctx;

static void on_tid_dir(const char *name, const char *full, int is_dir, void *vctx) {
    (void)full;
    tid_ctx *c = vctx;
    if (is_dir && is_tid(name))
        get_title(c->lib, c->stor, name);
}

typedef struct {
    title_t *t;
    kind_t   kind;
    char     label[96]; /* folder path below <TID>/ for DLC, "" otherwise */
    int      depth;     /* how many more directory levels may be descended */
} pkg_ctx;

static void on_pkg_file(const char *name, const char *full, int is_dir, void *vctx);

static void add_pkg(pkg_ctx *c, const char *name, const char *full) {
    struct stat st;
    if (stat(full, &st) != 0 || !S_ISREG(st.st_mode))
        return;

    title_t *t = c->t;
    if (t->n == t->cap) {
        int nc = t->cap ? t->cap * 2 : 4;
        item_t *np = realloc(t->items, (size_t)nc * sizeof *np);
        if (!np)
            return;
        t->items = np;
        t->cap = nc;
    }
    item_t *it = &t->items[t->n++];
    memset(it, 0, sizeof *it);
    it->kind = c->kind;
    pk_copy(it->path, sizeof it->path, full);
    pk_copy(it->file, sizeof it->file, name);
    pk_copy(it->label, sizeof it->label, c->label);
    it->size = (uint64_t)st.st_size;

    pkg_meta m;
    if (pkg_read_meta(full, &m) == 0) {
        it->ok = 1;
        pk_copy(it->cid, sizeof it->cid, m.content_id);
        if (m.have_sfo) {
            const char *v = m.sfo.app_ver[0] ? m.sfo.app_ver : m.sfo.version;
            pk_copy(it->ver, sizeof it->ver, v);
            pk_copy(it->name, sizeof it->name, m.sfo.title);
            /* DLC titles describe the DLC, not the game, so only base/update name the game. */
            if (c->kind != K_DLC && !t->name[0] && m.sfo.title[0])
                pk_copy(t->name, sizeof t->name, m.sfo.title);
        }
    }

    static const char *const kn[] = {"base", "update", "dlc"};
    char lab[96], fil[96];
    pk_copy(lab, sizeof lab, it->label);
    pk_copy(fil, sizeof fil, name);
    for (char *p = lab; *p; p++)
        if (*p == '|')
            *p = '_';
    for (char *p = fil; *p; p++)
        if (*p == '|')
            *p = '_';
    snprintf(it->key, sizeof it->key, "%s|%s|%s|%s|%s", t->storage, t->tid, kn[c->kind], lab, fil);
}

static void on_pkg_file(const char *name, const char *full, int is_dir, void *vctx) {
    pkg_ctx *c = vctx;
    if (is_dir) {
        if (c->depth <= 0)
            return;
        pkg_ctx sub = *c;
        sub.depth = c->depth - 1;
        if (c->label[0])
            snprintf(sub.label, sizeof sub.label, "%.60s/%.30s", c->label, name);
        else
            pk_copy(sub.label, sizeof sub.label, name);
        each_entry(full, on_pkg_file, &sub);
        return;
    }
    /* Anything named .pkg is listed (a broken one is flagged); other names only when the
     * file really starts with the package magic. */
    if (!has_pkg_ext(name) && !has_pkg_magic(full))
        return;
    add_pkg(c, name, full);
}

static int item_cmp(const void *a, const void *b) {
    const item_t *x = a, *y = b;
    if (x->kind != y->kind)
        return (int)x->kind - (int)y->kind;
    int c = pk_strcasecmp(x->label, y->label);
    return c ? c : pk_strcasecmp(x->file, y->file);
}

static int title_cmp(const void *a, const void *b) {
    const title_t *x = a, *y = b;
    int c = pk_strcasecmp(x->name, y->name);
    if (c)
        return c;
    c = strcmp(x->tid, y->tid);
    return c ? c : strcmp(x->storage, y->storage);
}

/* Name fallbacks for titles whose packages carry no readable param.sfo. */
static void name_from_sfo_file(title_t *t, const char *logical) {
    char real[PK_PATH];
    pk_path(real, sizeof real, logical);
    int fd = open(real, O_RDONLY);
    if (fd < 0)
        return;
    uint8_t buf[16384];
    ssize_t n = read(fd, buf, sizeof buf);
    close(fd);
    sfo_info s;
    if (n > 0 && sfo_parse(buf, (size_t)n, &s) == 0 && s.title[0])
        pk_copy(t->name, sizeof t->name, s.title);
}

static void fallback_name(title_t *t, const char *prefix) {
    char logical[PK_PATH];
    snprintf(logical, sizeof logical, "%.32s/user/appmeta/%.15s/param.sfo", prefix, t->tid);
    name_from_sfo_file(t, logical);
    if (!t->name[0]) {
        snprintf(logical, sizeof logical, "%.32s/user/app/%.15s/sce_sys/param.sfo", prefix, t->tid);
        name_from_sfo_file(t, logical);
    }
    if (!t->name[0])
        pk_copy(t->name, sizeof t->name, t->tid);
}

int scan_library(library_t *lib, char *err, size_t esz) {
    memset(lib, 0, sizeof *lib);

    char probe[PK_PATH];
    pk_path(probe, sizeof probe, "/user/app");
    DIR *d = opendir(probe);
    if (!d) {
        snprintf(err, esz,
                 "Cannot read /user/app (%s). The payload needs a jailbroken console and an ELF loader "
                 "that gives it full file system access.",
                 strerror(errno));
        return -1;
    }
    closedir(d);

    for (size_t r = 0; r < sizeof g_roots / sizeof g_roots[0]; r++) {
        const root_t *root = &g_roots[r];
        char logical[PK_PATH], app[PK_PATH], patch[PK_PATH], addc[PK_PATH];

        snprintf(logical, sizeof logical, "%s/user/app", root->prefix);
        pk_path(app, sizeof app, logical);
        snprintf(logical, sizeof logical, "%s/user/patch", root->prefix);
        pk_path(patch, sizeof patch, logical);
        snprintf(logical, sizeof logical, "%s/user/addcont", root->prefix);
        pk_path(addc, sizeof addc, logical);

        tid_ctx tc = {lib, root->tag};
        each_entry(app, on_tid_dir, &tc);
        each_entry(patch, on_tid_dir, &tc);
        each_entry(addc, on_tid_dir, &tc);

        for (int i = 0; i < lib->n; i++) {
            title_t *t = &lib->t[i];
            if (strcmp(t->storage, root->tag) != 0 || t->n > 0)
                continue;
            char dir[PK_PATH];

            pkg_ctx c;
            memset(&c, 0, sizeof c);
            c.t = t;
            c.kind = K_BASE;
            c.depth = 0;
            snprintf(dir, sizeof dir, "%.600s/%.15s", app, t->tid);
            each_entry(dir, on_pkg_file, &c);

            c.kind = K_UPDATE;
            snprintf(dir, sizeof dir, "%.600s/%.15s", patch, t->tid);
            each_entry(dir, on_pkg_file, &c);

            /* DLC: <TID>/<label>/<file>.pkg, plus any .pkg directly inside <TID>/ */
            c.kind = K_DLC;
            c.depth = 3;
            snprintf(dir, sizeof dir, "%.600s/%.15s", addc, t->tid);
            each_entry(dir, on_pkg_file, &c);

            if (t->n > 1)
                qsort(t->items, (size_t)t->n, sizeof *t->items, item_cmp);
            if (!t->name[0])
                fallback_name(t, root->prefix);
        }
    }

    /* Titles without any package file are not backup candidates: drop and count them. */
    int w = 0;
    for (int i = 0; i < lib->n; i++) {
        if (lib->t[i].n == 0) {
            free(lib->t[i].items);
            lib->hidden++;
            continue;
        }
        if (w != i)
            lib->t[w] = lib->t[i];
        w++;
    }
    lib->n = w;

    if (lib->n > 1)
        qsort(lib->t, (size_t)lib->n, sizeof *lib->t, title_cmp);
    return 0;
}

void lib_free(library_t *lib) {
    for (int i = 0; i < lib->n; i++)
        free(lib->t[i].items);
    free(lib->t);
    memset(lib, 0, sizeof *lib);
}

item_t *lib_find(library_t *lib, const char *key, title_t **title_out) {
    for (int i = 0; i < lib->n; i++) {
        title_t *t = &lib->t[i];
        for (int k = 0; k < t->n; k++) {
            if (!strcmp(t->items[k].key, key)) {
                if (title_out)
                    *title_out = t;
                return &t->items[k];
            }
        }
    }
    return NULL;
}
