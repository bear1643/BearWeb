#!/bin/sh
# 每天一次：把各站首页过一遍（--force 让种子无条件入队，链接照抓），
# 再重新生成离线单文件。跟 bearweb-daily.sh 的区别是不碰 sitemap、
# 不重启服务，纯给离线版刷新鲜度。
set -e
cd "$(dirname "$0")"
DB=${BW_DB:-$HOME/.bearweb-ai}
OUT=${BW_OUT:-../bearweb-offline.html}

SITES="https://www.qbitai.com/
https://www.ifanr.com/
https://www.leiphone.com/category/ai
https://www.ithome.com/
https://www.infoq.cn/
https://www.pingwest.com/
https://www.thepaper.cn/channel_119908
https://www.ruanyifeng.com/blog/"

for u in $SITES; do
  printf '%-46s ' "$u"
  timeout 70 ./bearweb crawl --db "$DB" --force --no-resume --max 60 --depth 1 --topic ai "$u" 2>&1 | tail -1
done

echo "== 重建站点索引"
./bearweb siteidx --db "$DB"

echo "== 重新生成离线版"
# 3.82 起离线版正文上限是 1500 字；这里写死 700 会把刚提升的召回悄悄退回旧版
./bearweb mini --db "$DB" --body "${BW_BODY:-1500}" -o "$OUT"
