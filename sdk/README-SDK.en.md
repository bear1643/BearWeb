# BearWeb Live SDK — 3.99.44

[中文](README-SDK.md) | English

The distribution SDK for the BearWeb live-search kernel (`libbearlive.so`). It does not
depend on a local index: it concurrently pulls RSS/Atom from several sources, matches the
query on the spot, ranks results and returns snippets. It ships a C ABI, a Python ctypes
binding, and an Android AAR (three ABI native libraries plus the JNI bridge class).

- Kernel version: **3.99.44** (matches the string returned by `bear_live_version()`)
- License: MIT (see `LICENSE`); the host build links OpenSSL 3.4.1, Apache-2.0 (see [THIRD_PARTY-LICENSES.en.md](../THIRD_PARTY-LICENSES.en.md)).

> This repository is the **source** release: the JNI bridge Java lives in `sdk/jni/java/`,
> the Android integration example in `sdk/examples/android/`, the C ABI header in
> `src/bearlive.h`, and the C/Python examples are `example.c` and `legacy/live_so.py` at
> the root. Prebuilt `.so` / `.aar` are built with `sdk/build_so.sh` and are not included in
> the source tree. The directory layout below describes the packaged SDK.

## Directory Layout

```
BearWeb-SDK-3.99.44/
├── LICENSE                          # MIT, Copyright (c) 2026 BearSearch
├── THIRD_PARTY-LICENSES.md          # third-party attribution
├── README-SDK.md                    # this file (Chinese)
├── include/
│   └── bearlive.h                   # C ABI header
├── lib/
│   ├── x86_64-linux-gnu/libbearlive.so   # Linux x86_64 host build
│   ├── arm64-v8a/libbearlive.so          # Android arm64-v8a
│   ├── armeabi-v7a/libbearlive.so        # Android armeabi-v7a
│   └── x86_64/libbearlive.so             # Android x86_64 (emulator)
├── examples/
│   ├── example.c                    # minimal C example
│   ├── live_so.py                   # Python ctypes binding example
│   └── android/
│       ├── MainActivity.java        # Android Activity integration example
│       └── AndroidManifest.xml      # matching manifest
├── third_party/
│   └── OpenSSL-LICENSE.txt          # OpenSSL Apache-2.0 full text
└── bearweb-livelib.aar              # Android library (three ABIs + JNI bridge)
```

## Supported Platforms / ABIs

| Target | Directory | Architecture | Runtime deps |
|---|---|---|---|
| Linux host | `lib/x86_64-linux-gnu` | x86-64 | libssl / libcrypto / libz / libc |
| Android 64-bit ARM | `lib/arm64-v8a` | AArch64 | libz / libdl / libm / libc (no OpenSSL) |
| Android 32-bit ARM | `lib/armeabi-v7a` | ARM EABI5 | libz / libdl / libm / libc |
| Android x86_64 | `lib/x86_64` | x86-64 | libz / libdl / libm / libc |

Android `minSdkVersion` 24, `targetSdkVersion` 34.

## C ABI

Header `include/bearlive.h`. The library exports only 4 global functions; internal
symbols are localized:

```c
int  bear_live_search(const char *query, int limit, int fetch_n, BLResult *out);
void bear_live_free(BLResult *r);
const char *bear_live_version(void);
int  bear_live_set_feeds(const char *lines);   /* "site\tURL" per line; NULL restores built-in */
```

Structs:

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

- `bear_live_search` returns 0 on success; the caller must release results with
  `bear_live_free()`.
- `fetch_n`: fetch the body for the top N items (0 = do not fetch).
- `bear_live_set_feeds`: the library keeps a copy; pass NULL to restore the built-in source list.

### Linux host compile and link

```sh
gcc -O2 examples/example.c -Iinclude -Llib/x86_64-linux-gnu \
    -lbearlive -o example -Wl,-rpath,'$ORIGIN/lib/x86_64-linux-gnu'
./example 苹果
```

The host build dynamically links the system OpenSSL; the Android build does not link OpenSSL.

## Python ctypes

See `examples/live_so.py`:

```sh
python3 examples/live_so.py 苹果 -n 10
python3 examples/live_so.py "大模型 推理" --fetch 3
```

The binding structs map one-to-one to the header fields; call `bear_live_free` after the
query finishes.

## Android (AAR)

Package `com.bearweb.live`. Copy `bearweb-livelib.aar` into the consuming project's
`app/libs/`, and include it directly with a fileTree in `app/build.gradle` (the most robust
local-AAR approach; it does not rely on repository coordinate resolution):

```gradle
dependencies {
    implementation fileTree(dir: 'libs', include: ['*.aar'])
}
```

> You can also add `repositories { flatDir { dirs('libs') } }` and use the coordinate
> `implementation 'com.bearweb.live:bearweb-livelib:3.99.44'`. Some AGP versions match the
> AAR strictly by the file name `bearweb-livelib-3.99.44.aar`; if it does not resolve, use
> the fileTree approach above.

The AAR contains the three ABI `libbearlive.so` and the bridge class `BearLive`:

```java
import com.bearweb.live.BearLive;

String v = BearLive.version();                       // library version, no request
BearLive.Result res = BearLive.search("大模型", 10, 0);
for (BearLive.Item it : res.items) {
    it.title; it.url; it.site; it.date; it.snippet; it.score;
}
// res.matched / res.feeds / res.docs / res.feedMs / res.ms
BearLive.setFeeds("机器之心\thttps://www.jiqizhixin.com/rss");  // optional, custom sources
```

> `search` is a synchronous blocking call (it fetches RSS over the network internally)
> and **must run on a background thread** (Thread / Executor / coroutine). Update the UI on
> the main thread after results come back; the host app must declare the `INTERNET` permission.

- The library loads `bearlive` in `BearLive`'s static block via `System.loadLibrary("bearlive")`; no manual loading needed.
- `classes.jar` is compiled to Java 8 bytecode; the consumer AGP/d8 desugars at build time. No lambdas, no AndroidX dependency.
- ProGuard keep rules are included in the AAR's `proguard.txt`.
- JNI method names correspond one-to-one with the exported symbols in `src/jni_bridge.c`; if you rename the class or fields, update the bridge C file too.
- A complete copyable Activity example is in `examples/android/MainActivity.java` (background-thread search, main-thread refresh, code-only UI, no lambdas); the matching manifest is `examples/android/AndroidManifest.xml` (INTERNET permission, Activity registration, LAUNCHER entry).

## Known Limitations

- **No character-set transcoding on Android**: bionic has no `iconv`, so non-UTF-8 (GB18030/GBK) pages are returned as-is and may show mojibake; the Linux host keeps iconv transcoding.
- This environment has no Android device/emulator; the Android `.so` and AAR are checked only by static build, architecture/dependency/symbol read-back, and have not been verified on a device.
- The Android `.so` does not link OpenSSL; its size comes mostly from the native search code and packaged content. Trim code paths and unused symbols if further slimming is needed.
- Live search uses the network, so the host app must hold the network permission (`INTERNET`).
