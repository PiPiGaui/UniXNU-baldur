#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the Peach (WCN7860, 17cb:110e) Ath12kWifi kernel runtime archive for
Lenovo Legion Y700 Wuji (iPadOS 27.0.1 24A446, arm64e-apple-ios27.0).

Zero proprietary blobs in repository. Fetches pinned public sources:
  - UniXNU/Ath12kWifi @ 61c3fac122ccfdc54c4adc70eae93c545918928c
  - Linux v7.0.14      @ 458c6079fc1d41d564c37679c8ace02cd83ee817 (via fetch-sources.sh)
  - wpa_supplicant 2.12 (via fetch-sources.sh)

Applies all verified WCN7860 (Peach, 17cb:110e) patches (32-vec MSI + WAKE,
API-1-only BDF/regdb, QMI 0x0044 QDSS config download, FW_READY_IND TLVs,
window reselect, MacPhyStride, non-MLO VDEV trailer, scan/GTK/TX tuning) with strict assertion
guards, compiles ~125 arm64e kernel objects, namespaces internal globals with
`_nwk` via llvm-objcopy, and produces `libBaldurAth12kPeach.a` + `build-report.json`.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys

ATH12K_REPO = "https://github.com/UniXNU/Ath12kWifi.git"
ATH12K_COMMIT = "61c3fac122ccfdc54c4adc70eae93c545918928c"
DEFAULT_TRIPLE = (
    f"{os.environ.get('UNIXNU_XNU_ARCH', 'arm64e')}-apple-ios"
    f"{os.environ.get('UNIXNU_IOS_VERSION', '27.0')}"
)

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_CACHE_DIR = Path.cwd().resolve() / ".cache/ath12k-baldur/Ath12kWifi"
DEFAULT_OUT_DIR = Path.cwd().resolve() / "build/baldur-ath12k"


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def detach_symlink(path: Path) -> None:
    """Replace a symlink into deps/linux with a writable local copy before patching."""
    if path.is_symlink():
        data = path.read_bytes()
        path.unlink()
        path.write_bytes(data)


def patch_once(path: Path, old: str, new: str, *, marker: str = "", count: int = 1, label: str = "") -> None:
    detach_symlink(path)
    text = path.read_text()
    if marker and marker in text:
        return
    if not marker and new in text:
        return
    actual = text.count(old)
    if actual != count:
        raise AssertionError(
            f"{path.name} [{label or 'patch'}]: expected {count} match(es), found {actual} for {old[:80]!r}"
        )
    path.write_text(text.replace(old, new, count))


def ensure_module_checkout(module_dir: Path) -> None:
    """Clone or verify pinned UniXNU/Ath12kWifi@61c3fac checkout."""
    module_dir.parent.mkdir(parents=True, exist_ok=True)
    if (module_dir / ".git").exists():
        head = subprocess.run(
            ["git", "-C", str(module_dir), "rev-parse", "HEAD"],
            capture_output=True,
            text=True,
            check=False,
        ).stdout.strip()
        if head == ATH12K_COMMIT:
            # Reset tracked source files to pristine pinned commit before re-applying patches
            subprocess.run(["git", "-C", str(module_dir), "checkout", "--", "."], check=True)
            return
        shutil.rmtree(module_dir)
    subprocess.run(["git", "clone", "--quiet", ATH12K_REPO, str(module_dir)], check=True)
    subprocess.run(["git", "-C", str(module_dir), "checkout", "--quiet", ATH12K_COMMIT], check=True)


def patch_fetch_sources_pinned_commit(module: Path) -> None:
    """Fix upstream fetch-sources.py when a locked branch advances and prefer GitHub's
    --filter=blob:none-capable mirror for stable Linux (still verified by exact commit SHA)."""
    fs = module / "tools/fetch-sources.py"
    txt = fs.read_text()
    old_clone = (
        '        subprocess.run(["git", "clone", "--depth", "1", "--branch", source["ref"],\n'
        '                        "--filter=blob:none", "--sparse", source["url"], str(directory)], check=True)\n'
    )
    new_clone = (
        '        clone_url = ("https://github.com/gregkh/linux.git"\n'
        '                     if source["url"] == "https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git"\n'
        '                     else source["url"])\n'
        '        subprocess.run(["git", "clone", "--depth", "1", "--branch", source["ref"],\n'
        '                        "--filter=blob:none", "--sparse", clone_url, str(directory)], check=True)\n'
    )
    if "github.com/gregkh/linux.git" not in txt and old_clone in txt:
        txt = txt.replace(old_clone, new_clone, 1)
    old = (
        '    revision = git(directory, "rev-parse", "HEAD")\n'
        '    if revision != source["commit"]:\n'
        '        raise SystemExit(f"{name}: expected {source[\'commit\']}, found {revision}; preserve the existing checkout and select the locked source")\n'
    )
    new = (
        '    revision = git(directory, "rev-parse", "HEAD")\n'
        '    if revision != source["commit"] and not check_only:\n'
        '        subprocess.run(["git", "-C", str(directory), "fetch", "--depth", "1", "origin", source["commit"]], check=True)\n'
        '        subprocess.run(["git", "-C", str(directory), "checkout", "--quiet", source["commit"]], check=True)\n'
        '        revision = git(directory, "rev-parse", "HEAD")\n'
        '    if revision != source["commit"]:\n'
        '        raise SystemExit(f"{name}: expected {source[\'commit\']}, found {revision}; preserve the existing checkout and select the locked source")\n'
    )
    if "fetch\", \"--depth\", \"1\", \"origin\", source[\"commit\"]" not in txt:
        assert txt.count(old) == 1, "fetch-sources.py pinned commit anchor mismatch"
        txt = txt.replace(old, new, 1)
    fs.write_text(txt)


def apply_peach_patches(module: Path) -> list[str]:
    """Apply all verified WCN7860 (Peach, 17cb:110e) patches with strict assertions."""
    applied: list[str] = []
    ath = module / "out/ath12k-src"
    mhi = module / "out/mhi-src"

    # 1. WCN7860 (17cb:110e) PCI ID + 32-vec MSI layout (MHI+CE+WAKE+DP) + Peach GCC + board_api1_only
    patch_once(
        ath / "wifi7/pci.c",
        "#define QCC2072_DEVICE_ID\t\t0x1112\n",
        "#define QCC2072_DEVICE_ID\t\t0x1112\n#define WCN7860_DEVICE_ID\t\t0x110e\t/* Wuji Peach HW2.0 */\n",
        marker="WCN7860_DEVICE_ID",
        label="pci-id-def",
    )
    patch_once(
        ath / "wifi7/pci.c",
        "\t{ PCI_VDEVICE(QCOM, QCC2072_DEVICE_ID) },\n",
        "\t{ PCI_VDEVICE(QCOM, QCC2072_DEVICE_ID) },\n\t{ PCI_VDEVICE(QCOM, WCN7860_DEVICE_ID) },\n",
        marker="PCI_VDEVICE(QCOM, WCN7860_DEVICE_ID)",
        label="pci-id-table",
    )
    patch_once(
        ath / "wifi7/pci.c",
        "\t\t\t{ .name = \"MHI\", .num_vectors = 3, .base_vector = 0 },\n"
        "\t\t\t{ .name = \"CE\", .num_vectors = 5, .base_vector = 3 },\n"
        "\t\t\t{ .name = \"DP\", .num_vectors = 8, .base_vector = 8 },\n"
        "\t\t},\n"
        "\t},\n"
        "};\n",
        "\t\t\t{ .name = \"MHI\", .num_vectors = 3, .base_vector = 0 },\n"
        "\t\t\t{ .name = \"CE\", .num_vectors = 5, .base_vector = 3 },\n"
        "\t\t\t{ .name = \"DP\", .num_vectors = 8, .base_vector = 8 },\n"
        "\t\t},\n"
        "\t},\n"
        "\t{ /* wuji-peach-msi-32: Peach HW2.0 32-vector MSI layout (MHI+CE+WAKE+DP) */\n"
        "\t\t.total_vectors = 32,\n"
        "\t\t.total_users = 4,\n"
        "\t\t.users = (struct ath12k_msi_user[]) {\n"
        "\t\t\t{ .name = \"MHI\", .num_vectors = 3, .base_vector = 0 },\n"
        "\t\t\t{ .name = \"CE\", .num_vectors = 10, .base_vector = 3 },\n"
        "\t\t\t{ .name = \"WAKE\", .num_vectors = 1, .base_vector = 13 },\n"
        "\t\t\t{ .name = \"DP\", .num_vectors = 18, .base_vector = 14 },\n"
        "\t\t},\n"
        "\t},\n"
        "};\n",
        marker="wuji-peach-msi-32",
        label="pci-peach-msi-32",
    )
    patch_once(
        ath / "wifi7/pci.c",
        "\tcase QCC2072_DEVICE_ID:\n"
        "\t\tab->id.bdf_search = ATH12K_BDF_SEARCH_BUS_AND_BOARD;\n"
        "\t\tab_pci->msi_config = &ath12k_wifi7_msi_config[0];\n"
        "\t\tab->static_window_map = false;\n"
        "\t\tab_pci->pci_ops = &ath12k_wifi7_pci_ops_wcn7850;\n"
        "\t\tab_pci->window_reg_addr = WINDOW_REG_ADDRESS_QCC2072;\n"
        "\t\tab->target_mem_mode = ATH12K_QMI_MEMORY_MODE_DEFAULT;\n"
        "\t\t/* there is only one version till now */\n"
        "\t\tab->hw_rev = ATH12K_HW_QCC2072_HW10;\n"
        "\t\tbreak;\n",
        "\tcase QCC2072_DEVICE_ID:\n"
        "\tcase WCN7860_DEVICE_ID:\n"
        "\t\tab->id.bdf_search = ATH12K_BDF_SEARCH_BUS_AND_BOARD;\n"
        "\t\tab_pci->msi_config = (pci_dev->device == WCN7860_DEVICE_ID) ?\n"
        "\t\t\t&ath12k_wifi7_msi_config[1] : &ath12k_wifi7_msi_config[0];\n"
        "\t\tab->static_window_map = false;\n"
        "\t\tab_pci->pci_ops = &ath12k_wifi7_pci_ops_wcn7850;\n"
        "\t\tab_pci->window_reg_addr = WINDOW_REG_ADDRESS_QCC2072;\n"
        "\t\tab->target_mem_mode = ATH12K_QMI_MEMORY_MODE_DEFAULT;\n"
        "\t\t/* there is only one version till now */\n"
        "\t\tab->hw_rev = ATH12K_HW_QCC2072_HW10;\n"
        "\t\tbreak;\n",
        marker="case WCN7860_DEVICE_ID:",
        label="pci-probe-case",
    )
    patch_once(
        ath / "wifi7/hal_qcc2072.c",
        ".gcc_gcc_pcie_hot_rst = 0x1e65304,",
        ".gcc_gcc_pcie_hot_rst = 0x1e40304,\t/* Peach GCC @ 0x1e40000 */",
        marker="0x1e40304",
        label="peach-gcc-hot-rst",
    )
    patch_once(
        ath / "hw.h",
        "\t\tbool download_aux_ucode:1;\n",
        "\t\tbool download_aux_ucode:1;\n\t\tbool board_api1_only:1;\t/* wuji-board-api1-only */\n",
        marker="wuji-board-api1-only",
        label="hw-h-board-api1-only",
    )
    hw_c = ath / "wifi7/hw.c"
    detach_symlink(hw_c)
    hw_txt = hw_c.read_text()
    qcc_idx = hw_txt.index('.name = "qcc2072 hw1.0"')
    if "/* wuji-board-api1-only */" not in hw_txt:
        aux_old = ".download_aux_ucode = true,"
        aux_idx = hw_txt.index(aux_old, qcc_idx)
        hw_txt = (
            hw_txt[:aux_idx]
            + ".download_aux_ucode = true,\n\t\t\t.board_api1_only = true,\t/* wuji-board-api1-only */"
            + hw_txt[aux_idx + len(aux_old):]
        )
    if "/* wuji-peach-sleep-clk */" not in hw_txt:
        slp_old = ".internal_sleep_clock = true,"
        slp_idx = hw_txt.index(slp_old, qcc_idx)
        hw_txt = (
            hw_txt[:slp_idx]
            + ".internal_sleep_clock = false,\t/* wuji-peach-sleep-clk: external PMK8850 GPIO3 32kHz */"
            + hw_txt[slp_idx + len(slp_old):]
        )
    if "/* wuji-peach-qmi-bitmap */" not in hw_txt:
        bm_old = (
            ".qmi_cnss_feature_bitmap = BIT(CNSS_QDSS_CFG_MISS_V01) |\n"
            "\t\t\t\t\t   BIT(CNSS_PCIE_PERST_NO_PULL_V01) |\n"
            "\t\t\t\t\t   BIT(CNSS_AUX_UC_SUPPORT_V01),"
        )
        bm_idx = hw_txt.index(bm_old, qcc_idx)
        hw_txt = (
            hw_txt[:bm_idx]
            + ".qmi_cnss_feature_bitmap = BIT(CNSS_PCIE_PERST_NO_PULL_V01) |\n"
            + "\t\t\t\t\t   BIT(CNSS_AUX_UC_SUPPORT_V01),\t/* wuji-peach-qmi-bitmap */"
            + hw_txt[bm_idx + len(bm_old):]
        )
    hw_c.write_text(hw_txt)
    applied.append("1-wcn7860-hw20-pci-hal-hw")

    # 2. Preserve 512 B PCIe MRRS on 0x110e + clamp MSI vectors to endpoint MMC & clear PVM mask
    patch_once(
        module / "src/nw_pci.c",
        '  { u32 ctl = 0; if (!nw_board->cfg_read(0x80000008, 2, &ctl)) { nw_board->cfg_write(0x80000008, 2, ctl & ~0x7000u); nw_board->cfg_read(0x80000008, 2, &sub_ctl_after); lx_log(6, "pci: device control %04x -> %04x", ctl, sub_ctl_after); } }',
        '  { u32 ctl = 0; if (!nw_board->cfg_read(0x80000008, 2, &ctl)) { if (nw_board->device_id != 0x110e) { nw_board->cfg_write(0x80000008, 2, ctl & ~0x7000u); nw_board->cfg_read(0x80000008, 2, &sub_ctl_after); } else { sub_ctl_after = ctl; } lx_log(6, "pci: device control %04x -> %04x", ctl, sub_ctl_after); } }',
        marker="device_id != 0x110e",
        label="peach-512b-mrrs",
    )
    patch_once(
        module / "src/nw_pci.c",
        "int pci_alloc_irq_vectors(struct pci_dev *d, unsigned int min, unsigned int max, unsigned int flags) {\n"
        "  (void)flags; unsigned int n = max < 32 ? max : 32; if (n < min) return -ENOSPC;\n"
        "  u32 lo, hi, data;\n"
        "  if (nw_board->msi_target(&lo, &hi, &data)) return -ENOSPC;\n"
        "  for (unsigned int i = 0; i < n; i++) { g_msi[i].msg.address_lo = lo; g_msi[i].msg.address_hi = hi; g_msi[i].msg.data = data + i; g_msi[i].pci.msi_attrib.is_64 = 1; }\n"
        "  /* program the endpoint's MSI capability: target address, base data, number of vectors enabled, enable */\n"
        "  int mme = 0; while ((1u << mme) < n) mme++;\n"
        "  u32 ctl; nw_board->cfg_read(nw_board->msi_cap, 4, &ctl);\n"
        "  int is64 = (ctl >> 23) & 1;\n"
        "  nw_board->cfg_write(nw_board->msi_cap + 4, 4, lo);\n"
        "  if (is64) { nw_board->cfg_write(nw_board->msi_cap + 8, 4, hi); nw_board->cfg_write(nw_board->msi_cap + 12, 4, data); }\n"
        "  else nw_board->cfg_write(nw_board->msi_cap + 8, 4, data);\n"
        "  ctl = (ctl & 0xff8fffffu) | ((u32)mme << 20) | (1u << 16);\n"
        "  nw_board->cfg_write(nw_board->msi_cap, 4, ctl);\n"
        "  d->nvec = n; d->msi_enabled = 1; d->irq = nw_board->irq_base; return n; }",
        "int pci_alloc_irq_vectors(struct pci_dev *d, unsigned int min, unsigned int max, unsigned int flags) {\n"
        "  (void)flags; /* wuji-msi-mmc-guard */\n"
        "  u32 ctl = 0; if (nw_board->cfg_read(nw_board->msi_cap, 4, &ctl)) return -ENOSPC;\n"
        "  u32 ctl_before = ctl;\n"
        "  unsigned int mmc = (ctl >> 17) & 7u;\n"
        "  unsigned int cap_max = (mmc <= 5u) ? (1u << mmc) : 32u;\n"
        "  unsigned int n = max < cap_max ? max : cap_max;\n"
        "  if (n > 32u) n = 32u;\n"
        "  if (n < min) return -ENOSPC;\n"
        "  u32 lo, hi, data;\n"
        "  if (nw_board->msi_target(&lo, &hi, &data)) return -ENOSPC;\n"
        "  int is64 = (ctl >> 23) & 1;\n"
        "  for (unsigned int i = 0; i < n; i++) { g_msi[i].msg.address_lo = lo; g_msi[i].msg.address_hi = hi; g_msi[i].msg.data = data + i; g_msi[i].pci.msi_attrib.is_64 = is64; }\n"
        "  int mme = 0; while ((1u << mme) < n) mme++;\n"
        "  nw_board->cfg_write(nw_board->msi_cap + 4, 4, lo);\n"
        "  if (is64) { nw_board->cfg_write(nw_board->msi_cap + 8, 4, hi); nw_board->cfg_write(nw_board->msi_cap + 12, 4, data); }\n"
        "  else nw_board->cfg_write(nw_board->msi_cap + 8, 4, data);\n"
        "  if ((ctl >> 24) & 1u) nw_board->cfg_write(nw_board->msi_cap + (is64 ? 16 : 12), 4, 0u);\n"
        "  ctl = (ctl & 0xff8fffffu) | ((u32)mme << 20) | (1u << 16);\n"
        "  nw_board->cfg_write(nw_board->msi_cap, 4, ctl);\n"
        '  lx_log(4, "pci: msi cap=0x%x ctl=0x%08x->0x%08x mmc=%u n=%u", nw_board->msi_cap, ctl_before, ctl, mmc, n);\n'
        "  d->nvec = n; d->msi_enabled = 1; d->irq = nw_board->irq_base; return (int)n; }",
        marker="wuji-msi-mmc-guard",
        label="pci-msi-mmc-guard",
    )
    applied.append("2-preserve-512b-mrrs-and-msi-cap")

    # 3. MHI synchronous disable flush + PCIe global reset posted-write flush + Peach window reselect
    patch_once(
        mhi / "pm.c",
        "\t/* Wait for shutdown to complete */\n\tflush_work(&mhi_cntrl->st_worker);\n",
        "\t/* Wait for shutdown to complete (lx_rt flush_work cancels; run inline) */\n"
        "\tif (cancel_work_sync(&mhi_cntrl->st_worker))\n"
        "\t\tmhi_cntrl->st_worker.func(&mhi_cntrl->st_worker);\n",
        marker="mhi_cntrl->st_worker.func(&mhi_cntrl->st_worker)",
        label="mhi-pm-flush-work",
    )
    patch_once(
        ath / "pci.c",
        "\tath12k_pci_write32(ab, PCIE_SOC_GLOBAL_RESET, val);",
        "\tath12k_pci_write32(ab, PCIE_SOC_GLOBAL_RESET, val);\n"
        "\t(void)ath12k_pci_read32(ab, PCIE_SOC_GLOBAL_RESET);",
        marker="ath12k_pci_read32(ab, PCIE_SOC_GLOBAL_RESET)",
        count=2,
        label="pci-global-reset-flush",
    )
    patch_once(
        ath / "pci.c",
        "\tif (window != ab_pci->register_window) {\n"
        "\t\tiowrite32(WINDOW_ENABLE_BIT | window,\n"
        "\t\t\t  ab->mem + ab_pci->window_reg_addr);\n",
        "\tif (ab->hw_rev == ATH12K_HW_QCC2072_HW10 || window != ab_pci->register_window) { /* wuji-peach-window-reselect */\n"
        "\t\tiowrite32(WINDOW_ENABLE_BIT | window,\n"
        "\t\t\t  ab->mem + ab_pci->window_reg_addr);\n",
        marker="wuji-peach-window-reselect",
        label="pci-peach-window-reselect",
    )
    applied.append("3-mhi-flush-reset-and-window-reselect")

    # 4. Peach GNG 2.0 QMI handshake: WAKE MSI in host_cap, QDSS 0x0044 download,
    #    FW_READY_IND 0x0038 TLV decode, non-fatal aux_uc, omit TLV 0x33, milestone logs
    patch_once(
        ath / "qmi.h",
        "struct qmi_wlanfw_fw_ready_ind_msg_v01 {\n\tchar placeholder;\n};\n",
        "struct qmi_wlanfw_fw_ready_ind_msg_v01 { /* wuji-fw-ready-tlvs */\n"
        "\tu8 hang_data_addr_offset_valid;\n"
        "\tu32 hang_data_addr_offset;\n"
        "\tu8 hang_data_length_valid;\n"
        "\tu16 hang_data_length;\n"
        "\tu8 soft_sku_features_valid;\n"
        "\tu64 soft_sku_features;\n"
        "};\n",
        marker="wuji-fw-ready-tlvs",
        label="qmi-h-fw-ready-tlvs",
    )
    patch_once(
        ath / "qmi.h",
        "struct qmi_wlanfw_bdf_download_resp_msg_v01 {\n"
        "\tstruct qmi_response_type_v01 resp;\n"
        "};\n",
        "struct qmi_wlanfw_bdf_download_resp_msg_v01 {\n"
        "\tstruct qmi_response_type_v01 resp;\n"
        "};\n\n"
        "/* wuji-qdss-qmi-0044: QDSS trace config download (required on Peach when QDSS_CFG_MISS is cleared) */\n"
        "#define QMI_WLFW_QDSS_TRACE_CONFIG_DOWNLOAD_REQ_V01\t\t0x0044\n"
        "#define QMI_WLFW_QDSS_TRACE_CONFIG_DOWNLOAD_RESP_V01\t\t0x0044\n"
        "#define QMI_WLFW_QDSS_TRACE_CONFIG_DOWNLOAD_REQ_MSG_V01_MAX_LEN\t6167\n"
        "#define QMI_WLFW_QDSS_TRACE_CONFIG_DOWNLOAD_RESP_MSG_V01_MAX_LEN\t7\n"
        "#define ATH12K_QMI_QDSS_CFG_FILE\t\t\t\t\"qdss_trace_config.bin\"\n\n"
        "struct qmi_wlanfw_qdss_trace_config_download_req_msg_v01 {\n"
        "\tu8 total_size_valid;\n"
        "\tu32 total_size;\n"
        "\tu8 seg_id_valid;\n"
        "\tu32 seg_id;\n"
        "\tu8 data_valid;\n"
        "\tu32 data_len;\n"
        "\tu8 data[QMI_WLANFW_MAX_DATA_SIZE_V01];\n"
        "\tu8 end_valid;\n"
        "\tu8 end;\n"
        "};\n\n"
        "struct qmi_wlanfw_qdss_trace_config_download_resp_msg_v01 {\n"
        "\tstruct qmi_response_type_v01 resp;\n"
        "};\n",
        marker="wuji-qdss-qmi-0044",
        label="qmi-h-qdss-structs",
    )
    patch_once(
        ath / "qmi.c",
        '#include "debug.h"\n',
        '#include "debug.h"\n#include "hif.h"\t/* wuji-qmi-hif */\n',
        marker="wuji-qmi-hif",
        label="qmi-c-include-hif",
    )
    patch_once(
        ath / "qmi.c",
        "static const struct qmi_elem_info qmi_wlanfw_m3_info_req_msg_v01_ei[] = {\n",
        "static const struct qmi_elem_info qmi_wlanfw_qdss_trace_config_download_req_msg_v01_ei[] = { /* wuji-qdss-ei */\n"
        "\t{\n"
        "\t\t.data_type\t= QMI_OPT_FLAG,\n"
        "\t\t.elem_len\t= 1,\n"
        "\t\t.elem_size\t= sizeof(u8),\n"
        "\t\t.array_type\t= NO_ARRAY,\n"
        "\t\t.tlv_type\t= 0x10,\n"
        "\t\t.offset\t\t= offsetof(struct qmi_wlanfw_qdss_trace_config_download_req_msg_v01,\n"
        "\t\t\t\t   total_size_valid),\n"
        "\t},\n"
        "\t{\n"
        "\t\t.data_type\t= QMI_UNSIGNED_4_BYTE,\n"
        "\t\t.elem_len\t= 1,\n"
        "\t\t.elem_size\t= sizeof(u32),\n"
        "\t\t.array_type\t= NO_ARRAY,\n"
        "\t\t.tlv_type\t= 0x10,\n"
        "\t\t.offset\t\t= offsetof(struct qmi_wlanfw_qdss_trace_config_download_req_msg_v01,\n"
        "\t\t\t\t   total_size),\n"
        "\t},\n"
        "\t{\n"
        "\t\t.data_type\t= QMI_OPT_FLAG,\n"
        "\t\t.elem_len\t= 1,\n"
        "\t\t.elem_size\t= sizeof(u8),\n"
        "\t\t.array_type\t= NO_ARRAY,\n"
        "\t\t.tlv_type\t= 0x11,\n"
        "\t\t.offset\t\t= offsetof(struct qmi_wlanfw_qdss_trace_config_download_req_msg_v01,\n"
        "\t\t\t\t   seg_id_valid),\n"
        "\t},\n"
        "\t{\n"
        "\t\t.data_type\t= QMI_UNSIGNED_4_BYTE,\n"
        "\t\t.elem_len\t= 1,\n"
        "\t\t.elem_size\t= sizeof(u32),\n"
        "\t\t.array_type\t= NO_ARRAY,\n"
        "\t\t.tlv_type\t= 0x11,\n"
        "\t\t.offset\t\t= offsetof(struct qmi_wlanfw_qdss_trace_config_download_req_msg_v01,\n"
        "\t\t\t\t   seg_id),\n"
        "\t},\n"
        "\t{\n"
        "\t\t.data_type\t= QMI_OPT_FLAG,\n"
        "\t\t.elem_len\t= 1,\n"
        "\t\t.elem_size\t= sizeof(u8),\n"
        "\t\t.array_type\t= NO_ARRAY,\n"
        "\t\t.tlv_type\t= 0x12,\n"
        "\t\t.offset\t\t= offsetof(struct qmi_wlanfw_qdss_trace_config_download_req_msg_v01,\n"
        "\t\t\t\t   data_valid),\n"
        "\t},\n"
        "\t{\n"
        "\t\t.data_type\t= QMI_DATA_LEN,\n"
        "\t\t.elem_len\t= 1,\n"
        "\t\t.elem_size\t= sizeof(u16),\n"
        "\t\t.array_type\t= NO_ARRAY,\n"
        "\t\t.tlv_type\t= 0x12,\n"
        "\t\t.offset\t\t= offsetof(struct qmi_wlanfw_qdss_trace_config_download_req_msg_v01,\n"
        "\t\t\t\t   data_len),\n"
        "\t},\n"
        "\t{\n"
        "\t\t.data_type\t= QMI_UNSIGNED_1_BYTE,\n"
        "\t\t.elem_len\t= QMI_WLANFW_MAX_DATA_SIZE_V01,\n"
        "\t\t.elem_size\t= sizeof(u8),\n"
        "\t\t.array_type\t= VAR_LEN_ARRAY,\n"
        "\t\t.tlv_type\t= 0x12,\n"
        "\t\t.offset\t\t= offsetof(struct qmi_wlanfw_qdss_trace_config_download_req_msg_v01,\n"
        "\t\t\t\t   data),\n"
        "\t},\n"
        "\t{\n"
        "\t\t.data_type\t= QMI_OPT_FLAG,\n"
        "\t\t.elem_len\t= 1,\n"
        "\t\t.elem_size\t= sizeof(u8),\n"
        "\t\t.array_type\t= NO_ARRAY,\n"
        "\t\t.tlv_type\t= 0x13,\n"
        "\t\t.offset\t\t= offsetof(struct qmi_wlanfw_qdss_trace_config_download_req_msg_v01,\n"
        "\t\t\t\t   end_valid),\n"
        "\t},\n"
        "\t{\n"
        "\t\t.data_type\t= QMI_UNSIGNED_1_BYTE,\n"
        "\t\t.elem_len\t= 1,\n"
        "\t\t.elem_size\t= sizeof(u8),\n"
        "\t\t.array_type\t= NO_ARRAY,\n"
        "\t\t.tlv_type\t= 0x13,\n"
        "\t\t.offset\t\t= offsetof(struct qmi_wlanfw_qdss_trace_config_download_req_msg_v01,\n"
        "\t\t\t\t   end),\n"
        "\t},\n"
        "\t{\n"
        "\t\t.data_type\t= QMI_EOTI,\n"
        "\t\t.array_type\t= NO_ARRAY,\n"
        "\t\t.tlv_type\t= QMI_COMMON_TLV_TYPE,\n"
        "\t},\n"
        "};\n\n"
        "static const struct qmi_elem_info qmi_wlanfw_qdss_trace_config_download_resp_msg_v01_ei[] = {\n"
        "\t{\n"
        "\t\t.data_type\t= QMI_STRUCT,\n"
        "\t\t.elem_len\t= 1,\n"
        "\t\t.elem_size\t= sizeof(struct qmi_response_type_v01),\n"
        "\t\t.array_type\t= NO_ARRAY,\n"
        "\t\t.tlv_type\t= 0x02,\n"
        "\t\t.offset\t\t= offsetof(struct qmi_wlanfw_qdss_trace_config_download_resp_msg_v01,\n"
        "\t\t\t\t   resp),\n"
        "\t\t.ei_array\t= qmi_response_type_v01_ei,\n"
        "\t},\n"
        "\t{\n"
        "\t\t.data_type\t= QMI_EOTI,\n"
        "\t\t.array_type\t= NO_ARRAY,\n"
        "\t\t.tlv_type\t= QMI_COMMON_TLV_TYPE,\n"
        "\t},\n"
        "};\n\n"
        "static const struct qmi_elem_info qmi_wlanfw_m3_info_req_msg_v01_ei[] = {\n",
        marker="wuji-qdss-ei",
        label="qmi-c-qdss-ei",
    )
    patch_once(
        ath / "qmi.c",
        "static const struct qmi_elem_info qmi_wlanfw_fw_ready_ind_msg_v01_ei[] = {\n"
        "\t{\n"
        "\t\t.data_type = QMI_EOTI,\n"
        "\t\t.array_type = NO_ARRAY,\n"
        "\t},\n"
        "};\n",
        "static const struct qmi_elem_info qmi_wlanfw_fw_ready_ind_msg_v01_ei[] = { /* wuji-fw-ready-ei */\n"
        "\t{\n"
        "\t\t.data_type\t= QMI_OPT_FLAG,\n"
        "\t\t.elem_len\t= 1,\n"
        "\t\t.elem_size\t= sizeof(u8),\n"
        "\t\t.array_type\t= NO_ARRAY,\n"
        "\t\t.tlv_type\t= 0x10,\n"
        "\t\t.offset\t\t= offsetof(struct qmi_wlanfw_fw_ready_ind_msg_v01,\n"
        "\t\t\t\t   hang_data_addr_offset_valid),\n"
        "\t},\n"
        "\t{\n"
        "\t\t.data_type\t= QMI_UNSIGNED_4_BYTE,\n"
        "\t\t.elem_len\t= 1,\n"
        "\t\t.elem_size\t= sizeof(u32),\n"
        "\t\t.array_type\t= NO_ARRAY,\n"
        "\t\t.tlv_type\t= 0x10,\n"
        "\t\t.offset\t\t= offsetof(struct qmi_wlanfw_fw_ready_ind_msg_v01,\n"
        "\t\t\t\t   hang_data_addr_offset),\n"
        "\t},\n"
        "\t{\n"
        "\t\t.data_type\t= QMI_OPT_FLAG,\n"
        "\t\t.elem_len\t= 1,\n"
        "\t\t.elem_size\t= sizeof(u8),\n"
        "\t\t.array_type\t= NO_ARRAY,\n"
        "\t\t.tlv_type\t= 0x11,\n"
        "\t\t.offset\t\t= offsetof(struct qmi_wlanfw_fw_ready_ind_msg_v01,\n"
        "\t\t\t\t   hang_data_length_valid),\n"
        "\t},\n"
        "\t{\n"
        "\t\t.data_type\t= QMI_UNSIGNED_2_BYTE,\n"
        "\t\t.elem_len\t= 1,\n"
        "\t\t.elem_size\t= sizeof(u16),\n"
        "\t\t.array_type\t= NO_ARRAY,\n"
        "\t\t.tlv_type\t= 0x11,\n"
        "\t\t.offset\t\t= offsetof(struct qmi_wlanfw_fw_ready_ind_msg_v01,\n"
        "\t\t\t\t   hang_data_length),\n"
        "\t},\n"
        "\t{\n"
        "\t\t.data_type\t= QMI_OPT_FLAG,\n"
        "\t\t.elem_len\t= 1,\n"
        "\t\t.elem_size\t= sizeof(u8),\n"
        "\t\t.array_type\t= NO_ARRAY,\n"
        "\t\t.tlv_type\t= 0x12,\n"
        "\t\t.offset\t\t= offsetof(struct qmi_wlanfw_fw_ready_ind_msg_v01,\n"
        "\t\t\t\t   soft_sku_features_valid),\n"
        "\t},\n"
        "\t{\n"
        "\t\t.data_type\t= QMI_UNSIGNED_8_BYTE,\n"
        "\t\t.elem_len\t= 1,\n"
        "\t\t.elem_size\t= sizeof(u64),\n"
        "\t\t.array_type\t= NO_ARRAY,\n"
        "\t\t.tlv_type\t= 0x12,\n"
        "\t\t.offset\t\t= offsetof(struct qmi_wlanfw_fw_ready_ind_msg_v01,\n"
        "\t\t\t\t   soft_sku_features),\n"
        "\t},\n"
        "\t{\n"
        "\t\t.data_type = QMI_EOTI,\n"
        "\t\t.array_type = NO_ARRAY,\n"
        "\t},\n"
        "};\n",
        marker="wuji-fw-ready-ei",
        label="qmi-c-fw-ready-ei",
    )
    patch_once(
        ath / "qmi.c",
        "\tif (ab->hw_params->qmi_cnss_feature_bitmap) {\n"
        "\t\treq.feature_list_valid = 1;\n"
        "\t\treq.feature_list = ab->hw_params->qmi_cnss_feature_bitmap;\n"
        "\t}\n",
        "\tif (ab->hw_params->qmi_cnss_feature_bitmap) {\n"
        "\t\treq.feature_list_valid = 1;\n"
        "\t\treq.feature_list = ab->hw_params->qmi_cnss_feature_bitmap;\n"
        "\t}\n"
        "\tif (ab->hw_rev == ATH12K_HW_QCC2072_HW10) { /* wuji-qmi-wake-msi */\n"
        "\t\tu32 wake_data = 0, wake_base = 0;\n"
        "\t\tint wake_n = 0;\n"
        '\t\tif (!ath12k_hif_get_user_msi_vector(ab, "WAKE", &wake_n, &wake_data, &wake_base) &&\n'
        "\t\t    wake_n > 0) {\n"
        "\t\t\treq.wake_msi_valid = 1;\n"
        "\t\t\treq.wake_msi = wake_data;\n"
        "\t\t}\n"
        '\t\tath12k_warn(ab, "qmi host_cap features=0x%llx wake_msi=%u (valid=%u)\\n",\n'
        "\t\t\t    (unsigned long long)req.feature_list, req.wake_msi, req.wake_msi_valid);\n"
        "\t}\n",
        marker="wuji-qmi-wake-msi",
        label="qmi-host-cap-wake-msi",
    )
    patch_once(
        ath / "qmi.c",
        '\tath12k_info(ab, "chip_id 0x%x chip_family 0x%x board_id 0x%x soc_id 0x%x\\n",\n'
        "\t\t    ab->qmi.target.chip_id, ab->qmi.target.chip_family,\n"
        "\t\t    ab->qmi.target.board_id, ab->qmi.target.soc_id);\n\n"
        '\tath12k_info(ab, "fw_version 0x%x fw_build_timestamp %s fw_build_id %s",\n'
        "\t\t    ab->qmi.target.fw_version,\n"
        "\t\t    ab->qmi.target.fw_build_timestamp,\n"
        "\t\t    ab->qmi.target.fw_build_id);\n",
        '\tath12k_warn(ab, "chip_id 0x%x chip_family 0x%x board_id 0x%x soc_id 0x%x fw_caps 0x%llx\\n", /* wuji-target-cap-log */\n'
        "\t\t    ab->qmi.target.chip_id, ab->qmi.target.chip_family,\n"
        "\t\t    ab->qmi.target.board_id, ab->qmi.target.soc_id,\n"
        "\t\t    (unsigned long long)(resp.fw_caps_valid ? resp.fw_caps : 0ULL));\n\n"
        '\tath12k_warn(ab, "fw_version 0x%x fw_build_timestamp %s fw_build_id %s\\n",\n'
        "\t\t    ab->qmi.target.fw_version,\n"
        "\t\t    ab->qmi.target.fw_build_timestamp,\n"
        "\t\t    ab->qmi.target.fw_build_id);\n",
        marker="wuji-target-cap-log",
        label="qmi-target-cap-log",
    )
    patch_once(
        ath / "qmi.c",
        "static int ath12k_qmi_wlanfw_mode_send(struct ath12k_base *ab,\n",
        "static int ath12k_qmi_wlanfw_qdss_config_send(struct ath12k_base *ab) /* wuji-qdss-send */\n"
        "{\n"
        "\tstruct qmi_wlanfw_qdss_trace_config_download_req_msg_v01 *req;\n"
        "\tstruct qmi_wlanfw_qdss_trace_config_download_resp_msg_v01 resp = {};\n"
        "\tconst struct firmware *fw;\n"
        "\tconst u8 *data;\n"
        "\tu32 remaining;\n"
        "\tu32 seg_id = 0;\n"
        "\tstruct qmi_txn txn;\n"
        "\tint ret;\n\n"
        "\tfw = ath12k_core_firmware_request(ab, ATH12K_QMI_QDSS_CFG_FILE);\n"
        "\tif (IS_ERR(fw)) {\n"
        "\t\tret = PTR_ERR(fw);\n"
        '\t\tath12k_warn(ab, "qmi failed to load %s: %d\\n", ATH12K_QMI_QDSS_CFG_FILE, ret);\n'
        "\t\treturn ret;\n"
        "\t}\n\n"
        "\tif (!fw->size || fw->size > U32_MAX) {\n"
        "\t\tret = fw->size ? -EFBIG : -EINVAL;\n"
        "\t\tgoto out_release;\n"
        "\t}\n\n"
        "\treq = kzalloc_obj(*req);\n"
        "\tif (!req) {\n"
        "\t\tret = -ENOMEM;\n"
        "\t\tgoto out_release;\n"
        "\t}\n\n"
        "\tdata = fw->data;\n"
        "\tremaining = fw->size;\n"
        "\twhile (remaining) {\n"
        "\t\tmemset(req, 0, sizeof(*req));\n"
        "\t\tmemset(&resp, 0, sizeof(resp));\n"
        "\t\treq->total_size_valid = 1;\n"
        "\t\treq->total_size = remaining;\n"
        "\t\treq->seg_id_valid = 1;\n"
        "\t\treq->seg_id = seg_id;\n"
        "\t\treq->data_valid = 1;\n"
        "\t\treq->data_len = min_t(u32, remaining, QMI_WLANFW_MAX_DATA_SIZE_V01);\n"
        "\t\treq->end_valid = 1;\n"
        "\t\treq->end = (remaining == req->data_len);\n"
        "\t\tmemcpy(req->data, data, req->data_len);\n\n"
        "\t\tret = qmi_txn_init(&ab->qmi.handle, &txn,\n"
        "\t\t\t\t   qmi_wlanfw_qdss_trace_config_download_resp_msg_v01_ei,\n"
        "\t\t\t\t   &resp);\n"
        "\t\tif (ret < 0)\n"
        "\t\t\tgoto out_free;\n\n"
        "\t\tret = qmi_send_request(&ab->qmi.handle, NULL, &txn,\n"
        "\t\t\t\t       QMI_WLFW_QDSS_TRACE_CONFIG_DOWNLOAD_REQ_V01,\n"
        "\t\t\t\t       QMI_WLFW_QDSS_TRACE_CONFIG_DOWNLOAD_REQ_MSG_V01_MAX_LEN,\n"
        "\t\t\t\t       qmi_wlanfw_qdss_trace_config_download_req_msg_v01_ei,\n"
        "\t\t\t\t       req);\n"
        "\t\tif (ret < 0) {\n"
        "\t\t\tqmi_txn_cancel(&txn);\n"
        "\t\t\tgoto out_free;\n"
        "\t\t}\n\n"
        "\t\tret = qmi_txn_wait(&txn, msecs_to_jiffies(ATH12K_QMI_WLANFW_TIMEOUT_MS));\n"
        "\t\tif (ret < 0)\n"
        "\t\t\tgoto out_free;\n\n"
        "\t\tif (resp.resp.result != QMI_RESULT_SUCCESS_V01) {\n"
        '\t\t\tath12k_warn(ab, "qmi QDSS config seg %u failed, result=%u err=%u\\n",\n'
        "\t\t\t\t    req->seg_id, resp.resp.result, resp.resp.error);\n"
        "\t\t\tret = -EINVAL;\n"
        "\t\t\tgoto out_free;\n"
        "\t\t}\n\n"
        "\t\tremaining -= req->data_len;\n"
        "\t\tdata += req->data_len;\n"
        "\t\tseg_id++;\n"
        "\t}\n\n"
        '\tath12k_warn(ab, "qmi QDSS config download ok (%zu B, %u segs)\\n", fw->size, seg_id);\n'
        "\tret = 0;\n\n"
        "out_free:\n"
        "\tkfree(req);\n"
        "out_release:\n"
        "\trelease_firmware(fw);\n"
        "\treturn ret;\n"
        "}\n\n"
        "static int ath12k_qmi_wlanfw_mode_send(struct ath12k_base *ab,\n",
        marker="wuji-qdss-send",
        label="qmi-c-qdss-send-fn",
    )
    patch_once(
        ath / "qmi.c",
        "\tif (hw_params->fw.download_aux_ucode) {\n"
        "\t\tret = ath12k_qmi_wlanfw_aux_uc_info_send(ab);\n"
        "\t\tif (ret < 0) {\n"
        '\t\t\tath12k_warn(ab, "qmi failed to send aux_uc info req: %d\\n", ret);\n'
        "\t\t\treturn ret;\n"
        "\t\t}\n"
        "\t}\n\n"
        "\treturn ret;\n",
        "\tif (hw_params->fw.download_aux_ucode) {\n"
        "\t\tret = ath12k_qmi_wlanfw_aux_uc_info_send(ab);\n"
        "\t\tif (ret < 0) {\n"
        '\t\t\tath12k_warn(ab, "qmi failed to send aux_uc info req: %d (non-fatal on Peach)\\n", ret);\n'
        "\t\t\tret = 0;\n"
        "\t\t}\n"
        "\t}\n\n"
        "\tif (!(hw_params->qmi_cnss_feature_bitmap & BIT(CNSS_QDSS_CFG_MISS_V01))) { /* wuji-qdss-call */\n"
        "\t\tret = ath12k_qmi_wlanfw_qdss_config_send(ab);\n"
        "\t\tif (ret < 0) {\n"
        '\t\t\tath12k_warn(ab, "qmi QDSS config download failed: %d (continuing)\\n", ret);\n'
        "\t\t\tret = 0;\n"
        "\t\t}\n"
        "\t}\n\n"
        "\treturn ret;\n",
        marker="wuji-qdss-call",
        label="qmi-aux-uc-and-qdss-call",
    )
    patch_once(
        ath / "qmi.c",
        '\tath12k_dbg(ab, ATH12K_DBG_QMI, "qmi firmware ready\\n");\n'
        "\tath12k_qmi_driver_event_post(qmi, ATH12K_QMI_EVENT_FW_READY, NULL);\n",
        "\t{ /* wuji-fw-ready-log */\n"
        "\t\tconst struct qmi_wlanfw_fw_ready_ind_msg_v01 *msg = decoded;\n"
        '\t\tath12k_warn(ab, "qmi FW_READY_IND received (sku=0x%llx)\\n",\n'
        "\t\t\t    (unsigned long long)(msg && msg->soft_sku_features_valid ? msg->soft_sku_features : 0ULL));\n"
        "\t}\n"
        "\tath12k_qmi_driver_event_post(qmi, ATH12K_QMI_EVENT_FW_READY, NULL);\n",
        marker="wuji-fw-ready-log",
        label="qmi-fw-ready-ind-log",
    )
    patch_once(
        ath / "qmi.c",
        "\treq.nw_on_demand_mem_valid = 1;\n\treq.nw_on_demand_mem = 1;\n",
        "\t/* Peach cnss2 omits TLV 0x33 unless firmware explicitly advertises nw_on_demand_ddr */\n"
        "\tif (nw_on_demand_ddr) {\n\t\treq.nw_on_demand_mem_valid = 1;\n\t\treq.nw_on_demand_mem = 1;\n\t}\n",
        marker="if (nw_on_demand_ddr)",
        label="qmi-tlv33-gate",
    )
    patch_once(
        ath / "qmi.c",
        "\tif (!ab->qmi.num_radios || ab->qmi.num_radios == U8_MAX) {",
        '\tif (!ag->mlo_capable) {\n'
        '\t\tath12k_dbg(ab, ATH12K_DBG_QMI, "MLO disabled on Peach, skip QMI MLO cap\\n");\n'
        '\t\treturn 0;\n'
        '\t}\n\n'
        "\tif (!ab->qmi.num_radios || ab->qmi.num_radios == U8_MAX) {",
        marker="MLO disabled on Peach",
        label="qmi-mlo-respect",
    )
    applied.append("4-peach-qmi-qdss-wake-fw-ready")

    # 5. API-1-only Peach BDF & regdb fetch (zero board-2.bin invalid-magic errors) + OTP board_id lookup
    patch_once(
        ath / "core.c",
        "\tfilename = ATH12K_BOARD_API2_FILE;\n\n"
        "\tret = ath12k_core_create_board_name(ab, boardname, sizeof(boardname));\n",
        "\tfilename = ATH12K_BOARD_API2_FILE;\n"
        "\tboardname[0] = '\\0';\n"
        "\tfallback_boardname[0] = '\\0';\n"
        "\tif (ab->hw_params->fw.board_api1_only) /* wuji-bdf-api1-skip */\n"
        "\t\tgoto api1;\n\n"
        "\tret = ath12k_core_create_board_name(ab, boardname, sizeof(boardname));\n",
        marker="wuji-bdf-api1-skip",
        label="core-bdf-skip-api2",
    )
    patch_once(
        ath / "core.c",
        "\tbd_api = 1;\n\tret = ath12k_core_fetch_board_data_api_1(ab, bd, ATH12K_DEFAULT_BOARD_FILE);\n",
        "api1:\n"
        "\tbd_api = 1;\n\t{\n"
        "\t\tchar peach_bdf[24];\n"
        "\t\tu32 bid = ab->qmi.target.board_id;\n"
        "\t\tif (bid == 0 || bid == 0xff)\n"
        '\t\t\tsnprintf(peach_bdf, sizeof(peach_bdf), "bdwlan.elf");\n'
        "\t\telse if (bid < 0xff)\n"
        '\t\t\tsnprintf(peach_bdf, sizeof(peach_bdf), "bdwlan.e%02x", bid);\n'
        "\t\telse\n"
        '\t\t\tsnprintf(peach_bdf, sizeof(peach_bdf), "bdwlan%02x.e%02x", (bid >> 8) & 0xff, bid & 0xff);\n'
        '\t\tath12k_warn(ab, "peach board_id=0x%x -> %s\\n", bid, peach_bdf);\n'
        "\t\tif (!ath12k_core_fetch_board_data_api_1(ab, bd, peach_bdf) ||\n"
        '\t\t    !ath12k_core_fetch_board_data_api_1(ab, bd, "bdwlan.elf"))\n'
        "\t\t\tgoto success;\n"
        "\t}\n"
        "\tret = ath12k_core_fetch_board_data_api_1(ab, bd, ATH12K_DEFAULT_BOARD_FILE);\n",
        marker="peach_bdf",
        label="core-otp-bdf-lookup",
    )
    patch_once(
        ath / "core.c",
        "int ath12k_core_fetch_regdb(struct ath12k_base *ab, struct ath12k_board_data *bd)\n"
        "{\n"
        "\tchar boardname[BOARD_NAME_SIZE], default_boardname[BOARD_NAME_SIZE];\n"
        "\tint ret;\n\n"
        "\tret = ath12k_core_create_board_name(ab, boardname, BOARD_NAME_SIZE);\n",
        "int ath12k_core_fetch_regdb(struct ath12k_base *ab, struct ath12k_board_data *bd)\n"
        "{\n"
        "\tchar boardname[BOARD_NAME_SIZE], default_boardname[BOARD_NAME_SIZE];\n"
        "\tint ret;\n\n"
        "\tif (ab->hw_params->fw.board_api1_only) /* wuji-regdb-api1-skip */\n"
        "\t\tgoto api1;\n\n"
        "\tret = ath12k_core_create_board_name(ab, boardname, BOARD_NAME_SIZE);\n",
        marker="wuji-regdb-api1-skip",
        label="core-regdb-skip-api2",
    )
    patch_once(
        ath / "core.c",
        "\tret = ath12k_core_fetch_board_data_api_1(ab, bd, ATH12K_REGDB_FILE_NAME);\n",
        "api1:\n\tret = ath12k_core_fetch_board_data_api_1(ab, bd, ATH12K_REGDB_FILE_NAME);\n",
        marker="api1:\n\tret = ath12k_core_fetch_board_data_api_1(ab, bd, ATH12K_REGDB_FILE_NAME);",
        label="core-regdb-api1-label",
    )
    patch_once(
        ath / "core.c",
        '\t\tath12k_dbg(ab, ATH12K_DBG_BOOT, "group %d started\\n", ag->id);\n',
        '\t\tath12k_warn(ab, "core_qmi_firmware_ready: group %d started\\n", ag->id); /* wuji-fw-ready-done-log */\n',
        marker="wuji-fw-ready-done-log",
        label="core-fw-ready-done-log",
    )
    applied.append("5-otp-board-id-bdf-api1-only")

    # 6. Disable MLO on Peach + Linux v7.0.14 mac_phy_caps stride fix + non-MLO VDEV empty MLO trailer
    patch_once(
        ath / "core.c",
        "\tag->mlo_capable = true;\n",
        "\tag->mlo_capable = (ab->hw_rev != ATH12K_HW_QCC2072_HW10);\t/* wuji-peach-no-mlo */\n",
        marker="wuji-peach-no-mlo",
        label="core-disable-peach-mlo",
    )
    patch_once(
        ath / "wmi.c",
        "\t\tsvc_rdy_ext->mac_phy_caps = kzalloc((svc_rdy_ext->tot_phy_id) * len,\n"
        "\t\t\t\t\t\t    GFP_ATOMIC);\n",
        "\t\tsvc_rdy_ext->mac_phy_caps = kzalloc((size_t)svc_rdy_ext->tot_phy_id *\n"
        "\t\t\t\t\t\t    sizeof(*svc_rdy_ext->mac_phy_caps), /* wuji-mac-phy-stride */\n"
        "\t\t\t\t\t\t    GFP_ATOMIC);\n",
        marker="wuji-mac-phy-stride",
        label="wmi-mac-phy-caps-stride",
    )
    patch_once(
        ath / "wmi.c",
        "\tlen = sizeof(*cmd) + TLV_HDR_SIZE +\n"
        "\t\t(WMI_NUM_SUPPORTED_BAND_MAX * sizeof(*txrx_streams)) +\n"
        "\t\t(is_ml_vdev ? TLV_HDR_SIZE + sizeof(*ml_params) : 0);\n",
        "\tbool add_empty_mlo = (!is_ml_vdev && ar->ab->hw_rev == ATH12K_HW_QCC2072_HW10); /* wuji-vdev-mlo-trailer */\n"
        "\tlen = sizeof(*cmd) + TLV_HDR_SIZE +\n"
        "\t\t(WMI_NUM_SUPPORTED_BAND_MAX * sizeof(*txrx_streams)) +\n"
        "\t\t(is_ml_vdev ? TLV_HDR_SIZE + sizeof(*ml_params) : (add_empty_mlo ? TLV_HDR_SIZE : 0));\n",
        marker="wuji-vdev-mlo-trailer",
        label="wmi-vdev-mlo-trailer-len",
    )
    patch_once(
        ath / "wmi.c",
        "\t\tether_addr_copy(ml_params->mld_macaddr.addr, args->mld_addr);\n"
        "\t}\n",
        "\t\tether_addr_copy(ml_params->mld_macaddr.addr, args->mld_addr);\n"
        "\t} else if (add_empty_mlo) { /* wuji-vdev-mlo-trailer-hdr */\n"
        "\t\ttlv = ptr;\n"
        "\t\ttlv->header = ath12k_wmi_tlv_hdr(WMI_TAG_ARRAY_STRUCT, 0);\n"
        "\t}\n",
        marker="wuji-vdev-mlo-trailer-hdr",
        label="wmi-vdev-mlo-trailer-hdr",
    )
    applied.append("6-peach-mlo-mac-phy-stride-vdev-trailer")

    # 7. Scan dwell tuning (35ms active / 110ms passive) + skip 6 GHz / DFS in unconstrained scans
    patch_once(
        ath / "wmi.c",
        "\targ->dwell_time_active = 50;\n\targ->dwell_time_active_2g = 0;\n\targ->dwell_time_passive = 150;",
        "\targ->dwell_time_active = 35;\n\targ->dwell_time_active_2g = 0;\n\targ->dwell_time_passive = 110;",
        marker="arg->dwell_time_active = 35;",
        label="wmi-scan-dwell",
    )
    patch_once(
        module / "src/nw_cfg80211_control.c",
        "    if (freq_bytes) continue;\n"
        "    for (unsigned i = 0; i < supported->n_channels; i++)\n"
        "      if (!(supported->channels[i].flags & (IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_NO_20MHZ)))\n"
        "        request->req.channels[request->req.n_channels++] = &supported->channels[i];",
        "    if (freq_bytes) continue;\n"
        "    if (band == NL80211_BAND_6GHZ) continue;\n"
        "    for (unsigned i = 0; i < supported->n_channels; i++)\n"
        "      if (!(supported->channels[i].flags & (IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_NO_20MHZ | IEEE80211_CHAN_RADAR)))\n"
        "        request->req.channels[request->req.n_channels++] = &supported->channels[i];",
        marker="band == NL80211_BAND_6GHZ",
        label="cfg80211-skip-6ghz-unconstrained",
    )
    applied.append("7-scan-dwell-and-skip-6ghz")

    # 8. Always bind deterministic board MAC (matches /arm-io/wlan + en0 LLADDR)
    patch_once(
        ath / "mac.c",
        "\t\tif (!is_valid_ether_addr(ar->mac_addr) ||\n"
        "\t\t    (!ar->mac_addr[0] && ar->mac_addr[1] == 0x03 && ar->mac_addr[2] == 0x7f)) {\n",
        "\t\t{\t/* wuji-always-board-mac: match en0 and /arm-io/wlan */\n",
        marker="wuji-always-board-mac",
        label="mac-always-board-mac",
    )
    applied.append("8-always-board-mac")

    # 9. GTK rekey fix + peer_id==0 reconnect fix + Tier-2 TX pool/queue tuning
    patch_once(
        module / "src/nw_cfg80211_control.c",
        "  assoc_request.crypto.control_port_no_encrypt = true;",
        "  assoc_request.crypto.control_port_no_encrypt = !wpa_versions;\n"
        "  { extern int nw_wifi_ps_default;\n"
        "    if (!nw_wifi_ps_default) {\n"
        "      rdev->wiphy.flags &= ~WIPHY_FLAG_PS_ON_BY_DEFAULT;\n"
        "      if (primary && primary->ieee80211_ptr) primary->ieee80211_ptr->ps = false;\n"
        "      if (rdev->ops->set_power_mgmt) (void)rdev_set_power_mgmt(rdev, primary, false, -1);\n"
        "    } }",
        marker="control_port_no_encrypt = !wpa_versions;",
        label="gtk-rekey-control-port",
    )
    patch_once(
        ath / "dp_peer.c",
        "\tif (!peer_id || peer_id >= ATH12K_DP_PEER_ID_INVALID)",
        "\tif (peer_id >= ATH12K_DP_PEER_ID_INVALID)",
        marker="if (peer_id >= ATH12K_DP_PEER_ID_INVALID)",
        label="dp-peer-allow-id0",
    )
    patch_once(
        ath / "dp_rx.c",
        "\tif (rxcb->peer_id)\n\t\tpeer = ath12k_dp_link_peer_find_by_peerid(dp_pdev, rxcb->peer_id);",
        "\tif (rxcb->peer_id != HAL_INVALID_PEERID)\n\t\tpeer = ath12k_dp_link_peer_find_by_peerid(dp_pdev, rxcb->peer_id);",
        marker="rxcb->peer_id != HAL_INVALID_PEERID",
        label="dp-rx-allow-id0",
    )
    patch_once(
        ath / "wifi7/dp_mon.c",
        "\t\tif (peer_id)\n\t\t\tppdu_info->peer_id = peer_id;",
        "\t\tif (peer_id != HAL_INVALID_PEERID)\n\t\t\tppdu_info->peer_id = peer_id;",
        marker="peer_id != HAL_INVALID_PEERID",
        label="dp-mon-allow-id0",
    )
    patch_once(
        module / "src/nw_wifi.c",
        "  nw_wifi_buffer_pool_configure(1024 * 1024);",
        "  nw_wifi_buffer_pool_configure(12 * 1024 * 1024);",
        marker="nw_wifi_buffer_pool_configure(12 * 1024 * 1024);",
        label="tx-12m-pool",
    )
    patch_once(
        module / "src/nw_wifi.c",
        "  static unsigned last_frames; nw_wifi_control_poll(); lx_pump(); nw_mainline_run(); wmi_stuck();",
        "  { extern int nw_wifi_ps_default;\n"
        "    if (g_hw && !nw_wifi_ps_default) g_hw->wiphy->flags &= ~WIPHY_FLAG_PS_ON_BY_DEFAULT; }\n"
        "  static unsigned last_frames; nw_wifi_control_poll(); nw_mainline_run(); lx_pump(); wmi_stuck();",
        marker="nw_wifi_control_poll(); nw_mainline_run(); lx_pump();",
        label="tx-step-order",
    )
    patch_once(
        module / "src/nw_mainline.c",
        "  if (stopping || status.state != NW_STA_UP || tx_count >= 256 || tx_bytes + length > 512 * 1024) {",
        "  if (stopping || status.state != NW_STA_UP || tx_count >= 1024 || tx_bytes + length > 2048 * 1024) {",
        marker="tx_count >= 1024",
        label="tx-queue-budget",
    )
    patch_once(
        module / "src/nw_mainline.c",
        "  for (unsigned budget = 0; budget < 64; budget++) {",
        "  for (unsigned budget = 0; budget < 128; budget++) {",
        marker="budget < 128",
        label="tx-burst-count",
    )
    patch_once(
        module / "src/nw_mainline.c",
        "    if (lx_now_ns() - started >= 2000000ULL) return;",
        "    if (lx_now_ns() - started >= 4000000ULL) return;",
        marker="4000000ULL",
        label="tx-burst-time",
    )
    patch_once(
        module / "shim/include/lx_os.h",
        "#define dma_unmap_single(d, h, n, dir) lx_dma_sync(d, h, n, dir)",
        "#define dma_unmap_single(d, h, n, dir) ((dir) == DMA_TO_DEVICE ? (void)0 : lx_dma_sync((d), (h), (n), (dir)))",
        marker="(dir) == DMA_TO_DEVICE ? (void)0",
        label="dma-unmap-tx-skip",
    )
    applied.append("9-gtk-rekey-peer0-tx-tuning")

    # 10. Kernel-only direct scan entry point `nw_wifi_direct_scan()` for Stage 2a (`wuji-wifi=2`)
    patch_once(
        module / "include/nw_abi.h",
        "int nw_wifi_scan(const uint8_t *ssid, size_t len);                       /* ssid may be NULL (all networks) */",
        "int nw_wifi_scan(const uint8_t *ssid, size_t len);                       /* ssid may be NULL (all networks) */\n"
        "int nw_wifi_direct_scan(void);                                           /* Stage 2a kernel-only scan (no supplicant) */\n"
        "void nw_wifi_set_ps_default(int enabled);                                /* 0 = disable WIPHY_FLAG_PS_ON_BY_DEFAULT */",
        marker="int nw_wifi_direct_scan(void);",
        label="abi-direct-scan",
    )
    patch_once(
        module / "include/nw_abi.h",
        "int nw_wifi_direct_scan(void);                                           /* Stage 2a kernel-only scan (no supplicant) */\n"
        "void nw_wifi_set_ps_default(int enabled);                                /* 0 = disable WIPHY_FLAG_PS_ON_BY_DEFAULT */",
        "int nw_wifi_direct_scan(void);                                           /* Stage 2a kernel-only scan (no supplicant) */\n"
        "void nw_wifi_set_ps_default(int enabled);                                /* 0 = disable WIPHY_FLAG_PS_ON_BY_DEFAULT */\n"
        "int nw_wifi_set_ps(int enabled, int timeout_ms);                         /* runtime 802.11 PS toggle (stage2Worker only) */\n"
        "int nw_wifi_ps_retryable(int status);",
        marker="int nw_wifi_set_ps(int enabled, int timeout_ms);",
        label="abi-runtime-ps",
    )
    patch_once(
        module / "src/nw_cfg80211_control.h",
        "int nw_cfg80211_set_power(int enabled);",
        "int nw_cfg80211_set_power(int enabled);\nint nw_cfg80211_direct_scan(void);",
        marker="nw_cfg80211_direct_scan",
        label="ctl-h-direct-scan",
    )
    patch_once(
        module / "src/nw_cfg80211_control.c",
        "int nw_cfg80211_set_power(int enabled) {",
        "int nw_wifi_ps_default = 0;\n"
        "void nw_wifi_set_ps_default(int enabled) { nw_wifi_ps_default = enabled != 0; }\n"
        "int nw_cfg80211_direct_scan(void) {\n"
        "  if (!primary || !primary->registered) return -ENODEV;\n"
        "  if (owner) return -EBUSY;\n"
        "  if (!radio_enabled) return -ERFKILL;\n"
        "  struct cfg80211_registered_device *rdev = wiphy_to_rdev(primary->ieee80211_ptr->wiphy);\n"
        "  rtnl_lock();\n"
        "  int result = dev_open(primary, NULL);\n"
        "  if (!result) {\n"
        "    wiphy_lock(&rdev->wiphy);\n"
        "    result = scan(rdev, NULL);\n"
        "    wiphy_unlock(&rdev->wiphy);\n"
        "  }\n"
        "  rtnl_unlock();\n"
        "  return result;\n"
        "}\n"
        "int nw_cfg80211_set_power(int enabled) {",
        marker="int nw_cfg80211_direct_scan(void)",
        label="ctl-c-direct-scan",
    )
    patch_once(
        module / "src/nw_cfg80211_control.c",
        "void nw_wifi_set_ps_default(int enabled) { nw_wifi_ps_default = enabled != 0; }",
        "void nw_wifi_set_ps_default(int enabled) { nw_wifi_ps_default = enabled != 0; }\n"
        "int nw_wifi_set_ps(int enabled, int timeout_ms) {\n"
        "  if (!primary || !primary->registered || !primary->ieee80211_ptr || !primary->ieee80211_ptr->wiphy) return -ENODEV;\n"
        "  struct cfg80211_registered_device *rdev = wiphy_to_rdev(primary->ieee80211_ptr->wiphy);\n"
        "  if (!rdev || !rdev->ops || !rdev->ops->set_power_mgmt) return -EOPNOTSUPP;\n"
        "  rtnl_lock();\n"
        "  wiphy_lock(&rdev->wiphy);\n"
        "  int rc = rdev_set_power_mgmt(rdev, primary, enabled != 0, timeout_ms);\n"
        "  if (!rc) {\n"
        "    nw_wifi_ps_default = enabled != 0;\n"
        "    if (enabled) rdev->wiphy.flags |= WIPHY_FLAG_PS_ON_BY_DEFAULT;\n"
        "    else rdev->wiphy.flags &= ~WIPHY_FLAG_PS_ON_BY_DEFAULT;\n"
        "    primary->ieee80211_ptr->ps = enabled != 0;\n"
        "  }\n"
        "  wiphy_unlock(&rdev->wiphy);\n"
        "  rtnl_unlock();\n"
        "  return rc;\n"
        "}\n"
        "/* Keep the Linux errno namespace on this side of the XNU bridge. */\n"
        "int nw_wifi_ps_retryable(int status) {\n"
        "  return status == -ENODEV || status == -EAGAIN || status == -EBUSY || status == -ETIMEDOUT;\n"
        "}",
        marker="int nw_wifi_set_ps(int enabled, int timeout_ms)",
        label="ctl-c-runtime-ps",
    )
    # macOS reasserts Wi-Fi power during system wake. The lower cfg80211
    # driver already treats an enabled, running device as unchanged. Do not
    # discard a live association, an in-flight join or its transmit epoch.
    patch_once(
        module / "src/nw_mainline.c",
        "void nw_wifi_power(int enabled) {\n"
        "  lx_shared_spin_lock(&boundary_lock); memzero_explicit(&ui, sizeof(ui));",
        "void nw_wifi_power(int enabled) {\n"
        "  lx_shared_spin_lock(&boundary_lock);\n"
        "  if (enabled && radio.enabled && (status.state == NW_STA_UP || join_waiting)) {\n"
        "    unsigned kept = status.state;\n"
        "    lx_shared_spin_unlock(&boundary_lock);\n"
        '    lx_log(4, "wifi: power reassert kept state=%u", kept);\n'
        "    return;\n"
        "  }\n"
        "  memzero_explicit(&ui, sizeof(ui));",
        marker="wifi: power reassert kept state=",
        label="ml-reassert-power",
    )
    patch_once(
        module / "src/nw_mainline.c",
        "static bool scan_ack_pending;",
        "static bool scan_ack_pending;\nstatic bool direct_scan_pending;",
        marker="direct_scan_pending",
        label="ml-direct-scan-flag",
    )
    patch_once(
        module / "src/nw_mainline.c",
        "  memset(&radio, 0, sizeof(radio)); radio.enabled = true; scan_waiting = false; scan_deadline = 0;",
        "  memset(&radio, 0, sizeof(radio)); radio.enabled = true; scan_waiting = false; scan_deadline = 0; direct_scan_pending = false;",
        marker="direct_scan_pending = false;",
        label="ml-direct-scan-init",
    )
    patch_once(
        module / "src/nw_mainline.c",
        "int nw_wifi_scan(const u8 *ssid, size_t length) { return nw_wifi_scan_frequencies(ssid, length, NULL, 0); }",
        "int nw_wifi_scan(const u8 *ssid, size_t length) { return nw_wifi_scan_frequencies(ssid, length, NULL, 0); }\n"
        "int nw_wifi_direct_scan(void) {\n"
        "  lx_shared_spin_lock(&boundary_lock);\n"
        "  if (stopping || !radio.enabled) { lx_shared_spin_unlock(&boundary_lock); return -ENETDOWN; }\n"
        "  if (scan_waiting) { lx_shared_spin_unlock(&boundary_lock); return 0; }\n"
        "  direct_scan_pending = true; scan_waiting = true; scan_deadline = lx_now_ms() + 15000;\n"
        "  lx_shared_spin_unlock(&boundary_lock);\n"
        "  return 0;\n"
        "}",
        marker="int nw_wifi_direct_scan(void)",
        label="ml-direct-scan-fn",
    )
    patch_once(
        module / "src/nw_mainline.c",
        "  bool scan_ack = scan_ack_pending; scan_ack_pending = false;\n"
        "  pending = ui; bool power_changing = radio.pending; lx_shared_spin_unlock(&boundary_lock);\n"
        "  if (scan_ack && nw_events.scan_done) nw_events.scan_done();",
        "  bool scan_ack = scan_ack_pending; scan_ack_pending = false;\n"
        "  bool do_direct_scan = direct_scan_pending; direct_scan_pending = false;\n"
        "  pending = ui; bool power_changing = radio.pending; lx_shared_spin_unlock(&boundary_lock);\n"
        "  if (scan_ack && nw_events.scan_done) nw_events.scan_done();\n"
        "  if (do_direct_scan && !power_changing) {\n"
        "    int drc = nw_cfg80211_direct_scan();\n"
        "    if (drc < 0) {\n"
        "      lx_shared_spin_lock(&boundary_lock); scan_waiting = false; lx_shared_spin_unlock(&boundary_lock);\n"
        '      lx_log(4, "wifi: direct scan failed: %d", drc);\n'
        "    }\n"
        "  }",
        marker="do_direct_scan",
        label="ml-direct-scan-run",
    )
    applied.append("10-kernel-only-direct-scan")

    # 11. Guard __ath12k_dbg / ath12k_dbg_dump under CONFIG_ATH12K_DEBUG so
    #     dropping -DCONFIG_ATH12K_DEBUG (ath12k_debug_mask is hardcoded to 0 in
    #     nw_wifi.c) compiles cleanly while keeping ath12k_info/warn/err intact.
    patch_once(
        module / "src/nw_debug.c",
        "void __ath12k_dbg(struct ath12k_base *ab, enum ath12k_debug_mask mask, const char *fmt, ...) { (void)ab; (void)mask; va_list ap; va_start(ap, fmt); emit(7, fmt, ap); va_end(ap); }\n"
        "void ath12k_dbg_dump(struct ath12k_base *ab, enum ath12k_debug_mask mask, const char *msg, const char *prefix, const void *buf, size_t len) {\n"
        "  (void)ab; (void)prefix; if (!(ath12k_debug_mask & mask)) return; if (msg) lx_plat->log(7, msg);\n"
        "  const u8 *p = buf; char l[100];\n"
        "  for (size_t i = 0; i < len; i += 16) { int o = snprintf(l, sizeof l, \"%04zx:\", i); for (size_t k = i; k < i + 16 && k < len; k++) o += snprintf(l + o, sizeof l - o, \" %02x\", p[k]); lx_plat->log(7, l); } }",
        "#ifdef CONFIG_ATH12K_DEBUG\n"
        "void __ath12k_dbg(struct ath12k_base *ab, enum ath12k_debug_mask mask, const char *fmt, ...) { (void)ab; (void)mask; va_list ap; va_start(ap, fmt); emit(7, fmt, ap); va_end(ap); }\n"
        "void ath12k_dbg_dump(struct ath12k_base *ab, enum ath12k_debug_mask mask, const char *msg, const char *prefix, const void *buf, size_t len) {\n"
        "  (void)ab; (void)prefix; if (!(ath12k_debug_mask & mask)) return; if (msg) lx_plat->log(7, msg);\n"
        "  const u8 *p = buf; char l[100];\n"
        "  for (size_t i = 0; i < len; i += 16) { int o = snprintf(l, sizeof l, \"%04zx:\", i); for (size_t k = i; k < i + 16 && k < len; k++) o += snprintf(l + o, sizeof l - o, \" %02x\", p[k]); lx_plat->log(7, l); } }\n"
        "#endif",
        marker="#ifdef CONFIG_ATH12K_DEBUG",
        label="nw-debug-ifdef",
    )
    applied.append("11-nw-debug-ifdef")

    # 12. Fix Peach regulatory update completion wedge & 11d chan-list stall:
    #     - wmi.c: capture pdev_idx before ath12k_reg_validate_reg_info() so DROP/FALLBACK
    #       (rejected or unchanged CC) still wakes ar->regd_update_completed at out:.
    #     - reg.c: complete_all on timeout (never stay permanently wedged), log status/phy/cc
    #       on rejected CC, complete on country WMI send error, and only wait on 11d scan
    #       when state_11d == ATH12K_11D_RUNNING (avoid 20s ab->workqueue block in PREPARING).
    #     - core.c / mac.c: complete_all(&ar->regd_update_completed) if WMI country cmd send fails.
    patch_once(
        ath / "wmi.c",
        "\tret = ath12k_pull_reg_chan_list_ext_update_ev(ab, skb, reg_info);\n"
        "\tif (ret) {\n"
        '\t\tath12k_warn(ab, "failed to extract regulatory info from received event\\n");\n'
        "\t\tgoto mem_free;\n"
        "\t}\n\n"
        "\tret = ath12k_reg_validate_reg_info(ab, reg_info);\n",
        "\tret = ath12k_pull_reg_chan_list_ext_update_ev(ab, skb, reg_info);\n"
        "\tif (ret) {\n"
        '\t\tath12k_warn(ab, "failed to extract regulatory info from received event\\n");\n'
        "\t\tgoto mem_free;\n"
        "\t}\n\n"
        "\t/* wuji-regd-pdev-before-validate: ensure DROP/FALLBACK still completes regd_update_completed */\n"
        "\tif (reg_info->phy_id < ab->num_radios)\n"
        "\t\tpdev_idx = reg_info->phy_id;\n"
        "\telse if (reg_info->status_code != REG_SET_CC_STATUS_PASS &&\n"
        "\t\t ab->hw_params->single_pdev_only && ab->num_radios > 0)\n"
        "\t\tpdev_idx = 0;\n\n"
        "\tret = ath12k_reg_validate_reg_info(ab, reg_info);\n",
        marker="wuji-regd-pdev-before-validate",
        label="wmi-regd-pdev-before-validate",
    )
    patch_once(
        ath / "reg.c",
        "\tif (time_left == 0) {\n"
        '\t\tath12k_warn(ab, "Timeout while waiting for regulatory update");\n',
        "\tif (time_left == 0) {\n"
        '\t\tath12k_warn(ab, "Timeout while waiting for regulatory update");\n'
        "\t\tcomplete_all(&ar->regd_update_completed); /* wuji-regd-complete-on-timeout */\n",
        marker="wuji-regd-complete-on-timeout",
        label="reg-complete-on-timeout",
    )
    patch_once(
        ath / "reg.c",
        '\t\t\tif (ret)\n'
        '\t\t\t\tath12k_warn(ar->ab,\n'
        '\t\t\t\t\t    "failed set current country code: %d\\n", ret);\n'
        '\t\t} else {\n'
        '\t\t\targ.flags = ALPHA_IS_SET;\n'
        '\t\t\tmemcpy(&arg.cc_info.alpha2, request->alpha2, 2);\n'
        '\t\t\targ.cc_info.alpha2[2] = 0;\n\n'
        '\t\t\tret = ath12k_wmi_send_init_country_cmd(ar, &arg);\n'
        '\t\t\tif (ret)\n'
        '\t\t\t\tath12k_warn(ar->ab,\n'
        '\t\t\t\t\t    "failed set INIT Country code: %d\\n", ret);\n'
        '\t\t}\n',
        '\t\t\tif (ret) {\n'
        '\t\t\t\tath12k_warn(ar->ab,\n'
        '\t\t\t\t\t    "failed set current country code: %d\\n", ret);\n'
        '\t\t\t\tcomplete_all(&ar->regd_update_completed); /* wuji-regd-notifier-err-complete */\n'
        '\t\t\t}\n'
        '\t\t} else {\n'
        '\t\t\targ.flags = ALPHA_IS_SET;\n'
        '\t\t\tmemcpy(&arg.cc_info.alpha2, request->alpha2, 2);\n'
        '\t\t\targ.cc_info.alpha2[2] = 0;\n\n'
        '\t\t\tret = ath12k_wmi_send_init_country_cmd(ar, &arg);\n'
        '\t\t\tif (ret) {\n'
        '\t\t\t\tath12k_warn(ar->ab,\n'
        '\t\t\t\t\t    "failed set INIT Country code: %d\\n", ret);\n'
        '\t\t\t\tcomplete_all(&ar->regd_update_completed);\n'
        '\t\t\t}\n'
        '\t\t}\n',
        marker="wuji-regd-notifier-err-complete",
        label="reg-notifier-err-complete",
    )
    patch_once(
        ath / "reg.c",
        "\t\tif (ar->state_11d != ATH12K_11D_IDLE) {\n"
        "\t\t\tleft = wait_for_completion_timeout(&ar->completed_11d_scan,\n",
        "\t\tif (ar->state_11d == ATH12K_11D_RUNNING) { /* wuji-regd-11d-running-only */\n"
        "\t\t\tleft = wait_for_completion_timeout(&ar->completed_11d_scan,\n",
        marker="wuji-regd-11d-running-only",
        label="reg-11d-running-only",
    )
    patch_once(
        ath / "reg.c",
        '\t\tath12k_warn(ab, "Failed to set the requested Country regulatory setting\\n");\n',
        '\t\tath12k_warn(ab, "Failed to set the requested Country regulatory setting (status=%d phy=%u cc=%c%c)\\n", /* wuji-regd-status-log */\n'
        "\t\t\t    reg_info->status_code, reg_info->phy_id,\n"
        "\t\t\t    reg_info->alpha2[0] ? reg_info->alpha2[0] : '?',\n"
        "\t\t\t    reg_info->alpha2[1] ? reg_info->alpha2[1] : '?');\n",
        marker="wuji-regd-status-log",
        label="reg-status-log",
    )
    patch_once(
        ath / "core.c",
        "\t\tret = ath12k_wmi_send_set_current_country_cmd(ar, &arg);\n"
        "\t\tif (ret)\n"
        "\t\t\tath12k_warn(ar->ab,\n"
        '\t\t\t\t    "pdev id %d failed set current country code: %d\\n",\n'
        "\t\t\t\t    i, ret);\n",
        "\t\tret = ath12k_wmi_send_set_current_country_cmd(ar, &arg);\n"
        "\t\tif (ret) {\n"
        "\t\t\tath12k_warn(ar->ab,\n"
        '\t\t\t\t    "pdev id %d failed set current country code: %d\\n",\n'
        "\t\t\t\t    i, ret);\n"
        "\t\t\tcomplete_all(&ar->regd_update_completed); /* wuji-regd-11d-err-complete */\n"
        "\t\t}\n",
        marker="wuji-regd-11d-err-complete",
        label="core-11d-err-complete",
    )
    patch_once(
        ath / "mac.c",
        "\t\t\treinit_completion(&ar->regd_update_completed);\n"
        "\t\t\tath12k_wmi_send_set_current_country_cmd(ar, &arg);\n",
        "\t\t\treinit_completion(&ar->regd_update_completed);\n"
        "\t\t\tif (ath12k_wmi_send_set_current_country_cmd(ar, &arg))\n"
        "\t\t\t\tcomplete_all(&ar->regd_update_completed); /* wuji-regd-reconfig-err-complete */\n",
        marker="wuji-regd-reconfig-err-complete",
        label="mac-reconfig-err-complete",
    )
    patch_once(
        ath / "mac.c",
        "\t\t\tret = ath12k_wmi_send_set_current_country_cmd(ar, &current_cc);\n"
        "\t\t\tif (ret)\n"
        "\t\t\t\tath12k_warn(ar->ab,\n"
        '\t\t\t\t\t    "failed set cc code for mac register: %d\\n",\n'
        "\t\t\t\t\t    ret);\n",
        "\t\t\tret = ath12k_wmi_send_set_current_country_cmd(ar, &current_cc);\n"
        "\t\t\tif (ret) {\n"
        "\t\t\t\tath12k_warn(ar->ab,\n"
        '\t\t\t\t\t    "failed set cc code for mac register: %d\\n",\n'
        "\t\t\t\t\t    ret);\n"
        "\t\t\t\tcomplete_all(&ar->regd_update_completed); /* wuji-regd-hwreg-err-complete */\n"
        "\t\t\t}\n",
        marker="wuji-regd-hwreg-err-complete",
        label="mac-hwreg-err-complete",
    )
    applied.append("12-peach-regd-completion-fix")

    # 13. Wi-Fi 6/7 PHY mode, channel width, MCS/NSS telemetry, and 1024 B TLV-safe beacon/probe IEs:
    #     - include/nw_abi.h: enum nw_phy_mode, enum nw_bw_code, status.{phy_mode,mcs,nss,bw_code},
    #       nw_bss_info.ie[1024] (was 384 B, which truncated HE/EHT/RSN IEs on modern APs).
    #     - dp_peer.c: also copy eht_gi & eht_ru_alloc in ath12k_dp_link_peer_get_sta_rate_info_stats().
    #     - nw_mainline.{h,c}: nw_mainline_link_info_update(), clear new fields in clear_connection(),
    #       TLV-boundary-safe IE copy in scan_snapshot(), and immediate nw_wifi_link_state() refresh
    #       on NW_STA_UP transition before connect_done callback.
    #     - nw_wifi.c: derive authoritative negotiated phy_mode & bw_code from peer->sta->deflink
    #       (EHT->HE->VHT->HT->band fallback, IEEE80211_STA_RX_BW_20..320) plus arsta->peer_nss
    #       fallback; use info.txrate for live rate/mcs/nss (and phy/bw fallback only if STA absent).
    patch_once(
        module / "include/nw_abi.h",
        "  uint16_t ie_len; uint8_t ie[384];                  /* the information elements as the access point sent them */\n"
        "};\n"
        "enum { NW_STA_OFF, NW_STA_IDLE, NW_STA_SCANNING, NW_STA_AUTH, NW_STA_ASSOC, NW_STA_KEYS, NW_STA_UP };\n"
        "enum { NW_RES_OK = 0, NW_RES_NOT_FOUND = 1, NW_RES_TIMEOUT = 2, NW_RES_REJECTED = 3, NW_RES_BAD_KEY = 4, NW_RES_UNSUPPORTED = 5, NW_RES_FAILED = 6 };\n"
        "struct nw_wifi_status { uint32_t state; int32_t result; uint8_t bssid[6]; uint8_t ssid_len; uint8_t ssid[32]; uint32_t freq_mhz; int8_t signal_dbm; uint8_t mac[6]; uint32_t channels, tx_rate_100kbps; };",
        "  uint16_t ie_len; uint8_t ie[1024];                 /* the information elements as the access point sent them */\n"
        "};\n"
        "enum { NW_STA_OFF, NW_STA_IDLE, NW_STA_SCANNING, NW_STA_AUTH, NW_STA_ASSOC, NW_STA_KEYS, NW_STA_UP };\n"
        "enum { NW_RES_OK = 0, NW_RES_NOT_FOUND = 1, NW_RES_TIMEOUT = 2, NW_RES_REJECTED = 3, NW_RES_BAD_KEY = 4, NW_RES_UNSUPPORTED = 5, NW_RES_FAILED = 6 };\n"
        "enum nw_phy_mode { NW_PHY_NONE = 0, NW_PHY_11A = 1, NW_PHY_11B = 2, NW_PHY_11G = 3, NW_PHY_11N = 4, NW_PHY_11AC = 5, NW_PHY_11AX = 6, NW_PHY_11BE = 7 };\n"
        "enum nw_bw_code { NW_BW_UNKNOWN = 0, NW_BW_20 = 1, NW_BW_40 = 2, NW_BW_80 = 3, NW_BW_160 = 4, NW_BW_320 = 5 };\n"
        "struct nw_wifi_status { uint32_t state; int32_t result; uint8_t bssid[6]; uint8_t ssid_len; uint8_t ssid[32]; uint32_t freq_mhz; int8_t signal_dbm; uint8_t mac[6]; uint32_t channels, tx_rate_100kbps; uint8_t phy_mode; uint8_t mcs; uint8_t nss; uint8_t bw_code; };",
        marker="enum nw_phy_mode",
        label="abi-phy-mode-ie-1024",
    )
    patch_once(
        ath / "dp_peer.c",
        "\tinfo->txrate.he_gi = link_peer->txrate.he_gi;\n"
        "\tinfo->txrate.he_dcm = link_peer->txrate.he_dcm;\n"
        "\tinfo->txrate.he_ru_alloc = link_peer->txrate.he_ru_alloc;\n"
        "\tinfo->txrate.flags = link_peer->txrate.flags;\n",
        "\tinfo->txrate.he_gi = link_peer->txrate.he_gi;\n"
        "\tinfo->txrate.he_dcm = link_peer->txrate.he_dcm;\n"
        "\tinfo->txrate.he_ru_alloc = link_peer->txrate.he_ru_alloc;\n"
        "\tinfo->txrate.eht_gi = link_peer->txrate.eht_gi;\n"
        "\tinfo->txrate.eht_ru_alloc = link_peer->txrate.eht_ru_alloc;\n"
        "\tinfo->txrate.flags = link_peer->txrate.flags;\n",
        marker="info->txrate.eht_gi = link_peer->txrate.eht_gi;",
        label="dp-peer-eht-rate-info",
    )
    patch_once(
        module / "src/nw_mainline.h",
        "void nw_mainline_rate_update(const unsigned char *bssid, unsigned rate);\n",
        "#include <stdint.h>\n"
        "void nw_mainline_rate_update(const unsigned char *bssid, unsigned rate);\n"
        "void nw_mainline_link_info_update(const uint8_t *bssid, uint32_t tx_rate_100kbps, uint8_t phy_mode, uint8_t mcs, uint8_t nss, uint8_t bw_code);\n",
        marker="nw_mainline_link_info_update",
        label="ml-h-link-info-update",
    )
    patch_once(
        module / "src/nw_mainline.c",
        "    out->ie_len = min_t(size_t, ies->len, sizeof(out->ie)); memcpy(out->ie, ies->data, out->ie_len);\n",
        "    /* wuji-ie-tlv-boundary: copy up to sizeof(out->ie) stopping on a clean TLV boundary */\n"
        "    size_t ie_copy = 0;\n"
        "    if (ies->len <= sizeof(out->ie)) {\n"
        "      ie_copy = ies->len;\n"
        "    } else {\n"
        "      size_t off = 0;\n"
        "      while (off + 2 <= ies->len) {\n"
        "        size_t elen = 2u + (size_t)ies->data[off + 1];\n"
        "        if (off + elen > ies->len || off + elen > sizeof(out->ie)) break;\n"
        "        off += elen;\n"
        "      }\n"
        "      ie_copy = off;\n"
        "    }\n"
        "    out->ie_len = (uint16_t)ie_copy;\n"
        "    if (ie_copy) memcpy(out->ie, ies->data, ie_copy);\n",
        marker="wuji-ie-tlv-boundary",
        label="ml-c-ie-tlv-boundary",
    )
    patch_once(
        module / "src/nw_mainline.c",
        "static void clear_connection(unsigned state) {\n"
        "  status.tx_rate_100kbps = 0;\n",
        "static void clear_connection(unsigned state) {\n"
        "  status.tx_rate_100kbps = 0;\n"
        "  status.phy_mode = NW_PHY_NONE; status.mcs = 0; status.nss = 0; status.bw_code = NW_BW_UNKNOWN; /* wuji-clear-phy */\n",
        marker="wuji-clear-phy",
        label="ml-c-clear-phy",
    )
    patch_once(
        module / "src/nw_mainline.c",
        "  case NW_CONTROL_SET_PORT:\n"
        "    if (result && status.state != NW_STA_UP) {\n"
        "      join_waiting = false;\n"
        "      status.state = NW_STA_UP; status.result = NW_RES_OK;\n"
        "      lx_shared_spin_unlock(&boundary_lock); if (nw_events.connect_done) nw_events.connect_done(NW_RES_OK); return;\n"
        "    }\n",
        "  case NW_CONTROL_SET_PORT:\n"
        "    if (result && status.state != NW_STA_UP) {\n"
        "      join_waiting = false;\n"
        "      status.state = NW_STA_UP; status.result = NW_RES_OK;\n"
        "      lx_shared_spin_unlock(&boundary_lock);\n"
        "      { char link_init[128]; nw_wifi_link_state(link_init, sizeof(link_init)); } /* wuji-sta-up-link-state */\n"
        "      if (nw_events.connect_done) nw_events.connect_done(NW_RES_OK); return;\n"
        "    }\n",
        marker="wuji-sta-up-link-state",
        label="ml-c-sta-up-link-state",
    )
    patch_once(
        module / "src/nw_mainline.c",
        "void nw_mainline_rate_update(const u8 *bssid, unsigned rate) {\n"
        "  lx_shared_spin_lock(&boundary_lock);\n"
        "  if (status.state == NW_STA_UP && ether_addr_equal(status.bssid, bssid)) status.tx_rate_100kbps = rate;\n"
        "  lx_shared_spin_unlock(&boundary_lock);\n"
        "}\n",
        "void nw_mainline_rate_update(const u8 *bssid, unsigned rate) {\n"
        "  lx_shared_spin_lock(&boundary_lock);\n"
        "  if (status.state == NW_STA_UP && ether_addr_equal(status.bssid, bssid)) status.tx_rate_100kbps = rate;\n"
        "  lx_shared_spin_unlock(&boundary_lock);\n"
        "}\n"
        "void nw_mainline_link_info_update(const uint8_t *bssid, uint32_t tx_rate_100kbps, uint8_t phy_mode, uint8_t mcs, uint8_t nss, uint8_t bw_code) {\n"
        "  lx_shared_spin_lock(&boundary_lock);\n"
        "  if (status.state == NW_STA_UP && ether_addr_equal(status.bssid, bssid)) {\n"
        "    if (tx_rate_100kbps) { status.tx_rate_100kbps = tx_rate_100kbps; status.mcs = mcs; }\n"
        "    if (phy_mode != NW_PHY_NONE) status.phy_mode = phy_mode;\n"
        "    if (nss) status.nss = nss;\n"
        "    if (bw_code != NW_BW_UNKNOWN) status.bw_code = bw_code;\n"
        "  }\n"
        "  lx_shared_spin_unlock(&boundary_lock);\n"
        "}\n",
        marker="void nw_mainline_link_info_update(",
        label="ml-c-link-info-update",
    )
    patch_once(
        module / "src/nw_wifi.c",
        '#include "dp_cmn.h"\n',
        '#include "dp_cmn.h"\n#include "dp_peer.h"\n',
        marker='#include "dp_peer.h"',
        label="nw-wifi-include-dp-peer",
    )
    patch_once(
        module / "src/nw_wifi.c",
        "void nw_wifi_link_state(char *text, int size) {\n"
        "  struct nw_wifi_status state; nw_wifi_status_get(&state);\n"
        "  text[0] = 0;\n"
        "  if (!g_hw || state.state != NW_STA_UP) return;\n"
        "  struct ath12k *ar = ath12k_ah_to_ar(g_hw->priv, 0);\n"
        "  struct ath12k_dp_link_peer_rate_info info = {};\n"
        "  ath12k_dp_link_peer_get_sta_rate_info_stats(ath12k_ab_to_dp(ar->ab), state.bssid, &info);\n"
        "  u32 rate = cfg80211_calculate_bitrate(&info.txrate);\n"
        "  nw_mainline_rate_update(state.bssid, rate);\n"
        "  if (info.rssi_comb) {\n"
        "    int signal = (s8)info.rssi_comb;\n"
        "    if (!test_bit(WMI_TLV_SERVICE_HW_DB2DBM_CONVERSION_SUPPORT, ar->ab->wmi_ab.svc_map))\n"
        "      signal += ath12k_pdev_get_noise_floor(ar);\n"
        "    nw_mainline_signal_update(state.bssid, signal);\n"
        "  }\n"
        "  struct nw_wifi_status updated; nw_wifi_status_get(&updated);\n"
        '  snprintf(text, size, "freq %u rssi %d tx %u.%u Mbps flags %x mcs %u nss %u bw-code %u gi %u",\n'
        "           state.freq_mhz, updated.signal_dbm, rate / 10, rate % 10, info.txrate.flags, info.txrate.mcs,\n"
        "           info.txrate.nss, info.txrate.bw, info.txrate.he_gi);\n"
        "}\n",
        "static uint8_t nw_bw_from_sta_rx_bw(enum ieee80211_sta_rx_bandwidth bw) {\n"
        "  switch (bw) {\n"
        "  case IEEE80211_STA_RX_BW_20:  return NW_BW_20;\n"
        "  case IEEE80211_STA_RX_BW_40:  return NW_BW_40;\n"
        "  case IEEE80211_STA_RX_BW_80:  return NW_BW_80;\n"
        "  case IEEE80211_STA_RX_BW_160: return NW_BW_160;\n"
        "  case IEEE80211_STA_RX_BW_320: return NW_BW_320;\n"
        "  default: return NW_BW_UNKNOWN;\n"
        "  }\n"
        "}\n"
        "static uint8_t nw_bw_from_rate_info(uint8_t bw) {\n"
        "  switch (bw) {\n"
        "  case RATE_INFO_BW_20:  return NW_BW_20;\n"
        "  case RATE_INFO_BW_40:  return NW_BW_40;\n"
        "  case RATE_INFO_BW_80:  return NW_BW_80;\n"
        "  case RATE_INFO_BW_160: return NW_BW_160;\n"
        "  case RATE_INFO_BW_320: return NW_BW_320;\n"
        "  default: return NW_BW_UNKNOWN;\n"
        "  }\n"
        "}\n"
        "static uint8_t nw_phy_from_rate_info(const struct rate_info *ri, uint32_t freq_mhz) {\n"
        "  if (ri->flags & RATE_INFO_FLAGS_EHT_MCS) return NW_PHY_11BE;\n"
        "  if (ri->flags & RATE_INFO_FLAGS_HE_MCS)  return NW_PHY_11AX;\n"
        "  if (ri->flags & RATE_INFO_FLAGS_VHT_MCS) return NW_PHY_11AC;\n"
        "  if (ri->flags & RATE_INFO_FLAGS_MCS)     return NW_PHY_11N;\n"
        "  if (ri->legacy) return freq_mhz >= 4900u ? NW_PHY_11A : NW_PHY_11G;\n"
        "  return NW_PHY_NONE;\n"
        "}\n"
        "void nw_wifi_link_state(char *text, int size) { /* wuji-sta-phy-bw-link-state */\n"
        "  struct nw_wifi_status state; nw_wifi_status_get(&state);\n"
        "  if (text && size > 0) text[0] = 0;\n"
        "  if (!g_hw || state.state != NW_STA_UP) return;\n"
        "  struct ath12k *ar = ath12k_ah_to_ar(g_hw->priv, 0);\n"
        "  struct ath12k_dp *dp = ath12k_ab_to_dp(ar->ab);\n"
        "  struct ath12k_dp_link_peer_rate_info info = {};\n"
        "  ath12k_dp_link_peer_get_sta_rate_info_stats(dp, state.bssid, &info);\n"
        "  u32 rate = cfg80211_calculate_bitrate(&info.txrate);\n"
        "  uint8_t phy_mode = NW_PHY_NONE, bw_code = NW_BW_UNKNOWN, sta_nss = 0;\n"
        "  bool have_sta = false;\n"
        "  rcu_read_lock();\n"
        "  spin_lock_bh(&dp->dp_lock);\n"
        "  struct ath12k_dp_link_peer *peer = ath12k_dp_link_peer_find_by_addr(dp, state.bssid);\n"
        "  if (peer && peer->sta) {\n"
        "    const struct ieee80211_link_sta *lsta = &peer->sta->deflink;\n"
        "    have_sta = true;\n"
        "    if (lsta->eht_cap.has_eht) phy_mode = NW_PHY_11BE;\n"
        "    else if (lsta->he_cap.has_he) phy_mode = NW_PHY_11AX;\n"
        "    else if (lsta->vht_cap.vht_supported) phy_mode = NW_PHY_11AC;\n"
        "    else if (lsta->ht_cap.ht_supported) phy_mode = NW_PHY_11N;\n"
        "    else phy_mode = state.freq_mhz >= 4900u ? NW_PHY_11A : NW_PHY_11G;\n"
        "    bw_code = nw_bw_from_sta_rx_bw(lsta->bandwidth);\n"
        "    struct ath12k_link_sta *arsta = ath12k_dp_link_peer_to_link_sta(ar->ab, peer);\n"
        "    if (arsta && arsta->peer_nss) sta_nss = (uint8_t)arsta->peer_nss;\n"
        "    else if (lsta->rx_nss) sta_nss = lsta->rx_nss;\n"
        "  }\n"
        "  spin_unlock_bh(&dp->dp_lock);\n"
        "  rcu_read_unlock();\n"
        "  if (!have_sta) {\n"
        "    phy_mode = nw_phy_from_rate_info(&info.txrate, state.freq_mhz);\n"
        "    if (info.txrate.flags || info.txrate.legacy)\n"
        "      bw_code = nw_bw_from_rate_info(info.txrate.bw);\n"
        "  }\n"
        "  uint8_t nss = info.txrate.nss ? info.txrate.nss : sta_nss;\n"
        "  nw_mainline_link_info_update(state.bssid, rate, phy_mode, info.txrate.mcs, nss, bw_code);\n"
        "  if (info.rssi_comb) {\n"
        "    int signal = (s8)info.rssi_comb;\n"
        "    if (!test_bit(WMI_TLV_SERVICE_HW_DB2DBM_CONVERSION_SUPPORT, ar->ab->wmi_ab.svc_map))\n"
        "      signal += ath12k_pdev_get_noise_floor(ar);\n"
        "    nw_mainline_signal_update(state.bssid, signal);\n"
        "  }\n"
        "  struct nw_wifi_status updated; nw_wifi_status_get(&updated);\n"
        "  if (text && size > 0)\n"
        '    snprintf(text, size, "freq %u rssi %d tx %u.%u Mbps phy %u bw %u mcs %u nss %u flags %x gi %u",\n'
        "             state.freq_mhz, updated.signal_dbm, rate / 10, rate % 10, updated.phy_mode, updated.bw_code,\n"
        "             updated.mcs, updated.nss, info.txrate.flags,\n"
        "             (info.txrate.flags & RATE_INFO_FLAGS_EHT_MCS) ? info.txrate.eht_gi : info.txrate.he_gi);\n"
        "}\n",
        marker="wuji-sta-phy-bw-link-state",
        label="nw-wifi-sta-phy-bw-link-state",
    )
    applied.append("13-phy-mode-ie-1024")
    return applied


def find_llvm_tool(name: str) -> str:
    brew = shutil.which("brew")
    if brew:
        r = subprocess.run([brew, "--prefix", "llvm"], capture_output=True, text=True, check=False)
        if r.returncode == 0:
            cand = Path(r.stdout.strip()) / "bin" / name
            if cand.is_file():
                return str(cand)
    found = shutil.which(name)
    if found:
        return found
    raise SystemExit(f"required LLVM tool not found: {name}")


def compile_archive(module: Path, out: Path, triple: str, jobs_count: int) -> Path:
    out.mkdir(parents=True, exist_ok=True)
    raw = out / "raw"
    raw.mkdir(exist_ok=True)
    inc_out = out / "include"
    inc_out.mkdir(exist_ok=True)
    for h in ("nw_abi.h", "nw_control.h", "nw_control_endpoint.h"):
        shutil.copy2(module / "include" / h, inc_out / h)

    if shutil.which("xcrun"):
        clang = subprocess.check_output(["xcrun", "-f", "clang"], text=True).strip()
        ar_cmd = ["xcrun", "ar"]
    else:
        clang = shutil.which("clang") or ""
        ar_cmd = [find_llvm_tool("llvm-ar")]
    if not clang:
        raise SystemExit("clang not found")
    resource = subprocess.check_output([clang, "-print-resource-dir"], text=True).strip() + "/include"

    flags = [
        "-target", triple, "-mkernel", "-Oz", "-mno-outline", "-g0", "-ffreestanding", "-fno-builtin",
        "-fno-common", "-fno-strict-aliasing", "-fwrapv", "-fno-stack-protector",
        "-Wno-incompatible-pointer-types", "-Wno-error", "-fno-delete-null-pointer-checks",
        "-mgeneral-regs-only", "-momit-leaf-frame-pointer", "-std=gnu11", "-w",
        f"-fmacro-prefix-map={module}=Ath12kWifi",
        "-DCONFIG_CFG80211=1", "-DCONFIG_MAC80211=1",
        "-DCONFIG_MAC80211_STA_HASH_MAX_SIZE=0", '-DCONFIG_MAC80211_RC_DEFAULT=""',
        "-nostdinc", "-isystem", str(module / "shim/libc"), "-isystem", resource,
        "-include", "lx_pci.h",
        "-I", str(module / "shim/include"), "-I", str(module / "include"),
        "-I", str(module / "out/pinned"), "-I", str(module / "src"), "-I", str(module / "out"),
    ]
    trees = {
        "ath12k": ["-I", str(module / "out/ath12k-src"), "-I", str(module / "out/ath12k-src/wifi7")],
        "mhi": ["-I", str(module / "out/mhi-src")],
        "qmi": ["-I", str(module / "out/os-src")],
        "mac80211": ["-I", str(module / "out/mac80211")],
        "cfg80211": ["-I", str(module / "out/cfg80211")],
        "generated": ["-I", str(module / "out/cfg80211")],
        "crypto": ["-I", str(module / "shim/crypto"), "-I", str(module / "out/crypto")],
    }

    jobs: list[tuple[Path, Path, list[str]]] = []
    for line in (module / "tools/sources.txt").read_text().splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        tree, _, name = line.partition(":") if ":" in line else ("", "", line)
        if tree == "ath12k":
            src = module / "out/ath12k-src" / name
        elif tree == "mhi":
            src = module / "out/mhi-src" / name
        elif tree == "qmi":
            src = module / "out/os-src" / name
        elif tree in ("mac80211", "cfg80211", "crypto"):
            src = module / "out" / tree / name
        elif tree == "generated":
            src = module / "out" / name
        else:
            src = module / name
        prefix = "w7_" if "/wifi7/" in str(src) else (tree + "_" if tree else "")
        obj = out / f"{prefix}{src.stem}.o"
        extra = list(trees.get(tree, trees["ath12k"] if name.startswith("src/") else []))
        if name.startswith("src/nw_cfg80211_"):
            extra = list(trees["cfg80211"])
        if name == "src/nw_fils.c":
            extra = list(trees["mac80211"])
        if name == "src/nw_crypto_mac80211.c":
            extra = list(trees["crypto"]) + list(trees["mac80211"])
        if tree == "crypto" and name == "aes-siv.c":
            extra += ["-Daes_siv_encrypt=nw_aes_siv_encrypt", "-Daes_siv_decrypt=nw_aes_siv_decrypt"]
        jobs.append((src, obj, extra))

    def build_one(job: tuple[Path, Path, list[str]]) -> Path:
        src, obj, extra = job
        raw_obj = raw / obj.name
        dep_file = raw_obj.with_suffix(".d")
        id_file = raw_obj.with_suffix(".inputs.json")
        cmd = [clang, "-c", *extra, *flags, "-MD", "-MF", str(dep_file), str(src), "-o", str(raw_obj)]
        if raw_obj.exists() and id_file.exists():
            rec = json.loads(id_file.read_text())
            if (
                rec.get("schema") == 1
                and rec.get("command") == cmd
                and rec.get("object_sha256") == sha256_file(raw_obj)
                and all(
                    Path(p).is_file() and sha256_file(Path(p)) == digest
                    for p, digest in rec.get("dependencies", {}).items()
                )
            ):
                return raw_obj
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            sys.stderr.write(res.stderr)
            raise SystemExit(f"compile failed: {src}")
        hdrs = shlex.split(dep_file.read_text().replace("\\\n", "").partition(":")[2])
        id_file.write_text(
            json.dumps(
                {
                    "schema": 1,
                    "command": cmd,
                    "object_sha256": sha256_file(raw_obj),
                    "dependencies": {str(Path(p).absolute()): sha256_file(Path(p)) for p in hdrs},
                },
                sort_keys=True,
            )
            + "\n"
        )
        return raw_obj

    with ThreadPoolExecutor(max_workers=jobs_count) as pool:
        raw_objs = list(pool.map(build_one, jobs))

    keep = {
        "_nw_wifi_start", "_nw_wifi_step", "_nw_wifi_stop", "_nw_wifi_stats",
        "_nw_wifi_set_events", "_nw_wifi_scan", "_nw_wifi_scan_frequencies",
        "_nw_wifi_direct_scan", "_nw_wifi_set_ps_default", "_nw_wifi_set_ps", "_nw_wifi_ps_retryable",
        "_nw_wifi_bss_count", "_nw_wifi_bss_get", "_nw_wifi_connect", "_nw_wifi_disconnect",
        "_nw_wifi_tx", "_nw_wifi_tx_packet", "_nw_wifi_status_get", "_nw_wifi_where",
        "_nw_wifi_power", "_nw_wifi_link_state", "_nw_wifi_tx_reasons",
        "_nw_wifi_buffer_stats_get", "_nw_wifi_buffer_pool_configure", "_nw_wifi_buffer_pool_trim",
        "_nw_wifi_irq_mode", "_nw_wifi_irq_pending", "_nw_wifi_wait_ms", "_nw_wifi_poll",
        "_nw_wifi_control_transport_set", "_nw_wifi_control_attach", "_nw_wifi_control_detach",
        "_nw_wifi_control_receive", "_nw_wifi_control_writable", "_nw_wifi_control_stats_get",
        "_nw_wifi_set_platform",
    }

    llvm_nm = find_llvm_tool("llvm-nm")
    llvm_objcopy = find_llvm_tool("llvm-objcopy")
    names: set[str] = set()
    for ro in raw_objs:
        nm_out = subprocess.check_output([llvm_nm, "-g", "--defined-only", str(ro)], text=True)
        for line in nm_out.splitlines():
            parts = line.split()
            if len(parts) == 3 and parts[2] not in keep:
                names.add(parts[2])

    mapping = out / "rename.txt"
    mapping.write_text("".join(f"{n} _nwk{n}\n" for n in sorted(names)))

    objs = [o for _, o, _ in jobs]
    for o in objs:
        shutil.copyfile(raw / o.name, o)
        subprocess.run([llvm_objcopy, f"--redefine-syms={mapping}", str(o)], check=True)

    archive = out / "libBaldurAth12kPeach.a"
    archive.unlink(missing_ok=True)
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from baldur_archive_util import coalesce_weak_for_fixup_chains, pack_archive_and_invalidate
    tree = Path.cwd().resolve()
    coalesce_weak_for_fixup_chains(tree, out, objs)
    pack_archive_and_invalidate(tree, archive, objs)

    report = {
        "runtime": "mainline-peach-17cb-110e",
        "triple": triple,
        "ath12kwifi_commit": ATH12K_COMMIT,
        "objects_count": len(objs),
        "archive": str(archive),
        "archive_bytes": archive.stat().st_size,
        "archive_sha256": sha256_file(archive),
        "source_identity": json.loads((module / "out/source-identity.json").read_text()),
    }
    (out / "build-report.json").write_text(json.dumps(report, indent=2) + "\n")
    for o in objs:
        print(f"OBJ {o}")
    print(f"ARCHIVE {archive}")
    return archive


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--module-dir", type=Path, default=DEFAULT_CACHE_DIR,
                        help="Path for pinned UniXNU/Ath12kWifi checkout")
    parser.add_argument("--output", type=Path, default=DEFAULT_OUT_DIR,
                        help="Output directory for objects and libBaldurAth12kPeach.a")
    parser.add_argument("--triple", default=DEFAULT_TRIPLE)
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 4))
    parser.add_argument("--prepare-only", action="store_true",
                        help="Fetch pinned sources, run prepare.sh, apply all 10 Peach patches, and exit")
    args = parser.parse_args()

    module = args.module_dir.resolve()
    out = args.output.resolve()

    ensure_module_checkout(module)
    patch_fetch_sources_pinned_commit(module)
    subprocess.run(["bash", str(module / "tools/fetch-sources.sh")], check=True)
    subprocess.run(["bash", str(module / "tools/prepare.sh")], check=True)
    patches = apply_peach_patches(module)
    print(f"[baldur-ath12k] prepared & applied {len(patches)} Peach 17cb:110e patch groups: {', '.join(patches)}")

    if args.prepare_only:
        out.mkdir(parents=True, exist_ok=True)
        (out / "peach-patches.json").write_text(
            json.dumps({"ath12kwifi_commit": ATH12K_COMMIT, "patches": patches}, indent=2) + "\n"
        )
        return

    compile_archive(module, out, args.triple, args.jobs)


if __name__ == "__main__":
    main()
