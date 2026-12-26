/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Clean-room Qualcomm Iris VPU 4.0 (num_vpp_pipe=2) decode buffer geometry
 * calculator for H.264 / HEVC / VP9 / AV1 NV12 linear output and internal
 * firmware scratch planes (PERSIST, BIN, LINE, COMV, NON_COMV).
 * Pure freestanding C11; host ASan/UBSan testable.
 */
#ifndef BALDUR_IRIS_BUF_VPU4X_H
#define BALDUR_IRIS_BUF_VPU4X_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BALDUR_IRIS_VPU4X_NUM_VPP_PIPE 2U
#define BALDUR_IRIS_NV12_STRIDE_ALIGN  128U
#define BALDUR_IRIS_NV12_SCAN_ALIGN    32U
#define BALDUR_IRIS_DMA_ALIGN          256U
#define BALDUR_IRIS_MAX_OUT_BUFS       24U

enum baldur_iris_codec {
	BALDUR_IRIS_CODEC_H264 = 1,
	BALDUR_IRIS_CODEC_HEVC = 3,
	BALDUR_IRIS_CODEC_VP9  = 5,
	BALDUR_IRIS_CODEC_AV1  = 7,
};

struct baldur_iris_nv12_layout {
	uint32_t width;
	uint32_t height;
	uint32_t y_stride;
	uint32_t y_scanlines;
	uint32_t y_bytes;
	uint32_t uv_stride;
	uint32_t uv_scanlines;
	uint32_t uv_bytes;
	uint32_t total_bytes; /* 4 KiB aligned */
};

struct baldur_iris_dec_buf_plan {
	struct baldur_iris_nv12_layout raw;
	uint32_t bitstream_bytes;
	uint32_t persist_bytes;
	uint32_t bin_bytes;
	uint32_t line_bytes;
	uint32_t comv_bytes;
	uint32_t non_comv_bytes;
	uint32_t partial_bytes;
	uint32_t dpb_bytes;
	uint32_t dpb_count;
	uint32_t comv_count;
	uint32_t min_output_count;
};

bool baldur_iris_vpu4x_nv12_layout(uint32_t width,
                                   uint32_t height,
                                   struct baldur_iris_nv12_layout *out);

bool baldur_iris_vpu4x_linear_layout(uint32_t width,
                                     uint32_t height,
                                     bool ten_bit,
                                     struct baldur_iris_nv12_layout *out);

bool baldur_iris_vpu4x_plan_decode_ex(enum baldur_iris_codec codec,
                                      uint32_t width,
                                      uint32_t height,
                                      uint32_t min_output_count,
                                      bool ten_bit,
                                      struct baldur_iris_dec_buf_plan *out);

bool baldur_iris_vpu4x_plan_decode(enum baldur_iris_codec codec,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t min_output_count,
                                   struct baldur_iris_dec_buf_plan *out);

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_IRIS_BUF_VPU4X_H */
