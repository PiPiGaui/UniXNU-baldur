/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef BALDUR_CAM_FRAME_H
#define BALDUR_CAM_FRAME_H
#include <stdint.h>

/* GC08A8 or S5KJNS internal colour bars only. The writer runs one complete burst.
 * A concurrent reader asks for successive 1-based frame numbers using
 * the same nonzero session. No virtual or physical pointers cross the ABI. */
#define BALDUR_CAM_FRAME_CTL "hw.baldur_cam_yuy2"
#define BALDUR_CAM_WIDTH 640U
#define BALDUR_CAM_HEIGHT 480U
#define BALDUR_CAM_ROW (2U * BALDUR_CAM_WIDTH)
#define BALDUR_CAM_FRAMES 32U
#define BALDUR_CAM_MAX_FRAMES 900U
struct BaldurCamRequest {
	uint32_t session, index;
};
/* The original eight-byte begin request still selects 32 frames. */
struct BaldurCamStart {
	struct BaldurCamRequest id;
	uint32_t count;
};
/* A 16-byte writer request explicitly selects the rear sensor.
 * Older kernels reject the length instead of returning front-camera bars. */
#define BALDUR_CAM_FRAME_S5KJNS 0x38eeU
struct BaldurCamSensorStart {
	struct BaldurCamStart start;
	uint32_t chipID;
};
struct BaldurCamFrame {
	struct BaldurCamRequest id;
	uint64_t doneTicks; /* mach_absolute_time at CSID completion */
	uint8_t yuy2[BALDUR_CAM_HEIGHT * BALDUR_CAM_ROW];
};
#endif
