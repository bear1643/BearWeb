#!/bin/sh
# 批量翻目录页：sh bearweb-pages.sh <site> <from> <to> [db]
# 站点模板：qbitai / ifanr / leiphone
site="$1"; from="$2"; to="$3"; db="${4:-$HOME/.bearweb-ai}"
case "$site" in
  qbitai)   tpl="https://www.qbitai.com/page/%d" ;;
  ifanr)    tpl="https://www.ifanr.com/page/%d" ;;
  leiphone) tpl="https://www.leiphone.com/category/ai/page/%d" ;;
  *) echo "未知站点：$site（可用 qbitai/ifanr/leiphone）"; exit 1 ;;
esac
n=$from
while [ "$n" -le "$to" ]; do
  u=$(printf "$tpl" "$n")
  out=$(timeout 70 ./bearweb crawl --db "$db" --force --no-resume --max 45 --depth 1 --topic ai "$u" 2>&1 | tail -1)
  echo "$site p$n: $out"
  n=$((n+1))
done
