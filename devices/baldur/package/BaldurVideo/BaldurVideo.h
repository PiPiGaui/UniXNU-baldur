/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Qualcomm Iris VPU 4.0 Phase-0 Bring-Up Public API.
 */
#ifndef BALDUR_VIDEO_H
#define BALDUR_VIDEO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Boot-time entry (default baldur-video=1, vt-paravirt=1; rollback via =0). */
void baldur_video_start(void);

/* Pre-userspace boot completion barrier (waits up to timeout_ms for Iris READY + VT stage 2). */
int baldur_video_wait_boot_completion(uint32_t timeout_ms);

/* Runtime opt-in one-shot trigger (called via root-only sysctl hw.baldur_video_probe). */
int baldur_video_trigger_probe(int mode);

/* Format live Phase-0 status string (pure RAM read, zero MMIO). */
size_t baldur_video_format_status(char *dst, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_VIDEO_H */
