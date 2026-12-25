#include "common.h"
#include "mini_html.h"
#include <zlib.h>

/* 离线单文件版：把最近若干篇的标题、正文和一份倒排索引一起塞进一个 HTML。
   手机浏览器打开、断网也能搜，索引和检索全在浏览器里跑。
   分词规则必须和 src/mini_tpl.html 里的 tok() 完全一致，否则查不到。 */

typedef struct { uint32_t doc; uint32_t *v; int n, cap; } MPost;
typedef struct { char *k; MPost p; } MEnt;

typedef struct {
    MEnt *e;
    size_t cap, n;
} MIdx;

static void midx_init(MIdx *m) {
    m->cap = 1u << 20;          /* 40 万次插入、二三十万唯一词，装得下 */
    m->e = (MEnt *)xmalloc(sizeof(MEnt) * m->cap);
    memset(m->e, 0, sizeof(MEnt) * m->cap);
    m->n = 0;
}
static void midx_free(MIdx *m) {
    if (!m->e) return;
    for (size_t i = 0; i < m->cap; i++) if (m->e[i].k) { free(m->e[i].k); free(m->e[i].p.v); }
    free(m->e);
    m->e = NULL;
}

static void midx_add(MIdx *m, const char *k, size_t kl, uint32_t doc) {
    uint64_t h = hash64(k, kl);
    size_t i = (size_t)(h & (m->cap - 1));
    for (size_t s = 0; s < m->cap; s++) {
        MEnt *e = &m->e[i];
        if (!e->k) {
            e->k = (char *)xmalloc(kl + 1);
            memcpy(e->k, k, kl);
            e->k[kl] = 0;
            e->p.doc = doc;
            e->p.n = 0;
            e->p.cap = 4;
            e->p.v = (uint32_t *)xmalloc(sizeof(uint32_t) * 4);
            break;
        }
        size_t elen = strlen(e->k);
        if (elen == kl && !memcmp(e->k, k, kl)) break;
        i = (i + 1) & (m->cap - 1);
    }
    MPost *p = &m->e[i].p;
    if (p->n && p->v[p->n - 1] == doc) return;   /* 同一篇里重复出现只记一次 */
    if (p->n == p->cap) {
        p->cap *= 2;
        p->v = (uint32_t *)xrealloc(p->v, sizeof(uint32_t) * (size_t)p->cap);
    }
    p->v[p->n++] = doc;
}

/* 只认三字节汉字（E0–EF）。原来写成 c >= 0xE0，把四字节的 emoji（F0 开头）
   也当汉字，再按 3 字节步长取二字组，就会切出半个 emoji 塞进索引——那正是
   文件里出现的非法 UTF-8。四字节字符统一当分隔符处理，和 JS 侧正则一致。 */
static int is_cjk(unsigned char c) { return c >= 0xE0 && c <= 0xEF; }

/* 把长度收到 UTF-8 字符边界上。注意必须看原始串的第 n 个字节：
   先写 s[n]=0 再判断，看到的就是那个 0，永远"合法"。 */
static size_t utf8_trim(const char *s, size_t n) {
    while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
    return n;
}

static int date_valid(int y, int m, int d, uint32_t now) {
    static const int mday[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    if (y < 2010 || y > 2030 || m < 1 || m > 12 || d < 1) return 0;
    int last = mday[m - 1];
    if (m == 2 && ((y % 400 == 0) || (y % 4 == 0 && y % 100 != 0))) last = 29;
    if (d > last) return 0;
    uint32_t v = (uint32_t)y * 10000u + (uint32_t)m * 100u + (uint32_t)d;
    if (now && v > now) return 0;
    return 1;
}

static int raw_date_valid(uint32_t v, uint32_t now) {
    if (!v) return 0;
    int y = (int)(v / 10000u), m = (int)((v / 100u) % 100u), d = (int)(v % 100u);
    return date_valid(y, m, d, now);
}

static uint32_t body_date(const char *s, size_t n, uint32_t now) {
    for (size_t i = 0; i + 10 <= n; i++) {
        if (isdigit((unsigned char)s[i]) && isdigit((unsigned char)s[i+1]) &&
            isdigit((unsigned char)s[i+2]) && isdigit((unsigned char)s[i+3]) &&
            s[i+4] == '-' && isdigit((unsigned char)s[i+5]) && isdigit((unsigned char)s[i+6]) &&
            s[i+7] == '-' && isdigit((unsigned char)s[i+8]) && isdigit((unsigned char)s[i+9])) {
            int y = (s[i]-'0')*1000 + (s[i+1]-'0')*100 + (s[i+2]-'0')*10 + (s[i+3]-'0');
            int m = (s[i+5]-'0')*10 + (s[i+6]-'0');
            int d = (s[i+8]-'0')*10 + (s[i+9]-'0');
            if (date_valid(y, m, d, now)) return (uint32_t)y * 10000u + (uint32_t)m * 100u + (uint32_t)d;
        }
    }
    for (size_t i = 0; i + 13 <= n; i++) {
        if (!isdigit((unsigned char)s[i]) || !isdigit((unsigned char)s[i+1]) ||
            !isdigit((unsigned char)s[i+2]) || !isdigit((unsigned char)s[i+3])) continue;
        if (!(s[i+4] == (char)0xE5 && s[i+5] == (char)0xB9 && s[i+6] == (char)0xB4)) continue;
        size_t j = i + 7;
        int m = 0, ml = 0;
        while (j < n && ml < 2 && isdigit((unsigned char)s[j])) { m = m*10 + (s[j]-'0'); j++; ml++; }
        if (ml < 1 || j + 3 > n) continue;
        if (!(s[j] == (char)0xE6 && s[j+1] == (char)0x9C && s[j+2] == (char)0x88)) continue;
        j += 3;
        int d = 0, dl = 0;
        while (j < n && dl < 2 && isdigit((unsigned char)s[j])) { d = d*10 + (s[j]-'0'); j++; dl++; }
        if (dl < 1 || j + 3 > n) continue;
        if (!(s[j] == (char)0xE6 && s[j+1] == (char)0x97 && s[j+2] == (char)0xA5)) continue;
        int y = (s[i]-'0')*1000 + (s[i+1]-'0')*100 + (s[i+2]-'0')*10 + (s[i+3]-'0');
        if (date_valid(y, m, d, now)) return (uint32_t)y * 10000u + (uint32_t)m * 100u + (uint32_t)d;
    }
    return 0;
}

/* 与模板里 tok() 同一套规则 */
/* 同一站点的页面，正文开头往往是一模一样的导航模板：IT之家那串
   「首页 IT圈 最会买 设置 日夜间 …」有六百多字节，雷峰是「您正在使用IE低版浏览器…」。
   截到 700 字节时，导航就把正文全挤掉了。统计每个 host 的公共前缀，
   写正文之前先剥掉，剩下的才是真内容。 */
typedef struct { char host[80]; unsigned char pre[400]; int plen; int n; } HPre;
static HPre g_hp[512];
static int g_nhp = 0;

static HPre *hp_get(const char *host, int create) {
    for (int i = 0; i < g_nhp; i++) if (!strcmp(g_hp[i].host, host)) return &g_hp[i];
    if (!create || g_nhp >= 512) return NULL;
    HPre *h = &g_hp[g_nhp++];
    memset(h, 0, sizeof(*h));
    snprintf(h->host, sizeof(h->host), "%s", host);
    return h;
}

/* 导航区跳过量：前 200 字节里分隔符够多、第一个中文句号又远在 150 字节之后，
   说明开头那坨是站点导航（IT之家「首页 IT圈 最会买…」、雷峰「您正在使用IE低版…」）。
   分隔符一定是换行不是空格——这几家站都用 \n 串。
   返回应该从第几个字节开始读正文。 */
static size_t nav_skip(const char *body, size_t len) {
    size_t scan = len < 1500 ? len : 1500;
    uint32_t head = (uint32_t)(scan < 200 ? scan : 200);
    int sp = 0;
    for (uint32_t z = 0; z < head; z++) {
        unsigned char c = (unsigned char)body[z];
        if (c == ' ' || c == '\n' || c == '\t' || c == 0xA0) sp++;
        else if (c == 0xE3 && z + 2 < head && (unsigned char)body[z + 1] == 0x80 &&
                 (unsigned char)body[z + 2] == 0x80) sp++;
    }
    if (sp < 6) return 0;
    for (size_t z = 0; z + 2 < scan; z++) {
        if ((unsigned char)body[z] == 0xE3 && (unsigned char)body[z + 1] == 0x80 &&
            (unsigned char)body[z + 2] == 0x82) {
            size_t pz = z + 3;
            if (pz >= 150 && pz < 1500) return pz;
            return 0;
        }
    }
    return 0;
}

/* 正文尾巴上的站点推广语：爱范儿每篇末尾挂"扫描小程序码，了解更多"，
   量子位挂"关注公众号"，截断到 700 字节时这些正好占了摘要最后两行。
   遇到就整句扔掉，别把推广语当正文索引进去。 */
/* 抓取时正文被硬截断，会留下半个汉字（比如 E4 B8 单独出现）。
   buf_jsonn 遇到这种字节就吐 \uFFFD，显示出来是 "换了个机器\uFFFD"。
   这里做一次完整的 UTF-8 校验：非法首字节丢掉，续字节不全的也丢掉。
   只清 EF BF BD 是不够的——真正的坏字节还没被替换成它。 */
static size_t utf8_sanitize(char *s, size_t len) {
    unsigned char *p = (unsigned char *)s;
    size_t o = 0, i = 0;
    while (i < len) {
        unsigned char c = p[i];
        int need;
        if (c < 0x80) need = 0;
        else if ((c & 0xE0) == 0xC0) need = 1;
        else if ((c & 0xF0) == 0xE0) need = 2;
        else if ((c & 0xF8) == 0xF0) need = 3;
        else { i++; continue; }
        if (i + (size_t)need >= len) break;
        int ok = 1;
        for (int k = 1; k <= need; k++) if ((p[i + k] & 0xC0) != 0x80) { ok = 0; break; }
        if (!ok) { i++; continue; }
        for (int k = 0; k <= need; k++) s[o++] = (char)p[i + k];
        i += (size_t)need + 1;
    }
    s[o] = 0;
    return o;
}

static size_t clean_junk(const char *in, char *out, size_t cap) {
    static const char *JUNK[] = {"扫描小程序码", "扫码关注", "关注公众号", "点击查看更多",
        "责任编辑", "原标题", "原文链接", "未经授权", "转载请注明", "长按识别",
        "免责声明", "更多精彩内容", "本文来自网络", NULL};
    size_t o = 0, i = 0, n = strlen(in);
    while (i < n && o + 8 < cap) {
        int hit = 0;
        for (int w = 0; JUNK[w]; w++) {
            size_t wl = strlen(JUNK[w]);
            if (i + wl <= n && memcmp(in + i, JUNK[w], wl) == 0) { hit = 1; break; }
        }
        if (hit) {
            /* 跳到这一句结束：中文句号（E3 80 82 / 81）、换行、英文句点都算 */
            while (i < n) {
                if (i + 2 < n && (unsigned char)in[i] == 0xE3 && (unsigned char)in[i + 1] == 0x80 &&
                    ((unsigned char)in[i + 2] == 0x82 || (unsigned char)in[i + 2] == 0x81)) { i += 3; break; }
                if (in[i] == '\n' || in[i] == '.') { i++; break; }
                i++;
            }
            continue;
        }
        out[o++] = in[i++];
    }
    out[o] = 0;
    return utf8_trim(out, o);
}

/* 列表页不是文章：量子位 1,200 多个"标签页"（/tag/哈工大、标题就是「哈工大 – 量子位」）、
   爱范儿的作者页和栏目页（/author/xxx、/category/aigc）、雷峰的首页。
   它们标题短、正文是文章摘要墙，混在搜索结果里又冒充真文章。
   URL 路径一眼就能认出来，按路径扔。 */
/* 注意：DocInfo.url 不是以 0 结尾的，它指向段缓冲区里的一段。
   3.45 直接 strstr(di.url, ...) 读穿了后面几千字节的邻居 URL，
   把雷峰 240 多篇正文（路径里没有 /tag/）也连坐删掉了。先拷成 C 串。 */
static int is_list_url(const char *url, uint32_t urllen) {
    static const char *PAT[] = {"/tag/", "/author/", "/category/", "/column/",
        "/list_", "/papers", "/notebooks", "/tutorials", "/datasets",
        "/topic/", "/topics/", "/search", "/page/", NULL};
    char ub[1024];
    uint32_t ul = urllen < sizeof(ub) - 1 ? urllen : (uint32_t)sizeof(ub) - 1;
    memcpy(ub, url, ul); ub[ul] = 0;
    url = ub;
    const char *p = strstr(url, "://");
    p = p ? strchr(p + 3, '/') : strchr(url, '/');
    if (!p) return 1;
    if (!strcmp(p, "/") || !p[1]) return 1;          /* 站点首页 */
    /* 爱范儿的正文是 /category/<栏目>/<hash>.html，雷峰的 /category/<栏目> 才是列表页 */
    size_t pl = strlen(p);
    if (pl > 5 && !strcmp(p + pl - 5, ".html") && strstr(p, "/category/")) return 0;
    for (int i = 0; PAT[i]; i++) if (strstr(p, PAT[i])) return 1;
    return 0;
}

static void index_text(MIdx *m, const char *s, size_t n, uint32_t doc) {
    size_t i = 0;
    char wbuf[64];
    int wl = 0;
    size_t cstart = 0;
    int cchars = 0;
#define FLUSH_W() do { if (wl >= 2) midx_add(m, wbuf, (size_t)wl, doc); wl = 0; } while (0)
#define FLUSH_C() do {                                                           \
        if (cchars >= 2) {                                                       \
            for (size_t k = cstart; k + 6 <= cstart + (size_t)cchars * 3; k += 3) \
                midx_add(m, s + k, 6, doc);                                      \
        } else if (cchars == 1) {                                                \
            midx_add(m, s + cstart, 3, doc);                                     \
        }                                                                        \
        cchars = 0;                                                              \
    } while (0)
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (is_cjk(c)) {
            FLUSH_W();
            /* 从 i+1 开始数后续字节：从 i 数的话 s[i] 本身不是 0x80，
               循环立刻停，i 只前进 1 字节，一个汉字会被当成三个字符——
               那样索引里只剩单字，二字组一个都建不出来。 */
            size_t cl = 1;
            while (i + cl < n && ((unsigned char)s[i + cl] & 0xC0) == 0x80) cl++;
            if (cchars == 0) cstart = i;
            cchars++;
            i += cl;
        } else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
            FLUSH_C();
            if (wl < (int)sizeof(wbuf) - 1) wbuf[wl++] = (char)(c | 0x20);
            i++;
        } else {
            FLUSH_C();
            FLUSH_W();
            i++;
        }
    }
    FLUSH_C();
    FLUSH_W();
#undef FLUSH_W
#undef FLUSH_C
}

typedef struct { uint32_t doc; uint64_t key; int flag; } MOrder;

static int cmp_order(const void *a, const void *b) {
    const MOrder *x = (const MOrder *)a, *y = (const MOrder *)b;
    if (x->key != y->key) return x->key > y->key ? -1 : 1;
    return 0;
}

int cmd_mini(const char *dbdir, int want, const char *outfile, int bodycap) {
    Db db;
    if (db_open(&db, dbdir) != 0) { fprintf(stderr, "bearweb: 索引不存在 %s\n", dbdir); return 1; }
    if (want <= 0) want = 60000;  /* 默认全收：两条通道加起来 3200 多篇 */
    if (want > 60000) want = 60000;
    if (bodycap <= 0) bodycap = 1500;
    if (bodycap < 300) bodycap = 300;
    if (bodycap > 8000) bodycap = 8000;

    /* 先按时间挑：离线版的价值是"最近的新闻随手可搜"，不是全库备份 */
    MOrder *ord = (MOrder *)xmalloc(sizeof(MOrder) * (size_t)(db.ndocs ? db.ndocs : 1));
    int no = 0;
    for (int s = 0; s < db.nseg; s++) {
        Seg *sg = &db.segs[s];
        for (uint32_t i = 0; i < sg->ndocs; i++) {
            DocInfo di;
            doc_get(sg, i, &di);
            if (!di.url || !di.body || di.bodylen < 200) continue;
            if (!di.titlelen) continue;
            if (is_list_url(di.url, di.urllen)) continue;
            /* 雷峰首页的标题「雷峰网_读懂智能&未来」不是哪篇文章（title 同样没 0 结尾） */
            {
                char t0[256]; uint32_t t0l = di.titlelen < 255 ? di.titlelen : 255;
                memcpy(t0, di.title, t0l); t0[t0l] = 0;
                if (strstr(t0, "_读懂智能")) continue;
            }
            {
                char hh[80] = "";
                url_host_of_len(di.url, di.urllen, hh, sizeof(hh));
                HPre *hp2 = hp_get(hh, 1);
                if (hp2) {
                    int capx = di.bodylen < 400 ? (int)di.bodylen : 400;
                    if (hp2->n == 0) { memcpy(hp2->pre, di.body, (size_t)capx); hp2->plen = capx; }
                    else {
                        int k2 = 0;
                        while (k2 < hp2->plen && k2 < capx && hp2->pre[k2] == (unsigned char)di.body[k2]) k2++;
                        hp2->plen = k2;
                    }
                    hp2->n++;
                }
            }
            /* 离线版给中文用户看，正文里中文占比太低的一律不要：
               HyperAI / OpenAI 这类页正文是"Skip to main content Research Products…"
               一整页英文导航，占着位置还搜不出东西。 */
            /* 判断都从导航之后开始：不然"最会买 日夜间 投稿"这些导航词
               也被当成正文参与统计，中文占比和主题词命中全是假的 */
            size_t nb = nav_skip(di.body, di.bodylen);
            const char *bodyp = di.body + nb;
            size_t bodyl = di.bodylen - nb;
            {
                uint32_t cap2 = bodyl < 3000 ? (uint32_t)bodyl : 3000;
                uint32_t cn2 = 0;
                for (uint32_t z = 0; z + 2 < cap2; z++)
                    if ((unsigned char)bodyp[z] >= 0xE4 && (unsigned char)bodyp[z] <= 0xE9) cn2 += 3;
                if ((uint64_t)cn2 * 100 < (uint64_t)cap2 * 25) continue;
            }
            int is_title_ai = 0;
            /* 只要 AI 相关内容：IT之家是综合科技站，最新 200 条里一半是手机发布会，
               全被它占满，离线库就变成"IT之家精读版"了。判定=标题命中 1 个主题词，
               或正文前 2000 字节命中 2 个。 */
            {
                static const char *KW[] = {"大模型","多模态","智能体","人工智能","机器学习",
                    "深度学习","神经网络","Transformer","transformer","LLM","大语言模型","GPT",
                    "扩散模型","diffusion","微调","对齐","算力","具身智能","RAG",
                    "向量数据库","embedding","prompt","提示词","幻觉","蒸馏","上下文窗口",
                    "Agent","agent","OpenAI","DeepSeek","Claude","Gemini","Llama","Qwen",
                    "Stable Diffusion","智谱","通义","文心","Kimi","语音识别","计算机视觉",
                    "生成式","模型训练","推理模型","开源模型",
                    /* 3.25 补的一批：只有"大模型/多模态"这类叫法，很多标题
                       写的是产品名（"豆包上线…""通义千问…"），全被漏掉 */
                    "豆包","元宝","通义","文心","智谱","MiniMax","月之暗面","阶跃",
                    "商汤","旷视","寒武纪","摩尔线程","燧原","LoRA","MoE","token",
                    "智能驾驶","智驾","机器视觉","多智能体","思维链",NULL};;;
                char tb2[512]; int tl2 = 0;
                for (int z = 0; z < (int)di.titlelen && tl2 < 500; z++) tb2[tl2++] = di.title[z];
                tb2[tl2] = 0;
                int hit_t = 0, hit_b = 0, ai_only = 0, hit_t_strong = 0;
                /* 标题里的独立 "AI" 也算命中。KW 表里只有"人工智能""大模型"
                   这类叫法，而周刊和博客最常用的写法就是"中国 AI 大厂访问记"。
                   但 "AI" 只有两个字母，直接用 strstr 会把 CHAIN / SAID / MAIL
                   全算上，所以要求前后都不是字母。 */
                {
                    char *q = tb2;
                    while ((q = strstr(q, "AI")) != NULL) {
                        int pre  = (q == tb2) ? ' ' : (unsigned char)q[-1];
                        int post = (unsigned char)q[2];
                        int ap = (pre >= 'A' && pre <= 'Z') || (pre >= 'a' && pre <= 'z');
                        int ao = (post >= 'A' && post <= 'Z') || (post >= 'a' && post <= 'z');
                        if (!ap && !ao) { hit_t++; ai_only = 1; break; }
                        q += 2;
                    }
                }
                uint32_t cap3 = bodyl < 2000 ? (uint32_t)bodyl : 2000;
                for (int w = 0; KW[w]; w++) {
                    if (strstr(tb2, KW[w])) { hit_t++; hit_t_strong++; }
                    char tmp[64]; size_t wl = strlen(KW[w]);
                    if (wl >= sizeof(tmp)) wl = sizeof(tmp) - 1;
                    memcpy(tmp, KW[w], wl); tmp[wl] = 0;
                    if (memmem(bodyp, cap3, tmp, wl)) hit_b++;
                }
                /* 两条通道：标题命中 1 个主题词（主），或者标题看不出但正文
                   前 2000 字节命中 4 个以上（次）。只放宽到"正文 2 个"时，
                   「英伟达 Shield TV」这类消费电子评测会混进来。 */
                /* 光靠标题里那两个字母 "AI" 进来的，正文得真有料：
                   "融云-融合 AI 的 IM 即时通讯"这类产品页标题也带 AI，
                   但正文一个主题词都没有，进来只会顶掉真文章。 */
                if (ai_only && !hit_t_strong && hit_b < 2) continue;
                if (!hit_t && hit_b < 4) continue;
                is_title_ai = hit_t;
                /* 合集标题（雷峰网把一天 3 条新闻塞进一个标题里）不要 */
                if (tl2 > 50) {
                    /* 全角"｜"是 EF BD 9C，不是 ASCII '|'，漏过这个就白写了 */
                    int sep = 0;
                    for (int z = 0; z < tl2; z++) {
                        if (tb2[z] == '|' || tb2[z] == ';') sep++;
                        if (z + 2 < tl2 && (unsigned char)tb2[z] == 0xEF &&
                            ((unsigned char)tb2[z+1] == 0xBD && (unsigned char)tb2[z+2] == 0x9C))
                            sep++;                                  /* ｜ */
                        if (z + 2 < tl2 && (unsigned char)tb2[z] == 0xEF &&
                            ((unsigned char)tb2[z+1] == 0xBC && (unsigned char)tb2[z+2] == 0x9B))
                            sep++;                                  /* ； */
                    }
                    if (sep >= 2) continue;
                }
            }
            /* 未来日期（hyper.ai 的活动页抓的是举办日期）当没有日期，改用抓取时间 */
            uint32_t dnow = 0;
            {
                time_t t = time(NULL);
                struct tm tm2;
                localtime_r(&t, &tm2);
                dnow = (uint32_t)((tm2.tm_year + 1900) * 10000 + (tm2.tm_mon + 1) * 100 + tm2.tm_mday);
            }
            /* 栏目页过滤：钛媒体这种"前沿直播-钛媒体官方网站"是栏目不是文章 */
            if (di.titlelen < 200) {
                char tb[256];
                memcpy(tb, di.title, di.titlelen);
                tb[di.titlelen] = 0;
                if (strstr(tb, "官方网站") || strstr(tb, "首页") || strstr(tb, "栏目")) continue;
            }
            /* 未来 100 天以上的日期只有两种来源：活动预告页（"2028-08-30 融云"）
               和脏数据。新闻不会提前两年发布，整篇丢掉。dnow+10000 在 YYYYMMDD
               上进位不影响判断精度，够用。 */
            if (di.date && di.date > dnow + 3000) continue;
            uint32_t udate = raw_date_valid(di.date, dnow) ? di.date : 0;
            uint64_t key = udate ? ((uint64_t)udate * 1000000ULL) : (di.fetched / 1000ULL);
            ord[no].doc = sg->base + i;
            ord[no].key = key;
            /* flag=0 标题就写着 AI（进"最新"列表好看），
               flag=1 只有正文相关（只在搜索里出现，别去污染首页） */
            ord[no].flag = is_title_ai ? 0 : 1;
            no++;
        }
    }
    qsort(ord, (size_t)no, sizeof(MOrder), cmp_order);
    int take = no < want ? no : want;

    /* 按选定顺序重排：DOC[] 的下标就是这里的序号 */
    MIdx m, mt;
    midx_init(&m);
    midx_init(&mt);
    Buf docs;
    buf_init(&docs);
    buf_str(&docs, "{\"d\":[");
    uint32_t dnow = 0;
    {
        time_t t = time(NULL);
        struct tm tmv;
        localtime_r(&t, &tmv);
        dnow = (uint32_t)((tmv.tm_year + 1900) * 10000 + (tmv.tm_mon + 1) * 100 + tmv.tm_mday);
    }
    uint32_t emitted = 0;
    for (int k = 0; k < take; k++) {
        uint32_t gdoc = ord[k].doc;
        int s = 0;
        while (s + 1 < db.nseg && db.segs[s + 1].base <= gdoc) s++;
        DocInfo di;
        doc_get(&db.segs[s], gdoc - db.segs[s].base, &di);
        char title[256], url[1024], site[128], date[16] = "";
        uint32_t udate = raw_date_valid(di.date, dnow) ? di.date : 0;   /* 收集阶段已确认未来/非法日期不在 ord 里 */
        /* 先把标题/URL 拷成 C 串。di.url / di.title 指向段缓冲区，没有 0 结尾，
           直接对它们 strstr 会读穿到下一条文档（3.45 栽过一次）。 */
        size_t tl = di.titlelen < sizeof(title) - 1 ? di.titlelen : sizeof(title) - 1;
        tl = utf8_trim(di.title, tl);      /* 别切半个字 */
        memcpy(title, di.title, tl);
        title[tl] = 0;
        size_t ul = di.urllen < sizeof(url) - 1 ? di.urllen : sizeof(url) - 1;
        memcpy(url, di.url, ul);
        url[ul] = 0;
        /* 博客/周刊归档页不给日期（阮一峰页面头部模板日期是建站那年 2016-07-04），
           URL 里其实写着 /blog/2026/06/weekly-issue-399.html。
           量子位 /2026/12/517388.html 只有年月，页面里 <span class="date">2026-12-15</span>
           才是真日期——之前不管三七二十一用 URL 覆盖成 12-01，整站 3,830 篇全堆在每月 1 号，
           "按时间排"和"近 30 天"全跟着失准。所以：年月完整用 URL；只有年月时，
           页面日期正好在同月就信页面，不同月（阮一峰那种）才退成当月 1 日。 */
        {
            const char *q = url;
            while ((q = strstr(q, "/20")) != NULL) {
                size_t qlen = strlen(q);
                if (qlen > 7 && isdigit((unsigned char)q[3]) && isdigit((unsigned char)q[4]) &&
                    q[5] == '/' && isdigit((unsigned char)q[6]) && isdigit((unsigned char)q[7])) {
                    int yy = 2000 + (q[3] - '0') * 10 + (q[4] - '0');
                    int mm = (q[6] - '0') * 10 + (q[7] - '0');
                    if (yy >= 2010 && yy <= 2030 && mm >= 1 && mm <= 12) {
                        int dd = 0;
                        int day_sep = 0;
                        if (qlen > 10 && (q[8] == '/' || q[8] == '-') &&
                            isdigit((unsigned char)q[9]) && isdigit((unsigned char)q[10])) {
                            int next = qlen > 11 ? (unsigned char)q[11] : 0;
                            day_sep = next == '/' || next == '-' ||
                                      (next && !isdigit((unsigned char)next));
                        }
                        if (day_sep) dd = (q[9] - '0') * 10 + (q[10] - '0');
                        if (date_valid(yy, mm, dd, dnow)) {
                            udate = (uint32_t)yy * 10000u + (uint32_t)mm * 100u + (uint32_t)dd;
                        } else {
                            int same = raw_date_valid(di.date, dnow) &&
                                       (int)(di.date / 10000u) == yy &&
                                       (int)((di.date / 100u) % 100u) == mm;
                            if (!same) udate = (uint32_t)yy * 10000u + (uint32_t)mm * 100u + 1u;
                        }
                    }
                    break;
                }
                q += 3;
            }
        }
        if (!udate) udate = body_date(di.body, di.bodylen, dnow);
        site[0] = 0;
        url_host_of_len(di.url, di.urllen, site, sizeof(site));
        if (udate) snprintf(date, sizeof(date), "%04u-%02u-%02u", udate / 10000, (udate / 100) % 100, udate % 100);
        /* 正文默认截 1200 字节：新闻主体基本都在里面，再多手机打开就吃力了 */
        size_t boff = nav_skip(di.body, di.bodylen);
        if (boff >= di.bodylen) boff = 0;
        size_t avail = di.bodylen - boff;
        size_t bl = avail < (uint32_t)bodycap ? avail : (size_t)bodycap;
        bl = utf8_trim(di.body + boff, bl);
        char *rawb = (char *)xmalloc(bl + 1);
        memcpy(rawb, di.body + boff, bl);
        rawb[bl] = 0;
        char *body = (char *)xmalloc(bl + 1);
        size_t bl2 = clean_junk(rawb, body, bl + 1);
        free(rawb);
        if (bl2 < 80) { free(body); continue; }   /* 洗完只剩推广语，这篇没内容 */
        bl = utf8_sanitize(body, bl2);
        /* 正文开头经常是"站点 slogan + 栏目名 + 标题再重复一遍"：
           爱范儿那篇就是「做你的明日生活指南 知晓云 制糖工厂 干翻 ChatGPT，市值超苹果…」。
           标题既然在开头重复了，就从句子里真正开始的地方算起。 */
        if (bl > 120 && tl >= 8) {
            size_t scan = bl < 500 ? bl : 500;
            /* 标题尾巴是站名（"干翻 ChatGPT… | 爱范儿"），正文里那段没有，
               拿它去匹配永远对不上。切掉最后一个竖线之后再比。 */
            size_t tcut = tl;
            for (size_t z = 0; z < tl; z++) if (title[z] == '|') tcut = z;
            size_t probe = tcut < 60 ? tcut : 60;
            if (probe < 8) probe = tl < 60 ? tl : 60;
            char *hp = (char *)memmem(body, scan, title, probe);
            if (hp && (size_t)(hp - body) >= 4 && (size_t)(hp - body) < 400) {
                size_t skip = (size_t)(hp - body);
                memmove(body, body + skip, bl - skip);
                bl -= skip;
                body[bl] = 0;
            }
        }

        buf_str(&docs, emitted ? ",[" : "[");
        buf_json(&docs, title);
        buf_str(&docs, ",");
        buf_json(&docs, url);
        buf_str(&docs, ",");
        buf_json(&docs, site);
        buf_str(&docs, ",");
        buf_json(&docs, date);
        buf_str(&docs, ",");
        buf_jsonn(&docs, body, bl);
        buf_printf(&docs, ",%u]", ord[k].flag);

        index_text(&m, title, tl, emitted);
        index_text(&mt, title, tl, emitted);
        /* 索引扫 1500 字节，页面只存 700：搜索时"这篇到底提到没提到"比
           "摘要能显示多少"重要得多，而索引只存词条不存原文，代价小得多。 */
        {
            size_t ilen = avail < 1200 ? avail : 1200;
            index_text(&m, di.body + boff, ilen, emitted);
        }
        emitted++;
        free(body);
        if ((k + 1) % 200 == 0) fprintf(stderr, "  %d/%d\n", k + 1, take);
    }
    buf_str(&docs, "],\"x\":{");
    int nterm = 0, nterm_ti = 0;
    for (size_t i = 0; i < m.cap; i++) {
        MEnt *e = &m.e[i];
        if (!e->k || e->p.n < 1) continue;
        if (nterm++) buf_str(&docs, ",");
        buf_json(&docs, e->k);
        buf_str(&docs, ":\"");
        for (int j = 0; j < e->p.n; j++) buf_printf(&docs, j ? ",%u" : "%u", e->p.v[j]);
        buf_str(&docs, "\"");
    }
    buf_str(&docs, "},\"t\":{");
    for (size_t i = 0; i < mt.cap; i++) {
        MEnt *e = &mt.e[i];
        if (!e->k || e->p.n < 1) continue;
        if (nterm_ti++) buf_str(&docs, ",");
        buf_json(&docs, e->k);
        buf_str(&docs, ":\"");
        for (int j = 0; j < e->p.n; j++) buf_printf(&docs, j ? ",%u" : "%u", e->p.v[j]);
        buf_str(&docs, "\"");
    }
    buf_str(&docs, "},\"g\":\"");
    {
        time_t now = time(NULL);
        struct tm tmv;
        localtime_r(&now, &tmv);
        buf_printf(&docs, "%04d-%02d-%02d", tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
    }
    buf_str(&docs, "\"}");

    /* 13MB 的 JSON 直接塞进 HTML，手机浏览器光解析就要两秒多。zlib 压一遍
       （本来就在链接里），base64 之后只有三分之一，浏览器用
       DecompressionStream 解，解析时间降到几十毫秒。 */
    size_t clen = compressBound(docs.len);
    unsigned char *cz = (unsigned char *)xmalloc(clen);
    if (compress2(cz, &clen, (const unsigned char *)docs.p, docs.len, 9) != Z_OK) {
        fprintf(stderr, "bearweb: 压缩失败\n");
        buf_free(&docs); free(cz); midx_free(&m); midx_free(&mt); free(ord); db_close(&db); return 1;
    }
    size_t b64cap = ((clen + 2) / 3) * 4 + 4;
    char *b64 = (char *)xmalloc(b64cap);
    {
        static const char *TB = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        size_t o = 0, i = 0;
        while (i + 2 < clen) {
            b64[o++] = TB[cz[i] >> 2];
            b64[o++] = TB[((cz[i] & 3) << 4) | (cz[i + 1] >> 4)];
            b64[o++] = TB[((cz[i + 1] & 15) << 2) | (cz[i + 2] >> 6)];
            b64[o++] = TB[cz[i + 2] & 63];
            i += 3;
        }
        if (i < clen) {
            b64[o++] = TB[cz[i] >> 2];
            if (i + 1 < clen) {
                b64[o++] = TB[((cz[i] & 3) << 4) | (cz[i + 1] >> 4)];
                b64[o++] = TB[(cz[i + 1] & 15) << 2];
                b64[o++] = '=';
            } else {
                b64[o++] = TB[(cz[i] & 3) << 4];
                b64[o++] = '=';
                b64[o++] = '=';
            }
        }
        b64[o] = 0;
    }
    free(cz);

    /* 模板里的 __DATA__ 换成上面的数据 */
    const char *tpl = (const char *)MINI_HTML_DATA;
    size_t tlen = MINI_HTML_LEN;
    const char *mark = strstr(tpl, "__DATA__");
    if (!mark) { fprintf(stderr, "bearweb: 模板里找不到 __DATA__ 占位\n"); buf_free(&docs); free(b64); midx_free(&m); midx_free(&mt); free(ord); db_close(&db); return 1; }
    size_t off = (size_t)(mark - tpl);

    FILE *f = fopen(outfile, "wb");
    if (!f) { fprintf(stderr, "bearweb: 写不了 %s\n", outfile); buf_free(&docs); free(b64); midx_free(&m); midx_free(&mt); free(ord); db_close(&db); return 1; }
    size_t b64len = strlen(b64);
    fwrite(tpl, 1, off, f);
    fwrite(b64, 1, b64len, f);
    fwrite(mark + 8, 1, tlen - off - 8, f);
    long total = (long)(off + b64len + (tlen - off - 8));
    fclose(f);

    printf("离线版已生成：%s\n  文档 %u 篇 · 正文词条 %d 个 · 标题词条 %d 个 · 文件 %.1f MB\n",
           outfile, emitted, nterm, nterm_ti, (double)total / 1048576.0);
    free(b64);
    buf_free(&docs);
    midx_free(&m);
    midx_free(&mt);
    free(ord);
    db_close(&db);
    return 0;
}