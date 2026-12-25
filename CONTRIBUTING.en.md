# Contributing

[中文](CONTRIBUTING.md) | English

Thanks for looking at BearWeb. Here are the conventions to know before contributing changes.

## Build & Local Self-Check

```sh
# 1. Prepare gcc, libssl-dev, zlib headers, python3 per the README dependencies
./build.sh

# 2. Basic self-check
./bearweb doctor                     # built-in health check
./bearweb stats --db ~/.bearweb      # index statistics (use your db dir)
```

- The host build uses `gnu11`; keep the existing warning level: `-Wall -Wextra -Wshadow -Wformat=2`. New code should not introduce new warnings.
- For a change, do a small smoke run: `crawl` → `serve`, and confirm search, the results page and the live panel work normally.
- `tools/eval.mjs` and `tools/shot.mjs` are Chrome DevTools protocol helpers. They need a local Chrome started with `--remote-debugging-port=9222` before they can evaluate page expressions or take screenshots; they are not part of the required flow.
- The repository ships **no automated test suite** at this time; verify locally with the build + smoke steps above before submitting.

## Code Conventions

- The kernel is plain C (`src/`). Do not introduce a third-party search API, and do not depend on libcurl / Elasticsearch / Lucene; discuss any new third-party dependency in an issue first.
- Keep the existing layout: `src/` kernel and command entry, `sdk/` C ABI and Android examples, `apk-shell/` and `apk-shell-lite/` the two shell projects, `legacy/` legacy scripts.
- Keep each commit focused on one change, stating what changed and why. Do not mix in build artifacts, index data, crawled corpora, or local keys.

## License

Submitted code is contributed under the **MIT License** in the root `LICENSE`. By submitting you agree that your contribution is released under the MIT license.
