#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the baldur (TB323FU / SM8850P) DPU v13.0 Display + AW99706A Backlight archive (libBaldurDpuDisplay.a)."""
from __future__ import annotations

import json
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

ARCHIVE_DIR = Path("build/baldur-dpu-display")
ARCHIVE_NAME = "libBaldurDpuDisplay.a"


def main() -> None:
    device, tree, framework, _ = resolve_context()
    target = load_helper("kernel_target", framework / "scripts/kernel_target.py")

    output = tree / ARCHIVE_DIR
    output.mkdir(parents=True, exist_ok=True)

    c_rec = load_compile_record(tree, "osfmk/DEVELOPMENT/startup.o.json")
    cpp_rec = load_compile_record(tree, "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")

    dpu_dir = device / "package/BaldurDpuDisplay"
    ipc_dir = device / "package/BaldurPlatformIpc"
    pkg_dir = device / "package"

    includes = [
        dpu_dir,
        ipc_dir,
        pkg_dir,
        tree / ".cache/xnu-work/osfmk",
        tree / ".cache/xnu-work/libkern",
    ]
    sources = [
        dpu_dir / "BaldurDpuProto.c",
        dpu_dir / "BaldurDpu13.cpp",
        dpu_dir / "BaldurAw99706Backlight.cpp",
    ]

    objects: list[Path] = []
    for path in sources:
        is_c = path.suffix == ".c"
        rec = c_rec if is_c else cpp_rec
        obj = output / (path.stem + ".o")
        # Keep W01 auditable across this entire mixed MMIO / state object.
        # The AArch64 load/store optimizer folds updates into indexed accesses.
        extra = ["-mllvm", "-aarch64-enable-ldst-opt=false"] if path.stem == "BaldurDpu13" else []
        cmd = build_compile_cmd(rec, path, obj, includes, extra, c_only=is_c)
        (output / f"{path.stem}.command.json").write_text(json.dumps(cmd, indent=2) + "\n")
        res = subprocess.run(cmd, cwd=rec["directory"], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (output / f"{path.stem}.log").write_text(res.stdout)
        if res.returncode:
            raise SystemExit(f"{path.name} compile failed:\n{res.stdout[-8000:]}")
        target.check_object(obj.read_bytes(), path.name)
        objects.append(obj)

    coalesce_weak_for_fixup_chains(tree, output, objects, label="baldur-dpu-display")
    pack_archive_and_invalidate(tree, output / ARCHIVE_NAME, objects, "dpu-display")
    print(f"BaldurDpuDisplay built from {dpu_dir} ({len(objects)} objects)")


if __name__ == "__main__":
    main()
