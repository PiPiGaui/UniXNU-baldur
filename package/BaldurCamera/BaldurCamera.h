/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Camera Subsystem Public API:
 *   - Rear:  Samsung S5KJNS (50MP -> 4080x3072@30 GRBG, CCI0 M0 @ 0x56, CSIPHY3, GT9764 VCM @ 0x0C)
 *   - Front: GalaxyCore GC08A8 (8MP -> 3264x2448@30 RGGB, CCI2 M1 @ 0x31, CSIPHY2)
 *   - Pure-kernel macOS 27.3 Virtual UVC 1.1 Bulk-IN cameras (1280x720 YUY2 @ 30fps)
 *     automatically matched by Apple's built-in UVCAssistant.systemextension.
 */
#ifndef BALDUR_CAMERA_H
#define BALDUR_CAMERA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BALDUR_CAM_REAR  0U
#define BALDUR_CAM_FRONT 1U
#define BALDUR_CAM_COUNT 2U

struct BaldurCameraInfo {
	uint32_t rear_probed;
	uint32_t front_probed;
	uint16_t rear_chip_id;
	uint16_t front_chip_id;
	uint32_t rear_frames;
	uint32_t front_frames;
	uint32_t vcm_ok;
};

/* Master bootstrap (called from Macos27Services) */
void baldur_camera_start(void);

/* Hardware CAMSS / CCI / sensor control API */
void baldur_cam_get_info(struct BaldurCameraInfo *out);
int  baldur_cam_start_stream(uint32_t cam_idx);
void baldur_cam_stop_stream(uint32_t cam_idx);
int  baldur_cam_grab_yuy2(uint32_t cam_idx, uint8_t *dst_yuy2,
                          uint32_t dst_w, uint32_t dst_h,
                          uint32_t *seq_io, uint32_t wait_ms);

/* Pure-kernel macOS 27.3 Virtual UVC 1.1 Host Controller bootstrap */
void baldur_virtual_uvc_start(void);

/* Strictly read-only Phase-0 camera census (SPMI Observer + cmd-db + TLMM + GCC, zero writes). */
size_t baldur_cam_run_phase0_census(char *dst, size_t cap);

/* GC08A8 one-shot: ID at 100/400 kHz (1/2), standby (3), receiver clocks (4),
 * CSID reset (5), idle DMA mapping (6), internal RAW10 colour bars (7),
 * burst (8), primary colours (9..11) and continuous YUY2 (12).
 * S5KJNS 13..20 mirror 1..8, 21 selects continuous YUY2. */
int    baldur_cam_trigger_probe(int mode);
size_t baldur_cam_format_status(char *dst, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_CAMERA_H */
