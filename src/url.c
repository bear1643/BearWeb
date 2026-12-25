#include "common.h"

/* ---------------- URL helpers ---------------- */
typedef struct {
    char scheme[8];
    char host[256];
    int port;
    char path[2048];
} UrlParts;

static int parse_url_len(const char *url, size_t len, UrlParts *u) {
    memset(u, 0, sizeof(*u));
    size_t rawlen = len ? len : strlen(url);
    const char *sep = NULL;
    for (size_t i = 0; i + 3 <= rawlen; i++) {
        if (url[i] == ':' && url[i+1] == '/' && url[i+2] == '/') { sep = url + i; break; }
    }
    if (!sep) return -1;
    size_t sl = (size_t)(sep - url);
    if (sl >= sizeof(u->scheme)) return -1;
    memcpy(u->scheme, url, sl);
    u->scheme[sl] = 0;
    for (char *s = u->scheme; *s; s++) *s = (char)tolower((unsigned char)*s);
    if (strcmp(u->scheme, "http") && strcmp(u->scheme, "https")) return -1;
    const char *p = sep + 3;
    const char *end = url + rawlen;
    const char *slash = NULL;
    for (const char *q = p; q < end; q++) {
        if (*q == '/') { slash = q; break; }
    }
    const char *at = NULL;
    for (const char *q = p; q < (slash ? slash : end); q++) if (*q == '@') at = q;
    if (at) p = at + 1;
    const char *hostend = slash ? slash : end;
    const char *colon = NULL;
    for (const char *q = p; q < hostend; q++) if (*q == ':') { colon = q; break; }
    size_t hl = colon ? (size_t)(colon - p) : (size_t)(hostend - p);
    if (!hl || hl >= sizeof(u->host)) return -1;
    memcpy(u->host, p, hl);
    u->host[hl] = 0;
    for (char *s = u->host; *s; s++) *s = (char)tolower((unsigned char)*s);
    u->port = colon ? atoi(colon + 1) : (!strcmp(u->scheme, "https") ? 443 : 80);
    if (u->port <= 0 || u->port > 65535) return -1;
    if (slash) snprintf(u->path, sizeof(u->path), "%s", slash);
    else snprintf(u->path, sizeof(u->path), "/");
    return 0;
}

static int parse_url(const char *url, UrlParts *u) { return parse_url_len(url, 0, u); }

static void path_clean(char *path) {
    /* decode nothing, just resolve ./ and ../ */
    char out[2048];
    size_t o = 0;
    const char *p = path;
    if (*p != '/') { out[o++] = '/'; }
    while (*p && o + 2 < sizeof(out)) {
        if (!strncmp(p, "/./", 3)) { p += 2; continue; }
        if (!strcmp(p, "/.")) break;
        if (!strncmp(p, "/../", 4) || !strcmp(p, "/..")) {
            p += 3;
            while (o > 0 && out[o - 1] != '/') o--;
            if (o > 0) o--;
            continue;
        }
        out[o++] = *p++;
    }
    if (!o) out[o++] = '/';
    out[o] = 0;
    snprintf(path, 2048, "%s", out);
}

/* 跟踪参数：这些只对广告/统计有用，同一篇文章带不带它们都是同一篇。
   ifanr 的 RSS 地址就带 ?utm_source=rss&utm_medium=rss&utm_campaign=…，
   和正文页 /1701115 指向同一篇，库里两条都进了索引。 */
static int is_tracker(const char *k, size_t kl) {
    static const char *pfx[] = { "utm_", "spm", "gclid", "fbclid", "yclid",
                                 "msclkid", "igshid", "ref_src", "_hsenc", "_hsmi",
                                 "mkt_tok", "trk", "sc_cid", "share_", "from_", NULL };
    for (int i = 0; pfx[i]; i++) {
        size_t pl = strlen(pfx[i]);
        if (kl >= pl && !strncasecmp(k, pfx[i], pl)) return 1;
    }
    return 0;
}

/* 就地改 query：去掉跟踪参数；全去掉就把 ? 也删掉。
   入参 q 指向原始 '?' 位置（可为 NULL），内部跳过 '?' 再解析，回写写回原位。 */
static void strip_trackers(char *q, size_t cap) {
    if (!q) return;
    char *raw = q;
    if (*q == '?') q++;
    char out[2048];
    size_t o = 0;
    int kept = 0;
    char *p = q;
    while (*p) {
        char *amp = strchr(p, '&');
        size_t kl = amp ? (size_t)(amp - p) : strlen(p);
        char *eq = memchr(p, '=', kl);
        size_t keyl = eq ? (size_t)(eq - p) : kl;
        if (!is_tracker(p, keyl) && kl) {
            if (kept) out[o++] = '&';
            if (o + kl + 1 < sizeof(out)) { memcpy(out + o, p, kl); o += kl; }
            kept++;
        }
        p = amp ? amp + 1 : p + kl;
    }
    out[o] = 0;
    if (kept && o + 2 < cap) { *raw = '?'; snprintf(raw + 1, cap - 1, "%s", out); }
    else *raw = 0;
}

char *url_normalize(const char *url) {
    if (!url || !*url) return NULL;
    UrlParts u;
    if (parse_url(url, &u) != 0) return NULL;
    char *hash = strchr(u.path, '#');
    if (hash) *hash = 0;
    char *q = strchr(u.path, '?');
    if (q) strip_trackers(q, sizeof(u.path) - (size_t)(q - u.path));
    if (!u.path[0]) snprintf(u.path, sizeof(u.path), "/");
    path_clean(u.path);
    char *out = xmalloc(4608);
    int def_port = !strcmp(u.scheme, "https") ? 443 : 80;
    if (u.port != def_port)
        snprintf(out, 4608, "%s://%s:%d%s", u.scheme, u.host, u.port, u.path);
    else
        snprintf(out, 4608, "%s://%s%s", u.scheme, u.host, u.path);
    return out;
}

char *url_resolve(const char *base, const char *href) {
    while (*href == ' ' || *href == '\t' || *href == '\n') href++;
    if (!*href || !strncasecmp(href, "javascript:", 11) || !strncasecmp(href, "mailto:", 7) ||
        !strncasecmp(href, "tel:", 4) || !strncasecmp(href, "data:", 5) || href[0] == '#')
        return NULL;
    if (!strncasecmp(href, "http://", 7) || !strncasecmp(href, "https://", 8))
        return url_normalize(href);

    UrlParts u;
    if (parse_url(base, &u) != 0) return NULL;
    char buf[4096];
    if (!strncmp(href, "//", 2)) {
        snprintf(buf, sizeof(buf), "%s:%s", u.scheme, href);
        return url_normalize(buf);
    }
    if (href[0] == '/') {
        snprintf(buf, sizeof(buf), "%s://%s%s", u.scheme, u.host, href);
        return url_normalize(buf);
    }
    char dir[2048];
    snprintf(dir, sizeof(dir), "%s", u.path);
    char *slash = strrchr(dir, '/');
    if (slash) slash[1] = 0; else snprintf(dir, sizeof(dir), "/");
    if (!strncmp(href, "./", 2)) href += 2;
    snprintf(buf, sizeof(buf), "%s://%s%s%s", u.scheme, u.host, dir, href);
    return url_normalize(buf);
}

int url_host_of_len(const char *url, uint32_t urllen, char *out, size_t n) {
    UrlParts u;
    if (!url || n == 0) return -1;
    if (parse_url_len(url, urllen, &u) != 0) return -1;
    snprintf(out, n, "%s", u.host);
    return 0;
}

int url_host_of(const char *url, char *out, size_t n) {
    return url_host_of_len(url, 0, out, n);
}

int url_is_interesting(const char *url) {
    static const char *BAD[] = {
        ".jpg", ".jpeg", ".png", ".gif", ".webp", ".svg", ".ico", ".css", ".js", ".woff", ".woff2",
        ".ttf", ".eot", ".mp4", ".mp3", ".avi", ".mov", ".zip", ".rar", ".7z", ".gz", ".exe", ".dmg",
        ".pdf", ".doc", ".docx", ".xls", ".xlsx", ".ppt", ".pptx", ".apk", ".iso", ".bin",
        NULL
    };
    const char *q = strchr(url, '?');
    size_t n = q ? (size_t)(q - url) : strlen(url);
    for (int i = 0; BAD[i]; i++) {
        size_t bl = strlen(BAD[i]);
        if (n >= bl && !strncasecmp(url + n - bl, BAD[i], bl)) return 0;
    }
    /* skip logout / login traps */
    if (strstr(url, "logout") || strstr(url, "signout")) return 0;
    return 1;
}

/* site: 过滤按主机名边界匹配：完整域名支持子域；裸关键词只匹配主机标签，
   避免 notqbitai.com 被 site:qbitai 这种任意子串规则误纳入。 */
int site_host_match(const char *host, const char *site) {
    if (!site || !*site) return 1;
    if (!host || !*host) return 0;
    if (!strcasecmp(host, site)) return 1;

    if (strchr(site, '.')) {
        size_t sl = strlen(site), hl = strlen(host);
        if (hl > sl && host[hl - sl - 1] == '.' && !strcasecmp(host + hl - sl, site)) return 1;
        return 0;
    }

    size_t sl = strlen(site);
    for (const char *p = host; *p; ) {
        const char *dot = strchr(p, '.');
        size_t ll = dot ? (size_t)(dot - p) : strlen(p);
        if (ll == sl && !strncasecmp(p, site, ll)) return 1;
        if (!dot) break;
        p = dot + 1;
    }
    return 0;
}
