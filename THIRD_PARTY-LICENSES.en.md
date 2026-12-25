# Third-Party Component Licenses

[中文](THIRD_PARTY-LICENSES.md) | English

BearWeb's self-written code (search kernel, frontend templates, shell projects, JNI
bridge, example scripts) is under the **MIT License**, Copyright (c) 2026 BearSearch;
see the root `LICENSE`.

## OpenSSL (linked only by the host build)

| Component | Version | License | Purpose | Source |
|---|---|---|---|---|
| OpenSSL | 3.4.1 | Apache License 2.0 | HTTPS / TLS client connection (live search fetches RSS/Atom) | https://www.openssl.org/source/ |

- **Linux host build**: dynamically links the system-provided `libssl` / `libcrypto`; install the OpenSSL development headers in the build environment (e.g. `libssl-dev` on Debian/Ubuntu). OpenSSL source is not bundled in the repository.
- **Android build**: does not link OpenSSL; the native library depends only on bionic and the system `libz` / `libdl` / `libm` / `libc`.
- This repository does not modify the OpenSSL source; to rebuild the host build, obtain the matching version from the official source above.
- The full Apache-2.0 license text is in `third_party/OpenSSL-LICENSE.txt`.

Except for OpenSSL, BearWeb does not bundle any other third-party source code or binary library.
