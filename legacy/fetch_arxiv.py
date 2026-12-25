#!/usr/bin/env python3
"""从 arXiv API 抓 AI 相关分类的标题+摘要，输出 BearWeb 导入用的 TSV。
用法: fetch_arxiv.py out.tsv [每类条数]"""
import sys, time, urllib.request, urllib.parse, re
import xml.etree.ElementTree as ET

OUT = sys.argv[1] if len(sys.argv) > 1 else 'arxiv.tsv'
PER = int(sys.argv[2]) if len(sys.argv) > 2 else 900
CATS = ['cs.AI', 'cs.LG', 'cs.CL', 'cs.CV', 'cs.MA', 'cs.NE', 'stat.ML']
NS = {'a': 'http://www.w3.org/2005/Atom'}
UA = {'User-Agent': 'BearWeb/1.4 (offline index builder)'}

def clean(s):
    s = re.sub(r'\s+', ' ', s or '').strip()
    return s.replace('\t', ' ')

n = 0
with open(OUT, 'w', encoding='utf-8') as f:
    for cat in CATS:
        got, start = 0, 0
        while got < PER:
            page = min(100, PER - got)
            q = urllib.parse.urlencode({
                'search_query': 'cat:%s' % cat, 'start': start,
                'max_results': page, 'sortBy': 'submittedDate', 'sortOrder': 'descending'})
            url = 'https://export.arxiv.org/api/query?' + q
            data = None
            for attempt in range(4):
                try:
                    with urllib.request.urlopen(urllib.request.Request(url, headers=UA), timeout=45) as r:
                        data = r.read()
                    break
                except Exception as e:
                    print('!!', cat, start, 'try', attempt, e, file=sys.stderr)
                    time.sleep(20 * (attempt + 1))
            if data is None:
                break
            root = ET.fromstring(data)
            ents = root.findall('a:entry', NS)
            if not ents:
                break
            for e in ents:
                aid = e.findtext('a:id', '', NS).strip()
                title = clean(e.findtext('a:title', '', NS))
                summ = clean(e.findtext('a:summary', '', NS))
                pub = e.findtext('a:published', '', NS)[:10].replace('-', '')
                if not aid or not title or not pub:
                    continue
                f.write('%s\t%s\t%s\t%s\n' % (aid, pub, title, summ))
                got += 1; n += 1
            start += len(ents)
            print('%s %d/%d total=%d' % (cat, got, PER, n), file=sys.stderr)
            time.sleep(12)
print('done', n, file=sys.stderr)
