#!/usr/bin/env python3
"""Add Xcode 27.3-reviewed prelink anchors for the pinned 24A446 kernelcache.

XnuPrelink's matcher loads reviewed ABI identities from
`kits/XnuPrelink/fixtures/fileset-24A446-symbols.json`. Three small kernel
leaves (_thread_tid, _absolutetime_to_microtime, _microuptime) are called by
several startup kexts but are not identified there; with Apple clang 21 they
add seven stubbed call sites over the recorded baseline policy. Adding their
reviewed identities maps those call sites instead of weakening the regression
policy. Idempotent and pinned to the exact kernelcache SHA-256.
"""
import argparse
import json
from pathlib import Path

KERNELCACHE_SHA256 = "38e6d9fa5f789b8228f4617ef4c6d2a3fd8ab564abdc9b62920f1db53fc1780a"

ENTRIES = [
    {
        "original": "0xfffffe000ad94128",
        "original_size": 16,
        "original_sha256": "486f0d0485670e933a6986389c215972ab15ae46a265bfa627f24f6f43ee3ab1",
        "native_symbol": "_thread_tid",
        "evidence": "Returns *(uint64_t*)(thread + 0x4f0) with a NULL guard (paciasp; cbz x0; ldr x0, [x0, #0x4f0]; ret). Reference kernel orders this 16-byte leaf between _thread_set_cpulimit and _thread_set_tag as _thread_tid; native build retains the identical tail with offset 0x7f0.",
    },
    {
        "original": "0xfffffe000aecefa8",
        "original_size": 44,
        "original_sha256": "6f1744dde3598b03551a1ddb013d3ff04536b4a8cfb9bd4a14675c747b1e1027",
        "native_symbol": "_absolutetime_to_microtime",
        "evidence": "Loads the global clock scale factor, stores [x0] = factor, then [x0] = (factor * (int32_t)[x0+8]) >> 32. Reference kernel orders this leaf between _clock_get_system_nanotime and the next clock routine as _absolutetime_to_microtime; native 56-byte body preserves the same arithmetic.",
    },
    {
        "original": "0xfffffe000b29e1b8",
        "original_size": 80,
        "original_sha256": "7661e38afecd6803620d5e2c034796df916bb7de474be815001ee871929233c7",
        "native_symbol": "_microuptime",
        "evidence": "Reads TPIDR_EL1/per-CPU data with an invariant loop, combines the CPU tick value with the global clock scale factor and writes two 32-bit words to [x0]. Reference kernel orders this 80-byte leaf between _getitimer and _timevalsub as _microuptime; native body performs the same computation.",
    },
]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--unixnu", type=Path, default=Path("../UniXNU"),
                        help="Path to the UniXNU checkout (default: ../UniXNU)")
    args = parser.parse_args()
    fixture = args.unixnu / "kits/XnuPrelink/fixtures/fileset-24A446-symbols.json"
    if not fixture.is_file():
        raise SystemExit("Reviewed anchors fixture not found: %s" % fixture)
    data = json.loads(fixture.read_text(encoding="utf-8"))
    pinned = data.get("inputs", {}).get("kernelcache_sha256")
    if pinned != KERNELCACHE_SHA256:
        print("prelink anchors: kernelcache %s is not the pinned 24A446 baseline; skipping" % pinned)
        return 0
    functions = data.setdefault("functions", [])
    existing = {(entry.get("original") or "").lower() for entry in functions}
    added = 0
    for entry in ENTRIES:
        if entry["original"].lower() not in existing:
            functions.append(entry)
            existing.add(entry["original"].lower())
            added += 1
    if added:
        fixture.write_text(json.dumps(data, indent=1) + "\n", encoding="utf-8")
    print("prelink anchors: %d added, %d total" % (added, len(functions)))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
