# BearWeb APK Installation and Usage Guide

[中文](INSTALL-APK.md) | English

## Packages

| Package | File | App ID | Offline index | Purpose |
|---|---|---|---|---|
| Full | `BearWeb-301.apk` | `com.bearweb.ai` | 5,409 articles, 247,092 terms | More content, larger size |
| Lite | `BearWeb-301-lite.apk` | `com.bearweb.ai.lite` | 400 articles, 47,838 terms | Smaller, suited to low-end phones |

The two packages use different app IDs and can be installed side by side on the same phone.

## Sideload Installation

1. Copy the APK to the phone's storage.
2. Tap the APK in the file manager.
3. If the system warns about "unknown sources", allow the current file manager to install apps as prompted.
4. Continue the install. This package is self-signed with a debug certificate (signer `CN=Debug Build, O=APK Builder, C=CN`); some systems show a security prompt — confirm to proceed.

Minimum: Android 7.0 (API 24), target API 34.

## Pre-Release Signing (Important)

- Both APKs are currently self-signed with a **debug keystore** for local self-testing only; do not distribute them to others or keep them sideloaded long term.
- Before a public release you must: generate a separate release keystore (keep it safe, never ship it with the package) → re-sign with `apksigner` using the release key (keep v2/v3 schemes) → redo 4-byte alignment and signature/DEX verification.
- After release signing, the signature differs from the debug build, so the two cannot upgrade over each other. For a smooth upgrade, build the final package with the release key before release.

## Permissions and Network Boundary

- The APK **does not declare the `INTERNET` permission**; it does not fetch web pages on its own inside the app.
- Offline search runs entirely in-app: index, titles, body and page data are packaged in the APK's `assets/index.html`.
- The WebView blocks network loading, disables file:// cross-file access, popups and form saving; external links go to the system browser via Intent, and schemes other than `http/https` are blocked.
- The "Baidu" / "Bing" buttons and article external links do not open inside the WebView; they open in the system browser. If the phone has no browser that can open links, a "no browser available" prompt appears.
- Offline results cover only the AI-topic material bundled at packaging time; this is not real-time whole-web search.

## Usage

- Type a query in the top search box and press Enter or tap search to see local results.
- When local results are insufficient, tap "Baidu" or "Bing" to hand the current query to the system browser for public web results.
- Tapping a result title or source link opens it in the system browser.
- Pressing Back: if the WebView has page history, go back one page first; otherwise exit the app.

## Known Limitations

- This environment has no Android device or emulator; this guide reflects static build, signing and packaged-resource review. If a white screen, crash, or broken link appears after installation, report the system version and the symptom.
- The offline page relies on the WebView's local `DecompressionStream` decompression; an older WebView without support shows a decompression failure notice.
- The C engine's live crawl pipeline in the source package is not packaged into the APK as a native process; the current "online" capability is browser redirection only, not in-app live fetching.

## Source Package Contents

`BearWeb-AI-3.99.44.zip` contains:

- The C search-engine source, generated headers, x86_64 local binary and `libbearlive.so`;
- Java source, AndroidManifest and icon resources for the two APK shells;
- SDK cross-compile script, JNI bridge source and Android integration examples under `sdk/`;
- Seed files, scripts, screenshots and documentation.

The offline `assets/index.html` bundled in the APK is large and is not duplicated in the source ZIP.
