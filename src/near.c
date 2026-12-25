#include "common.h"
#include <sys/mman.h>

#define NEAR_MAGIC 0x314E5742u   /* "BWN1" */

/* 折叠阈值：64 位里允许差几位。
   实测同一候选集里"明显不同的文章"最近也有 11~15 位差，
   而随机两篇的期望差是 32 位（标准差 4），所以 8 位既不会误伤无关文章，
   又能把改写/转载这两种改几个词的版本收进来。 */
#define NEAR_MAXD 8

typedef struct { uint32_t ndocs; const uint64_t *h; } NearDb;
static NearDb g_near;

typedef struct { uint64_t h; uint32_t d; } NearPair;
static int near_pair_cmp(const void *x, const void *y) {
    const NearPair *a = (const NearPair *)x;
    const NearPair *b = (const NearPair *)y;
    return (a->h > b->h) - (a->h < b->h);
}

int near_active(void) { return g_near.h != NULL; }

/* simhash 的特征不用词典分词：词典只收中文，碰到英文正文就一个特征都切不出来
   （实测 4 万篇里 2 万多篇正文是英文或列表页，全被判成"无指纹"）。
   改成不依赖词典的取法：
     · 连续汉字 → 每个"二字组"当一个特征（中文信息主要落在邻近两字）
     · 连续英文字母 → 整词当一个特征，权重高一些
   这样任何正文都有特征，且对改写/换词不敏感——这正是判近重复要的性质。 */
typedef struct { int64_t acc[64]; } SimAcc;

static void sim_add(SimAcc *a, const void *p, size_t n, int w) {
    uint64_t h = hash64(p, n);
    for (int i = 0; i < 64; i++) a->acc[i] += ((h >> i) & 1) ? w : -w;
}

static uint64_t simhash_text(const char *s, size_t n) {
    SimAcc a;
    memset(&a, 0, sizeof(a));
    const unsigned char *p = (const unsigned char *)s;
    size_t i = 0;
    int nf = 0;
    char wbuf[64];
    int wl = 0;
    size_t cstart = 0;
    size_t cbytes = 0;
    size_t last_cl = 0;
    int cchars = 0;
    while (i < n) {
        unsigned char c = p[i];
        if (c < 0x80) {
            /* 汉字段收尾 */
            if (cchars >= 2) {
                for (size_t k = cstart; k + 6 <= cstart + cbytes; k += 3) {
                    sim_add(&a, p + k, 6, 1);
                    nf++;
                }
            } else if (cchars == 1) {
                size_t cl = last_cl < 3 ? last_cl : 3;
                sim_add(&a, p + cstart, cl, 1);
                nf++;
            }
            cchars = 0;
            cbytes = 0;
            last_cl = 0;
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
                if (wl < (int)sizeof(wbuf) - 1) wbuf[wl++] = (char)(c | 0x20);
            } else if (wl) {
                if (wl >= 3) { sim_add(&a, wbuf, (size_t)wl, 2); nf++; }
                wl = 0;
            }
            i++;
        } else {
            /* 非 ASCII：ASCII 词收尾，累积汉字 */
            if (wl) { if (wl >= 3) { sim_add(&a, wbuf, (size_t)wl, 2); nf++; } wl = 0; }
            size_t cl = 1;
            while (i + cl < n && (p[i + cl] & 0xC0) == 0x80) cl++;
            if (cchars == 0) cstart = i;
            cchars++;
            cbytes += cl;
            last_cl = cl;
            i += cl;
            if (cchars > 4000) break;
        }
    }
    if (cchars >= 2) {
        for (size_t k = cstart; k + 6 <= cstart + cbytes; k += 3) { sim_add(&a, p + k, 6, 1); nf++; }
    } else if (cchars == 1) {
        size_t cl = last_cl < 3 ? last_cl : 3;
        sim_add(&a, p + cstart, cl, 1); nf++;
    }
    if (wl >= 3) { sim_add(&a, wbuf, (size_t)wl, 2); nf++; }
    if (!nf) return 0;
    uint64_t h = 0;
    for (int i2 = 0; i2 < 64; i2++) if (a.acc[i2] > 0) h |= 1ULL << i2;
    return h;
}

/* 建表：docid 是段 base 累加出来的连续编号，所以 near.dat 就是"下标即 docid"的
   平铺数组，查一条只要一次内存访问。库重建后 docid 会变，重跑本命令即可。 */
int cmd_neardup(const char *dbdir, int list) {
    Db db;
    if (db_open(&db, dbdir) != 0) { fprintf(stderr, "bearweb: 索引不存在 %s\n", dbdir); return 1; }
    fprintf(stderr, "计算 simhash：%llu 篇\n", (unsigned long long)db.ndocs);
    uint64_t *h = (uint64_t *)xmalloc((size_t)db.ndocs * 8);
    memset(h, 0, (size_t)db.ndocs * 8);
    uint64_t nz = 0, nob = 0, shortb = 0, zero = 0;
    long t0 = time(NULL);
    for (int s = 0; s < db.nseg; s++) {
        Seg *sg = &db.segs[s];
        for (uint32_t i = 0; i < sg->ndocs; i++) {
            DocInfo di;
            doc_get(sg, i, &di);
            if (!di.body || di.bodylen == 0) { nob++; continue; }
            if (di.bodylen < 80) {
                shortb++;
                /* 正文太短（列表页/登录页）就没有可比内容，退一步用标题；
                   标题短于 12 字节时不取，避免"首页""登录"这种全站同款被折叠 */
                if (di.titlelen >= 12) {
                    uint64_t v = simhash_text(di.title, di.titlelen);
                    h[sg->base + i] = v;
                    if (v) nz++;
                }
                continue;
            }
            /* 只取前 4000 字节：新闻正文基本都在这个范围内，
               而各站自带的页脚/推荐位差异全在正文后面，取多了反而降低判别力 */
            size_t n = di.bodylen > 4000 ? 4000 : di.bodylen;
            uint64_t v = simhash_text(di.body, n);
            h[sg->base + i] = v;
            if (v) nz++;
            else {
                zero++;
            }
        }
        if ((s + 1) % 100 == 0) fprintf(stderr, "  %d/%d 段\n", s + 1, db.nseg);
    }
    char p[1300];
    snprintf(p, sizeof(p), "%s/near.dat", dbdir);
    FILE *f = fopen(p, "wb");
    if (!f) { fprintf(stderr, "bearweb: 写不了 %s\n", p); free(h); db_close(&db); return 1; }
    fwrite(&(uint32_t){NEAR_MAGIC}, 4, 1, f);
    fwrite(&db.ndocs, 4, 1, f);
    fwrite(h, 8, (size_t)db.ndocs, f);
    fclose(f);
    printf("near.dat 已写入 %s：%llu 篇，%llu 篇有指纹，%ld 秒\n",
           p, (unsigned long long)db.ndocs, (unsigned long long)nz, (long)(time(NULL) - t0));
    printf("  无正文=%llu 正文<80字节=%llu 分词为空=%llu\n",
           (unsigned long long)nob, (unsigned long long)shortb, (unsigned long long)zero);
    if (list) {
        /* 按指纹分组：指纹相同就是逐字同一篇。用来核对库里到底有多少"同一篇挂多个网址" */
        NearPair *pr = (NearPair *)xmalloc((size_t)db.ndocs * sizeof(NearPair));
        uint64_t np = 0;
        for (uint64_t i = 0; i < db.ndocs; i++) if (h[i]) pr[np++] = (NearPair){h[i], (uint32_t)i};
        qsort(pr, (size_t)np, sizeof(NearPair), near_pair_cmp);
        int shown = 0;
        printf("\n指纹相同的分组（最多列 12 组）：\n");
        for (uint64_t i = 0; i < np && shown < 12;) {
            uint64_t j = i + 1;
            while (j < np && pr[j].h == pr[i].h) j++;
            if (j - i > 1) {
                shown++;
                printf("  [%llu 篇]\n", (unsigned long long)(j - i));
                for (uint64_t k = i; k < j && k < i + 3; k++) {
                    uint32_t d = pr[k].d;
                    int si = 0;
                    while (si + 1 < db.nseg && db.segs[si + 1].base <= d) si++;
                    DocInfo di;
                    char ub[1024];
                    doc_get(&db.segs[si], d - db.segs[si].base, &di);
                    if (di.url) {
                        size_t ul = di.urllen < 1023 ? di.urllen : 1023;
                        memcpy(ub, di.url, ul);
                        ub[ul] = 0;
                    } else {
                        ub[0] = 0;
                    }
                    printf("     %.90s\n", ub);
                }
                if (j - i > 3) printf("     …… 还有 %llu 篇\n", (unsigned long long)(j - i - 3));
            }
            i = j;
        }
        free(pr);
    }
    free(h);
    db_close(&db);
    return 0;
}

int near_load(const char *dbdir) {
    char p[1300];
    snprintf(p, sizeof(p), "%s/near.dat", dbdir);
    int fd = open(p, O_RDONLY);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 8) { close(fd); return 0; }
    void *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return 0;
    uint32_t magic = 0, nd = 0;
    memcpy(&magic, m, 4);
    memcpy(&nd, (char *)m + 4, 4);
    if (magic != NEAR_MAGIC || (size_t)st.st_size < 8 + (size_t)nd * 8) {
        munmap(m, (size_t)st.st_size);
        return 0;
    }
    g_near.ndocs = nd;
    g_near.h = (const uint64_t *)((char *)m + 8);
    return 1;
}

/* simhash 只是粗筛：同站文章的站点模板会让不同新闻也算得很近（实测有一对
   "Deepseek 输出变弱"和"Deepseek R2 延期"差 4 位，完全不是一回事）。
   所以过筛之后再比一次真正的字面重合：4 字节片段的重合比例。
   两篇无关文章即使同站同模板也压不到 0.5，同一篇的转载改写一般在 0.8 以上。 */
#define SH_BITS (1u << 18)
static double shingle_overlap(const char *a, size_t an, const char *b, size_t bn) {
    static __thread unsigned char bf[SH_BITS / 8];
    memset(bf, 0, sizeof(bf));
    if (an > 6000) an = 6000;
    if (bn > 6000) bn = 6000;
    if (an < 8 || bn < 8) return 0;
    int na = 0, nb = 0, hit = 0;
    for (size_t i = 0; i + 4 <= an; i += 2) {
        uint64_t h = hash64(a + i, 4);
        uint32_t k = (uint32_t)(h & (SH_BITS - 1));
        bf[k >> 3] |= (unsigned char)(1u << (k & 7));
        na++;
    }
    if (!na) return 0;
    for (size_t i = 0; i + 4 <= bn; i += 2) {
        uint64_t h = hash64(b + i, 4);
        uint32_t k = (uint32_t)(h & (SH_BITS - 1));
        nb++;
        if (bf[k >> 3] & (1u << (k & 7))) hit++;
    }
    return nb ? (double)hit / (double)nb : 0;
}

/* 折叠：把与前面某条太像的结果并进去，只留一条，并记下"另有几篇"。
   纯本地比较，每条只查一次表，200 条候选也就两万次异或。 */
int near_fold(Db *db, Hit *hits, int nh) {
    if (!g_near.h || (uint64_t)g_near.ndocs != db->ndocs) {
        /* 折叠表不可用时也要把 dups 清成 0：Hit 构造时未初始化该字段，
           不能把栈/堆上的旧垃圾带进 /api/search 的 dups 字段。 */
        for (int i = 0; i < nh; i++) hits[i].dups = 0;
        return nh;
    }
    int dbg = getenv("BW_NEARDBG") != NULL;
    int cap = nh > 400 ? 400 : nh;
    unsigned char dup[512];
    memset(dup, 0, sizeof(dup));
    int out = 0;
    for (int i = 0; i < cap; i++) {
        if (dup[i]) continue;
        uint32_t gi = db->segs[hits[i].seg].base + hits[i].local;
        uint64_t hi = gi < g_near.ndocs ? g_near.h[gi] : 0;
        Hit cur = hits[i];
        cur.dups = 0;
        if (hi) {
            for (int j = i + 1; j < cap; j++) {
                if (dup[j]) continue;
                uint32_t gj = db->segs[hits[j].seg].base + hits[j].local;
                uint64_t hj = gj < g_near.ndocs ? g_near.h[gj] : 0;
                if (!hj) continue;
                int d = __builtin_popcountll(hi ^ hj);
                if (d > NEAR_MAXD) continue;
                DocInfo da, db2;
                doc_get(&db->segs[hits[i].seg], hits[i].local, &da);
                doc_get(&db->segs[hits[j].seg], hits[j].local, &db2);
                double ov = shingle_overlap(da.body ? da.body : "", da.bodylen,
                                            db2.body ? db2.body : "", db2.bodylen);
                if (getenv("BW_NEARDBG"))
                    fprintf(stderr, "[near] 候选对 d=%d 字面重合=%.2f\n", d, ov);
                /* 同站的两篇"不同文章"最容易误判：站点模板、栏目尾巴、活动文案
                   全是共享的（实测量子位两期不同的榜单报名文重合 0.89）。
                   所以同站只在几乎逐字相同时才折 —— 那是 /amp、分页、加参数的变体，
                   同站真正的重复本来也该靠 URL 去重解决。跨站才是转载的主场。 */
                int same_site = 0;
                {
                    char u1[1024], u2[1024];
                    const char *h1 = NULL, *h2 = NULL;
                    if (da.url) {
                        size_t ul = da.urllen < 1023 ? da.urllen : 1023;
                        memcpy(u1, da.url, ul);
                        u1[ul] = 0;
                        h1 = strstr(u1, "://");
                    }
                    if (db2.url) {
                        size_t ul = db2.urllen < 1023 ? db2.urllen : 1023;
                        memcpy(u2, db2.url, ul);
                        u2[ul] = 0;
                        h2 = strstr(u2, "://");
                    }
                    if (h1 && h2) {
                        size_t l1 = strcspn(h1 + 3, "/?"), l2 = strcspn(h2 + 3, "/?");
                        same_site = (l1 == l2 && !strncmp(h1 + 3, h2 + 3, l1));
                    }
                }
                /* 同站一律不折：实测误判全出在同站（站点模板、活动文案、arXiv 摘要页
                   正文几乎一样）。同站的重复其实是"同一篇挂了多个网址"，
                   那是 URL 规范化该解决的问题，不该在结果里偷偷合并。 */
                if (same_site) continue;
                double need = 0.55;
                if (getenv("BW_NEARDBG"))
                    fprintf(stderr, "[near] %s 门槛=%.2f\n", same_site ? "同站" : "跨站", need);
                if (ov >= need) {
                    dup[j] = 1;
                    cur.dups++;
                    if (getenv("BW_NEARDBG")) {
                        DocInfo a, bb;
                        char au[1024], bu[1024];
                        doc_get(&db->segs[hits[i].seg], hits[i].local, &a);
                        doc_get(&db->segs[hits[j].seg], hits[j].local, &bb);
                        if (a.url) { size_t ul = a.urllen < 1023 ? a.urllen : 1023; memcpy(au, a.url, ul); au[ul] = 0; } else au[0] = 0;
                        if (bb.url) { size_t ul = bb.urllen < 1023 ? bb.urllen : 1023; memcpy(bu, bb.url, ul); bu[ul] = 0; } else bu[0] = 0;
                        fprintf(stderr, "[near] d=%d 折叠\n  留 %.50s (%.40s)\n  并 %.50s (%.40s)\n",
                                d, a.title ? a.title : "", au, bb.title ? bb.title : "", bu);
                    }
                }
            }
        }
        hits[out++] = cur;
    }
    for (int i = cap; i < nh; i++) { hits[i].dups = 0; hits[out++] = hits[i]; }
    if (dbg) {
        /* 调阈值要看真实分布：没有任何折叠时，最近的一对差多少位 */
        int mind = 99, pairs = 0;
        for (int i = 0; i < cap; i++) {
            uint32_t gi = db->segs[hits[i].seg].base + hits[i].local;
            uint64_t hi = gi < g_near.ndocs ? g_near.h[gi] : 0;
            if (!hi) continue;
            for (int j = i + 1; j < cap; j++) {
                uint32_t gj = db->segs[hits[j].seg].base + hits[j].local;
                uint64_t hj = gj < g_near.ndocs ? g_near.h[gj] : 0;
                if (!hj) continue;
                int d = __builtin_popcountll(hi ^ hj);
                pairs++;
                if (d < mind) mind = d;
            }
        }
        fprintf(stderr, "[near] 候选=%d 折叠后=%d 比较对=%d 最近距离=%d\n", nh, out, pairs, mind);
    }
    return out;
}