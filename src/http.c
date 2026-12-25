#include "net.h"
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <zlib.h>
#include <netinet/tcp.h>
#include <fcntl.h>
#include <errno.h>

static SSL_CTX *g_ctx = NULL;
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static void ssl_init(void) {
    SSL_library_init();
    SSL_load_error_strings();
    OpenSSL_add_all_algorithms();
    g_ctx = SSL_CTX_new(TLS_client_method());
    if (g_ctx) {
        SSL_CTX_set_verify(g_ctx, SSL_VERIFY_NONE, NULL);
        SSL_CTX_set_options(g_ctx, SSL_OP_NO_SSLv2 | SSL_OP_NO_SSLv3);
    }
}

void http_free(HttpResponse *r) {
    free(r->body);
    r->body = NULL;
    r->len = 0;
}

/* ---------------- tcp/tls ---------------- */
typedef struct {
    int fd;
    SSL *ssl;
} Conn;

static int tcp_connect(const char *host, int port, int timeout_ms) {
    char portstr[16];
    snprintf(portstr, sizeof(portstr), "%d", port);
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, portstr, &hints, &res) != 0) return -1;
    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        /* 非阻塞 connect + select 限时，避免被黑洞 IP 卡住两分钟 */
        int flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        int rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc != 0 && errno == EINPROGRESS) {
            fd_set wf;
            FD_ZERO(&wf);
            FD_SET(fd, &wf);
            struct timeval ct = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
            rc = -1;
            if (select(fd + 1, NULL, &wf, NULL, &ct) > 0) {
                int err = 0;
                socklen_t el = sizeof(err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0) rc = 0;
            }
        }
        fcntl(fd, F_SETFL, flags);
        if (rc == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

static int conn_open(Conn *c, const char *host, int port, int use_tls, int timeout_ms) {
    c->fd = tcp_connect(host, port, timeout_ms);
    if (c->fd < 0) return -1;
    c->ssl = NULL;
    if (use_tls) {
        pthread_once(&g_once, ssl_init);
        if (!g_ctx) { close(c->fd); c->fd = -1; return -1; }
        c->ssl = SSL_new(g_ctx);
        if (!c->ssl) { close(c->fd); c->fd = -1; return -1; }
        SSL_set_fd(c->ssl, c->fd);
        SSL_set_tlsext_host_name(c->ssl, host);
        if (SSL_connect(c->ssl) != 1) {
            SSL_free(c->ssl); c->ssl = NULL; close(c->fd); c->fd = -1;
            return -1;
        }
    }
    return 0;
}

static void conn_close(Conn *c) {
    if (c->ssl) { SSL_shutdown(c->ssl); SSL_free(c->ssl); c->ssl = NULL; }
    if (c->fd >= 0) { close(c->fd); c->fd = -1; }
}

static int conn_write(Conn *c, const void *buf, size_t n) {
    size_t off = 0;
    if (c->ssl) {
        while (off < n) {
            int w = SSL_write(c->ssl, (const char *)buf + off, (int)(n - off));
            if (w <= 0) return -1;
            off += (size_t)w;
        }
        return 0;
    }
    while (off < n) {
        ssize_t w = write(c->fd, (const char *)buf + off, n - off);
        if (w <= 0) return -1;
        off += (size_t)w;
    }
    return 0;
}

static int conn_read(Conn *c, void *buf, size_t n) {
    if (c->ssl) return SSL_read(c->ssl, buf, (int)n);
    return (int)read(c->fd, buf, n);
}

/* ---------------- body decoding ---------------- */
/* 给外部用：sitemap.gz 这类裸 gzip 文件（没有 Content-Encoding 头）要自己解 */
int gz_inflate(const void *in, size_t inlen, Buf *out);

static int inflate_gzip(const uint8_t *in, size_t inlen, Buf *out) {
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) return -1;
    zs.next_in = (Bytef *)in;
    zs.avail_in = (uInt)inlen;
    uint8_t tmp[65536];
    int rc;
    do {
        zs.next_out = tmp;
        zs.avail_out = sizeof(tmp);
        rc = inflate(&zs, Z_NO_FLUSH);
        if (rc != Z_OK && rc != Z_STREAM_END) { inflateEnd(&zs); return -1; }
        buf_add(out, tmp, sizeof(tmp) - zs.avail_out);
        if (out->len > (64u << 20)) { inflateEnd(&zs); return -1; }
    } while (rc != Z_STREAM_END && zs.avail_in > 0);
    if (rc != Z_STREAM_END) { inflateEnd(&zs); return -1; }
    inflateEnd(&zs);
    buf_byte(out, 0);
    out->len--;
    return 0;
}

static int dechunk(const uint8_t *in, size_t inlen, Buf *out) {
    size_t i = 0;
    while (i < inlen) {
        size_t j = i;
        while (j < inlen && in[j] != '\r') j++;
        if (j >= inlen) break;
        char num[16];
        size_t nl = j - i < sizeof(num) - 1 ? j - i : sizeof(num) - 1;
        memcpy(num, in + i, nl);
        num[nl] = 0;
        long sz = strtol(num, NULL, 16);
        if (sz <= 0) break;
        i = j + 2;
        if (i + (size_t)sz > inlen) sz = (long)(inlen - i);
        buf_add(out, in + i, (size_t)sz);
        i += (size_t)sz;
        if (i + 1 < inlen && in[i] == '\r' && in[i + 1] == '\n') i += 2;
    }
    return 0;
}

static char *header_value(const char *hdrs, const char *name, char *out, size_t outsz) {
    out[0] = 0;
    size_t nl = strlen(name);
    const char *p = hdrs;
    while (p && *p) {
        if (!strncasecmp(p, name, nl) && p[nl] == ':') {
            const char *v = p + nl + 1;
            while (*v == ' ') v++;
            const char *e = strstr(v, "\r\n");
            size_t n = e ? (size_t)(e - v) : strlen(v);
            if (n >= outsz) n = outsz - 1;
            memcpy(out, v, n);
            out[n] = 0;
            return out;
        }
        p = strstr(p, "\r\n");
        if (p) p += 2;
    }
    return out;
}

int gz_inflate(const void *in, size_t inlen, Buf *out) {
    return inflate_gzip((const uint8_t *)in, inlen, out);
}

int http_get(const char *url, HttpResponse *r, int timeout_ms, size_t maxbody) {
    memset(r, 0, sizeof(*r));
    char cur[2048];
    snprintf(cur, sizeof(cur), "%s", url);
    for (int redirect = 0; redirect < 6; redirect++) {
        /* parse */
        if (strncasecmp(cur, "http://", 7) && strncasecmp(cur, "https://", 8)) return -1;
        int tls = !strncasecmp(cur, "https://", 8);
        const char *hp = cur + (tls ? 8 : 7);
        const char *slash = strchr(hp, '/');
        char host[256];
        size_t hl = slash ? (size_t)(slash - hp) : strlen(hp);
        if (!hl || hl >= sizeof(host)) return -1;
        memcpy(host, hp, hl);
        host[hl] = 0;
        int port = tls ? 443 : 80;
        char *colon = strchr(host, ':');
        if (colon) {
            char *pe = NULL;
            long p = strtol(colon + 1, &pe, 10);
            if (pe == colon + 1 || *pe || p < 1 || p > 65535) return -1;
            port = (int)p;
            *colon = 0;
        }
        const char *path = slash ? slash : "/";
        char pathbuf[1800];
        char *hash = strchr(path, '#');
        if (hash) { size_t n = (size_t)(hash - path); if (n >= sizeof(pathbuf)) n = sizeof(pathbuf) - 1; memcpy(pathbuf, path, n); pathbuf[n] = 0; path = pathbuf; }
        if (path[0] != '/') {
            size_t plen = strlen(path);
            if (plen + 1 >= sizeof(pathbuf)) return -1;
            pathbuf[0] = '/';
            memcpy(pathbuf + 1, path, plen);
            pathbuf[plen + 1] = 0;
            path = pathbuf;
        }

        Conn c;
        if (conn_open(&c, host, port, tls, timeout_ms) != 0) return -1;

        Buf req;
        buf_init(&req);
        buf_printf(&req, "GET %s HTTP/1.1\r\n", path);
        buf_printf(&req, "Host: %s\r\n", host);
        /* 用普通桌面浏览器 UA。原来写的是 "Mozilla/5.0 (compatible; BearWebBot/1.0)"，
           InfoQ 直接回 404 + body "fail"，同一地址 curl -A Mozilla/5.0 是 200。
           自报家门的爬虫 UA 在中文站上就是会被挑出来掐掉。 */
        buf_str(&req, "User-Agent: Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) "
                      "AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36\r\n");
        buf_str(&req, "Accept: text/html,application/xhtml+xml,*/*;q=0.8\r\n");
        buf_str(&req, "Accept-Language: zh-CN,zh;q=0.9,en;q=0.6\r\n");
        buf_str(&req, "Accept-Encoding: gzip\r\n");
        buf_str(&req, "Connection: close\r\n\r\n");
        if (conn_write(&c, req.p, req.len) != 0) {
            buf_free(&req);
            conn_close(&c);
            return -1;
        }
        buf_free(&req);

        Buf raw;
        buf_init(&raw);
        char tmp[65536];
        /* 总时长预算：SO_RCVTIMEO 只管"单次 recv 多久没数据"，服务器要是每 5 秒吐一个字节，
           这个循环能转到天荒地老（实测被拖到 30 秒）。这里给整次请求一个硬截止。 */
        struct timespec t_start;
        clock_gettime(CLOCK_REALTIME, &t_start);
        long long deadline = (long long)t_start.tv_sec * 1000LL + t_start.tv_nsec / 1000000LL + timeout_ms;
        for (;;) {
            struct timespec tn;
            clock_gettime(CLOCK_REALTIME, &tn);
            if ((long long)tn.tv_sec * 1000LL + tn.tv_nsec / 1000000LL > deadline) break;
            int n = conn_read(&c, tmp, sizeof(tmp));
            if (n <= 0) break;
            buf_add(&raw, tmp, (size_t)n);
            if (raw.len > maxbody + (256u << 20)) break;
        }
        conn_close(&c);

        char *hdr_end = NULL;
        for (size_t i = 0; i + 3 < raw.len; i++) {
            if (!memcmp(raw.p + i, "\r\n\r\n", 4)) { hdr_end = (char *)raw.p + i; break; }
        }
        if (!hdr_end) { buf_free(&raw); return -1; }
        *hdr_end = 0;
        const char *hdrs = (const char *)raw.p;
        int status = 0;
        if (sscanf(hdrs, "HTTP/%*s %d", &status) != 1) { buf_free(&raw); return -1; }
        r->status = status;

        char *body_start = hdr_end + 4;
        size_t body_len = raw.len - (size_t)(body_start - (char *)raw.p);

        char enc_te[64], enc_ce[64], ct[128], loc[2048];
        header_value(hdrs, "Transfer-Encoding", enc_te, sizeof(enc_te));
        header_value(hdrs, "Content-Encoding", enc_ce, sizeof(enc_ce));
        header_value(hdrs, "Content-Type", ct, sizeof(ct));
        header_value(hdrs, "Location", loc, sizeof(loc));

        Buf body;
        buf_init(&body);
        if (strcasestr(enc_te, "chunked")) {
            dechunk((uint8_t *)body_start, body_len, &body);
        } else {
            buf_add(&body, body_start, body_len);
        }
        buf_free(&raw);

        if (strcasestr(enc_ce, "gzip")) {
            Buf un;
            buf_init(&un);
            if (inflate_gzip(body.p, body.len, &un) == 0) {
                buf_free(&body);
                body = un;
            } else {
                buf_free(&un);
            }
        }

        snprintf(r->ctype, sizeof(r->ctype), "%s", ct);

        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            buf_free(&body);
            if (!loc[0]) return -1;
            char *next = url_resolve(cur, loc);
            if (!next) return -1;
            snprintf(cur, sizeof(cur), "%s", next);
            free(next);
            continue;
        }

        if (body.len > maxbody) body.len = maxbody;
        r->body = (char *)body.p;
        r->len = body.len;
        r->ok = status >= 200 && status < 300;
        return r->ok ? 0 : -1;
    }
    return -1;
}
