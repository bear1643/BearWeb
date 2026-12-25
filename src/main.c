#include "common.h"
#include "bearlive.h"
#include <resolv.h>

static void usage(void) {
    printf("BearWeb %s — 自建网页搜索引擎（爬虫 + 倒排索引 + 检索页）\n\n", BW_VERSION);
    printf("用法:\n");
    printf("  bearweb vacuum [--db DIR] [--per-seg N]   合并碎段（库目录会留 .bak）\n");
    printf("  bearweb crawl  [--db DIR] [--max N] [--depth D] [--threads T] [--delay MS] [--seeds FILE] [--topic ai] [--rebuild] [--refetch] [--no-resume] [--force] [URL...]\n");
    printf("  bearweb search [--db DIR] [-n N] [-p PAGE] [-t] [查询词...]   -t 按时间；不给查询词=最新收录\n");
    printf("  bearweb serve  [--db DIR] [--port P] [--bind ADDR]\n");
    printf("  bearweb shell  [--db DIR]      交互式检索（索引只载入一次）\n");
    printf("  bearweb stats  [--db DIR]\n");
    printf("  bearweb sitemap <sitemap_url> [-o seeds.txt] [--since 2024] [--max N]   按 lastmod 挑最近的 URL\n");
    printf("  bearweb live   \"关键词\" [-n N] [--fetch N] [--json]   实时检索（不碰本地索引，直接拉各站 RSS）\n");
    printf("  bearweb dump   [--db DIR] [-o out.tsv]            导出成 TSV（可再 import 重建更少分段）\n");
    printf("  bearweb export [--db DIR] [-o out.html] [-n N] [-t] \"主题\" ...   导出离线 HTML 快照\n");
    printf("  bearweb import [--db DIR] corpus.tsv\n");
    printf("  bearweb newest [--db DIR]               库里最新日期 / 各站最新\n");
    printf("  bearweb discover [--db DIR] [--sitemaps FILE]  从各站 robots.txt 自动找 sitemap 写进清单\n");
    printf("  bearweb update [--db DIR] [--max N] [--threads T] [--sitemaps FILE] [--since YYYY-MM-DD]\n"
           "                                          读 sitemap 的 lastmod，只抓比库里更新的文章\n\n");
    printf("说明:\n");
    printf("  crawl 不给 URL 时使用内置种子站（人民网/博客园/中国政府网/新浪新闻）。\n");
    printf("  查询语法: +必须 -排除 \"短语\" site:example.com\n\n");
    printf("示例:\n");
    printf("  bearweb crawl --db ~/.bearweb --max 1200 --depth 2\n");
    printf("  bearweb serve --db ~/.bearweb --port 8080\n");
}

extern int g_topic_ai;

/* search 的数值选项：必须整串是十进制整数且不低于下限，避免 atoi 把
   `-n abc` 悄悄当 0、`-n -1` 留到后面按 size_t 爆破。 */
static int s_opt_int(const char *opt, const char *val, int min, int *dst) {
    char *e = NULL;
    long v = strtol(val, &e, 10);
    if (e == val || *e || v < min || v > 1000000) {
        fprintf(stderr, "选项 %s 需要 >=%d 的整数，收到：%s\n", opt, min, val);
        return 0;
    }
    *dst = (int)v;
    return 1;
}

static void print_json_str(const char *s) {
    if (!s) { printf("null"); return; }
    putchar('"');
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        switch (c) {
            case '"': printf("\\\""); break;
            case '\\': printf("\\\\"); break;
            case '\n': printf("\\n"); break;
            case '\r': printf("\\r"); break;
            case '\t': printf("\\t"); break;
            default:
                if (c < 0x20) printf("\\u%04x", c);
                else putchar(c);
        }
    }
    putchar('"');
}

int main(int argc, char **argv) {
    /* 收紧 DNS 重试，避免坏域名把抓取线程拖住 */
    res_init();
    _res.retrans = 1;
    _res.retry = 1;
    if (argc < 2) { usage(); return 1; }
    const char *cmd = argv[1];
    if (!strcmp(cmd, "shell")) {
        const char *sdb = "./bearweb.db";
        for (int i = 2; i < argc; i++) if (!strcmp(argv[i], "--db") && i + 1 < argc) sdb = argv[++i];
        return cmd_shell(sdb);
    }
    if (!strcmp(cmd, "export")) {
        const char *edb = "./bearweb.db", *eout = "bearweb-snapshot.html";
        int eper = 12, esort = 0, nq = 0;
        char *queries[64];
        for (int i = 2; i < argc && nq < 64; i++) {
            if (!strcmp(argv[i], "--db") && i + 1 < argc) edb = argv[++i];
            else if (!strcmp(argv[i], "-o") && i + 1 < argc) eout = argv[++i];
            else if (!strcmp(argv[i], "-n") && i + 1 < argc) eper = atoi(argv[++i]);
            else if (!strcmp(argv[i], "-t")) esort = 1;
            else queries[nq++] = argv[i];
        }
        if (!nq) { fprintf(stderr, "用法: bearweb export --db DIR -o out.html [-n 12] [-t] \"主题1\" \"主题2\" ...\n"); return 1; }
        return cmd_export(edb, eout, queries, nq, eper, esort);
    }
    if (!strcmp(cmd, "sitemap")) {
        const char *url = NULL, *out = "-";
        int since = 2024, maxn = 12000, dep = 1;
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
            else if (!strcmp(argv[i], "--since") && i + 1 < argc) since = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--max") && i + 1 < argc) maxn = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--depth") && i + 1 < argc) dep = atoi(argv[++i]);
            else url = argv[i];
        }
        if (!url) { fprintf(stderr, "用法: bearweb sitemap -o seeds.txt [--since 2024] [--max 12000] [--depth 1] <sitemap_url>\n"); return 1; }
        return cmd_sitemap(url, out, since, maxn, dep);
    }
    if (!strcmp(cmd, "live")) {
        const char *q = NULL;
        int ln = 10, lf = 0, ljson = 0;
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "-n") && i + 1 < argc) ln = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--fetch") && i + 1 < argc) lf = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--json")) ljson = 1;
            else q = argv[i];
        }
        if (!q) { fprintf(stderr, "用法: bearweb live \"关键词\" [-n 10] [--fetch N] [--json]\n"); return 1; }
        BLResult r;
        if (bear_live_search(q, ln, lf, &r) != 0) { fprintf(stderr, "bearweb: 检索失败\n"); return 1; }
        if (ljson) {
            printf("{\"q\":"); print_json_str(q);
            printf(",\"matched\":%d,\"ms\":%ld,\"feed_ms\":%ld,\"docs\":%d,\"feeds\":%d,\"hits\":[",
                   r.matched, r.ms, r.feed_ms, r.docs, r.feeds);
            for (int i = 0; i < r.n; i++) {
                if (i) printf(",");
                printf("{\"title\":"); print_json_str(r.items[i].title);
                printf(",\"url\":"); print_json_str(r.items[i].url);
                printf(",\"site\":"); print_json_str(r.items[i].site);
                printf(",\"date\":"); print_json_str(r.items[i].date);
                printf(",\"snippet\":"); print_json_str(r.items[i].snippet);
                printf(",\"score\":%d}", r.items[i].score);
            }
            printf("]}\n");
        } else {
            printf("「%s」实时检索：%d 条（拉取 %d 个源 / %d 条最新内容，用时 %ld ms，其中抓源 %ld ms）\n\n",
                   q, r.matched, r.feeds, r.docs, r.ms, r.feed_ms);
            for (int i = 0; i < r.n; i++) {
                printf("%2d. %s\n    %s  %s\n    %s\n", i + 1, r.items[i].title,
                       r.items[i].site, r.items[i].date, r.items[i].url);
                if (r.items[i].snippet[0]) printf("    %s\n", r.items[i].snippet);
                printf("\n");
            }
        }
        bear_live_free(&r);
        return 0;
    }
    if (!strcmp(cmd, "dump")) {
        const char *ddb = "./bearweb.db", *dout = "-";
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--db") && i + 1 < argc) ddb = argv[++i];
            else if (!strcmp(argv[i], "-o") && i + 1 < argc) dout = argv[++i];
        }
        return cmd_dump(ddb, dout);
    }
    if (!strcmp(cmd, "import")) {
        const char *idb = "./bearweb.db", *ifile = NULL;
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--db") && i + 1 < argc) idb = argv[++i];
            else if (!strcmp(argv[i], "--seg") && i + 1 < argc) i++;
            else ifile = argv[i];
        }
        int iseg = 60;
        for (int i = 2; i < argc; i++)
            if (!strcmp(argv[i], "--seg") && i + 1 < argc) iseg = atoi(argv[i + 1]);
        if (!ifile) { fprintf(stderr, "用法: bearweb import --db DIR [--seg N] corpus.tsv\n"); return 1; }
        return cmd_import2(idb, ifile, iseg < 60 ? 60 : iseg);
    }
    if (!strcmp(cmd, "newest") || !strcmp(cmd, "update") || !strcmp(cmd, "discover")) {
        const char *udb = "./bearweb.db", *smf = NULL, *usince = NULL;
        int umax = 1500, uthreads = 8, udelay = 150;
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--db") && i + 1 < argc) udb = argv[++i];
            else if (!strcmp(argv[i], "--sitemaps") && i + 1 < argc) smf = argv[++i];
            else if (!strcmp(argv[i], "--max") && i + 1 < argc) umax = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--threads") && i + 1 < argc) uthreads = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--delay") && i + 1 < argc) udelay = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--since") && i + 1 < argc) usince = argv[++i];
            else if (!strcmp(argv[i], "--topic") && i + 1 < argc && !strcmp(argv[i + 1], "ai")) { g_topic_ai = 1; i++; }
            else if (!strcmp(argv[i], "--no-resume")) g_no_resume = 1;
        }
        if (!strcmp(cmd, "newest")) return cmd_newest(udb);
        if (!strcmp(cmd, "discover")) return cmd_discover(udb, smf);
        return cmd_update(udb, smf, umax, uthreads, udelay, usince);
    }
    if (!strcmp(cmd, "help") || !strcmp(cmd, "-h") || !strcmp(cmd, "--help")) { usage(); return 0; }
    if (!strcmp(cmd, "version") || !strcmp(cmd, "-v")) { printf("bearweb %s\n", BW_VERSION); return 0; }

    const char *db = "./bearweb.db";
    const char *bindaddr = "127.0.0.1";
    const char *seedfile = NULL;
    signal(SIGPIPE, SIG_IGN);   /* 远端提前断连时不要把整个爬虫带走 */
    int port = 8080, max_pages = 1200, depth = -1, threads = 4, want = 10, page = 1;
    double delay_ms = 300;
    int rebuild = 0;
    char *seeds[16384];
    int nseeds = 0;
    char qbuf[4096];
    size_t qlen = 0;
    qbuf[0] = 0;

    for (int i = 2; i < argc; i++) {
        char *a = argv[i];
        if (!strcmp(cmd, "search") && i + 1 >= argc &&
            (!strcmp(a, "--db") || !strcmp(a, "-n") || !strcmp(a, "-p") || !strcmp(a, "--days") || !strcmp(a, "-d"))) {
            fprintf(stderr, "选项 %s 缺少参数\n", a);
            return 2;
        }
        if (!strcmp(a, "--db") && i + 1 < argc) { db = argv[++i]; continue; }
        if (!strncmp(a, "--db=", 5)) { db = a + 5; continue; }
        if (!strcmp(a, "--port") && i + 1 < argc) {
            if (!s_opt_int(a, argv[i + 1], 1, &port)) return 2;
            if (port > 65535) { fprintf(stderr, "端口需在 1..65535，收到：%d\n", port); return 2; }
            continue;
        }
        if (!strcmp(a, "--port") && i + 1 >= argc) { fprintf(stderr, "选项 --port 缺少参数\n"); return 2; }
        if (!strcmp(a, "--bind") && i + 1 < argc) { bindaddr = argv[++i]; continue; }
        if (!strcmp(a, "--max") && i + 1 < argc) { max_pages = atoi(argv[++i]); continue; }
        if (!strcmp(a, "--depth") && i + 1 < argc) { depth = atoi(argv[++i]); continue; }
        if (!strcmp(a, "--threads") && i + 1 < argc) { threads = atoi(argv[++i]); continue; }
        if (!strcmp(a, "--delay") && i + 1 < argc) { delay_ms = atof(argv[++i]); continue; }
        if (!strcmp(a, "--seeds") && i + 1 < argc) { seedfile = argv[++i]; continue; }
        if (!strcmp(a, "--topic") && i + 1 < argc) {
            if (!strcmp(argv[++i], "ai")) g_topic_ai = 1;
            continue;
        }
        if (!strcmp(a, "--rebuild")) { rebuild = 1; continue; }
        if (!strcmp(a, "--refetch")) { g_refetch = 1; continue; }
        if (!strcmp(a, "--no-resume")) { g_no_resume = 1; continue; }
        if (!strcmp(a, "--force")) { g_force = 1; continue; }
        if (!strcmp(a, "-n") && i + 1 < argc) {
            if (!strcmp(cmd, "search")) {
                if (!s_opt_int(a, argv[i + 1], 1, &want)) return 2;
                i++; continue;
            }
            want = atoi(argv[++i]); continue;
        }
        if (!strcmp(a, "-t") || !strcmp(a, "--time")) { g_sortby = 1; continue; }
        if ((!strcmp(a, "--days") || !strcmp(a, "-d")) && i + 1 < argc) {
            if (!strcmp(cmd, "search")) {
                if (!s_opt_int(a, argv[i + 1], 0, &g_date_days)) return 2;
                i++; continue;
            }
            g_date_days = atoi(argv[++i]); continue;
        }
        if (!strcmp(a, "-p") && i + 1 < argc) {
            if (!strcmp(cmd, "search")) {
                if (!s_opt_int(a, argv[i + 1], 1, &page)) return 2;
                i++; continue;
            }
            page = atoi(argv[++i]); continue;
        }
        if (!strcmp(cmd, "crawl")) {
            if (nseeds < 16384) seeds[nseeds++] = a;
        } else {
            /* 不认识的长选项之前会被当普通查询词拼进去：`--limit 300` 悄悄
               变成搜「--limit 300」返回 11 条，用户还以为分页生效了。直接报错。 */
            if (!strcmp(cmd, "search") && a[0] == '-' && a[1] == '-' && a[2] && isalpha((unsigned char)a[2])) {
                fprintf(stderr, "未知选项: %s（search 可用：--db DIR / -n N / -p PAGE / -t|--time / --days N）\n", a);
                return 2;
            }
            size_t l = strlen(a);
            if (qlen + l + 2 < sizeof(qbuf)) {
                if (qlen) qbuf[qlen++] = ' ';
                memcpy(qbuf + qlen, a, l);
                qlen += l;
                qbuf[qlen] = 0;
            }
        }
    }

    if (!strcmp(cmd, "crawl")) {
        static char *def[] = {
            "https://www.people.com.cn/",
            "https://www.cnblogs.com/",
            "https://www.gov.cn/",
            "https://news.sina.com.cn/"
        };
        if (!nseeds && seedfile) {
            FILE *f = fopen(seedfile, "r");
            if (!f) { fprintf(stderr, "bearweb: 打不开种子文件 %s\n", seedfile); return 1; }
            char line[2048];
            while (fgets(line, sizeof(line), f) && nseeds < 16384) {
                char *s = line;
                while (*s == ' ' || *s == '\t') s++;
                size_t n = strlen(s);
                while (n && (s[n-1] == '\n' || s[n-1] == '\r' || s[n-1] == ' ')) s[--n] = 0;
                if (n && s[0] != '#') seeds[nseeds++] = xstrdup(s);
            }
            fclose(f);
        }
        if (!nseeds) {
            for (int i = 0; i < 4; i++) seeds[nseeds++] = def[i];
        }
        return cmd_crawl(db, seeds, nseeds, max_pages, depth, threads, delay_ms, rebuild);
    } else if (!strcmp(cmd, "search")) {
        if (!qbuf[0] && !g_sortby) { fprintf(stderr, "bearweb: 缺少查询词（想看最新收录加 -t）\n"); return 1; }
        return cmd_search(db, qbuf, want, page);
    } else if (!strcmp(cmd, "serve")) {
        return cmd_serve(db, port, bindaddr);
    } else if (!strcmp(cmd, "stats")) {
        return cmd_stats(db);
    } else if (!strcmp(cmd, "doctor")) {
        return cmd_doctor(db);
    } else if (!strcmp(cmd, "sync")) {
        const char *sdb = db, *sff = NULL; int smax = 400, sdays = 45, sth = 8, sdl = 150;
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--db") && i + 1 < argc) sdb = argv[++i];
            else if (!strcmp(argv[i], "--feeds") && i + 1 < argc) sff = argv[++i];
            else if (!strcmp(argv[i], "--max") && i + 1 < argc) smax = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--days") && i + 1 < argc) sdays = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--threads") && i + 1 < argc) sth = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--delay") && i + 1 < argc) sdl = atoi(argv[++i]);
            else if (argv[i][0] != '-') sff = argv[i];
        }
        if (!sff) { fprintf(stderr, "用法: bearweb sync --db DIR --feeds feeds.txt [--max N] [--days 45]\n"); return 1; }
        return cmd_sync(sdb, sff, smax, sdays > 0 ? sdays : 45, sth, sdl);
    } else if (!strcmp(cmd, "rss")) {
        char *urls[512]; int nu = 0; const char *out = "-"; int mx = 120;
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
            else if (!strcmp(argv[i], "--max") && i + 1 < argc) mx = atoi(argv[++i]);
            else if (nu < 512) urls[nu++] = argv[i];
        }
        if (!nu) { fprintf(stderr, "用法: bearweb rss [-o seeds.txt] [--max N] <feed1> [feed2 ...]\n"); return 1; }
        return cmd_rss(urls, nu, out, mx);
    } else if (!strcmp(cmd, "mini")) {
        const char *mdb = db; const char *mout = "bearweb-offline.html"; int mw = 0, mb = 1000;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--db") && i + 1 < argc) mdb = argv[++i];
            else if (!strcmp(argv[i], "-o") && i + 1 < argc) mout = argv[++i];
            else if (!strcmp(argv[i], "--docs") && i + 1 < argc) mw = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--body") && i + 1 < argc) mb = atoi(argv[++i]);
        }
        return cmd_mini(mdb, mw, mout, mb);
    } else if (!strcmp(cmd, "clean")) {
        /* 清掉累积的队列/去重数据：frontier.dat 会无限膨胀，seen.dat 会把
           抓失败过的 URL 永久拉黑。两个都按需清，别一起清。 */
        const char *cdb = db;
        int f_front = 0, f_seen = 0, f_done = 0;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--db") && i + 1 < argc) cdb = argv[++i];
            else if (!strcmp(argv[i], "--frontier")) f_front = 1;
            else if (!strcmp(argv[i], "--seen")) f_seen = 1;
            else if (!strcmp(argv[i], "--done")) f_done = 1;
        }
        if (!f_front && !f_seen && !f_done) f_front = 1;
        char pth[1300];
        struct { const char *n; int on; } files[] = {
            {"frontier.dat", f_front}, {"seen.dat", f_seen}, {"done.dat", f_done}
        };
        for (int i = 0; i < 3; i++) {
            if (!files[i].on) continue;
            snprintf(pth, sizeof(pth), "%s/%s", cdb, files[i].n);
            struct stat st;
            if (stat(pth, &st) != 0) { printf("  %s：没有这个文件，跳过\n", files[i].n); continue; }
            printf("  清掉 %s（%.1f MB）\n", files[i].n, (double)st.st_size / 1048576.0);
            unlink(pth);
        }
        return 0;
    } else if (!strcmp(cmd, "siteidx")) {
        const char *sdb = db;
        for (int i = 1; i < argc; i++) if (!strcmp(argv[i], "--db") && i + 1 < argc) sdb = argv[++i];
        return cmd_siteidx(sdb);
    } else if (!strcmp(cmd, "neardup")) {
        const char *ndb = db; int nlist = 0;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--db") && i + 1 < argc) ndb = argv[++i];
            else if (!strcmp(argv[i], "--list")) nlist = 1;
        }
        return cmd_neardup(ndb, nlist);
    } else if (!strcmp(cmd, "vacuum")) {
        /* 段合并：把 1478 个碎段重建成几十个大段。只是 dedupe 的"强制重建"模式，
           不去重（库里本来就没重复 URL），--per-seg 默认 1000 篇一段。 */
        const char *vdb = db; int vps = 1000;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--db") && i + 1 < argc) vdb = argv[++i];
            else if (!strcmp(argv[i], "--per-seg") && i + 1 < argc) vps = atoi(argv[++i]);
        }
        return cmd_dedupe(vdb, vps > 0 ? vps : 1000, 1, 0, 0);
    } else if (!strcmp(cmd, "dedupe")) {
        const char *ddb = db; int ps = 60, ap = 0, dl = 0, fd = 0;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--db") && i + 1 < argc) ddb = argv[++i];
            else if (!strcmp(argv[i], "--per-seg") && i + 1 < argc) ps = atoi(argv[++i]);
            else if (!strcmp(argv[i], "--apply")) ap = 1;
            else if (!strcmp(argv[i], "--drop-listing")) dl = 1;
            else if (!strcmp(argv[i], "--fix-date")) fd = 1;
        }
        return cmd_dedupe(ddb, ps > 0 ? ps : 60, ap, dl, fd);
    }
    fprintf(stderr, "bearweb: 未知命令 %s\n", cmd);
    usage();
    return 1;
}
