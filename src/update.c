/* 增量更新：读 sitemap 的 <lastmod>，只抓比库里最新日期更新的文章。
 *
 * 思路：一个已经抓完的库是"快照"，光靠全量重抓没法每天跟上更新。
 * sitemap 里每条 URL 都带 <lastmod>，而库里每篇文档都有发布日期（docs 记录 rec+36），
 * 两边一比，差集就是要补的部分。
 *
 * 用法：
 *   bearweb newest --db ~/.bearweb-ai          看库里最新日期、各站最新
 *   bearweb update --db ~/.bearweb-ai           读 $db/sitemap.txt 增量抓取
 */
#include "common.h"
#include "net.h"

/* 大小写不敏感的子串查找（query.c 里那份是 static，这里要独立一份） */
static const char *mem_find_ci(const char *h, size_t hn, const char *nd, size_t nn) {
    if (!nn || hn < nn) return NULL;
    for (size_t i = 0; i + nn <= hn; i++) {
        size_t k = 0;
        while (k < nn && tolower((unsigned char)h[i + k]) == tolower((unsigned char)nd[k])) k++;
        if (k == nn) return h + i;
    }
    return NULL;
}

/* yyyymmdd；失败返回 0 */
static uint32_t date_of(const char *s) {
    if (!s) return 0;
    int y = 0, m = 0, d = 0;
    if (sscanf(s, "%4d-%2d-%2d", &y, &m, &d) != 3) return 0;
    if (y < 1990 || y > 2100 || m < 1 || m > 12 || d < 1 || d > 31) return 0;
    return (uint32_t)(y * 10000 + m * 100 + d);
}

/* 取 <tag ...> 之后第一个 > 到 </tag> 之间的内容，忽略属性 */
static const char *tag_content(const char *p, const char *end, const char *tag, size_t *outlen) {
    char open[32], close[32];
    snprintf(open, sizeof(open), "<%s", tag);
    snprintf(close, sizeof(close), "</%s>", tag);
    const char *a = p;
    while (a < end) {
        const char *h = mem_find_ci(a, (size_t)(end - a), open, strlen(open));
        if (!h) return NULL;
        const char *gt = memchr(h, '>', (size_t)(end - h));
        if (!gt) return NULL;
        const char *c = mem_find_ci(gt + 1, (size_t)(end - gt - 1), close, strlen(close));
        if (!c) return NULL;
        *outlen = (size_t)(c - (gt + 1));
        return gt + 1;
    }
    return NULL;
}

/* 抽 <loc> 列表；返回条数 */
static int collect_locs(const char *xml, size_t n, char **out, int max) {
    int k = 0;
    const char *p = xml, *end = xml + n;
    while (k < max) {
        size_t len = 0;
        const char *c = tag_content(p, end, "loc", &len);
        if (!c) break;
        while (len && (c[len - 1] == ' ' || c[len - 1] == '\n' || c[len - 1] == '\r')) len--;
        if (len && len < 2000) {
            char *u = xmalloc(len + 1);
            memcpy(u, c, len);
            u[len] = 0;
            out[k++] = u;
        }
        p = c + len;
    }
    return k;
}

typedef struct { char *url; uint32_t date; } UpEnt;

static int cmp_up(const void *A, const void *B) {
    const UpEnt *a = (const UpEnt *)A, *b = (const UpEnt *)B;
    return a->date > b->date ? -1 : (a->date < b->date ? 1 : 0);
}

/* 扫库拿最新日期；host 非空时只看该站。返回 yyyymmdd */
static uint32_t db_newest(Db *db, const char *host, int *ndocs, int quiet) {
    uint32_t best = 0;
    /* 未来日期不可信（首页日历控件、预发布稿），一律当噪音排除 */
    time_t now = time(NULL);
    struct tm tm_;
    localtime_r(&now, &tm_);
    uint32_t today = (uint32_t)((tm_.tm_year + 1900) * 10000 + (tm_.tm_mon + 1) * 100 + tm_.tm_mday);
    int cnt = 0;
    for (int s = 0; s < db->nseg; s++) {
        for (uint32_t i = 0; i < db->segs[s].ndocs; i++) {
            DocInfo di;
            doc_get(&db->segs[s], i, &di);
            if (!di.date || di.date > today) continue;
            if (host && host[0]) {
                char hbuf[128];
                if (!di.url || url_host_of_len(di.url, di.urllen, hbuf, sizeof(hbuf)) != 0 ||
                    !strstr(hbuf, host)) continue;
            }
            if (di.date > best) best = di.date;
            cnt++;
        }
    }
    if (ndocs) *ndocs = cnt;
    if (!quiet && best)
        fprintf(stderr, "库内最新日期: %04u-%02u-%02u（%d 篇有日期）\n",
                best / 10000, (best / 100) % 100, best % 100, cnt);
    return best;
}

int cmd_newest(const char *dbdir) {
    Db db;
    if (db_open(&db, dbdir) != 0) { fprintf(stderr, "bearweb: 索引不存在 %s\n", dbdir); return 1; }
    uint32_t best = db_newest(&db, NULL, NULL, 1);
    printf("索引: %s  网页: %llu\n", dbdir, (unsigned long long)db.ndocs);
    if (!best) { printf("没有任何发布日期\n"); db_close(&db); return 0; }
    printf("最新日期: %04u-%02u-%02u\n", best / 10000, (best / 100) % 100, best % 100);
    /* 各站最新：同一批候选站，方便看哪家停更了 */
    const char *hosts[] = { "qbitai.com", "ifanr.com", "leiphone.com", "tmtpost.com",
                            "ithome.com", "the-decoder.com", "hyper.ai", "arxiv.org" };
    for (size_t i = 0; i < sizeof(hosts) / sizeof(hosts[0]); i++) {
        int n = 0;
        uint32_t d = db_newest(&db, hosts[i], &n, 1);
        if (!d) continue;
        printf("  %-18s %04u-%02u-%02u  %d 篇\n", hosts[i], d / 10000, (d / 100) % 100, d % 100, n);
    }
    db_close(&db);
    return 0;
}

int cmd_update(const char *dbdir, const char *smfile, int max_pages, int threads, int delay_ms,
               const char *since) {
    if (max_pages <= 0) max_pages = 1500;
    if (threads <= 0) threads = 8;
    if (threads > 20) threads = 20;
    if (delay_ms < 0) delay_ms = 150;
    Db db;
    if (db_open(&db, dbdir) != 0) { fprintf(stderr, "bearweb: 索引不存在 %s\n", dbdir); return 1; }
    uint32_t floor = db_newest(&db, NULL, NULL, 0);
    db_close(&db);
    if (since && since[0]) {
        uint32_t s0 = date_of(since);
        if (s0) {
            floor = s0;
            fprintf(stderr, "按 --since 覆盖下界：从 %04u-%02u-%02u 起补\n",
                    floor / 10000, (floor / 100) % 100, floor % 100);
        } else fprintf(stderr, "!! --since 格式应是 YYYY-MM-DD，已忽略\n");
    }

    char listpath[1300];
    if (!smfile) {
        snprintf(listpath, sizeof(listpath), "%s/sitemap.txt", dbdir);
        smfile = listpath;
    }
    FILE *f = fopen(smfile, "r");
    if (!f) {
        fprintf(stderr, "bearweb: 打不开 sitemap 清单 %s\n（一行一个 sitemap 地址，写进库里即可）\n", smfile);
        return 1;
    }
    char *roots[64];
    int nr = 0;
    char line[2048];
    while (fgets(line, sizeof(line), f) && nr < 64) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        size_t n = strlen(s);
        while (n && (s[n-1] == '\n' || s[n-1] == '\r' || s[n-1] == ' ')) s[--n] = 0;
        if (!n || s[0] == '#') continue;
        roots[nr++] = xstrdup(s);
    }
    fclose(f);
    if (!nr) { fprintf(stderr, "bearweb: sitemap 清单是空的\n"); return 1; }

    /* 跳过名单：sitemap 清单里混进来的噪声站（模型卡、论坛、状态页）在这里排掉 */
    static char skip[64][128];
    int nskip = 0;
    {
        char sp2[1300];
        snprintf(sp2, sizeof(sp2), "%s/sitemap-skip.txt", dbdir);
        FILE *sk = fopen(sp2, "r");
        if (sk) {
            char skline[512];
            while (fgets(skline, sizeof(skline), sk) && nskip < 64) {
                char *t = skline;
                while (*t == ' ' || *t == '\t') t++;
                size_t n = strlen(t);
                while (n && (t[n-1] == '\n' || t[n-1] == '\r' || t[n-1] == ' ')) t[--n] = 0;
                if (!n || t[0] == '#') continue;
                size_t ncpy = n < sizeof(skip[nskip]) - 1 ? n : sizeof(skip[nskip]) - 1;
                memcpy(skip[nskip], t, ncpy);
                skip[nskip][ncpy] = 0;
                nskip++;
            }
            fclose(sk);
        }
    }

    UpEnt *ents = NULL;
    int nents = 0, cap = 0;
    for (int r = 0; r < nr; r++) {
        /* 一层展开：sitemapindex -> 子 sitemap */
        int skipped = 0;
        for (int k = 0; k < nskip; k++)
            if (strstr(roots[r], skip[k])) { skipped = 1; break; }
        if (skipped) { fprintf(stderr, "skip %s（在 sitemap-skip.txt 里）\n", roots[r]); continue; }
        char *queue[512];
        int nq = 0;
        queue[nq++] = roots[r];
        int heads = 0, zero_streak = 0;
        while (heads < nq && heads < 512) {
            char *u = queue[heads++];
            HttpResponse resp;
            if (http_get(u, &resp, 30000, 20u << 20) != 0 || !resp.ok || !resp.body) {
                fprintf(stderr, "!! %s 取不到\n", u);
                http_free(&resp);
                continue;
            }
            /* 裸 .gz（机器之心那种 sitemap.xml.gz）要自己解一层 */
            Buf un;
            buf_init(&un);
            if (resp.len > 2 && (unsigned char)resp.body[0] == 0x1f && (unsigned char)resp.body[1] == 0x8b) {
                if (gz_inflate(resp.body, resp.len, &un) == 0 && un.len) {
                    free(resp.body);
                    resp.body = (char *)un.p;
                    resp.len = un.len;
                    resp.body[resp.len] = 0;
                    fprintf(stderr, "  (解压后 %zu 字节)\n", resp.len);
                } else {
                    buf_free(&un);
                }
            }
            int is_index = mem_find_ci(resp.body, resp.len, "<sitemapindex", strlen("<sitemapindex")) != NULL;
            if (getenv("BW_DEBUG_SM"))
                fprintf(stderr, "[dbg] %s len=%zu head=%.60s is_index=%d\n", u, resp.len, resp.body, is_index);
            if (is_index) {
                char *subs[512];
                int ns = collect_locs(resp.body, resp.len, subs, 512);
                fprintf(stderr, "index %s -> %d 个子 sitemap\n", u, ns);
                /* 反过来放：子 sitemap 是按时间顺序排的，最后一个才是最新的，
                   先处理最新的那几个，命中新文章就能早点停 */
                for (int i = ns - 1; i >= 0; i--) {
                    int bad = 0;
                    for (int k = 0; k < nskip; k++) if (strstr(subs[i], skip[k])) { bad = 1; break; }
                    if (bad) { free(subs[i]); continue; }
                    if (strstr(subs[i], ".xml") || strstr(subs[i], ".gz")) {
                        if (nq < 512) queue[nq++] = subs[i];
                        else free(subs[i]);
                    } else free(subs[i]);
                }
            } else {
                /* <url><loc>..</loc><lastmod>..</lastmod></url> */
                const char *p = resp.body, *end = resp.body + resp.len;
                int kept = 0, seen = 0;
                while (p < end) {
                    size_t ll = 0;
                    const char *lc = tag_content(p, end, "loc", &ll);
                    if (!lc) break;
                    char url[2048];
                    size_t cpy = ll < sizeof(url) - 1 ? ll : sizeof(url) - 1;
                    memcpy(url, lc, cpy);
                    url[cpy] = 0;
                    /* lastmod 必须紧跟在 loc 之后 */
                    const char *rest = lc + ll;
                    const char *mo = mem_find_ci(rest, (size_t)(end - rest), "<lastmod", strlen("<lastmod"));
                    uint32_t d = 0;
                    if (mo && mo - rest < 200) {
                        const char *mg = memchr(mo, '>', (size_t)(end - mo));
                        if (mg) {
                            const char *me = mem_find_ci(mg + 1, (size_t)(end - mg - 1), "</lastmod>", strlen("</lastmod>"));
                            if (me) d = date_of(mg + 1);
                        }
                    }
                    seen++;
                    if (!d) {
                        /* 没有 lastmod 就从 URL 里找日期（/2026/12/13/ 这种很常见） */
                        for (const char *q = url; q[0]; q++) {
                            if (q[0] == '2' && isdigit((unsigned char)q[1]) && isdigit((unsigned char)q[2]) &&
                                isdigit((unsigned char)q[3]) && (q[4] == '/' || q[4] == '-')) {
                                d = date_of(q);
                                if (d) break;
                            }
                        }
                    }
                    if (floor && (!d || d < floor)) { p = lc + ll; continue; }
                    if (strstr(url, ".xml") || strstr(url, ".gz")) { p = lc + ll; continue; }
                    if (nents == cap) { cap = cap ? cap * 2 : 4096; ents = xrealloc(ents, sizeof(UpEnt) * cap); }
                    ents[nents].url = xstrdup(url);
                    ents[nents].date = d;
                    nents++;
                    kept++;
                    p = lc + ll;
                }
                fprintf(stderr, "urls %s %d 条，其中比 %.0f 新的 %d 条\n",
                        u, seen, (double)floor, kept);
                if (kept) zero_streak = 0; else zero_streak++;
                /* 从新到旧扫，连着 3 个子 sitemap 都没有新文章就收工 */
                if (zero_streak >= 3) {
                    fprintf(stderr, "（连续 %d 个子 sitemap 无新增，往后都是更旧的，停止扫描）\n", zero_streak);
                    http_free(&resp);
                    break;
                }
            }
            http_free(&resp);
        }
        free(roots[r]);
        /* queue 里剩下的是本次展开出来的子 sitemap，需要释放 */
        for (int i = 1; i < nq; i++) free(queue[i]);
    }

    if (!nents) {
        printf("已是最新：没有比 %04u-%02u-%02u 更新的文章\n",
               floor / 10000, (floor / 100) % 100, floor % 100);
        free(ents);
        return 0;
    }
    qsort(ents, (size_t)nents, sizeof(UpEnt), cmp_up);
    int take = nents < max_pages ? nents : max_pages;

    /* 写 seeds 文件（也留着，方便下次核对），然后直接跑 depth 0 抓取 */
    char sp[1300];
    snprintf(sp, sizeof(sp), "%s/seeds-update.txt", dbdir);
    FILE *sf = fopen(sp, "w");
    if (!sf) {
        fprintf(stderr, "bearweb: 写不了 %s\n", sp);
        for (int i = 0; i < nents; i++) free(ents[i].url);
        free(ents);
        return 1;
    }
    for (int i = 0; i < take; i++) fprintf(sf, "%s\n", ents[i].url);
    fclose(sf);
    printf("待抓 %d 条（共发现 %d 条新 URL，按日期从新到旧取 %d 条）\n", take, nents, take);
    fflush(stdout);

    char **seeds = xmalloc(sizeof(char *) * (size_t)take);
    for (int i = 0; i < take; i++) seeds[i] = ents[i].url;
    int rc = cmd_crawl(dbdir, seeds, take, take, 0, threads, (double)delay_ms, 0);
    for (int i = 0; i < nents; i++) free(ents[i].url);
    free(ents);
    free(seeds);
    return rc;
}
/* ================= 自动发现 sitemap ================= */
/* 从库里已有的站点出发，读每个站的 robots.txt 里的 Sitemap: 行，
 * 没有就试 /sitemap.xml，再合并进 $db/sitemap.txt。
 * 这样加新站不用手工维护清单。 */
static int add_line(char **lines, int n, int cap, const char *s) {
    if (n >= cap) return n;
    lines[n] = xstrdup(s);
    return n + 1;
}

int cmd_discover(const char *dbdir, const char *outfile) {
    Db db;
    if (db_open(&db, dbdir) != 0) { fprintf(stderr, "bearweb: 索引不存在 %s\n", dbdir); return 1; }
    static char hosts[512][128];
    int nh = 0;
    for (int s = 0; s < db.nseg; s++) {
        for (uint32_t d = 0; d < db.segs[s].ndocs; d++) {
            DocInfo di;
            doc_get(&db.segs[s], d, &di);
            if (!di.url) continue;
            char h[128];
            if (url_host_of_len(di.url, di.urllen, h, sizeof(h)) != 0) continue;
            int found = 0;
            for (int k = 0; k < nh; k++) if (!strcmp(hosts[k], h)) { found = 1; break; }
            if (!found && nh < 512) snprintf(hosts[nh++], 128, "%s", h);
        }
    }
    db_close(&db);
    printf("库内 %d 个站点，开始探测 sitemap\n", nh);

    char *found[512];
    int nf = 0;
    for (int i = 0; i < nh; i++) {
        char url[512];
        HttpResponse r;
        int got = 0;
        if (strlen(hosts[i]) + 20 >= sizeof(url)) continue;
        snprintf(url, sizeof(url), "https://%.127s/robots.txt", hosts[i]);
        if (http_get(url, &r, 15000, 1u << 20) == 0 && r.ok && r.body) {
            /* 逐行找 Sitemap: */
            char *p = r.body, *end = r.body + r.len;
            while (p < end && !got) {
                char *nl = memchr(p, '\n', (size_t)(end - p));
                size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
                char line[1024];
                size_t cpy = ll < sizeof(line) - 1 ? ll : sizeof(line) - 1;
                memcpy(line, p, cpy);
                line[cpy] = 0;
                const char *c = mem_find_ci(line, strlen(line), "sitemap:", 8);
                if (c) {
                    c += 8;
                    while (*c == ' ' || *c == '\t') c++;
                    char *e2 = (char *)c;
                    while (*e2 && *e2 != '\r' && *e2 != '\n' && *e2 != ' ') e2++;
                    *e2 = 0;
                    if (strlen(c) > 8 && nf < 512) { found[nf++] = xstrdup(c); got = 1; }
                }
                p = nl ? nl + 1 : end;
            }
            http_free(&r);
        }
        if (!got) {   /* 没有 robots 声明，试默认位置 */
            char probe[512];
            if (strlen(hosts[i]) + 24 >= sizeof(probe)) continue;
            snprintf(probe, sizeof(probe), "https://%.127s/sitemap.xml", hosts[i]);
            HttpResponse pr;
            if (http_get(probe, &pr, 15000, 1u << 20) == 0 && pr.ok && pr.body && pr.len > 64 &&
                mem_find_ci(pr.body, pr.len, "<urlset", 7)) {
                if (nf < 512) { found[nf++] = xstrdup(probe); got = 1; }
            }
            http_free(&pr);
        }
        printf("  %-28s %s\n", hosts[i], got ? "有 sitemap" : "无（跳过）");
    }

    char path[1300];
    if (!outfile) { snprintf(path, sizeof(path), "%s/sitemap.txt", dbdir); outfile = path; }

    /* 合并：已存在的条目保留（含手工加的），新发现的不重复追加 */
    static char *merged[600];
    int nm = 0;
    FILE *f = fopen(outfile, "r");
    if (f) {
        char line[2048];
        while (fgets(line, sizeof(line), f) && nm < 600) {
            char *s = line;
            while (*s == ' ' || *s == '\t') s++;
            size_t n = strlen(s);
            while (n && (s[n-1] == '\n' || s[n-1] == '\r')) s[--n] = 0;
            if (!n || s[0] == '#') continue;
            nm = add_line(merged, nm, 600, s);
        }
        fclose(f);
    }
    int added = 0;
    for (int i = 0; i < nf; i++) {
        int dup = 0;
        for (int k = 0; k < nm; k++) if (!strcmp(merged[k], found[i])) { dup = 1; break; }
        if (!dup && nm < 600) { nm = add_line(merged, nm, 600, found[i]); added++; }
        free(found[i]);
    }
    f = fopen(outfile, "w");
    if (!f) {
        fprintf(stderr, "bearweb: 写不了 %s\n", outfile);
        for (int i = 0; i < nm; i++) free(merged[i]);
        return 1;
    }
    fprintf(f, "# BearWeb 增量更新的 sitemap 清单（bearweb discover 自动生成，可手工增删）\n");
    for (int i = 0; i < nm; i++) fprintf(f, "%s\n", merged[i]);
    fclose(f);
    printf("\n写入 %s：共 %d 条，本次新增 %d 条\n", outfile, nm, added);
    for (int i = 0; i < nm; i++) free(merged[i]);
    return 0;
}
