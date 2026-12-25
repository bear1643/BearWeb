#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""BearWeb Live —— 不依赖本地索引的实时检索

直接并发拉取各站的 RSS/Atom，当场匹配关键词、当场排名、当场出结果。
适合"现在有什么新消息"这种时效性问题；覆盖范围就是这些源此刻推出来的内容。

用法:
    python3 live.py 苹果
    python3 live.py "大模型 推理" -n 20
    python3 live.py 苹果 --fetch 5        # 再抓正文补真实摘要（慢 1-2 秒）
    python3 live.py 苹果 --json
"""
import sys, os, re, time, json, html, argparse, socket
import concurrent.futures as cf
import urllib.request, urllib.error
import gzip, io

UA = "Mozilla/5.0 (compatible; BearWeb-Live/1.0; +local)"

FEEDS = [
    ("量子位",   "https://www.qbitai.com/feed"),
    ("爱范儿",   "https://www.ifanr.com/feed"),
    ("IT之家",   "https://www.ithome.com/rss/"),
    ("雷峰网",   "https://www.leiphone.com/feed"),
    ("钛媒体",   "https://www.tmtpost.com/rss"),
    ("Solidot", "https://www.solidot.org/index.rss"),
]

def fetch(url, timeout=8):
    req = urllib.request.Request(url, headers={
        "User-Agent": UA,
        "Accept": "text/html,application/xml,application/rss+xml,*/*",
        "Accept-Language": "zh-CN,zh;q=0.9",
        "Accept-Encoding": "gzip",
    })
    with urllib.request.urlopen(req, timeout=timeout) as r:
        data = r.read()
        if r.headers.get("Content-Encoding") == "gzip":
            data = gzip.GzipFile(fileobj=io.BytesIO(data)).read()
        return data

def strip_tags(s):
    s = re.sub(r"<[^>]+>", " ", s or "")
    s = html.unescape(s)
    return re.sub(r"\s+", " ", s).strip()

def parse_feed(raw):
    """RSS 2.0 / Atom 都走这条：不引第三方库，正则够用"""
    txt = raw.decode("utf-8", "replace")
    items = []
    for m in re.finditer(r"<(item|entry)\b[^>]*>(.*?)</\1>", txt, re.S):
        body = m.group(2)
        def pick(*tags):
            for t in tags:
                mm = re.search(r"<%s\b[^>]*>(.*?)</%s>" % (t, t), body, re.S)
                if mm:
                    v = mm.group(1)
                    v = re.sub(r"^<!\[CDATA\[(.*?)\]\]>$", r"\1", v.strip(), flags=re.S)
                    return v
            return ""
        title = strip_tags(pick("title"))
        link = strip_tags(pick("link"))
        if not link:
            mm = re.search(r'<link[^>]+href="([^"]+)"', body)
            link = mm.group(1) if mm else ""
        desc = strip_tags(pick("description", "summary", "content:encoded", "content"))
        date = strip_tags(pick("pubDate", "published", "updated", "dc:date"))
        if title:
            items.append({"title": title, "url": link, "desc": desc, "date": date})
    return items

TOK = re.compile(r"[a-z0-9_+#.]+|[\u4e00-\u9fff]+", re.I)

def tokens(q):
    out = []
    for t in q.split():
        for m in TOK.finditer(t):
            s = m.group(0)
            if re.fullmatch(r"[\u4e00-\u9fff]+", s) and len(s) > 1:
                # 中文按二元组切，和索引侧一致（大模型 → 大模/模型）
                out.extend([s[i:i+2] for i in range(len(s) - 1)])
            else:
                out.append(s.lower())
    return out

def clean_date(s):
    if not s:
        return ""
    m = re.search(r"(\d{4})-(\d{2})-(\d{2})", s)
    if m:
        return m.group(0)
    m = re.search(r"(\d{1,2})\s+(\w{3})\s+(\d{4})", s)
    if m:
        mon = ["Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"]
        if m.group(2) in mon:
            return "%s-%02d-%02d" % (m.group(3), mon.index(m.group(2)) + 1, int(m.group(1)))
    return s[:10]

def snippet(text, toks, width=140):
    low = text.lower()
    pos = -1
    for t in toks:
        p = low.find(t)
        if p >= 0 and (pos < 0 or p < pos):
            pos = p
    if pos < 0:
        return text[:width] + ("…" if len(text) > width else "")
    s = max(0, pos - 40)
    seg = text[s:s + width]
    return ("…" if s else "") + seg + ("…" if s + width < len(text) else "")

def search(query, limit=10, fetch_n=0, workers=8, timeout=8):
    t0 = time.time()
    toks = tokens(query)
    if not toks:
        return {"q": query, "hits": [], "ms": 0, "sources": 0, "docs": 0}

    items, stat = [], []
    with cf.ThreadPoolExecutor(max_workers=workers) as ex:
        futs = {ex.submit(fetch, url, timeout): (name, url) for name, url in FEEDS}
        for f in cf.as_completed(futs):
            name, url = futs[f]
            try:
                raw = f.result()
                its = parse_feed(raw)
                for it in its:
                    it["site"] = name
                items.extend(its)
                stat.append((name, len(its), "ok"))
            except Exception as e:
                stat.append((name, 0, type(e).__name__))
    t_feeds = time.time() - t0

    scored = []
    for it in items:
        low_t = it["title"].lower()
        low_d = it["desc"].lower()
        hit_t = sum(1 for t in toks if t in low_t)
        hit_d = sum(1 for t in toks if t in low_d)
        if hit_t == 0 and hit_d == 0:
            continue
        # 标题全命中优先，其次标题部分命中，最后才是只有正文提到
        s = hit_t * 10 + (3 if hit_t == len(toks) else 0) + min(hit_d, 4)
        d = clean_date(it["date"])
        if d[:4].isdigit():
            s += max(0, int(d[:4]) - 2020) * 0.6   # 新一点的文章稍抬
        it["score"] = s
        it["date"] = d
        it["snippet"] = snippet(it["desc"] or it["title"], toks)
        scored.append(it)

    scored.sort(key=lambda x: -x["score"])
    seen, uniq = set(), []
    for it in scored:
        k = it["url"].rstrip("/")
        if k in seen:
            continue
        seen.add(k)
        uniq.append(it)
    hits = uniq[:limit]

    if fetch_n and hits:
        # 抓正文只为把摘要换成真内容（可选，默认不开）
        def enrich(it):
            try:
                page = fetch(it["url"], timeout=6).decode("utf-8", "replace")
                page = re.sub(r"(?is)<(script|style|noscript|head)\b.*?</\1>", " ", page)
                paras = re.findall(r"(?is)<p\b[^>]*>(.*?)</p>", page)
                text = " ".join(strip_tags(x) for x in paras)
                if len(text) < 80:
                    text = strip_tags(page)
                return snippet(text, toks, 160) or it["snippet"]
            except Exception:
                return it["snippet"]
        with cf.ThreadPoolExecutor(max_workers=min(8, fetch_n)) as ex:
            for it, sn in zip(hits[:fetch_n], ex.map(enrich, hits[:fetch_n])):
                it["snippet"] = sn

    return {"q": query, "hits": hits, "ms": int((time.time() - t0) * 1000),
            "feed_ms": int(t_feeds * 1000), "sources": len(FEEDS), "docs": len(items),
            "stat": stat, "matched": len(uniq)}

def main():
    ap = argparse.ArgumentParser(add_help=True)
    ap.add_argument("query", nargs="+")
    ap.add_argument("-n", "--num", type=int, default=10)
    ap.add_argument("--fetch", type=int, default=0)
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args()
    q = " ".join(a.query)
    r = search(q, a.num, a.fetch)

    if a.json:
        print(json.dumps(r, ensure_ascii=False, indent=1))
        return
    print("「%s」实时检索：%d 条（拉取 %d 个源 / %d 条最新内容，用时 %d ms，其中抓源 %d ms）\n"
          % (q, r["matched"], r["sources"], r["docs"], r["ms"], r["feed_ms"]))
    for i, h in enumerate(r["hits"], 1):
        print("%2d. %s" % (i, h["title"]))
        print("    %s  %s" % (h["site"], h["date"]))
        print("    %s" % h["url"])
        if h["snippet"]:
            print("    %s" % h["snippet"])
        print()

if __name__ == "__main__":
    socket.setdefaulttimeout(10)
    main()