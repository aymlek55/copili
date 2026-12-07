/* Reads just enough of a .pkg to validate it and find its title / version. */
#include "pkgbk.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>

static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int read_at(int fd, uint64_t off, void *buf, size_t n) {
    if (lseek(fd, (off_t)off, SEEK_SET) == (off_t)-1)
        return -1;
    uint8_t *p = buf;
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r <= 0)
            return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

int pkg_read_meta(const char *path, pkg_meta *m) {
    memset(m, 0, sizeof *m);
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;

    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return -1;
    }
    uint64_t fsz = (uint64_t)st.st_size;

    /* PS4 PKG header: "\x7fCNT", all integers big endian. */
    uint8_t h[0x80];
    if (fsz < sizeof h || read_at(fd, 0, h, sizeof h) != 0 || memcmp(h, "\x7f" "CNT", 4) != 0) {
        close(fd);
        return -1;
    }

    memcpy(m->content_id, h + 0x40, 36);
    m->content_id[36] = 0;
    for (int i = 0; i < 36; i++)
        if ((unsigned char)m->content_id[i] < 0x20 || (unsigned char)m->content_id[i] > 0x7e)
            m->content_id[i] = i < 1 ? '?' : 0;

    /* Entry table (0x20 bytes per entry); entry id 0x1000 is param.sfo and is not encrypted. */
    uint32_t count = be32(h + 0x10);
    uint32_t toff = be32(h + 0x18);
    if (count > 0 && count <= 1024 && (uint64_t)toff + (uint64_t)count * 32 <= fsz) {
        uint8_t *tab = malloc((size_t)count * 32);
        if (tab && read_at(fd, toff, tab, (size_t)count * 32) == 0) {
            for (uint32_t i = 0; i < count; i++) {
                const uint8_t *e = tab + (size_t)i * 32;
                if (be32(e) != 0x1000)
                    continue;
                uint32_t so = be32(e + 16), ss = be32(e + 20);
                if (ss >= 0x20 && ss <= 65536 && (uint64_t)so + ss <= fsz) {
                    uint8_t *sfo = malloc(ss);
                    if (sfo && read_at(fd, so, sfo, ss) == 0 && sfo_parse(sfo, ss, &m->sfo) == 0)
                        m->have_sfo = 1;
                    free(sfo);
                }
                break;
            }
        }
        free(tab);
    }
    close(fd);
    return 0;
}
