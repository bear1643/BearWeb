# BearWeb Live SDK — 3.99.44

中文 | [English](README-SDK.en.md)

BearWeb 实时检索内核（`libbearlive.so`）的对外分发包。不依赖本地索引：并发拉取各站
RSS/Atom，当场匹配关键词、排名、出摘要。提供 C ABI、Python ctypes 绑定与 Android
AAR（含三 ABI 原生库与 JNI 桥接类）。

- 内核版本：**3.99.44**（与 `bear_live_version()` 返回串一致）
- 许可：MIT（见 `LICENSE`）；主机版链接 OpenSSL 3.4.1，Apache-2.0（见 `THIRD_PARTY-LICENSES.md`）

> 本仓库为**源码**发布：JNI 桥接 Java 在 `sdk/jni/java/`，Android 接入示例在
> `sdk/examples/android/`，C 接口头在 `src/bearlive.h`，C/Python 示例在根目录
> `example.c`、`legacy/live_so.py`；预编译 `.so` / `.aar` 由 `sdk/build_so.sh` 构建，
> 不在源码仓库内。下面的目录结构描述预编译分发包的组织方式。

## 目录结构

```
BearWeb-SDK-3.99.44/
├── LICENSE                          # MIT，Copyright (c) 2026 BearSearch
├── THIRD_PARTY-LICENSES.md          # 第三方组件声明
├── README-SDK.md                    # 本文件
├── include/
│   └── bearlive.h                   # C ABI 头文件
├── lib/
│   ├── x86_64-linux-gnu/libbearlive.so   # Linux x86_64 主机版
│   ├── arm64-v8a/libbearlive.so          # Android arm64-v8a
│   ├── armeabi-v7a/libbearlive.so        # Android armeabi-v7a
│   └── x86_64/libbearlive.so            # Android x86_64（模拟器）
├── examples/
│   ├── example.c                    # 最小 C 示例
│   ├── live_so.py                   # Python ctypes 绑定示例
│   └── android/
│       ├── MainActivity.java        # Android Activity 接入示例
│       └── AndroidManifest.xml      # 配套应用清单
├── third_party/
│   └── OpenSSL-LICENSE.txt          # OpenSSL Apache-2.0 全文
└── bearweb-livelib.aar              # Android 库包（三 ABI + JNI 桥接）
```

## 支持平台 / ABI

| 目标 | 目录 | 架构 | 动态依赖 |
|---|---|---|---|
| Linux 主机 | `lib/x86_64-linux-gnu` | x86-64 | libssl / libcrypto / libz / libc |
| Android 64 位 ARM | `lib/arm64-v8a` | AArch64 | libz / libdl / libm / libc（未链接 OpenSSL） |
| Android 32 位 ARM | `lib/armeabi-v7a` | ARM EABI5 | libz / libdl / libm / libc |
| Android x86_64 | `lib/x86_64` | x86-64 | libz / libdl / libm / libc |

Android `minSdkVersion` 24，`targetSdkVersion` 34。

## C ABI

头文件 `include/bearlive.h`。库只导出 4 个全局函数，内部符号全部本地化：

```c
int  bear_live_search(const char *query, int limit, int fetch_n, BLResult *out);
void bear_live_free(BLResult *r);
const char *bear_live_version(void);
int  bear_live_set_feeds(const char *lines);   /* "站名\tURL" 每行一条；NULL 恢复内置 */
```

结构体：

```c
typedef struct {
    char title[256]; char url[768]; char site[64];
    char date[16]; char snippet[640]; int score;
} BLRItem;

typedef struct {
    int n, matched, feeds, docs, feeds_ok;
    long feed_ms, ms;
    BLRItem *items;
} BLResult;
```

- `bear_live_search` 返回 0 成功；调用方用完必须 `bear_live_free()` 释放结果。
- `fetch_n`：前 N 条补抓正文（0 = 不抓）。
- `bear_live_set_feeds`：库内保存一份拷贝；传 NULL 恢复内置源列表。

### Linux 主机编译链接

```sh
gcc -O2 examples/example.c -Iinclude -Llib/x86_64-linux-gnu \
    -lbearlive -o example -Wl,-rpath,'$ORIGIN/lib/x86_64-linux-gnu'
./example 苹果
```

主机版动态链接系统 OpenSSL；Android 版未链接 OpenSSL。

## Python ctypes

见 `examples/live_so.py`：

```sh
python3 examples/live_so.py 苹果 -n 10
python3 examples/live_so.py "大模型 推理" --fetch 3
```

绑定结构体与头文件字段一一对应；`bear_live_free` 在查询结束后调用。

## Android（AAR）

包名 `com.bearweb.live`。把 `bearweb-livelib.aar` 复制到消费工程的 `app/libs/`，在
`app/build.gradle` 的 `dependencies` 中用 fileTree 直接纳入（本地 AAR 最稳妥写法，
不走仓库坐标解析）：

```gradle
dependencies {
    implementation fileTree(dir: 'libs', include: ['*.aar'])
}
```

> 也可在 `repositories { flatDir { dirs('libs') } }` 后用坐标
> `implementation 'com.bearweb.live:bearweb-livelib:3.99.44'`；部分 AGP 版本会按
> `bearweb-livelib-3.99.44.aar` 文件名严格匹配，解析不到时改用上面的 fileTree 写法。

AAR 内含三 ABI `libbearlive.so` 与桥接类 `BearLive`：

```java
import com.bearweb.live.BearLive;

String v = BearLive.version();                       // 库版本，不发请求
BearLive.Result res = BearLive.search("大模型", 10, 0);
for (BearLive.Item it : res.items) {
    it.title; it.url; it.site; it.date; it.snippet; it.score;
}
// res.matched / res.feeds / res.docs / res.feedMs / res.ms
BearLive.setFeeds("机器之心\thttps://www.jiqizhixin.com/rss");  // 可选，自定义源
```

> `search` 是同步阻塞调用（内部联网拉 RSS），**必须放在后台线程**（Thread /
> Executor / 协程）执行，取回结果后再切回主线程更新 UI；宿主 App 需声明
> `INTERNET` 权限。

- 库在 `BearLive` 静态块内 `System.loadLibrary("bearlive")`，无需手动加载。
- `classes.jar` 以 Java 8 字节码编译，由消费方 AGP/d8 在构建时统一脱糖；无 lambda、无 AndroidX 依赖。
- 混淆保留规则已写入 AAR 的 `proguard.txt`。
- JNI 方法名与 `src/jni_bridge.c` 导出符号一一对应；如需改类名/字段，须同步改桥接 C 文件。
- 可直接复制的完整 Activity 示例见 `examples/android/MainActivity.java`（后台线程检索、主线程刷新、纯代码 UI，无 lambda）；配套应用清单见 `examples/android/AndroidManifest.xml`（INTERNET 权限、Activity 注册与 LAUNCHER 入口）。

## 已知限制

- **Android 版不做字符集转码**：bionic 无 `iconv`，非 UTF-8（GB18030/GBK）页面按原样
  返回，可能乱码；Linux 主机版保留 iconv 转码。
- 本环境无安卓真机/模拟器，Android `.so` 与 AAR 仅做静态编译、架构/依赖/符号回读复核，
  未做装机运行验证。
- Android `.so` 未链接 OpenSSL；体积主要来自原生检索代码与打包内容，如需进一步瘦身
  可裁剪代码路径与未用符号。
- 实时检索走网络，宿主应用需持有网络权限（`INTERNET`）。
