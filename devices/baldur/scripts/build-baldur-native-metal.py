#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build an isolated A840 NativeMetal plugin and probes on the UniXNU macOS host.

Optional --r54 contains the original orig.GPU, orig.TRU and unixnu.toml.
No board configuration, system installation or boot partition is changed.
"""
import argparse
import hashlib
import os
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import zlib

DEVICE = Path(__file__).resolve().parents[1]
NATIVE = "7b8620cbd28a257d87d67d1ce3298dd4ad7f8911"
# ly666hhh/Mac27-for-OPPOpad5pro @ a957a9043d022c2d741e245d2c3c7dc59fbcf851
PATCHES = {
    "0016-a840-on-7b8620c.patch": "3bd52bd5653c2918afdad6165727fd0674c65928343047cc5934d3e8a4877cc7",
    "0019-a840-m6.3-a8xx-mip-null-sampler-descriptors.patch": "1651d91e3f0c12ba92517c069f9ae997d1dd569b303c26fc224caf77974c9eed",
    "0020-a840-ubwc6-fixes.patch": "dc826fee6104003592e7d12b85b0a9cf3487ee8927738b79f81b8cbcc979be05",
    "0021-a840-m6.5-ycbcr-drag-webkit.patch": "3fc4fce61bb22a53334556374596786ff29ed465bb883bd66ac30aaa52dcef6f",
}


def run(*args, **kw):
    subprocess.run(args, check=True, **kw)


def checked(path, digest):
    if hashlib.sha256(path.read_bytes()).hexdigest() != digest:
        raise ValueError(f"unexpected input: {path}")
    return path


def addon(path):
    """Keep existing file records including compression, permissions and alignment."""
    data = path.read_bytes()
    magic, count, flags, size = struct.unpack_from("<8sIIQ", data)
    if magic != b"NGPUADD2" or flags or size != len(data):
        raise ValueError(f"unexpected addon header: {path}")
    at, files = 24, {}
    for _ in range(count):
        start = at
        length, _, raw, packed = struct.unpack_from("<IIQQ", data, at)
        at += 24
        if not 1 < length <= 160 or data[at + length - 1]:
            raise ValueError("invalid addon path")
        name = data[at:at + length - 1].decode()
        at += (length + 7) & ~7
        if name in files or len(zlib.decompress(data[at:at + packed])) != raw:
            raise ValueError(name)
        at += (packed + 7) & ~7
        files[name] = data[start:at]
    if at != size:
        raise ValueError("unexpected addon length")
    return files



def edge_menu(menu):
    """The R54 template predates the two-cluster XNU scheduler."""
    # 0008 already enforces this vnode floor on >=2 GiB. DarwinBoot
    # consumes window-auto before XNU starts, so retain both memory options.
    old = " kern.maxvnodes=65536 "
    lines = [s for s in menu.splitlines() if s.startswith('args = "')]
    if len(lines) != 2:
        raise ValueError("expected the two original R54 command lines")
    for line in lines:
        args = line[len('args = "'):].removesuffix('"').split()
        for key in ("window-auto=0", "memory-outside=2", old.strip()):
            if [v for v in args if v.split("=")[0] == key.split("=")[0]] != [key]:
                raise ValueError(f"missing or ambiguous R54 argument {key}")
        if any(v.startswith("armcpu-edge=") for v in args):
            raise ValueError("unexpected armcpu-edge override")
    return menu.replace(old, " armcpu-edge=1 ")


def dual_menu(menu):
    # The two low-resolution DP buffers alias the manual overlay test buffers.
    # Keep that experiment on its own entry while touch stays on for every entry.
    header, touch, verbose = menu.split("[[entry]]")
    daily = verbose.replace('id = "verbose"', 'id = "xnu"')
    daily = daily.replace("macOS - Verbose Log", "macOS")
    daily = daily.replace(" -v baldur-early-console=1 ", " baldur-early-console=0 ")
    native = verbose.replace('id = "verbose"', 'id = "native"')
    native = native.replace("macOS - Verbose Log", "macOS - NativeMetal")
    native = native.replace("tu-debug=sysmem tu-cb=0", "tb-nm=1")
    overlay = touch.replace('id = "xnu"', 'id = "overlay"')
    overlay = overlay.replace("macOS - Multi-Touch", "macOS - DPU Overlay Test")
    if ("dp=2 tb-tpg=2 " not in daily or "dpu-overlay=1 " not in daily
            or "baldur-early-console=0 " not in daily or "dpu-overlay=2 " not in overlay):
        raise ValueError("unexpected R54 menu")
    return "[[entry]]".join([header, daily, verbose, native, overlay])


def dual_plugin(out, new):
    """Use a distinct bundle and executable so both menu choices work on persistent Data."""
    import plistlib
    import shutil

    name = "BaldurNativeMetal"
    bundle = out / (name + ".bundle")
    shutil.copytree(out / "NativeAdrenoMetal.bundle", bundle)
    info = bundle / "Contents/Info.plist"
    plist = plistlib.loads(info.read_bytes())
    (bundle / "Contents/MacOS" / plist["CFBundleExecutable"]).rename(bundle / "Contents/MacOS" / name)
    plist.update(CFBundleExecutable=name, CFBundleIdentifier="org.unixnu.baldur.NativeMetal")
    info.write_bytes(plistlib.dumps(plist))
    run("codesign", "--force", "--sign", "-", "--pagesize", "4096", bundle)
    run("codesign", "--verify", "--strict", bundle)

    def record(path, mode, data):
        def aligned(blob):
            return blob + bytes(-len(blob) % 8)
        encoded = path.encode() + b"\0"
        packed = zlib.compress(data, 9)
        if len(encoded) > 160:
            raise ValueError(path)
        new[path] = (struct.pack("<IIQQ", len(encoded), mode, len(data), len(packed))
                     + aligned(encoded) + aligned(packed))

    for path in sorted(p for p in bundle.rglob("*") if p.is_file()):
        record("GPUBundles/" + path.relative_to(out).as_posix(),
               0o755 if path.parent.name == "MacOS" else 0o644, path.read_bytes())
    record("GPUBundles/" + name + ".publish", 0o644, b"1\n")


def merge_r54(base, scripts, dual=False, edge=False):
    original = checked(base / "orig.GPU", "8c33661520a0fbda91e730e2a358d588b2bb65e3f696ee459bb2af9976ef4b7d")
    trust = checked(base / "orig.TRU", "74237f2d74f632cbd10a1e13a9eccbbb55a47aad41622a476a2ee9e7175b4d39")
    old, new = addon(original), addon(Path("gpu-only.addon"))
    def gpu(name):
        return (name.startswith(("GPUBundles/NativeAdrenoMetal.", "Applications/Shader Cache.app/"))
                or name == "Library/LaunchAgents/org.unixnu.ShaderCache.register.plist")
    keep = {k: v for k, v in old.items() if not gpu(k)}
    if len(keep) != 33 or len(new) != 6 or not all(map(gpu, new)):
        raise ValueError("unexpected GPU package layout")
    if dual:
        keep, new = old, {}
        dual_plugin(Path.cwd(), new)
    body = b"".join(new.values()) + b"".join(keep.values())
    result = Path("native.GPU")
    result.write_bytes(struct.pack("<8sIIQ", b"NGPUADD2", len(new)+len(keep), 0, 24+len(body)) + body)
    if addon(result) != {**new, **keep}:
        raise ValueError("addon round trip failed")

    # Preserve the three OS modules byte for byte. Replace the entire owner module.
    data = trust.read_bytes()
    _, a, b, c, d = struct.unpack_from("<5I", data)
    Path("base.TRU").write_bytes(struct.pack("<4I", 3, a-4, b-4, c-4) + data[a:d])
    hashes = runpy.run_path(str(scripts / "build-boot-runtime.py"))["addon_hashes"]
    before = hashes(original, Path("audit-old"))
    after = hashes(result, Path("audit-native"))
    if before != [data[i:i+20].hex() for i in range(d+24, len(data), 24)] or len(after) != (18 if dual else 13):
        raise ValueError("unexpected owner module")
    run(sys.executable, scripts / "trust-append-module.py", "base.TRU", "native.TRU", *after)
    if Path("native.TRU").read_bytes()[a:d] != data[a:d]:
        raise ValueError("OS trust modules changed")
    run("codesign", "--verify", "--strict", "audit-native/GPUBundles/NativeAdrenoMetal.bundle")
    if dual:
        if not set(before).issubset(after):
            raise ValueError("R54 signatures changed")
        run("codesign", "--verify", "--strict", "audit-native/GPUBundles/BaldurNativeMetal.bundle")
    menu = (base / "unixnu.toml").read_text()
    if menu.count("tu-debug=sysmem tu-cb=0") != 2:
        raise ValueError("expected both R54 entries")
    if edge:
        menu = edge_menu(menu)
    if dual:
        Path("unixnu.toml").write_text(dual_menu(menu))
        return
    menu = menu.replace("tu-debug=sysmem tu-cb=0 ", "", 1)
    Path("unixnu.toml").write_text(menu.replace("tu-debug=sysmem tu-cb=0", "baldur-a840-watch=1"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("tree", "native", "patch-dir", "out", "r54"):
        parser.add_argument("--"+key, type=lambda p: Path(p).resolve(), required=key != "r54")
    parser.add_argument("--dual", action="store_true", help="keep R54 and add a NativeMetal boot entry")
    parser.add_argument("--edge", action="store_true", help="enable ArmCpu completion on an Edge kernel (R65+)")
    parser.add_argument("--planner-cache", action="store_true",
                        help="test generation-stamped resource and read caches from NativeMetal PR 100")
    parser.add_argument("--texture-key-cache", action="store_true",
                        help="test reuse of the private texture shape in the render descriptor key")
    parser.add_argument("--buffer-shape", action="store_true",
                        help="reuse the private descriptor shape on directly pinned linear views (includes --texture-key-cache)")
    parser.add_argument("--descriptor-snapshot", action="store_true",
                        help="compare A840 texture inputs directly and publish the descriptor once (includes --texture-key-cache)")
    parser.add_argument("--pass-index", action="store_true",
                        help="test indexed pre-pass resource lookup with exact-key collision handling")
    parser.add_argument("--retained-cache", action="store_true",
                        help="reduce retained object cache collisions within each command buffer")
    parser.add_argument("--air-hoist", action="store_true",
                        help="skip identical A840 IR3 retries for unchanged uniform load hoists")
    parser.add_argument("--air-occupancy", action="store_true",
                        help="skip A840 occupancy retries at full single-wave occupancy (includes --air-hoist)")
    parser.add_argument("--reloc-index", action="store_true",
                        help="build the A840 PM4 relocation index only on demand")
    parser.add_argument("--pm4-packets", action="store_true",
                        help="share A840 packet register checks across the PM4 writer")
    parser.add_argument("--scissor-only", action="store_true",
                        help="reuse unchanged A840 viewport state for SYSMEM scissor updates")
    parser.add_argument("--private-bgra", action="store_true",
                        help="try uncompressed tiling on selected A840 private BGRA8 render targets")
    parser.add_argument("--function-clone", action="store_true",
                        help="retain UBO specialization fields on cached compiled-function copies")
    parser.add_argument("--nocopy-usage", action="store_true",
                        help="check VM permissions for no-copy textures of unspecified usage")
    parser.add_argument("--block-region", action="store_true",
                        help="copy a linear compressed texture level without overwriting other mips")
    parser.add_argument("--direct-index", action="store_true",
                        help="index direct access records on misses in large Metal batches")
    parser.add_argument("--ws-timeline", action="store_true",
                        help="record main-thread spans during the WindowServer CPU sample")
    parser.add_argument("--ws-work", action="store_true",
                        help="sample CPU-side WindowServer packet counts (includes --ws-timeline)")
    parser.add_argument("--submission-timing", action="store_true",
                        help="include CPU phase diagnostics for isolated probes (BALDUR_NATIVE_PHASES=1)")
    parser.add_argument("--owned-cache", action="store_true",
                        help="use WC+NC dsb sy instead of per-line dc cvac/civac on BaldurA840 owned BOs and narrow Layer 1 clean rules")
    parser.add_argument("--visual-fixes", action="store_true",
                        help="allow A840 compute branchstack=64 and invalidate non-WS GPU-written direct IOSurfaces on fence retire")
    parser.add_argument("--sync-fastpath", action="store_true",
                        help="unlock BO_FREE with deferred non-ex worker, skip unused IOSurfaceGetSeed, inline drain takeover, and fix dual-display CA pacing")
    parser.add_argument("--direct-ios-fast-inv", action="store_true",
                        help="unroll dc civac 8x, run 4-thread parallel arm64e dc civac outside Rust mutex on >=4 MiB direct IOSurfaces, and dedup/gate capFence")
    parser.add_argument("--a840-private-ubwc6", action="store_true",
                        help="enable Adreno 840 Private 1x 2D render-target UBWC 6 compression (256..4096 RGBA16F/BGRA8/RGBA8)")
    parser.add_argument("--a840-gmem-18mib", action="store_true",
                        help="enable Adreno 840 18 MiB on-chip GMEM binning/tiling (usable 0xFCC000; kill-switch NATIVE_METAL_DISABLE_GMEM / BALDUR_A840_DISABLE_GMEM / /tmp/nm_disable_gmem)")
    parser.add_argument("--a840-weather-route", action="store_true",
                        help="enable runtime selective WindowServer FB-fetch SYSMEM routing (/tmp/baldur_ws_route / BALDUR_WS_ROUTE) and A840 scheduled-present A/B (/tmp/baldur_sched_present / BALDUR_WEATHER_SCHED=1)")
    parser.add_argument("--r169-gl-a840", action="store_true",
                        help="R169: A840 GMEM entry WFI + SYSMEM CCU clean-before-invalidate + 165Hz CA pacing + GL depth=2 pacing + GL shared-event GPU fence sync")
    args = parser.parse_args()
    if args.buffer_shape and args.descriptor_snapshot:
        parser.error("--buffer-shape and --descriptor-snapshot select different descriptor caches")
    if (args.dual or args.edge) and not args.r54:
        parser.error("--dual and --edge require --r54")
    scripts, out = args.tree / "scripts", args.out
    patches = [checked(args.patch_dir / k, v) for k, v in PATCHES.items()]
    out.mkdir(parents=True, exist_ok=False)
    os.chdir(out)
    src = out / "NativeMetal"
    run("git", "clone", "-q", "--no-checkout", "--no-hardlinks", args.native, src)
    run("git", "checkout", "-q", "--detach", NATIVE, cwd=src)
    for patch in patches:
        run("git", "apply", "--whitespace=nowarn", patch, cwd=src)
    # 0016 carries the new test in CRLF. Keep the board patch LF and reviewable.
    test = src / "cpp/pm4-a740/tests/pm4_a8xx_test.cpp"
    test.write_bytes(test.read_bytes().replace(b"\r\n", b"\n"))
    run("git", "apply", DEVICE / "patches/native-metal/baldur-a840.patch", cwd=src)
    run("git", "apply", DEVICE / "patches/native-metal/baldur-pass-timing.patch", cwd=src)
    if args.planner_cache:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-planner.patch", cwd=src)
    if args.texture_key_cache or args.descriptor_snapshot or args.buffer_shape:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-texture.patch", cwd=src)
    if args.pass_index:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-pass-index.patch", cwd=src)
    if args.retained_cache:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-retained-cache.patch", cwd=src)
    if args.air_hoist or args.air_occupancy:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-air-hoist.patch", cwd=src)
    if args.air_occupancy:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-air-occupancy.patch", cwd=src)
    if args.reloc_index:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-reloc-index.patch", cwd=src)
    if args.pm4_packets:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-packets.patch", cwd=src)
    if args.scissor_only:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-scissor.patch", cwd=src)
    if args.private_bgra:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-private-bgra.patch", cwd=src)
    if args.function_clone:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-function-clone.patch", cwd=src)
    if args.nocopy_usage:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-nocopy-usage.patch", cwd=src)
    if args.block_region:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-block-region.patch", cwd=src)
    if args.direct_index:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-direct-index.patch", cwd=src)
    if args.ws_timeline or args.ws_work:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-ws-timeline.patch", cwd=src)
    if args.ws_work:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-ws-work.patch", cwd=src)
    if args.submission_timing:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-submission-timing.patch", cwd=src)
    if args.buffer_shape:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-buffer-shape.patch", cwd=src)
    if args.descriptor_snapshot:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-descriptor-snapshot.patch", cwd=src)
    if args.owned_cache:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-owned-cache.patch", cwd=src)
    if args.visual_fixes:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-a840-visual-fixes.patch", cwd=src)
    if args.sync_fastpath:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-sync-fastpath.patch", cwd=src)
    if args.direct_ios_fast_inv:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-direct-ios-fast-inv.patch", cwd=src)
    if args.a840_private_ubwc6:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-a840-private-ubwc6.patch", cwd=src)
    if args.a840_gmem_18mib:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-a840-gmem-18mib.patch", cwd=src)
    if args.a840_weather_route:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-a840-weather-route.patch", cwd=src)
    if args.r169_gl_a840:
        run("git", "apply", DEVICE / "patches/native-metal/baldur-r169-gl-a840.patch", cwd=src)
    # Only host-mock and NM_V2_HOST_TEST consume BALDUR_HOST_A840=1.
    run("git", "apply", DEVICE / "patches/native-metal/baldur-host-a840.patch", cwd=src)
    run(sys.executable, "-c", "from pathlib import Path; from tools.run_cpp_tests import "
        "run_pm4_a8xx_tests; run_pm4_a8xx_tests(Path.cwd())", cwd=src)
    bundle = out / "NativeAdrenoMetal.bundle"
    run(sys.executable, scripts / "build-native-metal-plugin.py", "--target", "macos27",
        "--pagesize", "4096", "--source", src, "--out", bundle, "--work", out / "work",
        "--no-seed-cache", cwd=args.tree)
    run("codesign", "--verify", "--strict", bundle)
    for source, target in (("baldur-native-probe.mm", "baldur-native-probe"), ("baldur-gpu-rotate.mm", "rotate-ab")):
        run("xcrun", "--sdk", "macosx", "clang++", "-target", "arm64e-apple-macos27.0",
            "-O2", "-std=c++17", "-fobjc-arc", "-framework", "Foundation", "-framework", "Metal",
            "-framework", "IOKit", "-framework", "IOSurface", "-I", args.tree / "drivers/GopFramebuffer", "-DBALDUR_NATIVE_STANDALONE=1",
            DEVICE / "scripts" / source, "-o", target)
        run("codesign", "--force", "--sign", "-", "--pagesize", "4096", target)
        run("codesign", "--verify", "--strict", target)
    run(sys.executable, scripts / "make-gpu-addon.py", "--publish", "--no-daemon",
        "--prefix", "GPUBundles", "--allow-no-shader-cache", "gpu-only.addon",
        env=dict(os.environ, COPYFILE_DISABLE="1", ADRENO_PLUGIN_DIR=str(out)))
    if args.r54:
        merge_r54(args.r54, scripts, args.dual, args.edge)


if __name__ == "__main__":
    main()
