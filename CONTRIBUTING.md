# 贡献指南

中文 | [English](CONTRIBUTING.en.md)

感谢你关注 BearWeb。下面是参与开发、提交改动前需要知道的约定。

## 构建与本地自检

```sh
# 1. 按 README 的依赖准备好 gcc、libssl-dev、zlib 开发头文件、python3
./build.sh

# 2. 自检与基本检查
./bearweb doctor            # 内置体检
./bearweb stats --db ~/.bearweb   # 索引库统计（库目录按实际）
```

- 主机端构建使用 `gnu11`，编译告警保持现有级别：`-Wall -Wextra -Wshadow -Wformat=2`，新增代码不应引入新告警。
- 改动建议先做一次小范围抓取 + 起服务的冒烟：`crawl` → `serve`，确认检索、结果页与实时板块正常。
- `tools/eval.mjs`、`tools/shot.mjs` 是 Chrome DevTools 协议辅助脚本，需要本机 Chrome 以 `--remote-debugging-port=9222` 启动后才能用于页面求值与截图，不属于必跑流程。
- 仓库当前**未附带自动化测试套件**；提交前请在本地用上述构建 + 冒烟方式验证。

## 代码约定

- 内核为纯 C（`src/`），不引入第三方搜索 API、不依赖 libcurl / Elasticsearch / Lucene；新增第三方依赖需先在 issue 中讨论。
- 保持现有目录结构：`src/` 内核与命令入口，`sdk/` C ABI 与 Android 示例，`apk-shell/`、`apk-shell-lite/` 两套壳工程，`legacy/` 旧版脚本。
- 提交信息聚焦单一改动，说明“改了什么、为什么”；不要混入编译产物、索引库、爬取语料或本地密钥。

## 许可

提交的代码默认按仓库根目录 `LICENSE` 的 **MIT License** 授权。提交即表示你同意你的贡献以 MIT 协议发布。
