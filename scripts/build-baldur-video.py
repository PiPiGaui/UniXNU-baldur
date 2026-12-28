#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build BALDUR SM8850P Iris VPU 4.0 Phase-0 archive (libBaldurVideo.a)."""
from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from baldur_archive_util import (
    build_compile_cmd,
    coalesce_weak_for_fixup_chains,
    load_compile_record,
    load_helper,
    pack_archive_and_invalidate,
    resolve_context,
)


def main() -> None:
    device, tree, framework, _ = resolve_context()
    target = load_helper("kernel_target", framework / "scripts/kernel_target.py")
    cxx_rec = load_compile_record(tree, "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")
    c_rec = load_compile_record(tree, "osfmk/DEVELOPMENT/startup.o.json")

    output = tree / "build/baldur-video"
    output.mkdir(parents=True, exist_ok=True)

    src_dir = device / "package/BaldurVideo"
    pkg_dir = device / "package"
    ipc_dir = device / "package/BaldurPlatformIpc"
    dpu_dir = device / "package/BaldurDpuDisplay"
    aud_dir = device / "package/BaldurAudio"
    svc_dir = device / "package/BaldurMacos27Services"
    xnu_work = tree / ".cache/xnu-work"
    includes = [
        output, src_dir, pkg_dir, ipc_dir, dpu_dir, aud_dir, svc_dir,
        xnu_work / "osfmk", xnu_work / "libkern",
    ]

    vt_flags = ["-Oz", "-DQCOM_IRIS_HEAP_TABLES=1",
                "-UQCOM_IRIS_ENABLE_ENCODER", "-UVT_NATIVE_KEXT", "-DVT_NATIVE_KEXT=0"]
    sources = [
        (src_dir / "BaldurIrisClock.c", True, ["-Oz"]),
        (src_dir / "BaldurIrisVpu4x.c", True, ["-Oz"]),
        (src_dir / "BaldurIrisHfiGen2.c", True, ["-Oz"]),
        (src_dir / "BaldurIrisMmu.c", True, ["-Oz"]),
        (src_dir / "BaldurIrisBufVpu4x.c", True, ["-Oz"]),
        (src_dir / "BaldurIrisSession.c", True, ["-Oz"]),
        (src_dir / "BaldurIrisPhase0.cpp", False, ["-Oz"]),
        (src_dir / "BaldurIrisMedia.cpp", False, vt_flags),
        # Match the DPU object policy for W01, including inlined plist and replay helpers.
        (src_dir / "VtHost.cpp", False, vt_flags + ["-mllvm", "-aarch64-enable-ldst-opt=false"]),
        (src_dir / "VtParavirt.cpp", False, vt_flags),
    ]

    objects: list[Path] = []
    for path, is_c, extra in sources:
        rec = c_rec if is_c else cxx_rec
        obj = output / f"{path.stem}.o"
        cmd = build_compile_cmd(rec, path, obj, includes, extra, c_only=is_c)
        res = subprocess.run(cmd, cwd=rec["directory"], text=True,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (output / f"{path.stem}.log").write_text(res.stdout)
        if res.returncode:
            raise SystemExit(f"{path.name} compile failed:\n{res.stdout[-6000:]}")
        if path.name == "VtParavirt.cpp":
            late = output / "VtParavirt.late.o"
            objcopy = (
                shutil.which("llvm-objcopy")
                or "/opt/homebrew/opt/llvm/bin/llvm-objcopy"
            )
            subprocess.run(
                [
                    objcopy,
                    "--remove-section=__DATA,__mod_init_func",
                    "--globalize-symbol=__GLOBAL__sub_I_VtParavirt.cpp",
                    str(obj),
                    str(late),
                ],
                check=True,
            )
            obj = late
        target.check_object(obj.read_bytes(), path.name)
        objects.append(obj)

    coalesce_weak_for_fixup_chains(tree, output, objects)
    archive = output / "libBaldurVideo.a"
    pack_archive_and_invalidate(tree, archive, objects)
    print(f"Built {archive} ({len(objects)} objects)")


if __name__ == "__main__":
    main()
