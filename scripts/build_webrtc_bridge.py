#!/usr/bin/env python3
"""
Reproducible cross-platform builder for WPortal's pure C-ABI WebRTC bridge
(`wp_webrtc_bridge`), compiled from unpatched upstream Chromium/WebRTC.

Usage:
  python3 scripts/build_webrtc_bridge.py \
      --target windows-x64 \
      --checkout-dir /tmp/webrtc_checkout \
      --out-dir dist \
      --smoke-test
"""

from __future__ import annotations

import argparse
import datetime
import hashlib
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent

TARGET_SPECS = {
    "windows-x64": {"target_os": "win", "target_cpu": "x64", "shared_name": "wp_webrtc_bridge.dll"},
    "windows-arm64": {"target_os": "win", "target_cpu": "arm64", "shared_name": "wp_webrtc_bridge.dll"},
    "linux-x64": {"target_os": "linux", "target_cpu": "x64", "shared_name": "libwp_webrtc_bridge.so"},
    "linux-arm64": {"target_os": "linux", "target_cpu": "arm64", "shared_name": "libwp_webrtc_bridge.so"},
    "macos-arm64": {"target_os": "mac", "target_cpu": "arm64", "shared_name": "libwp_webrtc_bridge.dylib"},
    "macos-x64": {"target_os": "mac", "target_cpu": "x64", "shared_name": "libwp_webrtc_bridge.dylib"},
    "android-arm64-v8a": {"target_os": "android", "target_cpu": "arm64", "shared_name": "libwp_webrtc_bridge.so"},
    "ios-xcframework": {"target_os": "ios", "target_cpu": "arm64", "shared_name": "WebRTC.xcframework"},
}

IOS_PRIVACY_MANIFEST_XML = """<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
\t<key>NSPrivacyTracking</key>
\t<false/>
\t<key>NSPrivacyTrackingDomains</key>
\t<array/>
\t<key>NSPrivacyCollectedDataTypes</key>
\t<array/>
\t<key>NSPrivacyAccessedAPITypes</key>
\t<array>
\t\t<dict>
\t\t\t<key>NSPrivacyAccessedAPIType</key>
\t\t\t<string>NSPrivacyAccessedAPICategorySystemBootTime</string>
\t\t\t<key>NSPrivacyAccessedAPITypeReasons</key>
\t\t\t<array>
\t\t\t\t<string>35F9.1</string>
\t\t\t</array>
\t\t</dict>
\t\t<dict>
\t\t\t<key>NSPrivacyAccessedAPIType</key>
\t\t\t<string>NSPrivacyAccessedAPICategoryFileTimestamp</string>
\t\t\t<key>NSPrivacyAccessedAPITypeReasons</key>
\t\t\t<array>
\t\t\t\t<string>C617.1</string>
\t\t\t</array>
\t\t</dict>
\t\t<dict>
\t\t\t<key>NSPrivacyAccessedAPIType</key>
\t\t\t<string>NSPrivacyAccessedAPICategoryDiskSpace</string>
\t\t\t<key>NSPrivacyAccessedAPITypeReasons</key>
\t\t\t<array>
\t\t\t\t<string>E174.1</string>
\t\t\t</array>
\t\t</dict>
\t</array>
</dict>
</plist>
"""

REQUIRED_EXPORTS = [
    "wp_rtc_bridge_version",
    "wp_rtc_engine_create",
    "wp_rtc_engine_destroy",
    "wp_rtc_engine_clear_ice_servers",
    "wp_rtc_engine_add_ice_server",
    "wp_rtc_engine_set_force_relay",
    "wp_rtc_session_accept_offer",
    "wp_rtc_pusher_create_offer",
    "wp_rtc_pusher_accept_answer",
    "wp_rtc_pusher_push_h264_frame",
    "wp_rtc_pusher_push_pcm_audio",
    "wp_rtc_session_add_ice_candidate",
    "wp_rtc_session_request_keyframe",
    "wp_rtc_session_set_video_rotation",
    "wp_rtc_session_send_data",
    "wp_rtc_session_close",
]


def run(cmd: list[str], cwd: Path | None = None, env: dict[str, str] | None = None, capture: bool = False) -> subprocess.CompletedProcess:
    printable = " ".join(str(c) for c in cmd)
    print(f"[CMD] {printable} (cwd={cwd or os.getcwd()})", flush=True)
    return subprocess.run(
        cmd,
        cwd=str(cwd) if cwd else None,
        env=env,
        check=True,
        text=True,
        capture_output=capture,
    )


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def build_env(depot_tools: Path) -> dict[str, str]:
    env = os.environ.copy()
    env["PATH"] = str(depot_tools) + os.pathsep + env.get("PATH", "")
    if os.name == "nt":
        env["DEPOT_TOOLS_WIN_TOOLCHAIN"] = "0"
        env.setdefault("GYP_MSVS_VERSION", "2022")
    return env


def ensure_depot_tools_bootstrapped(depot_tools: Path, env: dict[str, str]) -> None:
    if (depot_tools / "python3_bin_reldir.txt").exists():
        return
    boot_env = env.copy()
    boot_env.pop("DEPOT_TOOLS_UPDATE", None)
    if os.name == "nt":
        for name in ("update_depot_tools.bat", "gclient.bat"):
            cand = depot_tools / name
            if cand.exists():
                cmd = [str(cand)] if name == "update_depot_tools.bat" else [str(cand), "--version"]
                run(cmd, cwd=depot_tools, env=boot_env)
                if (depot_tools / "python3_bin_reldir.txt").exists():
                    return
    else:
        for name in ("ensure_bootstrap", "update_depot_tools"):
            cand = depot_tools / name
            if cand.exists():
                run([str(cand)], cwd=depot_tools, env=boot_env)
                if (depot_tools / "python3_bin_reldir.txt").exists():
                    return
    if not (depot_tools / "python3_bin_reldir.txt").exists():
        raise RuntimeError(f"Failed to bootstrap depot_tools in {depot_tools} (python3_bin_reldir.txt missing)")


def resolve_tool(name: str, depot_tools: Path) -> str:
    if os.name == "nt":
        for ext in (".bat", ".exe", ".cmd"):
            cand = depot_tools / f"{name}{ext}"
            if cand.exists():
                return str(cand)
    else:
        cand = depot_tools / name
        if cand.exists():
            return str(cand)
    found = shutil.which(name)
    if found:
        return found
    raise FileNotFoundError(f"Tool '{name}' not found in {depot_tools} or PATH")


def sync_webrtc(checkout_dir: Path, milestone: str, target_os: str, depot_tools: Path, env: dict[str, str]) -> str:
    checkout_dir.mkdir(parents=True, exist_ok=True)
    ref = milestone if milestone.startswith("refs/") else f"refs/{milestone}"
    gclient_lines = [
        "solutions = [",
        "  {",
        '    "name": "src",',
        f'    "url": "https://webrtc.googlesource.com/src.git@{ref}",',
        '    "deps_file": "DEPS",',
        '    "managed": False,',
        '    "custom_deps": {},',
        "  },",
        "]",
    ]
    if target_os == "android":
        gclient_lines.append('target_os = ["android"]')
    elif target_os == "ios":
        gclient_lines.append('target_os = ["ios"]')
    (checkout_dir / ".gclient").write_text("\n".join(gclient_lines) + "\n", encoding="utf-8")

    gclient = resolve_tool("gclient", depot_tools)
    run([gclient, "sync", "--no-history", "--nohooks", "--with_branch_heads", "-D", "-R", "--force"], cwd=checkout_dir, env=env)

    src_dir = checkout_dir / "src"
    if target_os == "linux":
        for arch in ("amd64", "arm64"):
            sysroot_script = src_dir / "build" / "linux" / "sysroot_scripts" / "install-sysroot.py"
            if sysroot_script.exists():
                run([sys.executable, str(sysroot_script), f"--arch={arch}"], cwd=src_dir, env=env)

    run([gclient, "runhooks"], cwd=checkout_dir, env=env)
    rev = run(["git", "rev-parse", "HEAD"], cwd=src_dir, env=env, capture=True).stdout.strip()
    print(f"[INFO] Synced WebRTC {milestone} @ {rev}", flush=True)
    return rev


def inject_bridge(src_dir: Path) -> None:
    dst = src_dir / "wportal_bridge"
    if dst.exists():
        shutil.rmtree(dst)
    shutil.copytree(REPO_ROOT / "bridge", dst)

    root_gn = src_dir / "BUILD.gn"
    gn_text = root_gn.read_text(encoding="utf-8")
    vis_entry = '"//wportal_bridge:*"'
    if vis_entry not in gn_text:
        target_m = re.search(r'rtc_static_library\s*\(\s*"webrtc"\s*\)\s*\{', gn_text)
        if not target_m:
            raise RuntimeError('Could not locate rtc_static_library("webrtc") in root BUILD.gn')
        vis_m = re.search(r'visibility\s*=\s*\[', gn_text[target_m.end():])
        if not vis_m:
            raise RuntimeError('Could not locate visibility list in rtc_static_library("webrtc")')
        insert_pos = target_m.end() + vis_m.end()
        gn_text = gn_text[:insert_pos] + f"\n      {vis_entry}," + gn_text[insert_pos:]
        preview = gn_text[target_m.start():insert_pos + 120]
        print(f"[INFO] Updated //:webrtc visibility:\n{preview}", flush=True)
    marker = 'group("wportal_bridge_all")'
    if marker not in gn_text:
        gn_text += (
            "\n# WPortal WebRTC pure C-ABI shared library entrypoint\n"
            'group("wportal_bridge_all") {\n'
            '  deps = [ "//wportal_bridge:wp_webrtc_bridge" ]\n'
            "}\n"
        )
    root_gn.write_text(gn_text, encoding="utf-8")
    print(f"[INFO] Injected bridge into {dst}", flush=True)


def compute_gn_args(target: str, version_str: str) -> dict[str, str]:
    spec = TARGET_SPECS[target]
    t_os = spec["target_os"]
    t_cpu = spec["target_cpu"]

    args: dict[str, str] = {
        "target_os": f'"{t_os}"',
        "target_cpu": f'"{t_cpu}"',
        "is_debug": "false",
        "is_component_build": "false",
        "dcheck_always_on": "false",
        "symbol_level": "0",
        "use_custom_libcxx": "true",
        "rtc_include_tests": "false",
        "rtc_build_examples": "false",
        "rtc_build_tools": "false",
        "rtc_use_h264": "false",
        "proprietary_codecs": "false",
        "rtc_include_ilbc": "false",
        "rtc_include_internal_audio_device": "false",
        "treat_warnings_as_errors": "false",
        "wp_rtc_bridge_version": f'"{version_str}"',
    }

    if t_os == "win":
        args["is_clang"] = "true"
    elif t_os == "linux":
        args["is_clang"] = "true"
        args["use_sysroot"] = "true"
        args["rtc_use_x11"] = "false"
        args["rtc_use_pipewire"] = "false"
        args["rtc_include_pulse_audio"] = "false"
    elif t_os == "mac":
        args["mac_deployment_target"] = '"12.0"'
        args["rtc_enable_objc_symbol_export"] = "false"
    elif t_os == "android":
        args["use_rtti"] = "false"

    return args


def audit_windows_binary(dll_path: Path, lib_path: Path, env: dict[str, str]) -> None:
    if not dll_path.is_file():
        raise FileNotFoundError(f"Missing Windows DLL: {dll_path}")
    if not lib_path.is_file():
        raise FileNotFoundError(f"Missing Windows import lib: {lib_path}")

    dumpbin = shutil.which("dumpbin")
    if dumpbin:
        deps = run([dumpbin, "/NOLOGO", "/DEPENDENTS", str(dll_path)], env=env, capture=True).stdout
        print(deps, flush=True)
        lower_deps = deps.lower()
        for forbidden in ("vcruntime140d.dll", "ucrtbased.dll", "msvcp140d.dll", "concrt140d.dll"):
            if forbidden in lower_deps:
                raise RuntimeError(f"Forbidden Debug CRT dependency detected in {dll_path.name}: {forbidden}")

        exps = run([dumpbin, "/NOLOGO", "/EXPORTS", str(dll_path)], env=env, capture=True).stdout
        for sym in REQUIRED_EXPORTS:
            if sym not in exps:
                raise RuntimeError(f"Missing required export '{sym}' in {dll_path.name}")
        print(f"[AUDIT] Windows DLL verified: 0 Debug CRT deps, all {len(REQUIRED_EXPORTS)} exports present.", flush=True)
    else:
        raw = dll_path.read_bytes()
        for forbidden in (b"vcruntime140d.dll", b"ucrtbased.dll", b"msvcp140d.dll"):
            if forbidden in raw.lower():
                raise RuntimeError(f"Forbidden Debug CRT string detected in {dll_path.name}: {forbidden!r}")
        for sym in REQUIRED_EXPORTS:
            if sym.encode("ascii") not in raw:
                raise RuntimeError(f"Missing required export string '{sym}' in {dll_path.name}")
        print(f"[AUDIT] Windows DLL binary scan passed ({dll_path.stat().st_size / (1024*1024):.2f} MB).", flush=True)


def audit_elf_binary(so_path: Path, target: str, src_dir: Path, env: dict[str, str]) -> None:
    if not so_path.is_file():
        raise FileNotFoundError(f"Missing ELF shared library: {so_path}")

    llvm_bin = src_dir / "third_party" / "llvm-build" / "Release+Asserts" / "bin"
    readelf = str(llvm_bin / "llvm-readelf") if (llvm_bin / "llvm-readelf").exists() else (shutil.which("readelf") or "readelf")
    nm = str(llvm_bin / "llvm-nm") if (llvm_bin / "llvm-nm").exists() else (shutil.which("nm") or "nm")

    hdr = run([readelf, "-h", str(so_path)], env=env, capture=True).stdout
    expected_arch = "AArch64" if "arm64" in target else "X86-64"
    if expected_arch.lower() not in hdr.lower():
        raise RuntimeError(f"ELF machine mismatch for {target}: expected {expected_arch}\n{hdr}")

    dyn = run([readelf, "-d", str(so_path)], env=env, capture=True).stdout
    print(dyn, flush=True)
    for forbidden in ("libX11", "libpipewire", "libpulse", "libstdc++", "libssl", "libcrypto"):
        if forbidden.lower() in dyn.lower():
            raise RuntimeError(f"Unexpected DT_NEEDED '{forbidden}' in {so_path.name}")

    if target.startswith("android-"):
        segs = run([readelf, "-l", "-W", str(so_path)], env=env, capture=True).stdout
        print(segs, flush=True)
        load_aligns = []
        for line in segs.splitlines():
            parts = line.split()
            if parts and parts[0] == "LOAD":
                align_str = parts[-1]
                align_val = int(align_str, 16) if align_str.startswith("0x") else int(align_str)
                load_aligns.append(align_val)
        if not load_aligns or any(a < 0x4000 for a in load_aligns):
            raise RuntimeError(f"Android 16 KB page alignment check failed: LOAD aligns={[hex(a) for a in load_aligns]}")
        print(f"[AUDIT] Android 16 KB page alignment verified: {[hex(a) for a in load_aligns]}", flush=True)

    syms_out = run([nm, "-D", "--defined-only", str(so_path)], env=env, capture=True).stdout
    defined = set()
    for line in syms_out.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[1] in ("T", "W", "D", "R", "B"):
            defined.add(parts[2].split("@")[0])

    missing = [s for s in REQUIRED_EXPORTS if s not in defined]
    if missing:
        raise RuntimeError(f"Missing required exports in {so_path.name}: {missing}")

    leaked = [
        s for s in sorted(defined)
        if not s.startswith("wp_rtc_") and not s.startswith("_")
    ]
    if leaked:
        raise RuntimeError(f"Unexpected leaked non-wp_rtc_* symbols in {so_path.name}: {leaked[:20]}")

    print(f"[AUDIT] ELF verified ({so_path.name}): {len(REQUIRED_EXPORTS)} exports, 0 symbol leaks.", flush=True)


def audit_macos_binary(dylib_path: Path, target: str, env: dict[str, str]) -> None:
    if not dylib_path.is_file():
        raise FileNotFoundError(f"Missing macOS dylib: {dylib_path}")

    archs = run(["lipo", "-archs", str(dylib_path)], env=env, capture=True).stdout.strip().split()
    expected = "arm64" if "arm64" in target else "x86_64"
    if expected not in archs:
        raise RuntimeError(f"Mach-O arch mismatch for {target}: expected {expected}, got {archs}")

    otool_id = run(["otool", "-D", str(dylib_path)], env=env, capture=True).stdout
    if "@rpath/libwp_webrtc_bridge.dylib" not in otool_id:
        raise RuntimeError(f"Unexpected install_name:\n{otool_id}")

    otool_deps = run(["otool", "-L", str(dylib_path)], env=env, capture=True).stdout
    print(otool_deps, flush=True)

    nm_out = run(["nm", "-gU", str(dylib_path)], env=env, capture=True).stdout
    defined = set()
    for line in nm_out.splitlines():
        parts = line.split()
        if len(parts) >= 3:
            defined.add(parts[2])

    missing = [f"_{s}" for s in REQUIRED_EXPORTS if f"_{s}" not in defined]
    if missing:
        raise RuntimeError(f"Missing required Mach-O exports: {missing}")

    leaked = [s for s in sorted(defined) if not s.startswith("_wp_rtc_")]
    if leaked:
        raise RuntimeError(f"Unexpected leaked Mach-O symbols: {leaked[:20]}")

    print(f"[AUDIT] Mach-O verified ({dylib_path.name}, {expected}): {len(REQUIRED_EXPORTS)} exports, 0 leaks.", flush=True)


def compute_ios_slice_gn_args(cpu: str, target_environment: str) -> dict[str, str]:
    return {
        "target_os": '"ios"',
        "target_cpu": f'"{cpu}"',
        "target_environment": f'"{target_environment}"',
        "ios_deployment_target": '"15.0"',
        "ios_enable_code_signing": "false",
        "is_debug": "false",
        "is_component_build": "false",
        "dcheck_always_on": "false",
        "symbol_level": "0",
        "enable_dsyms": "false",
        "enable_stripping": "true",
        "use_custom_libcxx": "true",
        "rtc_include_tests": "false",
        "rtc_build_examples": "false",
        "rtc_build_tools": "false",
        "rtc_use_h264": "false",
        "proprietary_codecs": "false",
        "rtc_include_ilbc": "false",
        "rtc_enable_symbol_export": "true",
        "rtc_enable_objc_symbol_export": "true",
        "treat_warnings_as_errors": "false",
    }


def ensure_ios_privacy_manifest(framework_dir: Path, env: dict[str, str]) -> None:
    manifest_path = framework_dir / "PrivacyInfo.xcprivacy"
    if not manifest_path.is_file():
        manifest_path.write_text(IOS_PRIVACY_MANIFEST_XML, encoding="utf-8")
        print(f"[INFO] Bundled fallback PrivacyInfo.xcprivacy into {framework_dir}", flush=True)
    else:
        print(f"[INFO] Upstream PrivacyInfo.xcprivacy already present in {framework_dir}", flush=True)
    run(["plutil", "-lint", str(manifest_path)], env=env)


def audit_ios_framework(framework_dir: Path, expected_arch: str, env: dict[str, str]) -> None:
    bin_path = framework_dir / "WebRTC"
    if not bin_path.is_file():
        raise FileNotFoundError(f"Missing WebRTC framework binary: {bin_path}")

    archs = run(["lipo", "-archs", str(bin_path)], env=env, capture=True).stdout.strip().split()
    if expected_arch not in archs:
        raise RuntimeError(f"iOS WebRTC.framework arch mismatch: expected {expected_arch}, got {archs}")

    info_plist = framework_dir / "Info.plist"
    if not info_plist.is_file():
        raise FileNotFoundError(f"Missing Info.plist in {framework_dir}")
    run(["plutil", "-lint", str(info_plist)], env=env)

    module_map = framework_dir / "Modules" / "module.modulemap"
    umbrella = framework_dir / "Headers" / "WebRTC.h"
    if not module_map.is_file() or not umbrella.is_file():
        raise FileNotFoundError(f"Incomplete framework headers/modules in {framework_dir}")

    otool_deps = run(["otool", "-L", str(bin_path)], env=env, capture=True).stdout
    print(otool_deps, flush=True)
    if "VideoToolbox.framework" not in otool_deps:
        raise RuntimeError("iOS WebRTC.framework does not link VideoToolbox.framework (hardware H.264 missing)")

    nm_out = run(["nm", "-gU", str(bin_path)], env=env, capture=True).stdout
    required_objc = [
        "_OBJC_CLASS_$_RTCPeerConnectionFactory",
        "_OBJC_CLASS_$_RTCDefaultVideoEncoderFactory",
        "_OBJC_CLASS_$_RTCVideoEncoderH264",
        "_OBJC_CLASS_$_RTCCVPixelBuffer",
        "_OBJC_CLASS_$_RTCVideoFrame",
        "_RTCInitializeSSL",
    ]
    for sym in required_objc:
        if sym not in nm_out:
            raise RuntimeError(f"Missing required iOS symbol '{sym}' in {bin_path}")

    lower_nm = nm_out.lower()
    for forbidden in ("avcodec_open", "x264_encoder", "wels_create_svc_encoder"):
        if forbidden in lower_nm:
            raise RuntimeError(f"Forbidden software H.264/FFmpeg symbol '{forbidden}' found in {bin_path}")

    print(
        f"[AUDIT] iOS WebRTC.framework ({expected_arch}) verified: VideoToolbox H.264 present, "
        f"all required ObjC/Swift symbols exported, 0 forbidden codec symbols.",
        flush=True,
    )


def patch_ios_subframeworks_if_needed(src_dir: Path, env: dict[str, str]) -> None:
    """Support iOS 26+ SDKs where Apple relocated UIUtilities.framework into System/Library/SubFrameworks."""
    try:
        sdk_path = run(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], env=env, capture=True).stdout.strip()
    except Exception:
        return
    if not sdk_path or not (Path(sdk_path) / "System" / "Library" / "SubFrameworks").is_dir():
        return

    ios_gn = src_dir / "build" / "config" / "ios" / "BUILD.gn"
    if not ios_gn.is_file():
        return
    text = ios_gn.read_text(encoding="utf-8")
    if "System/Library/SubFrameworks" in text:
        return

    m = re.search(r'(config\s*\(\s*"runtime_library"\s*\)\s*\{.*?ldflags\s*=\s*common_flags)', text, flags=re.S)
    if not m:
        raise RuntimeError(f"Could not locate config(\"runtime_library\") / ldflags = common_flags in {ios_gn}")

    addition = (
        "\n  # iOS 26+ SDK moved UIUtilities.framework under System/Library/SubFrameworks\n"
        "  cflags += [\n"
        '    "-iframework",\n'
        '    _sdk_root + "/System/Library/SubFrameworks",\n'
        "  ]\n"
        "  ldflags += [\n"
        '    "-F" + _sdk_root + "/System/Library/SubFrameworks",\n'
        "  ]"
    )
    new_text = text[:m.end()] + addition + text[m.end():]
    ios_gn.write_text(new_text, encoding="utf-8")
    print(f"[INFO] Patched {ios_gn} with System/Library/SubFrameworks for iOS 26+ SDK ({sdk_path})", flush=True)


def build_and_package_ios_xcframework(
    src_dir: Path,
    out_dir: Path,
    depot_tools: Path,
    version_str: str,
    milestone: str,
    upstream_rev: str,
    env: dict[str, str],
) -> Path:
    patch_ios_subframeworks_if_needed(src_dir, env)
    gn_bin = resolve_tool("gn", depot_tools)
    ninja_bin = resolve_tool("ninja", depot_tools)

    slices = [
        ("ios-arm64-device", "arm64", "device"),
        ("ios-arm64-simulator", "arm64", "simulator"),
    ]
    built_frameworks: list[Path] = []
    slice_gn_args: dict[str, dict[str, str]] = {}

    for slice_name, cpu, target_env in slices:
        build_dir = src_dir / "out" / slice_name
        build_dir.mkdir(parents=True, exist_ok=True)
        gn_args = compute_ios_slice_gn_args(cpu, target_env)
        slice_gn_args[slice_name] = gn_args
        args_gn_content = "\n".join(f"{k} = {v}" for k, v in gn_args.items()) + "\n"
        (build_dir / "args.gn").write_text(args_gn_content, encoding="utf-8")
        print(f"[INFO] Generated {build_dir / 'args.gn'}:\n{args_gn_content}", flush=True)

        run([gn_bin, "gen", str(build_dir)], cwd=src_dir, env=env)
        run([ninja_bin, "-C", str(build_dir), "framework_objc"], cwd=src_dir, env=env)

        fw_dir = build_dir / "WebRTC.framework"
        ensure_ios_privacy_manifest(fw_dir, env)
        audit_ios_framework(fw_dir, cpu, env)
        built_frameworks.append(fw_dir)

    stage_dir = out_dir / "_stage_ios_xcframework"
    if stage_dir.exists():
        shutil.rmtree(stage_dir)
    stage_dir.mkdir(parents=True)

    xcfw_path = stage_dir / "WebRTC.xcframework"
    cmd = ["xcodebuild", "-create-xcframework"]
    for fw_dir in built_frameworks:
        cmd.extend(["-framework", str(fw_dir)])
    cmd.extend(["-output", str(xcfw_path)])
    run(cmd, cwd=stage_dir, env=env)

    # Run Swift iOS compile-time API smoke test against the device slice
    swift_smoke = REPO_ROOT / "tests" / "ios_smoke_test.swift"
    if swift_smoke.is_file():
        run(
            [
                "xcrun",
                "-sdk",
                "iphoneos",
                "swiftc",
                "-typecheck",
                "-target",
                "arm64-apple-ios15.0",
                "-F",
                str(xcfw_path / "ios-arm64"),
                str(swift_smoke),
            ],
            cwd=stage_dir,
            env=env,
        )
        print("[AUDIT] iOS Swift API smoke test (WPortalIosRtcPlugin surface) passed.", flush=True)

    out_dir.mkdir(parents=True, exist_ok=True)
    zip_path = out_dir / "WebRTC.xcframework.zip"
    if zip_path.exists():
        zip_path.unlink()
    # Use system `zip -qry --symlinks` so Apple framework symlinks & bundle structure stay intact for SwiftPM.
    run(["zip", "-qry", "--symlinks", str(zip_path), "WebRTC.xcframework"], cwd=stage_dir, env=env)

    zip_sha256 = sha256_file(zip_path)
    manifest = {
        "name": "WebRTC.xcframework",
        "version": version_str,
        "target": "ios-xcframework",
        "webrtc_milestone": milestone,
        "webrtc_commit": upstream_rev,
        "built_at_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "host": f"{platform.system()}-{platform.machine()}",
        "archive": zip_path.name,
        "archive_size_bytes": zip_path.stat().st_size,
        "swiftpm_checksum": zip_sha256,
        "slices": [s[0] for s in slices],
        "gn_args": slice_gn_args,
    }
    manifest_path = out_dir / "WebRTC.xcframework.manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

    shutil.rmtree(stage_dir)
    print(
        f"[SUCCESS] Packaged {zip_path.name} ({zip_path.stat().st_size / (1024*1024):.2f} MB), "
        f"SwiftPM SHA-256={zip_sha256}",
        flush=True,
    )
    return zip_path


def run_smoke_test(target: str, stage_dir: Path, env: dict[str, str]) -> None:
    smoke_src = REPO_ROOT / "tests" / "smoke_test.c"
    work_dir = stage_dir / "_smoke"
    work_dir.mkdir(parents=True, exist_ok=True)
    inc_dir = stage_dir / "include"
    smoke_env = env.copy()
    smoke_env["WP_WEBRTC_TRACE"] = "1"

    if target == "windows-x64":
        exe = work_dir / "smoke_test.exe"
        shutil.copy2(stage_dir / "bin" / "wp_webrtc_bridge.dll", work_dir / "wp_webrtc_bridge.dll")
        run(
            [
                "cl.exe",
                "/nologo",
                "/MD",
                "/O2",
                f"/I{inc_dir}",
                str(smoke_src),
                f"/Fe:{exe}",
                "/link",
                str(stage_dir / "lib" / "wp_webrtc_bridge.lib"),
            ],
            cwd=work_dir,
            env=env,
        )
        fw_rule = "wportal_webrtc_smoke_test_in"
        subprocess.run(
            [
                "netsh", "advfirewall", "firewall", "add", "rule",
                f"name={fw_rule}", "dir=in", "action=allow", f"program={exe}", "enable=yes",
            ],
            check=False,
            capture_output=True,
        )
        try:
            run([str(exe)], cwd=work_dir, env=smoke_env)
        finally:
            subprocess.run(
                ["netsh", "advfirewall", "firewall", "delete", "rule", f"name={fw_rule}"],
                check=False,
                capture_output=True,
            )
    elif target == "linux-x64":
        exe = work_dir / "smoke_test"
        lib_dir = stage_dir / "lib"
        run(
            [
                "gcc",
                "-O2",
                "-pthread",
                f"-I{inc_dir}",
                str(smoke_src),
                f"-L{lib_dir}",
                "-lwp_webrtc_bridge",
                f"-Wl,-rpath,{lib_dir}",
                "-o",
                str(exe),
            ],
            cwd=work_dir,
            env=env,
        )
        run([str(exe)], cwd=work_dir, env=smoke_env)
    elif target in ("macos-arm64", "macos-x64"):
        host_arch = platform.machine().lower()
        want_arm = target == "macos-arm64"
        if (want_arm and host_arch not in ("arm64", "aarch64")) or (not want_arm and host_arch not in ("x86_64", "amd64")):
            print(f"[INFO] Skipping macOS smoke test for cross-compiled target '{target}' on host '{host_arch}'.", flush=True)
            return
        exe = work_dir / "smoke_test"
        lib_dir = stage_dir / "lib"
        run(
            [
                "clang",
                "-O2",
                f"-I{inc_dir}",
                str(smoke_src),
                f"-L{lib_dir}",
                "-lwp_webrtc_bridge",
                f"-Wl,-rpath,{lib_dir}",
                "-o",
                str(exe),
            ],
            cwd=work_dir,
            env=env,
        )
        run([str(exe)], cwd=work_dir, env=smoke_env)
    else:
        print(f"[INFO] Skipping host smoke test for cross-compiled target '{target}'.", flush=True)
        return

    shutil.rmtree(work_dir)


def package_artifact(
    target: str,
    build_dir: Path,
    out_dir: Path,
    version_str: str,
    milestone: str,
    upstream_rev: str,
    gn_args: dict[str, str],
    src_dir: Path,
    run_smoke: bool,
    env: dict[str, str],
) -> Path:
    spec = TARGET_SPECS[target]
    shared_name = spec["shared_name"]
    shared_src = build_dir / shared_name
    stage_dir = out_dir / f"_stage_{target}"
    if stage_dir.exists():
        shutil.rmtree(stage_dir)
    (stage_dir / "include").mkdir(parents=True)
    shutil.copy2(REPO_ROOT / "bridge" / "wp_webrtc_bridge.h", stage_dir / "include" / "wp_webrtc_bridge.h")
    shutil.copy2(REPO_ROOT / "LICENSE", stage_dir / "LICENSE")

    if spec["target_os"] == "win":
        import_lib_src = build_dir / "wp_webrtc_bridge.dll.lib"
        if not import_lib_src.exists():
            import_lib_src = build_dir / "wp_webrtc_bridge.lib"
        audit_windows_binary(shared_src, import_lib_src, env)
        (stage_dir / "bin").mkdir(parents=True)
        (stage_dir / "lib").mkdir(parents=True)
        shutil.copy2(shared_src, stage_dir / "bin" / "wp_webrtc_bridge.dll")
        shutil.copy2(import_lib_src, stage_dir / "lib" / "wp_webrtc_bridge.lib")
        primary_rel = "bin/wp_webrtc_bridge.dll"
    elif spec["target_os"] == "mac":
        audit_macos_binary(shared_src, target, env)
        (stage_dir / "lib").mkdir(parents=True)
        shutil.copy2(shared_src, stage_dir / "lib" / shared_name)
        primary_rel = f"lib/{shared_name}"
    else:
        audit_elf_binary(shared_src, target, src_dir, env)
        (stage_dir / "lib").mkdir(parents=True)
        shutil.copy2(shared_src, stage_dir / "lib" / shared_name)
        primary_rel = f"lib/{shared_name}"

    if run_smoke:
        run_smoke_test(target, stage_dir, env)

    primary_file = stage_dir / primary_rel
    manifest = {
        "name": "wp_webrtc_bridge",
        "version": version_str,
        "target": target,
        "webrtc_milestone": milestone,
        "webrtc_commit": upstream_rev,
        "built_at_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "host": f"{platform.system()}-{platform.machine()}",
        "binary": primary_rel,
        "binary_size_bytes": primary_file.stat().st_size,
        "binary_sha256": sha256_file(primary_file),
        "gn_args": gn_args,
    }
    (stage_dir / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

    out_dir.mkdir(parents=True, exist_ok=True)
    zip_path = out_dir / f"wp_webrtc_bridge-{target}.zip"
    with zipfile.ZipFile(zip_path, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        for fp in sorted(stage_dir.rglob("*")):
            if fp.is_file():
                zf.write(fp, fp.relative_to(stage_dir).as_posix())

    shutil.rmtree(stage_dir)
    print(f"[SUCCESS] Packaged {zip_path.name} ({zip_path.stat().st_size / (1024*1024):.2f} MB)", flush=True)
    return zip_path


def main() -> int:
    parser = argparse.ArgumentParser(description="Build WPortal pure C-ABI WebRTC bridge")
    parser.add_argument("--target", choices=sorted(TARGET_SPECS.keys()), required=True)
    parser.add_argument("--depot-tools", type=Path, required=True)
    parser.add_argument("--checkout-dir", type=Path, required=True)
    parser.add_argument("--out-dir", type=Path, default=REPO_ROOT / "dist")
    parser.add_argument("--milestone", default=(REPO_ROOT / "WEBRTC_MILESTONE").read_text(encoding="utf-8").strip())
    parser.add_argument("--version", default=(REPO_ROOT / "VERSION").read_text(encoding="utf-8").strip())
    parser.add_argument("--skip-sync", action="store_true", help="Reuse existing checkout without gclient sync")
    parser.add_argument("--smoke-test", action="store_true", help="Compile & execute pure C loopback smoke test")
    args = parser.parse_args()

    depot_tools = args.depot_tools.resolve()
    checkout_dir = args.checkout_dir.resolve()
    out_dir = args.out_dir.resolve()
    env = build_env(depot_tools)
    ensure_depot_tools_bootstrapped(depot_tools, env)
    env["DEPOT_TOOLS_UPDATE"] = "0"
    spec = TARGET_SPECS[args.target]
    version_tag = f"wportal-webrtc-{args.version}"

    if args.skip_sync:
        src_dir = checkout_dir / "src"
        upstream_rev = run(["git", "rev-parse", "HEAD"], cwd=src_dir, env=env, capture=True).stdout.strip()
    else:
        upstream_rev = sync_webrtc(checkout_dir, args.milestone, spec["target_os"], depot_tools, env)
        src_dir = checkout_dir / "src"

    if args.target == "ios-xcframework":
        build_and_package_ios_xcframework(
            src_dir=src_dir,
            out_dir=out_dir,
            depot_tools=depot_tools,
            version_str=args.version,
            milestone=args.milestone,
            upstream_rev=upstream_rev,
            env=env,
        )
        return 0

    inject_bridge(src_dir)

    build_dir = src_dir / "out" / args.target
    build_dir.mkdir(parents=True, exist_ok=True)
    gn_args = compute_gn_args(args.target, version_tag)
    args_gn_content = "\n".join(f"{k} = {v}" for k, v in gn_args.items()) + "\n"
    (build_dir / "args.gn").write_text(args_gn_content, encoding="utf-8")
    print(f"[INFO] Generated {build_dir / 'args.gn'}:\n{args_gn_content}", flush=True)

    gn_bin = resolve_tool("gn", depot_tools)
    ninja_bin = resolve_tool("ninja", depot_tools)
    run([gn_bin, "gen", str(build_dir)], cwd=src_dir, env=env)
    run([ninja_bin, "-C", str(build_dir), "wportal_bridge_all"], cwd=src_dir, env=env)

    package_artifact(
        target=args.target,
        build_dir=build_dir,
        out_dir=out_dir,
        version_str=args.version,
        milestone=args.milestone,
        upstream_rev=upstream_rev,
        gn_args=gn_args,
        src_dir=src_dir,
        run_smoke=args.smoke_test,
        env=env,
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
