# wportal-webrtc

Self-maintained, reproducible cross-platform **pure C-ABI WebRTC shared library** (`wp_webrtc_bridge`) builds for [WPortal](https://wportalcast.com), compiled directly from unpatched upstream Chromium/WebRTC release milestones.

## Design Highlights

- **Zero patches to upstream WebRTC**: uses 100% standard public WebRTC APIs (`VideoFrameBuffer::Type::kNative` + `supports_native_handle = true` for zero-copy H.264 passthrough, `LibvpxVp8/Vp9` software decoders, and a lock-safe virtual `AudioDeviceModule` feeding `AudioTransport` directly).
- **Pure C ABI isolation (`bridge/wp_webrtc_bridge.h`)**: compiles inside Chromium's official Clang + bundled `libc++` Release toolchain (`is_debug=false`, `dcheck_always_on=false`, `use_custom_libcxx=true`, `rtc_use_h264=false`, `rtc_include_internal_audio_device=false`), exporting **only** `wp_rtc_*` C symbols.
  - **Windows (`x64`, `arm64`)**: `wp_webrtc_bridge.dll` + `wp_webrtc_bridge.lib` (static Release CRT `/MT` inside the DLL — zero `/MDd` Debug CRT dependencies, zero MSVC STL mismatch).
  - **Linux (`x64`, `arm64`)**: `libwp_webrtc_bridge.so` (linker version script hides all BoringSSL/libvpx/opus/libc++ symbols; `rtc_use_x11=false`, `rtc_use_pipewire=false` for universal headless/Wayland/X11 portability).
  - **macOS (`arm64`, `x64`)**: `libwp_webrtc_bridge.dylib` (`@rpath/libwp_webrtc_bridge.dylib`, `mac_deployment_target=12.0`, `-exported_symbols_list` hides all non-`wp_rtc_*` symbols).
  - **Android (`arm64-v8a`)**: `libwp_webrtc_bridge.so` (16 KB ELF page alignment `-Wl,-z,max-page-size=16384`, zero Java JNI bloat, zero `libc++_shared.so` ABI conflict).
  - **iOS (`arm64` device + `arm64` simulator)**: `WebRTC.xcframework.zip` (`//sdk:framework_objc`, Apple VideoToolbox H.264 hardware codec, bundled `PrivacyInfo.xcprivacy`, SwiftPM `.binaryTarget` ready, same upstream milestone).

## Supported Targets

| Target | Archive Asset | Output Files |
| :--- | :--- | :--- |
| Windows x64 | `wp_webrtc_bridge-windows-x64.zip` | `include/wp_webrtc_bridge.h`, `lib/wp_webrtc_bridge.lib`, `bin/wp_webrtc_bridge.dll`, `manifest.json` |
| Windows ARM64 | `wp_webrtc_bridge-windows-arm64.zip` | `include/wp_webrtc_bridge.h`, `lib/wp_webrtc_bridge.lib`, `bin/wp_webrtc_bridge.dll`, `manifest.json` |
| Linux x64 | `wp_webrtc_bridge-linux-x64.zip` | `include/wp_webrtc_bridge.h`, `lib/libwp_webrtc_bridge.so`, `manifest.json` |
| Linux ARM64 | `wp_webrtc_bridge-linux-arm64.zip` | `include/wp_webrtc_bridge.h`, `lib/libwp_webrtc_bridge.so`, `manifest.json` |
| macOS arm64 | `wp_webrtc_bridge-macos-arm64.zip` | `include/wp_webrtc_bridge.h`, `lib/libwp_webrtc_bridge.dylib`, `manifest.json` |
| macOS x64 | `wp_webrtc_bridge-macos-x64.zip` | `include/wp_webrtc_bridge.h`, `lib/libwp_webrtc_bridge.dylib`, `manifest.json` |
| Android arm64-v8a | `wp_webrtc_bridge-android-arm64-v8a.zip` | `include/wp_webrtc_bridge.h`, `lib/libwp_webrtc_bridge.so`, `manifest.json` |
| iOS (`arm64` + simulator) | `WebRTC.xcframework.zip` | `WebRTC.xcframework/` (device `ios-arm64` + simulator `ios-arm64-simulator` + `PrivacyInfo.xcprivacy`), `WebRTC.xcframework.manifest.json` |

## Upstream Baseline

- Upstream repository: `https://webrtc.googlesource.com/src`
- Pinned milestone branch: see [`WEBRTC_MILESTONE`](WEBRTC_MILESTONE)
- Release version: see [`VERSION`](VERSION)
- License: BSD-3-Clause (no bundled GPL/LGPL FFmpeg or OpenH264; `rtc_use_h264=false`, `proprietary_codecs=false`)

## Triggering a Release Build

1. Push a tag matching `v*` (e.g., `v1.0.0-m132`) or trigger **Build & Release WebRTC Bridge** via `workflow_dispatch`.
2. CI builds all 8 targets in parallel, audits binary imports/exports/alignment (and iOS VideoToolbox + Privacy Manifest + Swift API typecheck), runs the pure-C loopback smoke test (`tests/smoke_test.c`) on native host runners, and publishes all archives plus `SHA256SUMS.txt` to GitHub Releases.
