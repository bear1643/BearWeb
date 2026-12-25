# 第三方组件许可

中文 | [English](THIRD_PARTY-LICENSES.en.md)

BearWeb 自研代码（检索内核、前端模板、壳工程、JNI 桥接、示例脚本）采用
**MIT License**，Copyright (c) 2026 BearSearch，见根目录 `LICENSE`。

## OpenSSL（仅主机版链接）

| 组件 | 版本 | 许可 | 用途 | 来源 |
|---|---|---|---|---|
| OpenSSL | 3.4.1 | Apache License 2.0 | HTTPS / TLS 客户端连接（实时检索拉取 RSS/Atom） | https://www.openssl.org/source/ |

- **Linux 主机版**：动态链接系统提供的 `libssl` / `libcrypto`，需要在编译环境安装
  OpenSSL 开发头文件（如 Debian/Ubuntu 的 `libssl-dev`）。仓库内不附带 OpenSSL 源码。
- **Android 版**：未链接 OpenSSL，原生库只依赖 bionic 与系统 `libz` / `libdl` / `libm` / `libc`。
- 本仓库未修改 OpenSSL 源码；如重新编译主机版，可从上述官方来源获取对应版本。
- Apache-2.0 许可全文见 `third_party/OpenSSL-LICENSE.txt`。

除 OpenSSL 外，BearWeb 不附带其他第三方源代码或二进制库。
