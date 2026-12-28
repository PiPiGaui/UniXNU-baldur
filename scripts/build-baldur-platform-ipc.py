#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build BALDUR (TB323FU / SM8850P) shared Platform IPC, Power, I2C, UFS FAT & SCMI CPUFreq archive."""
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
    c_record = load_compile_record(tree, "bsd/DEVELOPMENT/bsd_init.o.json")
    processor_record = load_compile_record(tree, "osfmk/DEVELOPMENT/processor.o.json")
    cxx_record = load_compile_record(tree, "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json")

    src_dir = device / "package/BaldurPlatformIpc"
    pkg_dir = device / "package"
    output = tree / "build/baldur-platform-ipc"
    output.mkdir(parents=True, exist_ok=True)

    includes = [
        output,
        src_dir,
        pkg_dir,
        tree / ".cache/xnu-work/osfmk",
        tree / ".cache/xnu-work/libkern",
    ]
    common_flags = [
        "-Wno-sign-conversion",
        "-Wno-shorten-64-to-32",
        "-Wno-missing-field-initializers",
        "-Wno-unused-function",
    ]

    # Keep W01 auditable across CPUCP TX/RX and the sleep counter reader.
    # Match BaldurDpu13 for the three objects that access these windows.
    def flags_for(name: str) -> list[str]:
        if name in ("BaldurScmiMemlatProto.c", "BaldurScmiMemlat.cpp", "BaldurSleep.cpp"):
            return common_flags + ["-mllvm", "-aarch64-enable-ldst-opt=false"]
        return common_flags

    c_sources = [
        "BaldurCpuIdle.c",
        "BaldurGccArbiter.c",
        "BaldurGeniI2c.c",
        "BaldurQcomSmem.c",
        "BaldurQcomSmp2p.c",
        "BaldurQcomGlink.c",
        "BaldurQcomQmp.c",
        "BaldurQcomRpmh.c",
        "BaldurQcomQrtr.c",
        "BaldurQcomMdt.c",
        "BaldurUfsFat.c",
        "BaldurUfsSuperExt4.c",
        "BaldurScmiCpufreqProto.c",
        "BaldurScmiMemlatProto.c",
    ]
    cxx_sources = [
        "BaldurPowerMgr.cpp",
        "BaldurIpcc.cpp",
        "BaldurScmiCpufreq.cpp",
        "BaldurScmiMemlat.cpp",
        "BaldurSleep.cpp",
    ]

    objects: list[Path] = []
    for name in c_sources:
        path = src_dir / name
        obj = output / (path.stem + ".o")
        record = processor_record if name == "BaldurCpuIdle.c" else c_record
        cmd = build_compile_cmd(record, path, obj, includes, flags_for(name), c_only=True)
        res = subprocess.run(cmd, cwd=record["directory"], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (output / f"{path.stem}.log").write_text(res.stdout)
        if res.returncode:
            raise SystemExit(f"{path.name} compile failed:\n{res.stdout[-6000:]}")
        target.check_object(obj.read_bytes(), path.name)
        objects.append(obj)

    for name in cxx_sources:
        path = src_dir / name
        obj = output / (path.stem + ".o")
        cmd = build_compile_cmd(cxx_record, path, obj, includes, flags_for(name), c_only=False)
        res = subprocess.run(cmd, cwd=cxx_record["directory"], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (output / f"{path.stem}.log").write_text(res.stdout)
        if res.returncode:
            raise SystemExit(f"{path.name} compile failed:\n{res.stdout[-6000:]}")
        target.check_object(obj.read_bytes(), path.name)
        objects.append(obj)

    coalesce_weak_for_fixup_chains(tree, output, objects, "baldur-platform-ipc")
    pack_archive_and_invalidate(tree, output / "libBaldurPlatformIpc.a", objects, "platform-ipc")


if __name__ == "__main__":
    main()
