#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build BALDUR Audio & Hexagon ADSP PAS archive (libBaldurAudio.a)."""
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

    output = tree / "build/baldur-audio"
    output.mkdir(parents=True, exist_ok=True)

    src_dir = device / "package/BaldurAudio"
    pkg_dir = device / "package"
    ipc_dir = device / "package/BaldurPlatformIpc"
    xnu_work = tree / ".cache/xnu-work"
    includes = [
        src_dir,
        pkg_dir,
        ipc_dir,
        xnu_work / "bsd",
        xnu_work / "osfmk",
        xnu_work / "libkern",
    ]

    sources = [
        (src_dir / "wuji_adsp_pas_proto.c", True, ["-Oz"]),
        (src_dir / "wuji_audio_gpr_proto.c", True, ["-Oz"]),
        (src_dir / "wuji_aw88480_proto.c", True, ["-Oz"]),
        (src_dir / "BaldurAudioGlue.cpp", False, ["-Oz"]),
        (src_dir / "BaldurMicHw.cpp", False, ["-Oz"]),
        # W01 covers the PAS object, including inlined SMEM accesses.
        (src_dir / "wuji_adsp_pas.cpp", False, ["-Oz", "-mllvm", "-aarch64-enable-ldst-opt=false"]),
        (src_dir / "wuji_aw88480.cpp", False, ["-Oz"]),
        (src_dir / "wuji_audio_service.cpp", False, ["-Oz"]),
        (src_dir / "wuji_audio.cpp", False, ["-Oz"]),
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
        target.check_object(obj.read_bytes(), path.name)
        objects.append(obj)

    coalesce_weak_for_fixup_chains(tree, output, objects)
    archive = output / "libBaldurAudio.a"
    pack_archive_and_invalidate(tree, archive, objects)
    print(f"Built {archive} ({len(objects)} objects)")


if __name__ == "__main__":
    main()
