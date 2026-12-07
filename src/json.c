/* Minimal JSON parser for the (small) request bodies the web UI sends. */
#include "pkgbk.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *s;
    size_t      n, i;
    int         depth;
    int         nodes;
} jp_t;

static jv *jnew(jp_t *p, jt_t t) {
    if (++p->nodes > 4096)
        return NULL;
    jv *v = calloc(1, sizeof *v);
    if (v)
        v->t = t;
    return v;
}

static void skip_ws(jp_t *p) {
    while (p->i < p->n && (p->s[p->i] == ' ' || p->s[p->i] == '\t' || p->s[p->i] == '\n' || p->s[p->i] == '\r'))
        p->i++;
}

static int hex4(const char *s, uint32_t *out) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        char c = s[i];
        v <<= 4;
        if (c >= '0' && c <= '9')
            v |= (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f')
            v |= (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F')
            v |= (uint32_t)(c - 'A' + 10);
        else
            return 0;
    }
    *out = v;
    return 1;
}

static size_t put_utf8(char *o, uint32_t cp) {
    if (cp < 0x80) {
        o[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        o[0] = (char)(0xC0 | (cp >> 6));
        o[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        o[0] = (char)(0xE0 | (cp >> 12));
        o[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        o[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    o[0] = (char)(0xF0 | (cp >> 18));
    o[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    o[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    o[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/* Parses a string starting at the opening quote; returns malloc'd UTF-8 or NULL. */
static char *parse_string(jp_t *p) {
    if (p->i >= p->n || p->s[p->i] != '"')
        return NULL;
    p->i++;
    char *out = malloc(p->n - p->i + 1);
    if (!out)
        return NULL;
    size_t o = 0;
    while (p->i < p->n) {
        char c = p->s[p->i++];
        if (c == '"') {
            out[o] = 0;
            return out;
        }
        if ((unsigned char)c < 0x20)
            break;
        if (c != '\\') {
            out[o++] = c;
            continue;
        }
        if (p->i >= p->n)
            break;
        c = p->s[p->i++];
        switch (c) {
        case '"':  out[o++] = '"'; break;
        case '\\': out[o++] = '\\'; break;
        case '/':  out[o++] = '/'; break;
        case 'b':  out[o++] = '\b'; break;
        case 'f':  out[o++] = '\f'; break;
        case 'n':  out[o++] = '\n'; break;
        case 'r':  out[o++] = '\r'; break;
        case 't':  out[o++] = '\t'; break;
        case 'u': {
            uint32_t cp;
            if (p->i + 4 > p->n || !hex4(p->s + p->i, &cp))
                goto bad;
            p->i += 4;
            if (cp >= 0xD800 && cp <= 0xDBFF) {
                uint32_t lo;
                if (p->i + 6 <= p->n && p->s[p->i] == '\\' && p->s[p->i + 1] == 'u' &&
                    hex4(p->s + p->i + 2, &lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    p->i += 6;
                } else {
                    cp = 0xFFFD;
                }
            } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                cp = 0xFFFD;
            }
            o += put_utf8(out + o, cp);
            break;
        }
        default:
            goto bad;
        }
    }
bad:
    free(out);
    return NULL;
}

static jv *parse_value(jp_t *p);

static jv *parse_container(jp_t *p, int is_obj) {
    char close = is_obj ? '}' : ']';
    jv *v = jnew(p, is_obj ? JT_OBJ : JT_ARR);
    if (!v)
        return NULL;
    p->i++; /* [ or { */
    if (++p->depth > 12)
        goto bad;
    jv *tail = NULL;
    skip_ws(p);
    if (p->i < p->n && p->s[p->i] == close) {
        p->i++;
        p->depth--;
        return v;
    }
    for (;;) {
        skip_ws(p);
        char *key = NULL;
        if (is_obj) {
            key = parse_string(p);
            if (!key)
                goto bad;
            skip_ws(p);
            if (p->i >= p->n || p->s[p->i] != ':') {
                free(key);
                goto bad;
            }
            p->i++;
        }
        jv *child = parse_value(p);
        if (!child) {
            free(key);
            goto bad;
        }
        child->key = key;
        if (tail)
            tail->next = child;
        else
            v->first = child;
        tail = child;
        skip_ws(p);
        if (p->i >= p->n)
            goto bad;
        if (p->s[p->i] == ',') {
            p->i++;
            continue;
        }
        if (p->s[p->i] == close) {
            p->i++;
            p->depth--;
            return v;
        }
        goto bad;
    }
bad:
    json_free(v);
    return NULL;
}

static jv *parse_value(jp_t *p) {
    skip_ws(p);
    if (p->i >= p->n)
        return NULL;
    char c = p->s[p->i];
    if (c == '{')
        return parse_container(p, 1);
    if (c == '[')
        return parse_container(p, 0);
    if (c == '"') {
        jv *v = jnew(p, JT_STR);
        if (!v)
            return NULL;
        v->s = parse_string(p);
        if (!v->s) {
            json_free(v);
            return NULL;
        }
        return v;
    }
    if (p->n - p->i >= 4 && !strncmp(p->s + p->i, "true", 4)) {
        jv *v = jnew(p, JT_BOOL);
        if (v) {
            v->b = 1;
            p->i += 4;
        }
        return v;
    }
    if (p->n - p->i >= 5 && !strncmp(p->s + p->i, "false", 5)) {
        jv *v = jnew(p, JT_BOOL);
        if (v)
            p->i += 5;
        return v;
    }
    if (p->n - p->i >= 4 && !strncmp(p->s + p->i, "null", 4)) {
        jv *v = jnew(p, JT_NULL);
        if (v)
            p->i += 4;
        return v;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        /* The UI only sends plain integers (ports, flags); fractions and exponents are
         * accepted syntactically but truncated, which avoids depending on strtod(). */
        size_t k = 0;
        int neg = 0;
        double n = 0;
        if (p->s[p->i] == '-') {
            neg = 1;
            k++;
        }
        size_t digits = 0;
        while (p->i + k < p->n && p->s[p->i + k] >= '0' && p->s[p->i + k] <= '9') {
            if (n < 1e15)
                n = n * 10 + (p->s[p->i + k] - '0');
            k++;
            digits++;
        }
        if (!digits)
            return NULL;
        while (p->i + k < p->n && strchr("+-.eE0123456789", p->s[p->i + k]) != NULL)
            k++;
        jv *v = jnew(p, JT_NUM);
        if (v) {
            v->n = neg ? -n : n;
            p->i += k;
        }
        return v;
    }
    return NULL;
}

jv *json_parse(const char *s, size_t len) {
    jp_t p = {s, len, 0, 0, 0};
    jv *v = parse_value(&p);
    if (!v)
        return NULL;
    skip_ws(&p);
    if (p.i != p.n) {
        json_free(v);
        return NULL;
    }
    return v;
}

void json_free(jv *v) {
    while (v) {
        jv *next = v->next;
        json_free(v->first);
        free(v->s);
        free(v->key);
        free(v);
        v = next;
    }
}

const jv *jv_get(const jv *obj, const char *key) {
    if (!obj || obj->t != JT_OBJ)
        return NULL;
    for (const jv *c = obj->first; c; c = c->next)
        if (c->key && !strcmp(c->key, key))
            return c;
    return NULL;
}

const char *jv_str(const jv *v, const char *def) {
    return (v && v->t == JT_STR && v->s) ? v->s : def;
}

double jv_num(const jv *v, double def) {
    return (v && v->t == JT_NUM) ? v->n : def;
}

int jv_bool(const jv *v, int def) {
    return (v && v->t == JT_BOOL) ? v->b : def;
}
