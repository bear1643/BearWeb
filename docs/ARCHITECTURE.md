# BearWeb 架构说明

中文 | [English](ARCHITECTURE.en.md)

本文对应源码 `3.99.44`，描述各模块职责、检索链路与并发模型。更基础的上手方式见 [README](../README.md)，对外 C 接口见 [sdk/README-SDK.md](../sdk/README-SDK.md)。

![BearWeb 架构流程](architecture.svg)

## 总览

```
抓取(爬虫) ──> 解析(HTML/链接/日期) ──> 分词 ──> 段式倒排索引
                                                      │
                              查询解析 ──> 候选命中 ──> BM25 评分 ──> 加权/折叠 ──> 返回
                                                      │
                              内置 HTTP 服务 + 网页界面（/api/search、/api/live …）
```

内核为纯 C（`gnu11`），链接系统 OpenSSL、zlib、pthread；**不依赖** libcurl、Elasticsearch、Lucene 或任何第三方搜索 API。

## 目录与模块

### 命令与调度

| 文件 | 职责 |
|---|---|
| `main.c` | 命令入口与参数解析，分派到各 `cmd_*` 子命令；`help` 输出用法 |

### 抓取与解析

| 文件 | 职责 |
|---|---|
| `http.c` | HTTP GET、跟随重定向、gzip 解压、响应体/类型/定位 |
| `url.c` | URL 归一化、相对链接解析、主机提取、可抓性判断、站点匹配 |
| `html.c` | 从 HTML 提取标题/正文/链接、日期抽取、编码与实体处理 |
| `lex.c` | 中英文分词（词典 `lexicon.h` + 二字组）、词表查找、查询尾部建议 |
| `crawl.c` | 抓取队列、抓取线程、深度/页数/延迟控制、种子站建库 |
| `update.c` | 增量更新、`newest`（最新日期/各站最新）、`discover`（robots.txt 找 sitemap） |
| `rss.c` | RSS/Atom 拉取与解析、`sync` 把订阅条目喂进索引 |
| `sitemap.c` | sitemap XML 解析，按 `lastmod` 筛选最近 URL |

### 索引与检索

| 文件 | 职责 |
|---|---|
| `query.c` | 索引打开/预热、查询分词与语法解析、倒排候选、BM25 评分、标题与新鲜度加权、分页 |
| `syn.c` | 同义词 / 词形扩展 |
| `near.c` | 近重复文档检测与结果折叠 |
| `siteidx.c` | 站点索引构建、保存/加载、按站点聚合 |
| `dedupe.c` | 库内去重、列表页/标签页下沉、日期修复 |
| `export.c` | 离线 HTML 快照导出、TSV dump |
| `mini.c` | 轻量离线包（mini BLOB）导出 |
| `doctor.c` | 索引库自检 |

### 服务与 SDK 出口

| 文件 | 职责 |
|---|---|
| `serve.c` | 内置 HTTP 服务、路由、结果缓存、点击记录、建议/热词/统计，live 请求独立线程 |
| `live.c` | 实时检索内核：CLI 子命令与 `libbearlive.so` 双出口共用 |
| `jni_bridge.c` | JNI 桥接，供 Android 调用 `libbearlive.so` |
| `bearlive.h` | 对外 C ABI 声明（`BLRItem` / `BLResult`、检索/释放/版本） |

### 构建期生成

| 文件 | 职责 |
|---|---|
| `embed.py` | 由 HTML 模板生成内嵌 C 头文件（`ui_html.h` / `mini_html.h`） |
| `gen_lex.py` | 生成词法相关头文件 |

## 检索链路

1. **查询解析**：解析 `+必须`、`-排除`、`"短语"`、`site:example.com` 与普通词。
2. **候选命中**：按倒排索引取出候选文档，逐词累积词频与文档长度。
3. **BM25 评分**：`k1 = 1.2`、`b = 0.75`，配合 IDF；文档长度用平均文档长 `avgdl` 归一化。
4. **加权**：标题命中加分（上限一档）；新鲜度在两年内线性衰减，最多扣 15%。
5. **折叠与排序**：近重复文档折叠，列表页/标签页整体下沉，再按分数排序分页。

## 存储模型

- 索引按**段（segment）**组织：段缓冲 + 变长整数（vint）编码；文档记录长度固定 `DOCREC = 64`。
- 每个词表条目记录文档列表、词频；库内保存文档长度总和与 `avgdl`。
- 站点索引、点击/收藏等为侧车文件；`vacuum` 合并碎段并在库目录保留 `.bak`。

## 并发与缓存

- `serve` 主线程接受请求；`/api/live` 交给独立 detached 线程拉取 RSS 当场匹配，不阻塞主查询，并发有上限。
- 站点索引访问用读写锁；检索结果与实时结果各带 TTL 缓存，翻页/重排不必重复抓取。
- 实时检索不读本地索引，直接拉各站 RSS/Atom 当场匹配。

## 接口与构建

- **主机可执行文件**：`build.sh` 生成 `bearweb`（命令行）与 `libbearlive.so`（共享库）。
- **Android 交叉编译**：`sdk/build_so.sh` 按指定 ABI 编译 `libbearlive.so`；头文件与 Android 示例见 `sdk/`。
- **C ABI**：`bear_live_search(query, limit, fetch_n, out)`、`bear_live_free(result)`、`bear_live_version()`，详见 `bearlive.h`。

## 边界说明

- 仓库仅含源码、脚本、文档与示例；预编译二进制（`.so` / `.aar` / ELF）和爬取语料不随源码分发。
- Android 端 `.so` / AAR / APK 需在对应工具链下构建；本仓库不附带签名密钥。
