#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline repository audit for UniXNU-baldur (TB323FU, Format 2 device repo).

Checks, all offline and with the Python standard library only:
  1. no forbidden binary blobs (.efi/.fd/.img/.age/.bin/.mbn/.fw/...), private
     keys or access tokens, and no legacy TB322FC/SM8750 identifiers in
     configuration or source files;
  2. every TOML file parses; every GitHub Actions workflow parses as YAML when
     PyYAML is installed (otherwise a structural fallback check runs);
  3. every Python file under scripts/, tools/, package/ and firmware/ compiles;
  4. dts/baldur.dts compiles with dtc when dtc is installed;
  5. references are self-consistent: feeds.toml local sources exist, the device
     tree source and include dirs exist, defconfigs and config fragments exist,
     every local patch_series entry and every patch listed in a series exists,
     component:<ID> archive entries are selected components, local
     build-baldur-*.py builders exist and build-baldur-armcpu.py follows
     component:ArmCpu, firmware overlay/preflight paths and userdata geometry
     are sane for both the default profile and each [os_overrides] profile;
  6. .gitignore blocks local.toml, firmware/binary extensions, dumps, out,
     upstream, build and .cache; proprietary-files.txt lists the four
     gen80200_* inputs; required CI workflows exist and carry no REPLACE
     placeholders.

Exit code 0 when no error is found; dtc/YAML checks are skipped with a notice
when the tool is absent.
"""
from __future__ import annotations

import argparse
import py_compile
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

try:  # Python 3.11+
    import tomllib
except ModuleNotFoundError:  # pragma: no cover
    import tomli as tomllib  # type: ignore

ROOT = Path(__file__).resolve().parents[1]
SELF = Path(__file__).resolve()

SKIP_TOP = {".git", ".work", ".cache", ".venv", "node_modules", "out", "build", "dumps", "upstream"}
SKIP_PARTS = {"__pycache__", ".mypy_cache", ".pytest_cache"}

FORBIDDEN_EXTS = {
    ".efi", ".fd", ".img", ".dmg", ".ipsw", ".dbr", ".macho", ".age", ".bin",
    ".key", ".dtb", ".elf", ".mbn", ".fw", ".p12", ".pfx", ".jks", ".keystore",
    ".zip",
}

SECRET_PATTERNS = [
    re.compile(r"AGE-SECRET-KEY-" r"1[0-9A-Z]+"),
    re.compile(r"ghp_" r"[A-Za-z0-9]{20,}"),
    re.compile(r"github_pat_" r"[A-Za-z0-9_]{20,}"),
    re.compile(r"gh[ousr]_" r"[A-Za-z0-9]{20,}"),
    re.compile(r"-----BEGIN " r"(?:RSA |EC |DSA |OPENSSH |ENCRYPTED )?PRIVATE KEY-----"),
]

# Legacy y700g5 hardware identifiers that must not leak into this board.
LEGACY_TOKENS = ("tb" "322fc", "sm" "8750", "0x" "16000000", "0x" "16080000")
LEGACY_RE = re.compile("|".join(re.escape(t) for t in LEGACY_TOKENS), re.IGNORECASE)

GITIGNORE_REQUIRED = [
    "local.toml", "unixnu.local.toml", "agent.md",
    "*.age", "*.key", "*.img", "*.mbn", "*.fw", "*.bin",
    ".cache", "out", "build", "upstream", "dumps",
] + ["*" + x for x in sorted(FORBIDDEN_EXTS)]

PROPRIETARY_REQUIRED = (
    "gen80200_gmu.bin", "gen80200_sqe.fw", "gen80200_aqe.fw", "gen80200_zap.mbn",
)

TEXT_DOC_SUFFIXES = {".md", ".txt", ".rst"}


def walk(root: Path):
    for path in sorted(root.rglob("*")):
        rel = path.relative_to(root)
        if rel.parts and rel.parts[0] in SKIP_TOP:
            continue
        if any(part in SKIP_PARTS for part in rel.parts):
            continue
        if path.is_file():
            yield path, rel


def read_text(path: Path) -> str | None:
    try:
        return path.read_text(encoding="utf-8")
    except (UnicodeDecodeError, OSError):
        return None


def check_blobs(files, errors: list[str]) -> None:
    for path, rel in files:
        if path.resolve() == SELF:
            continue
        if path.suffix.lower() in FORBIDDEN_EXTS:
            errors.append(f"forbidden binary/blob in tree: {rel}")
            continue
        text = read_text(path)
        if text is None:
            continue
        for pattern in SECRET_PATTERNS:
            if pattern.search(text):
                errors.append(f"secret-like token in {rel}: {pattern.pattern}")
        if path.suffix.lower() in TEXT_DOC_SUFFIXES or rel.parts[0] == "docs" or path.name == "ci_audit.py":
            continue
        match = LEGACY_RE.search(text)
        if match:
            errors.append(f"legacy hardware token in {rel}: {match.group(0)}")


def check_toml(files, errors: list[str]) -> None:
    for path, rel in files:
        if path.suffix != ".toml" or path.name == "local.toml":
            continue
        try:
            tomllib.loads(path.read_text(encoding="utf-8"))
        except Exception as exc:  # tomllib.TOMLDecodeError and Unicode errors
            errors.append(f"TOML parse error in {rel}: {exc}")


def check_yaml(root: Path, errors: list[str], notices: list[str]) -> None:
    workflows = sorted((root / ".github" / "workflows").glob("*.yml"))
    if not workflows:
        errors.append("no workflow files under .github/workflows")
        return
    try:
        import yaml  # type: ignore
    except ModuleNotFoundError:
        yaml = None
    for path in workflows:
        rel = path.relative_to(root)
        text = read_text(path) or ""
        if "\t" in text:
            errors.append(f"tab character in YAML workflow {rel}")
        if yaml is not None:
            try:
                data = yaml.safe_load(text)
                # YAML 1.1 parsers (PyYAML) read the unquoted key `on` as True.
                has_on = isinstance(data, dict) and ("on" in data or True in data)
                if not isinstance(data, dict) or "jobs" not in data or not has_on:
                    errors.append(f"workflow {rel} lacks on/jobs")
            except Exception as exc:
                errors.append(f"YAML parse error in {rel}: {exc}")
        else:
            for key in ("name:", "on:", "jobs:"):
                if f"\n{key}" not in f"\n{text}" and not text.startswith(key):
                    errors.append(f"workflow {rel} missing top-level {key}")
            notices.append(f"PyYAML not installed; structural fallback checked {rel}")
    names = {p.name for p in workflows}
    for required in ("package.yml", "checks.yml", "porting-record.yml"):
        if required not in names:
            errors.append(f"missing workflow: .github/workflows/{required}")


def check_python(root: Path, errors: list[str]) -> None:
    with tempfile.TemporaryDirectory() as td:
        for base in ("scripts", "tools", "package", "firmware"):
            directory = root / base
            if not directory.is_dir():
                continue
            for path in sorted(directory.rglob("*.py")):
                if any(part in SKIP_PARTS for part in path.parts):
                    continue
                try:
                    py_compile.compile(str(path), cfile=str(Path(td) / "out.pyc"), doraise=True)
                except py_compile.PyCompileError as exc:
                    errors.append(f"python compile error in {path.relative_to(root)}: {exc.msg}")


def check_dts(root: Path, errors: list[str], notices: list[str]) -> None:
    dtc = shutil.which("dtc")
    if not dtc:
        notices.append("dtc not installed; skipped dts/baldur.dts compile")
        return
    dts = root / "dts" / "baldur.dts"
    if not dts.is_file():
        errors.append("missing dts/baldur.dts")
        return
    with tempfile.TemporaryDirectory() as td:
        result = subprocess.run(
            [dtc, "-I", "dts", "-O", "dtb", "-q", "-i", str(root / "soc" / "sm8850" / "dts"),
             "-o", str(Path(td) / "baldur.dtb"), str(dts)],
            capture_output=True, text=True,
        )
        if result.returncode != 0:
            errors.append(f"dtc failed for dts/baldur.dts: {result.stderr.strip()[:400]}")


def resolve_series(root: Path, soc_dir: Path, entry: str) -> Path | None:
    """Resolve a patch_series entry; None for upstream arch/os series."""
    if entry.startswith("device:"):
        return root / entry.split(":", 1)[1]
    if entry.startswith("soc:"):
        return soc_dir / entry.split(":", 1)[1]
    if entry.startswith(("arch:", "os:")):
        return None
    return root / entry


def check_series_file(root: Path, series: Path, errors: list[str], label: str) -> int:
    if not series.is_file():
        shown = series.relative_to(root) if series.is_relative_to(root) else series
        errors.append(f"{label}: patch series missing: {shown}")
        return 0
    count = 0
    for line in series.read_text(encoding="utf-8").splitlines():
        entry = line.strip()
        if not entry or entry.startswith("#"):
            continue
        patch = series.parent / entry
        if not patch.is_file():
            errors.append(f"{label}: patch listed in {series.name} not found: {entry}")
        count += 1
    return count


def check_archives(root: Path, archives, components: set[str], errors: list[str], label: str) -> None:
    seen_armcpu = False
    for entry in archives:
        if not isinstance(entry, str) or not entry.strip():
            errors.append(f"{label}: empty archive entry")
            continue
        if entry.startswith("component:"):
            cid = entry.split(":", 1)[1]
            if cid not in components:
                errors.append(f"{label}: archive {entry} is not a selected component")
            if cid == "ArmCpu":
                seen_armcpu = True
        elif entry.startswith("build-baldur-") and " " not in entry:
            if not (root / "scripts" / entry).is_file():
                errors.append(f"{label}: local archive builder missing: scripts/{entry}")
            if entry == "build-baldur-armcpu.py" and not seen_armcpu:
                errors.append(f"{label}: build-baldur-armcpu.py must come after component:ArmCpu")
        # upstream builders (build-corecrypto-14.py, build-libpthread-kernel.py,
        # build-fileset-release-reference.py, ...) live in the UniXNU checkout.


def check_kernel_block(root: Path, soc_dir: Path, block: dict, components: set[str],
                       profiles: dict, errors: list[str], label: str) -> None:
    defconfig = block.get("defconfig")
    if not defconfig:
        errors.append(f"{label}: kernel.defconfig missing")
    elif not (root / "configs" / defconfig).is_file():
        errors.append(f"{label}: defconfig not found: configs/{defconfig}")
    elif defconfig not in profiles.values():
        errors.append(f"{label}: defconfig {defconfig} is not mapped in [package.defconfig]")
    for fragment in block.get("config_fragments", []):
        if fragment.startswith(("device:", "soc:")):
            path = resolve_series(root, soc_dir, fragment)
            if path is None or not path.is_file():
                errors.append(f"{label}: config fragment missing: {fragment}")
        elif not fragment.startswith(("arch:", "os:")):
            errors.append(f"{label}: config fragment needs a feed prefix: {fragment}")
    series_count = 0
    for series in block.get("patch_series", []):
        path = resolve_series(root, soc_dir, series)
        if path is None:
            continue
        series_count += check_series_file(root, path, errors, label)
    if series_count == 0:
        errors.append(f"{label}: patch_series resolves no local patches")
    check_archives(root, block.get("archives", []), components, errors, label)


def check_references(root: Path, errors: list[str]) -> None:
    board = tomllib.loads((root / "board.toml").read_text(encoding="utf-8"))
    if board.get("schema_version") != 2:
        errors.append("board.toml: schema_version must be 2")
    info = board.get("board", {})
    for key in ("name", "soc", "soc_source", "os_profile"):
        if not isinstance(info.get(key), str) or not info[key].strip():
            errors.append(f"board.toml: [board].{key} is required")
    if info.get("example") is not False:
        errors.append("board.toml: [board].example must be false")
    components = board.get("components", {}).get("include", [])
    if not isinstance(components, list) or not components:
        errors.append("board.toml: [components].include must not be empty")
        components = []
    if len(components) != len(set(components)):
        errors.append("board.toml: duplicate component ID in components.include")
    for cid in components:
        if not re.fullmatch(r"[A-Za-z][A-Za-z0-9_]*", str(cid)):
            errors.append(f"board.toml: invalid component ID {cid!r}")

    soc_name = info.get("soc_source", "")
    soc_dir = root / "soc" / soc_name
    soc_toml = soc_dir / "soc.toml"
    if not (soc_toml.is_file() and (soc_dir / "AGENTS.md").is_file()):
        errors.append(f"soc/{soc_name}: soc.toml and AGENTS.md are required for the local SoC layer")
    else:
        soc_data = tomllib.loads(soc_toml.read_text(encoding="utf-8"))
        soc_name_in_file = soc_data.get("name") or soc_data.get("soc", {}).get("name")
        if soc_name_in_file != soc_name:
            errors.append(f"soc/{soc_name}/soc.toml: name must be {soc_name}")

    feeds = tomllib.loads((root / "feeds.toml").read_text(encoding="utf-8"))
    local_kinds = set()
    for source in feeds.get("source", []):
        if "local" in source:
            local_dir = root / source["local"]
            if not local_dir.is_dir():
                errors.append(f"feeds.toml: local source missing: {source['local']}")
            local_kinds.add(source.get("kind"))
        elif "git" in source:
            if not re.fullmatch(r"[0-9a-f]{40}", str(source.get("commit", ""))):
                errors.append(f"feeds.toml: git source {source.get('name')} needs a 40-character commit")
    if "soc" not in local_kinds:
        errors.append("feeds.toml: expected the local sm8850 soc source")
    if "package" not in local_kinds:
        errors.append("feeds.toml: expected the local package source")

    tree = board.get("device_tree", {})
    source = str(tree.get("source", ""))
    if not source.startswith("device:") or not (root / source.split(":", 1)[1]).is_file():
        errors.append(f"board.toml: device_tree.source missing: {source!r}")
    for inc in tree.get("include_dirs", []):
        if inc.startswith("soc:"):
            if not (soc_dir / inc.split(":", 1)[1]).is_dir():
                errors.append(f"board.toml: device_tree include_dir missing: {inc}")
        elif inc.startswith("device:"):
            if not (root / inc.split(":", 1)[1]).is_dir():
                errors.append(f"board.toml: device_tree include_dir missing: {inc}")

    profiles = board.get("package", {}).get("defconfig", {})
    if info.get("os_profile") not in profiles:
        errors.append("board.toml: [package.defconfig] must map the default os_profile")
    for profile, defconfig in profiles.items():
        if not (root / "configs" / defconfig).is_file():
            errors.append(f"board.toml: [package.defconfig] {profile} -> missing configs/{defconfig}")

    check_kernel_block(root, soc_dir, board.get("kernel", {}), set(components), profiles, errors, "default")

    overrides = board.get("os_overrides", {})
    for profile, override in overrides.items():
        if profile not in profiles:
            errors.append(f"board.toml: os_overrides.{profile} is not mapped in [package.defconfig]")
        if isinstance(override.get("components"), dict):
            extra = override["components"].get("include", [])
            if not isinstance(extra, list) or not extra:
                errors.append(f"os_overrides.{profile}: components.include must be a non-empty list")
            elif not set(extra) <= set(components):
                errors.append(f"os_overrides.{profile}: component not in board components.include")
        if isinstance(override.get("kernel"), dict):
            check_kernel_block(root, soc_dir, override["kernel"], set(components), profiles, errors,
                               f"os_overrides.{profile}")
        runtime = override.get("payload", {}).get("runtime")
        if isinstance(runtime, dict):
            check_runtime(board.get("userdata", {}), runtime, errors, f"os_overrides.{profile}")

    check_runtime(board.get("userdata", {}), board.get("payload", {}).get("runtime", {}), errors, "default")

    firmware = board.get("firmware", {})
    dsc = firmware.get("dsc")
    if dsc and not (root / "firmware" / dsc).is_file():
        errors.append(f"board.toml: firmware overlay DSC missing: firmware/{dsc}")
    for script in firmware.get("preflight", []):
        if not (root / script).is_file():
            errors.append(f"board.toml: firmware preflight script missing: {script}")
    if not firmware.get("fd") or not firmware.get("fd_base") or not firmware.get("fd_size"):
        errors.append("board.toml: [firmware] fd, fd_base and fd_size are required")


def check_runtime(userdata: dict, runtime: dict, errors: list[str], label: str) -> None:
    if not userdata:
        return
    first, last, lba = userdata.get("first_lba"), userdata.get("last_lba"), userdata.get("lba_bytes")
    if not all(isinstance(v, int) for v in (first, last, lba)) or first >= last:
        errors.append(f"{label}: invalid userdata geometry (first_lba/last_lba/lba_bytes)")
        return
    if lba != 4096:
        errors.append(f"{label}: [userdata].lba_bytes must be 4096")
        return
    span = (last - first + 1) * lba
    if not userdata.get("target_partition"):
        errors.append(f"{label}: [userdata].target_partition is required")
    if runtime:
        data_gib = runtime.get("data_gib")
        if isinstance(data_gib, int) and data_gib > 0:
            if data_gib * (1 << 30) > span:
                errors.append(f"{label}: runtime data_gib {data_gib} exceeds the userdata partition")
        else:
            errors.append(f"{label}: payload.runtime.data_gib must be a positive integer")
        if runtime.get("appsync") and (runtime.get("target") != "ios27" or runtime.get("build") != "24A446"):
            errors.append(f"{label}: appsync is only supported for target ios27 build 24A446")


def check_repo_meta(root: Path, errors: list[str]) -> None:
    gitignore = root / ".gitignore"
    if not gitignore.is_file():
        errors.append("missing .gitignore")
    else:
        lines = {line.strip().strip("/") for line in gitignore.read_text(encoding="utf-8").splitlines()}
        for required in GITIGNORE_REQUIRED:
            if required not in lines:
                errors.append(f".gitignore: missing required pattern {required!r}")

    prop = root / "proprietary-files.txt"
    if not prop.is_file():
        errors.append("missing proprietary-files.txt")
    else:
        text = prop.read_text(encoding="utf-8")
        for name in PROPRIETARY_REQUIRED:
            if name not in text:
                errors.append(f"proprietary-files.txt: missing input {name}")

    for doc in ("README.md", "AGENTS.md", "porting.toml", "unixnu.lock", "scripts/package.sh", "tools/ci_audit.py"):
        if not (root / doc).is_file():
            errors.append(f"missing required file: {doc}")

    package_yml = root / ".github" / "workflows" / "package.yml"
    if package_yml.is_file():
        text = package_yml.read_text(encoding="utf-8")
        if "REPLACE/" in text:
            errors.append("package.yml: REPLACE placeholder left in workflow")
        if "UNIXNU_UNIQUE_CHIP_ID" not in text:
            errors.append("package.yml: platform seed check (UNIXNU_UNIQUE_CHIP_ID) missing")
        if "sync-uefi-baldur.py" not in text:
            errors.append("package.yml: UEFI overlay sync step missing")
        if "--uefi ../uefi-baldur" not in text:
            errors.append("package.yml: must pass --uefi ../uefi-baldur")
        if re.search(r"--page-size\s+[\"']?\$", text) or re.search(r"args\+?=\([^)]*--page-size", text, re.S):
            errors.append("package.yml: must not pass --page-size (4 KiB defconfigs are the board default)")

    readme = read_text(root / "README.md") or ""
    for name in ("baldur_ipados27_defconfig", "ipados-27.0.1-24A446", "macos-27.3-26C5035r"):
        if name not in readme:
            errors.append(f"README.md: does not mention {name}")
    iceland_url = "https://github.com/zhangxucheng018/UniXNU-iceland"
    iceland_links = re.findall(r"(?i)https?://[^\s)>]*unixnu-iceland[^\s)>]*", readme)
    if iceland_links != [iceland_url] or f"[Iceland]({iceland_url})" not in readme:
        errors.append("README.md: restore canonical Iceland attribution link")


def release_files(root: Path, errors: list[str]):
    rows = subprocess.check_output(
        ["git", "-C", str(root), "ls-files", "--cached", "--eol", "-z"]
    )
    names: set[str] = set()
    for row in rows.split(b"\0")[:-1]:
        meta, raw = row.split(b"\t", 1)
        name = raw.decode("utf-8")
        rel = Path(name)
        names.add(name)
        i_eol, w_eol = meta.split()[:2]
        if i_eol not in (b"i/lf", b"i/none") or w_eol not in (b"w/lf", b"w/none"):
            errors.append(f"non-LF or non-text: {name}")
        if (rel.parts[0] in SKIP_TOP or SKIP_PARTS.intersection(rel.parts)
                or name in {"agent.md", "local.toml", "unixnu.local.toml"}
                or name.startswith(("firmware/vendor/", "tools/bin/"))):
            errors.append(f"local path tracked: {name}")
        yield root / rel, rel
    required = {
        "TODO.md",
        "patches/native-metal/baldur-a840-weather-route.patch",
        "patches/native-metal/baldur-r169-gl-a840.patch",
        "scripts/BaldurTouchKeyboard-Info.plist",
        "scripts/BaldurTouchKeyboard.mm",
        "scripts/build-baldur-touch-keyboard.sh",
        "scripts/org.unixnu.baldur-touch-keyboard.plist",
    }
    for name in sorted(required - names):
        errors.append(f"release input untracked: {name}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT, help="device repository root")
    parser.add_argument("--release", action="store_true", help="audit git-tracked release inputs & LF line endings")
    args = parser.parse_args()
    root = args.root.resolve()
    errors: list[str] = []
    notices: list[str] = []
    files = list(release_files(root, errors) if args.release else walk(root))
    check_blobs(files, errors)
    check_toml(files, errors)
    check_yaml(root, errors, notices)
    check_python(root, errors)
    check_dts(root, errors, notices)
    check_references(root, errors)
    check_repo_meta(root, errors)
    for notice in notices:
        print(f"notice: {notice}")
    if errors:
        for error in errors:
            print(f"ERROR: {error}")
        print(f"ci_audit: {len(errors)} error(s)")
        return 1
    print(f"ci_audit: OK ({len(files)} files checked)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
