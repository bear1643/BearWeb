#include "common.h"

/* 站点索引：把 host → docid 列表预先算好。
   `site:qbitai.com` 这类"只给站点不给关键词"的查询原来要全库走一遍
   doc_get（3.8 万次网络盘随机读，200–350ms）。有了这张表，直接拿到
   该站的 docid 列表，只读这些文档。 */

int siteidx_build(SiteIdx *si, Db *db) {
    memset(si, 0, sizeof(*si));
    if (!db || !db->nseg) return -1;
    si->cap = 64;
    si->e = (SiteDocs *)xmalloc(sizeof(SiteDocs) * (size_t)si->cap);
    memset(si->e, 0, sizeof(SiteDocs) * (size_t)si->cap);
    for (int s = 0; s < db->nseg; s++) {
        Seg *sg = &db->segs[s];
        for (uint32_t i = 0; i < sg->ndocs; i++) {
            DocInfo di;
            doc_get(sg, i, &di);
            if (!di.url || !di.urllen) continue;
            char h[128];
            if (url_host_of_len(di.url, di.urllen, h, sizeof(h)) != 0) continue;
            int k = -1;
            for (int j = 0; j < si->n; j++)
                if (!strcasecmp(si->e[j].host, h)) { k = j; break; }
            if (k < 0) {
                if (si->n == si->cap) {
                    si->cap *= 2;
                    si->e = (SiteDocs *)xrealloc(si->e, sizeof(SiteDocs) * (size_t)si->cap);
                    memset(si->e + si->n, 0, sizeof(SiteDocs) * (size_t)(si->cap - si->n));
                }
                k = si->n++;
                snprintf(si->e[k].host, sizeof(si->e[k].host), "%s", h);
            }
            SiteDocs *e = &si->e[k];
            if (e->n == e->cap) {
                e->cap = e->cap ? e->cap * 2 : 64;
                e->docs = (uint32_t *)xrealloc(e->docs, sizeof(uint32_t) * (size_t)e->cap);
            }
            e->docs[e->n++] = sg->base + i;
        }
    }
    return 0;
}

/* host 数只有几十个，线性扫比哈希更省事；匹配规则复用 url.c。 */

int siteidx_collect(const SiteIdx *si, const char *site, uint32_t **out, int *outn) {
    *out = NULL;
    *outn = 0;
    if (!si || !si->e || !site[0]) return -1;
    int total = 0;
    for (int i = 0; i < si->n; i++) {
        const char *h = si->e[i].host;
        if (site_host_match(h, site)) total += si->e[i].n;
    }
    if (!total) return 0;
    uint32_t *v = (uint32_t *)xmalloc(sizeof(uint32_t) * (size_t)total);
    int k = 0;
    for (int i = 0; i < si->n; i++) {
        const char *h = si->e[i].host;
        if (!site_host_match(h, site)) continue;
        for (int j = 0; j < si->e[i].n; j++) v[k++] = si->e[i].docs[j];
    }
    *out = v;
    *outn = k;
    return 0;
}

void siteidx_free(SiteIdx *si) {
    if (!si || !si->e) return;
    /* 遍历到 cap：load 错误路径里失败站的 docs 已分配但 n 未递增，
       只遍历 n 会漏掉它；未填充站 docs 为 NULL，free(NULL) 安全。 */
    for (int i = 0; i < si->cap; i++) free(si->e[i].docs);
    free(si->e);
    si->e = NULL;
    si->n = si->cap = 0;
}

int siteidx_hosts(const SiteIdx *si) { return si ? si->n : 0; }
/* ---------------- 持久化 ----------------
 * 建索引要全库 doc_get（3.8 万次随机读，网络盘上 20 秒级）。
 * 启动时读这个文件就是几毫秒，重建放后台线程慢慢做。 */
#define SITES_MAGIC 0x31535742u  /* "BWS1" */

int siteidx_save(const SiteIdx *si, const char *dbdir, uint64_t covered) {
    char p[1300];
    snprintf(p, sizeof(p), "%s/sites.dat", dbdir);
    char tmp[1400];
    snprintf(tmp, sizeof(tmp), "%s.tmp", p);
    FILE *f = fopen(tmp, "wb");
    if (!f) return -1;
    uint32_t magic = SITES_MAGIC, nh = (uint32_t)si->n;
    fwrite(&magic, 4, 1, f);
    fwrite(&covered, 8, 1, f);
    fwrite(&nh, 4, 1, f);
    for (int i = 0; i < si->n; i++) {
        char host[128];
        memset(host, 0, sizeof(host));
        snprintf(host, sizeof(host), "%s", si->e[i].host);
        uint32_t n = (uint32_t)si->e[i].n;
        fwrite(host, 1, sizeof(host), f);
        fwrite(&n, 4, 1, f);
        if (n) fwrite(si->e[i].docs, 4, n, f);
    }
    fclose(f);
    return rename(tmp, p) == 0 ? 0 : -1;
}

int siteidx_load(SiteIdx *si, const char *dbdir, uint64_t *covered) {
    memset(si, 0, sizeof(*si));
    *covered = 0;
    char p[1300];
    snprintf(p, sizeof(p), "%s/sites.dat", dbdir);
    FILE *f = fopen(p, "rb");
    if (!f) return -1;
    uint32_t magic = 0, nh = 0;
    uint64_t cov = 0;
    if (fread(&magic, 4, 1, f) != 1 || magic != SITES_MAGIC) { fclose(f); return -1; }
    if (fread(&cov, 8, 1, f) != 1) { fclose(f); return -1; }
    if (fread(&nh, 4, 1, f) != 1 || nh > 100000) { fclose(f); return -1; }
    si->cap = (int)(nh ? nh : 1);
    si->e = (SiteDocs *)xmalloc(sizeof(SiteDocs) * (size_t)si->cap);
    memset(si->e, 0, sizeof(SiteDocs) * (size_t)si->cap);
    for (uint32_t i = 0; i < nh; i++) {
        char host[128];
        uint32_t n = 0;
        if (fread(host, 1, sizeof(host), f) != sizeof(host)) goto bad;
        if (fread(&n, 4, 1, f) != 1 || n > 5000000u) goto bad;
        host[sizeof(host) - 1] = 0;
        si->e[i].n = (int)n;
        si->e[i].cap = (int)n;
        snprintf(si->e[i].host, sizeof(si->e[i].host), "%s", host);
        if (n) {
            si->e[i].docs = (uint32_t *)xmalloc(sizeof(uint32_t) * (size_t)n);
            if (fread(si->e[i].docs, 4, n, f) != n) goto bad;
        }
        si->n++;
    }
    fclose(f);
    *covered = cov;
    return 0;
bad:
    fclose(f);
    siteidx_free(si);
    return -1;
}
