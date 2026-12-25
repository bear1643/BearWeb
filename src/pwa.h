/* PWA 三件套：manifest / service worker / 图标。
 * 全部编译进二进制，不额外带静态文件——保持"单文件分发"这个性质。
 * 说明：service worker 只在 https 或 localhost 下生效；用局域网 IP 走 http 时
 * 浏览器会拒绝注册，但 manifest（"添加到主屏幕"）照常可用。 */
#ifndef BW_PWA_H
#define BW_PWA_H

static const char PWA_MANIFEST[] =
"{\n"
"  \"name\": \"BearWeb 搜索\",\n"
"  \"short_name\": \"BearWeb\",\n"
"  \"description\": \"自建爬虫 + 倒排索引的搜索引擎\",\n"
"  \"start_url\": \"/\",\n"
"  \"scope\": \"/\",\n"
"  \"display\": \"standalone\",\n"
"  \"background_color\": \"#ffffff\",\n"
"  \"theme_color\": \"#f2b544\",\n"
"  \"icons\": [{ \"src\": \"/icon.svg\", \"sizes\": \"any\", \"type\": \"image/svg+xml\", \"purpose\": \"any\" }]\n"
"}\n";

static const char PWA_SW[] =
"/* BearWeb 离线壳：只缓存界面本身，搜索结果一律走网络（索引在服务端，壳没法替它答） */\n"
"const C = 'bearweb-shell-v1';\n"
"self.addEventListener('install', e => {\n"
"  e.waitUntil(caches.open(C).then(c => c.addAll(['/'])).then(() => self.skipWaiting()));\n"
"});\n"
"self.addEventListener('activate', e => {\n"
"  e.waitUntil(caches.keys()\n"
"    .then(ks => Promise.all(ks.filter(k => k !== C).map(k => caches.delete(k))))\n"
"    .then(() => self.clients.claim()));\n"
"});\n"
"self.addEventListener('fetch', e => {\n"
"  const req = e.request;\n"
"  if (req.method !== 'GET') return;\n"
"  const u = new URL(req.url);\n"
"  if (u.origin !== location.origin) return;\n"
"  if (u.pathname.startsWith('/api/')) return;      /* 接口从不缓存 */\n"
"  e.respondWith(\n"
"    fetch(req).catch(() => caches.match(req).then(r => r || caches.match('/')))\n"
"  );\n"
"});\n";

static const char PWA_ICON[] =
"<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 512 512'>"
"<rect width='512' height='512' rx='112' fill='#f2b544'/>"
"<g transform='translate(64,72) scale(12)'>"
"<circle cx='8.5' cy='9' r='4.2' fill='#3c2a00'/>"
"<circle cx='23.5' cy='9' r='4.2' fill='#3c2a00'/>"
"<circle cx='16' cy='18' r='9' fill='#3c2a00'/>"
"<circle cx='12.6' cy='16.2' r='1.35' fill='#fff6e2'/>"
"<circle cx='19.4' cy='16.2' r='1.35' fill='#fff6e2'/>"
"<ellipse cx='16' cy='21.6' rx='3' ry='2.1' fill='#fff6e2'/>"
"</g></svg>";

#endif