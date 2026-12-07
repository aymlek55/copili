/* Small TCP helpers shared by the FTP / HTTP sinks and the web server. */
#include "pkgbk.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/* Dotted-quad parser (no resolver needed on the console). Returns 1 on success. */
int net_ipv4(const char *s, uint32_t *be) {
    unsigned v[4] = {0, 0, 0, 0};
    unsigned cur = 0;
    int part = 0, digits = 0;
    for (const char *p = s;; p++) {
        if (*p >= '0' && *p <= '9') {
            cur = cur * 10 + (unsigned)(*p - '0');
            if (++digits > 3 || cur > 255)
                return 0;
        } else if (*p == '.' || *p == 0) {
            if (!digits || part > 3)
                return 0;
            v[part++] = cur;
            cur = 0;
            digits = 0;
            if (*p == 0)
                break;
        } else {
            return 0;
        }
    }
    if (part != 4)
        return 0;
    *be = htonl((v[0] << 24) | (v[1] << 16) | (v[2] << 8) | v[3]);
    return 1;
}

void net_ipv4_str(uint32_t be, char *out, size_t sz) {
    uint32_t h = ntohl(be);
    snprintf(out, sz, "%u.%u.%u.%u", (h >> 24) & 255, (h >> 16) & 255, (h >> 8) & 255, h & 255);
}

void net_set_timeouts(int fd, int ms) {
    struct timeval tv;
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

void net_nosigpipe(int fd) {
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#else
    (void)fd;
#endif
}

/* The console's own LAN address, or -1 when it has none (no route: the network is down).
 * connect() on a UDP socket sends nothing but makes the kernel pick the outgoing interface,
 * whose address getsockname() then reports. */
int net_local_ip(char *out, size_t sz) {
#ifdef PKGBK_HOST
    /* Tests: the file named here holds the address to report, or "none" for a network that is down. */
    const char *fake = getenv("PKGBK_FAKE_IP_FILE");
    if (fake) {
        char buf[64] = "";
        FILE *fp = fopen(fake, "r");
        if (fp) {
            if (!fgets(buf, sizeof buf, fp))
                buf[0] = 0;
            fclose(fp);
        }
        buf[strcspn(buf, " \t\r\n")] = 0;
        uint32_t be;
        if (!net_ipv4(buf, &be))
            return -1;
        pk_copy(out, sz, buf);
        return 0;
    }
#endif
    static const char *const probes[] = {"8.8.8.8", "192.168.0.1", "192.168.1.1", "10.0.0.1", "172.16.0.1"};
    for (size_t i = 0; i < sizeof probes / sizeof probes[0]; i++) {
        uint32_t be;
        if (!net_ipv4(probes[i], &be))
            continue;
        int s = socket(AF_INET, SOCK_DGRAM, 0);
        if (s < 0)
            continue;
        struct sockaddr_in to, me;
        memset(&to, 0, sizeof to);
        to.sin_family = AF_INET;
        to.sin_port = htons(53);
        to.sin_addr.s_addr = be;
        socklen_t ml = sizeof me;
        if (connect(s, (struct sockaddr *)&to, sizeof to) == 0 && getsockname(s, (struct sockaddr *)&me, &ml) == 0 &&
            me.sin_addr.s_addr != 0) {
            net_ipv4_str(me.sin_addr.s_addr, out, sz);
            close(s);
            return 0;
        }
        close(s);
    }
    return -1;
}

/* Opens a TCP connection to ip:port and closes it again. 1 = the connection was accepted,
 * 0 = refused or no answer in time, -1 = could not tell (no route, no socket to try with). */
int net_probe(const char *ip, int port, int timeout_ms) {
    uint32_t be;
    if (!net_ipv4(ip, &be))
        return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    net_nosigpipe(fd);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    sa.sin_addr.s_addr = be;
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int result = -1;
    int rc = connect(fd, (struct sockaddr *)&sa, sizeof sa);
    if (rc == 0) {
        result = 1;
    } else if (errno == ECONNREFUSED) {
        result = 0;
    } else if (errno == EINPROGRESS) {
        fd_set wf;
        FD_ZERO(&wf);
        FD_SET(fd, &wf);
        struct timeval tv;
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        int sr = select(fd + 1, NULL, &wf, NULL, &tv);
        if (sr == 0) {
            result = 0;
        } else if (sr > 0) {
            int soerr = 0;
            socklen_t sl = sizeof soerr;
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
            result = soerr == 0 ? 1 : (soerr == ECONNREFUSED || soerr == ETIMEDOUT) ? 0 : -1;
        }
    }
    close(fd);
    return result;
}

int net_connect(const char *host, int port, int timeout_ms, char *err, size_t esz) {
    uint32_t ip;
    if (!net_ipv4(host, &ip)) {
        snprintf(err, esz, "'%s' is not an IPv4 address. Use the server's IP, e.g. 192.168.1.50", host);
        return -1;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        snprintf(err, esz, "socket() failed: %s", strerror(errno));
        return -1;
    }
    net_nosigpipe(fd);

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    sa.sin_addr.s_addr = ip;

    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int rc = connect(fd, (struct sockaddr *)&sa, sizeof sa);
    if (rc != 0 && errno != EINPROGRESS) {
        snprintf(err, esz, "cannot connect to %s:%d: %s", host, port, strerror(errno));
        close(fd);
        return -1;
    }
    if (rc != 0) {
        fd_set wf;
        FD_ZERO(&wf);
        FD_SET(fd, &wf);
        struct timeval tv;
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        rc = select(fd + 1, NULL, &wf, NULL, &tv);
        if (rc <= 0) {
            snprintf(err, esz, "cannot connect to %s:%d: timed out", host, port);
            close(fd);
            return -1;
        }
        int soerr = 0;
        socklen_t sl = sizeof soerr;
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
        if (soerr) {
            snprintf(err, esz, "cannot connect to %s:%d: %s", host, port, strerror(soerr));
            close(fd);
            return -1;
        }
    }
    fcntl(fd, F_SETFL, fl);
    net_set_timeouts(fd, 30000);
    return fd;
}

int net_send_all(int fd, const void *buf, size_t n) {
    const char *p = buf;
#ifdef MSG_NOSIGNAL
    const int flags = MSG_NOSIGNAL;
#else
    const int flags = 0;
#endif
    while (n > 0) {
        ssize_t w = send(fd, p, n, flags);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (w == 0) {
            errno = EPIPE;
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

void nb_init(nbuf_t *b, int fd) {
    b->fd = fd;
    b->pos = b->len = 0;
}

/* Reads one line (CRLF/LF stripped, long lines truncated). Returns its length or -1. */
int nb_readline(nbuf_t *b, char *out, size_t sz) {
    size_t o = 0;
    for (;;) {
        if (b->pos >= b->len) {
            ssize_t r = recv(b->fd, b->buf, sizeof b->buf, 0);
            if (r < 0 && errno == EINTR)
                continue;
            if (r <= 0)
                return -1;
            b->pos = 0;
            b->len = (int)r;
        }
        char c = b->buf[b->pos++];
        if (c == '\n')
            break;
        if (o + 1 < sz)
            out[o++] = c;
    }
    while (o > 0 && out[o - 1] == '\r')
        o--;
    out[o] = 0;
    return (int)o;
}

void b64_encode(const uint8_t *in, size_t n, char *out) {
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < n)
            v |= (uint32_t)in[i + 1] << 8;
        if (i + 2 < n)
            v |= in[i + 2];
        out[o++] = T[(v >> 18) & 63];
        out[o++] = T[(v >> 12) & 63];
        out[o++] = (i + 1 < n) ? T[(v >> 6) & 63] : '=';
        out[o++] = (i + 2 < n) ? T[v & 63] : '=';
    }
    out[o] = 0;
}

void url_encode_path(const char *in, char *out, size_t sz, int keep_percent) {
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    if (!sz)
        return;
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        int safe = (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') ||
                   strchr("-._~/", *p) != NULL || (keep_percent && *p == '%');
        if (safe) {
            if (o + 1 >= sz)
                break;
            out[o++] = (char)*p;
        } else {
            if (o + 3 >= sz)
                break;
            out[o++] = '%';
            out[o++] = hex[*p >> 4];
            out[o++] = hex[*p & 15];
        }
    }
    out[o] = 0;
}
