/* param.sfo ("PSF") parser: pulls out the few string fields we display. */
#include "pkgbk.h"

#include <string.h>

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

int sfo_parse(const uint8_t *b, size_t n, sfo_info *out) {
    memset(out, 0, sizeof *out);
    if (n < 0x14 || memcmp(b, "\0PSF", 4) != 0)
        return -1;
    uint32_t key_tab = rd32(b + 8);
    uint32_t dat_tab = rd32(b + 12);
    uint32_t count = rd32(b + 16);
    if (count > 256 || 0x14u + (size_t)count * 16 > n)
        return -1;

    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = b + 0x14 + (size_t)i * 16;
        uint16_t koff = rd16(e);
        uint16_t fmt = rd16(e + 2);
        uint32_t len = rd32(e + 4);
        uint32_t doff = rd32(e + 12);

        size_t kpos = (size_t)key_tab + koff;
        size_t dpos = (size_t)dat_tab + doff;
        if (kpos >= n || dpos > n || len > n - dpos)
            continue;
        if (fmt != 0x0204 && fmt != 0x0004) /* only UTF-8 string fields */
            continue;

        const char *key = (const char *)b + kpos;
        size_t klen = pk_strnlen(key, n - kpos);
        if (klen == n - kpos) /* not terminated inside the buffer */
            continue;

        const char *val = (const char *)b + dpos;
        size_t vlen = pk_strnlen(val, len);

        char *dst = NULL;
        size_t dsz = 0;
        if (!strcmp(key, "TITLE")) {
            dst = out->title;
            dsz = sizeof out->title;
        } else if (!strcmp(key, "TITLE_ID")) {
            dst = out->title_id;
            dsz = sizeof out->title_id;
        } else if (!strcmp(key, "CONTENT_ID")) {
            dst = out->content_id;
            dsz = sizeof out->content_id;
        } else if (!strcmp(key, "CATEGORY")) {
            dst = out->category;
            dsz = sizeof out->category;
        } else if (!strcmp(key, "APP_VER")) {
            dst = out->app_ver;
            dsz = sizeof out->app_ver;
        } else if (!strcmp(key, "VERSION")) {
            dst = out->version;
            dsz = sizeof out->version;
        }
        if (dst) {
            size_t c = vlen < dsz - 1 ? vlen : dsz - 1;
            memcpy(dst, val, c);
            dst[c] = 0;
        }
    }
    return 0;
}
