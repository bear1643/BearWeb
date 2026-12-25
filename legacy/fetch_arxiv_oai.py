#!/usr/bin/env python3
"""用 arXiv 的 OAI-PMH 接口抓 AI 分类论文（标题+摘要），输出 BearWeb 导入用 TSV。
OAI 每页 1300 条左右，比 REST API 稳（不会 429）；单页 ~3 分钟，所以按页数控制。
用法: fetch_arxiv_oai.py out.tsv [每类页数]"""
import sys, re, time, os, html, urllib.request

OUT = sys.argv[1] if len(sys.argv) > 1 else 'arxiv-oai.tsv'
PAGES = int(sys.argv[2]) if len(sys.argv) > 2 else 1
SETS = ['cs:cs:AI', 'cs:cs:LG', 'cs:cs:CL', 'cs:cs:CV', 'cs:cs:MA', 'cs:cs:NE', 'stat:stat:ML']
UA = {'User-Agent': 'BearWeb/1.4 offline index (polite; 1 req/10s)'}

def fetch(url):
    req = urllib.request.Request(url, headers=UA)
    with urllib.request.urlopen(req, timeout=300) as r:
        return r.read().decode('utf-8', 'replace')

def write_records(xml, f):
    n = 0
    for rec in re.findall(r'<record>(.*?)</record>', xml, re.S):
        title = re.search(r'<dc:title>(.*?)</dc:title>', rec, re.S)
        desc = re.search(r'<dc:description>(.*?)</dc:description>', rec, re.S)
        date = re.search(r'<dc:date>(.*?)</dc:date>', rec, re.S)
        ids = re.findall(r'<dc:identifier>(.*?)</dc:identifier>', rec, re.S)
        abst = ''
        idu = ''
        for x in ids:
            x = html.unescape(x.strip())
            if 'arxiv.org/abs/' in x:
                idu = x
        if not (title and date and idu):
            continue
        if desc:
            # 第一条 description 通常是摘要，最后一条是 "Produced by arXivLaTeX"
            for cand in re.findall(r'<dc:description>(.*?)</dc:description>', rec, re.S):
                c = html.unescape(re.sub(r'<[^>]+>', ' ', cand))
                c = re.sub(r'\s+', ' ', c).strip()
                if len(c) > len(abst):
                    abst = c
        t = html.unescape(re.sub(r'<[^>]+>', ' ', title.group(1)))
        t = re.sub(r'\s+', ' ', t).strip().replace('\t', ' ')
        ds = html.unescape(date.group(1).strip())[:10].replace('-', '')
        if len(ds) != 8:
            continue
        f.write('%s\t%s\t%s\t%s\n' % (idu, ds, t, abst.replace('\t', ' ')))
        n += 1
    return n

total = 0
with open(OUT, 'a', encoding='utf-8') as f:
    for st in SETS:
        url = 'https://oaipmh.arxiv.org/oai?verb=ListRecords&metadataPrefix=oai_dc&set=' + st.replace(':', '%3A')
        for page in range(PAGES):
            t0 = time.time()
            try:
                xml = fetch(url)
            except Exception as e:
                print('!!', st, page, e, file=sys.stderr)
                time.sleep(15)
                continue
            got = write_records(xml, f)
            total += got
            print('%s p%d +%d (%.0fs) total=%d' % (st, page, got, time.time() - t0, total),
                  file=sys.stderr, flush=True)
            tok = re.search(r'<resumptionToken[^>]*>([^<]*)<', xml)
            if not tok or not tok.group(1).strip():
                break
            url = 'https://oaipmh.arxiv.org/oai?verb=ListRecords&resumptionToken=' + tok.group(1).strip()
            time.sleep(8)
print('done', total, file=sys.stderr)
