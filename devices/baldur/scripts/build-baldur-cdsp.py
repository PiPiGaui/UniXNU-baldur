#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build BALDUR SM8850P Hexagon HTP v81 Compute DSP / NPU archive (libBaldurCdsp.a)."""
from __future__ import annotations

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

    output = tree / "build/baldur-cdsp"
    output.mkdir(parents=True, exist_ok=True)

    src_dir = device / "package/BaldurCdsp"
    pkg_dir = device / "package"
    ipc_dir = device / "package/BaldurPlatformIpc"
    dpu_dir = device / "package/BaldurDpuDisplay"
    aud_dir = device / "package/BaldurAudio"
    xnu_work = tree / ".cache/xnu-work"
    includes = [
        output,
        src_dir,
        pkg_dir,
        ipc_dir,
        dpu_dir,
        aud_dir,
        xnu_work / "bsd",
        xnu_work / "osfmk",
        xnu_work / "libkern",
    ]
    common_flags = [
        "-Oz",
        "-Wno-sign-conversion",
        "-Wno-shorten-64-to-32",
        "-Wno-missing-field-initializers",
        "-Wno-unused-function",
    ]

    sources = [
        (src_dir / "BaldurCdspProto.c", True),
        (src_dir / "BaldurCdspMmu.c", True),
        (src_dir / "BaldurCdspPas.cpp", False),
        (src_dir / "BaldurCdspService.cpp", False),
    ]

    objects: list[Path] = []
    for path, is_c in sources:
        rec = c_rec if is_c else cxx_rec
        obj = output / f"{path.stem}.o"
        cmd = build_compile_cmd(rec, path, obj, includes, common_flags, c_only=is_c)
        res = subprocess.run(
            cmd,
            cwd=rec["directory"],
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )
        (output / f"{path.stem}.log").write_text(res.stdout)
        if res.returncode:
            raise SystemExit(f"{path.name} compile failed:\n{res.stdout[-6000:]}")
        target.check_object(obj.read_bytes(), path.name)
        objects.append(obj)

    coalesce_weak_for_fixup_chains(tree, output, objects, "baldur-cdsp")
    archive = output / "libBaldurCdsp.a"
    pack_archive_and_invalidate(tree, archive, objects, "cdsp")
    print(f"Built {archive} ({len(objects)} objects)")


if __name__ == "__main__":
    main()
