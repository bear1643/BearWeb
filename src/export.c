/* export：把若干查询的检索结果导出成一份可以离线打开、可以打印的静态 HTML 快照 */
#include "common.h"
#include <time.h>

static void h_esc(Buf *b, const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '&') buf_str(b, "&amp;");
        else if (c == '<') buf_str(b, "&lt;");
        else if (c == '>') buf_str(b, "&gt;");
        else if (c == '"') buf_str(b, "&quot;");
        else buf_byte(b, c);
    }
}

static void site_of2(const char *url, size_t n, char *out, size_t cap) {
    size_t i = 0;
    while (i < n && url[i] != ':' ) i++;
    if (i + 2 < n && url[i+1] == '/' && url[i+2] == '/') i += 3; else i = 0;
    size_t s = i;
    while (i < n && url[i] != '/' && url[i] != '?' && url[i] != '#') i++;
    size_t len = i - s;
    if (len >= cap) len = cap - 1;
    memcpy(out, url + s, len);
    out[len] = 0;
}

int cmd_export(const char *dbdir, const char *outfile, char **queries, int nq, int per, int sortby) {
    Db db;
    if (db_open(&db, dbdir) != 0) { fprintf(stderr, "bearweb: 打不开索引 %s\n", dbdir); return 1; }
    uint64_t terms = 0;
    for (int i = 0; i < db.nseg; i++) terms += db.segs[i].nterms;

    FILE *f = fopen(outfile, "wb");
    if (!f) { fprintf(stderr, "bearweb: 写不了 %s\n", outfile); db_close(&db); return 1; }

    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    char stamp[64];
    strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M", &tmv);

    Buf h;
    buf_init(&h);
    buf_str(&h,
      "<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
      "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
      "<title>BearWeb AI 快照</title><style>"
      ":root{--txt:#202124;--dim:#5f6368;--line:#ebedf0;--gold:#f2b544}"
      "*{box-sizing:border-box}"
      "body{margin:0;background:#fff;color:var(--txt);font:15px/1.7 -apple-system,\"PingFang SC\","
      "\"Microsoft YaHei\",system-ui,sans-serif;-webkit-font-smoothing:antialiased}"
      ".wrap{max-width:820px;margin:0 auto;padding:44px 22px 80px}"
      "header{border-bottom:2px solid var(--gold);padding-bottom:16px;margin-bottom:8px}"
      "h1{font-size:23px;margin:0 0 6px;letter-spacing:.3px}"
      ".meta{color:var(--dim);font-size:12.5px}"
      ".meta b{color:#8a6100;font-weight:600}"
      "nav{margin:18px 0 30px;font-size:13.5px;color:var(--dim)}"
      "nav a{color:#1a0dab;text-decoration:none;margin-right:14px;white-space:nowrap}"
      "h2{font-size:16.5px;margin:38px 0 4px;padding-left:10px;border-left:3px solid var(--gold)}"
      ".cnt{color:var(--dim);font-size:12.5px;margin:0 0 14px 13px}"
      "article{margin:0 0 20px}"
      "a.t{font-size:15.5px;color:#1a0dab;text-decoration:none;line-height:1.5}"
      "a.t:hover{text-decoration:underline}"
      "a.t em{font-style:normal;color:#8a6100;background:rgba(242,181,68,.16)}"
      ".src{color:#0b7a3b;font-size:12px;margin-top:3px;word-break:break-all}"
      ".snip{color:#4d5156;font-size:13.5px;margin-top:3px}"
      ".snip em{font-style:normal;color:#202124;font-weight:600;background:rgba(242,181,68,.22)}"
      "footer{margin-top:56px;padding-top:16px;border-top:1px solid var(--line);color:var(--dim);font-size:12px}"
      "@media print{body{font-size:12.5px}.wrap{padding:0}nav{display:none}article{page-break-inside:avoid}}"
      "</style></head><body><div class=\"wrap\"><header>"
      "<h1>BearWeb · AI 主题检索快照</h1><div class=\"meta\">生成于 ");
    buf_str(&h, stamp);
    buf_printf(&h, "　·　索引 %llu 篇网页 / %llu 个词条 / %d 段　·　<b>完全离线检索，不调用任何第三方搜索接口</b>",
               (unsigned long long)db.ndocs, (unsigned long long)terms, db.nseg);
    buf_str(&h, "</div></header><nav>");
    for (int i = 0; i < nq; i++) {
        buf_printf(&h, "<a href=\"#t%d\">%d. ", i, i + 1);
        h_esc(&h, queries[i], strlen(queries[i]));
        buf_str(&h, "</a>");
    }
    buf_str(&h, "</nav>");

    Buf sn, th;
    buf_init(&sn);
    buf_init(&th);
    for (int i = 0; i < nq; i++) {
        Hit *hits = NULL;
        int nh = 0, matched = 0;
        double ms = 0;
        QueryTokens qt;
        char err[256];
        SiteCount facets[12];
        int nf = 0;
        memset(facets, 0, sizeof(facets));
        if (search_run(&db, queries[i], per, &hits, &nh, &matched, &qt, &ms, err, sizeof(err),
                       facets, 12, &nf, sortby) != 0) {
            fprintf(stderr, "bearweb: %s\n", err);
            continue;
        }
        buf_printf(&h, "<h2 id=\"t%d\">", i);
        h_esc(&h, queries[i], strlen(queries[i]));
        buf_str(&h, "</h2><p class=\"cnt\">");
        buf_printf(&h, "约 %d 条结果，展示前 %d 条，用时 %.0f ms", matched, nh < per ? nh : per, ms);
        if (nf > 0) {
            buf_str(&h, "　·　");
            for (int k = 0; k < nf && k < 5; k++) {
                if (k) buf_str(&h, " / ");
                h_esc(&h, facets[k].host, strlen(facets[k].host));
                buf_printf(&h, " %d", facets[k].n);
            }
        }
        buf_str(&h, "</p>");
        for (int k = 0; k < nh && k < per; k++) {
            DocInfo di;
            doc_get(&db.segs[hits[k].seg], hits[k].local, &di);
            th.len = 0;
            build_title_html(&di, &qt, &th);
            sn.len = 0;
            build_snippet(&di, &qt, &sn);
            char site[128];
            site_of2(di.url ? di.url : "", di.urllen, site, sizeof(site));
            buf_str(&h, "<article><a class=\"t\" href=\"");
            h_esc(&h, di.url ? di.url : "", di.urllen);
            buf_str(&h, "\" target=\"_blank\" rel=\"noopener\">");
            if (th.len) buf_add(&h, th.p, th.len);
            else h_esc(&h, di.title ? di.title : "", di.titlelen);
            buf_str(&h, "</a><div class=\"src\">");
            h_esc(&h, site, strlen(site));
            if (di.date) buf_printf(&h, "　%04u-%02u-%02u", di.date / 10000, (di.date / 100) % 100, di.date % 100);
            buf_str(&h, "</div>");
            if (sn.len) {
                buf_str(&h, "<div class=\"snip\">");
                buf_add(&h, sn.p, sn.len);
                buf_str(&h, "</div>");
            }
            buf_str(&h, "</article>");
        }
        free(hits);
    }
    buf_free(&sn);
    buf_free(&th);
    buf_str(&h, "<footer>这份文件由 BearWeb 自带索引离线生成，双击即可在任意浏览器打开，断网也能看。"
                "内容版权归原站点所有，仅供个人检索与阅读。</footer></div></body></html>");
    fwrite(h.p, 1, h.len, f);
    fclose(f);
    buf_free(&h);
    db_close(&db);
    printf("已写出 %s（%d 个主题 × 最多 %d 条）\n", outfile, nq, per);
    return 0;
}
/* dump：把整个索引导回 TSV（url \t yyyymmdd \t 标题 \t 正文），用于重建更少分段的索引 */
int cmd_dump(const char *dbdir, const char *outfile) {
    Db db;
    if (db_open(&db, dbdir) != 0) { fprintf(stderr, "bearweb: 打不开索引 %s\n", dbdir); return 1; }
    FILE *f = stdout;
    if (outfile && strcmp(outfile, "-")) {
        f = fopen(outfile, "wb");
        if (!f) { fprintf(stderr, "bearweb: 写不了 %s\n", outfile); db_close(&db); return 1; }
    }
    uint64_t n = 0;
    for (int s = 0; s < db.nseg; s++) {
        for (uint32_t i = 0; i < db.segs[s].ndocs; i++) {
            DocInfo di;
            doc_get(&db.segs[s], i, &di);
            if (!di.url || !di.urllen) continue;
            fwrite(di.url, 1, di.urllen, f);
            fprintf(f, "\t%u\t", di.date);
            fwrite(di.title ? di.title : "", 1, di.titlelen, f);
            fputc('\t', f);
            /* 正文里的 tab/换行/反斜杠要转义，否则一行装不下 */
            for (uint32_t k = 0; k < di.bodylen; k++) {
                unsigned char c = (unsigned char)di.body[k];
                if (c == '\n') fputs("\\n", f);
                else if (c == '\t') fputs("\\t", f);
                else if (c == '\r') continue;
                else if (c == '\\') fputs("\\\\", f);
                else fputc(c, f);
            }
            fputc('\n', f);
            n++;
        }
    }
    if (f != stdout) fclose(f);
    db_close(&db);
    fprintf(stderr, "已导出 %llu 篇\n", (unsigned long long)n);
    return 0;
}
