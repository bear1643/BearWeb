#!/bin/sh
# 每天补一次增量：读 sitemap 的 lastmod，只抓比库里更新的文章，然后重启服务。
# crontab 示例： 30 7 * * * /path/to/bearweb-daily.sh >> /path/to/daily.log 2>&1
set -e
cd "$(dirname "$0")"
DB=${BW_DB:-$HOME/.bearweb-ai}
PORT=${BW_PORT:-8092}

echo "== $(date '+%F %T') 开始增量更新"
./bearweb newest --db "$DB"
# --no-resume 必须有：frontier.dat 里积压过 20 万条待抓链接，每次启动先恢复它们，
# --max 的配额会被这批旧队列吃光，新种子一条都排不上。
./bearweb update --db "$DB" --max "${BW_MAX:-1500}" --threads 8 --delay 150 --topic ai --no-resume
./bearweb sync --db "$DB" --feeds feeds.txt --refetch --no-resume --max "${BW_SYNC:-120}" --days 30

echo "== 重建站点索引"
./bearweb siteidx --db "$DB"

# 抓完换掉服务进程（索引是新段落盘的，老进程看不到）
ps -eo pid=,comm=,args= | awk -v p="$PORT" '$2=="bearweb" && $0 ~ ("serve.*" p) {print $1}' | while read pid; do
    kill "$pid" 2>/dev/null || true
done
sleep 1
nohup setsid ./bearweb serve --db "$DB" --port "$PORT" > serve-ai.log 2>&1 &
sleep 3
curl -s "http://127.0.0.1:$PORT/api/stats" || echo "（服务可能还没起来）"
echo
echo "== $(date '+%F %T') 完成"
