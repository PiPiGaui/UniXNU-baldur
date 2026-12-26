/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Clean-room Qualcomm Iris VPU 4.0 (num_vpp_pipe=2) decode buffer geometry
 * calculator. Every returned buffer size is 4 KiB page-aligned and meets or
 * exceeds VPU 4.0 firmware internal alignment & DMA_ALIGNMENT requirements.
 */
#include "BaldurIrisBufVpu4x.h"

#include <string.h>

static uint32_t align_up(uint32_t v, uint32_t a)
{
	return (v + a - 1U) & ~(a - 1U);
}

static uint32_t ceil_div(uint32_t n, uint32_t d)
{
	return (n + d - 1U) / d;
}

bool baldur_iris_vpu4x_nv12_layout(uint32_t width,
                                   uint32_t height,
                                   struct baldur_iris_nv12_layout *out)
{
	if (!out || width < 64U || height < 64U || width > 8192U || height > 8192U) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	const uint32_t y_stride    = align_up(width, BALDUR_IRIS_NV12_STRIDE_ALIGN);
	const uint32_t y_scanlines = align_up(height, BALDUR_IRIS_NV12_SCAN_ALIGN);
	const uint32_t y_bytes     = y_stride * y_scanlines;
	const uint32_t uv_stride   = y_stride;
	const uint32_t uv_scan     = align_up(ceil_div(height, 2U), 16U);
	const uint32_t uv_bytes    = uv_stride * uv_scan;
	const uint32_t total       = align_up(y_bytes + uv_bytes, 4096U);

	out->width        = width;
	out->height       = height;
	out->y_stride     = y_stride;
	out->y_scanlines  = y_scanlines;
	out->y_bytes      = y_bytes;
	out->uv_stride    = uv_stride;
	out->uv_scanlines = uv_scan;
	out->uv_bytes     = uv_bytes;
	out->total_bytes  = total;
	return true;
}

bool baldur_iris_vpu4x_linear_layout(uint32_t width,
                                     uint32_t height,
                                     bool ten_bit,
                                     struct baldur_iris_nv12_layout *out)
{
	if (!baldur_iris_vpu4x_nv12_layout(width, height, out)) {
		return false;
	}
	if (ten_bit) {
		out->y_stride    *= 2U;
		out->uv_stride   *= 2U;
		out->y_bytes     *= 2U;
		out->uv_bytes    *= 2U;
		out->total_bytes  = align_up(out->y_bytes + out->uv_bytes, 4096U);
	}
	return true;
}

static uint32_t vpu4x_size_dpb_opb(uint32_t height, uint32_t lcu_size, bool ten_bit)
{
	const uint32_t max_tile_h = ceil_div(height, lcu_size) * lcu_size + 8U;
	uint32_t dpb_opb = 3U * ((max_tile_h >> 3) * BALDUR_IRIS_DMA_ALIGN);
	if (ten_bit) dpb_opb *= 2U;
	return align_up(dpb_opb, BALDUR_IRIS_DMA_ALIGN) * 2U;
}

static uint32_t larger(uint32_t a, uint32_t b)
{
	return a > b ? a : b;
}

static uint32_t dma256(uint32_t v)
{
	return align_up(v, 256U);
}

static uint32_t page4(uint32_t v)
{
	return align_up(v, 4096U);
}

static uint32_t ibc_size(uint32_t w, uint32_t h, bool tp)
{
	uint32_t stride = align_up(w, 128U);

	if (tp) {
		const uint32_t compat = (w + 191U) & ~191U;
		stride = larger(
			256U * ceil_div(w, 192U),
			dma256(compat * 4U / 3U));
	}

	uint32_t size = 0U;
	const uint32_t ms = align_up(ceil_div(w, tp ? 48U : 32U), 64U);

	for (unsigned plane = 0U; plane < 2U; ++plane) {
		const uint32_t rows = plane ? ceil_div(h, 2U) : h;
		size += page4(stride * align_up(rows, tp ? 16U : 32U));
		size += page4(ms * align_up(ceil_div(rows, tp ? 4U : 8U), 16U));
	}

	return size;
}

static void vpx_plan(struct baldur_iris_dec_buf_plan *p,
                     bool av1,
                     uint32_t w,
                     uint32_t h,
                     uint32_t refs,
                     bool ten)
{
	const uint32_t x = ceil_div(w, 64U);
	const uint32_t y = ceil_div(h, 64U);

	const uint32_t q  = dma256(128U * x * y);
	const uint32_t se = dma256(16U * ceil_div(h, 16U));
	const uint32_t pe = dma256(384U * x);

	if (!av1) {
		const uint32_t d = vpu4x_size_dpb_opb(h, 64U, ten);
		const uint32_t top =
			512U * x + 256U +
			dma256(64U * ceil_div(w, 16U)) +
			pe + 43U * 256U * x;
		const uint32_t left = 2U * 123U * 256U * ceil_div(y, 2U);

		p->line_bytes = page4(top + left + 2U * se + q + 4U * d);
		p->persist_bytes = page4(
			36U * 3840U +
			2U * 128U * 68U * 1024U +
			256U + 512U +
			32U * (512U + 6400U) + 4096U);
		return;
	}

	const uint32_t a = align_up(h, 128U);
	const uint32_t e = align_up(h, 8U);

	const uint32_t top =
		dma256(32U * align_up(w, 128U)) +
		dma256(160U * x) +
		dma256(16U * ceil_div(w, 8U)) +
		pe +
		larger(1280U * x, 2304U * ceil_div(w, 128U));

	const uint32_t left =
		2U * (dma256(195U * a) + dma256(2U * a) + se);

	const uint32_t wr =
		256U * (63U + larger(align_up(w, 128U) / 32U,
		                     ceil_div(align_up(w, 256U), 48U)));

	const uint32_t vpss =
		2U * larger(256U * (ceil_div(w, 32U) + 31U), 32U * e) +
		64U * e;

	p->line_bytes = page4(
		2U * (top + left + 2U * dma256(32U * e) + q + wr + vpss));

	p->persist_bytes = page4(
		2U * 768U + 512U +
		16U * (65536U + 3328U + 9728U + 512U) +
		16U * (1280U + 2U * 22784U) +
		4096U);

	p->comv_bytes = page4(
		2U * refs * dma256(
			larger(512U * x * y,
			       2816U * ceil_div(w, 128U) * ceil_div(h, 128U))));

	p->partial_bytes = larger(ibc_size(w, h, false), ibc_size(w, h, true));
}

bool baldur_iris_vpu4x_plan_decode_ex(enum baldur_iris_codec codec,
                                      uint32_t width,
                                      uint32_t height,
                                      uint32_t min_output_count,
                                      bool ten_bit,
                                      struct baldur_iris_dec_buf_plan *out)
{
	if (!out) return false;
	memset(out, 0, sizeof(*out));
	if (!baldur_iris_vpu4x_linear_layout(width, height, ten_bit, &out->raw)) {
		return false;
	}

	const uint32_t pipes = BALDUR_IRIS_VPU4X_NUM_VPP_PIPE;
	const uint32_t aw = align_up(width, 64U);
	const uint32_t ah = align_up(height, 64U);
	const uint32_t mb_w = ceil_div(width, 16U);
	const uint32_t mb_h = ceil_div(height, 16U);
	if (!min_output_count || min_output_count > BALDUR_IRIS_MAX_OUT_BUFS)
		return false;

	const uint32_t out_cnt = larger(min_output_count, 4U);

	/* Bitstream input staging buffer (at least 512 KiB, scales for 4K/8K). */
	uint32_t bs = (aw * ah * 3U) / 2U;
	if (bs < 512U * 1024U) bs = 512U * 1024U;
	out->bitstream_bytes  = align_up(bs, 4096U);
	out->min_output_count = out_cnt;
	out->dpb_count        = (codec == BALDUR_IRIS_CODEC_AV1) ? 11U : min_output_count;
	out->comv_count       = (codec == BALDUR_IRIS_CODEC_VP9) ? 0U : min_output_count;

	/* BIN buffer: CABAC/syntax bin scratch scales with YUV area, floor at 1920x1088
	 * (~12.0 MiB safe upper bound >= 1280x736 threshold so VPU 4.0 never hits guard page). */
	uint32_t bin_area = aw * ah;
	if (bin_area < 1920U * 1088U) bin_area = 1920U * 1088U;
	const uint32_t yuv_ref = (bin_area * 3U) >> 1;

	/* Split-mode (OPB_ENABLE=1) internal UBWC DPB plane sizing: QC08C (8-bit) or QC10C (10-bit). */
	if (ten_bit) {
		const uint32_t y_meta  = align_up(align_up(ceil_div(width, 48U), 64U) *
		                                  align_up(ceil_div(height, 4U), 16U), 4096U);
		const uint32_t y_str   = align_up((width * 4U) / 3U, 256U);
		const uint32_t y_data  = align_up(y_str * align_up(height, 16U), 4096U);
		const uint32_t uv_meta = align_up(align_up(ceil_div((width + 1U) >> 1, 24U), 64U) *
		                                  align_up(ceil_div((height + 1U) >> 1, 4U), 16U), 4096U);
		const uint32_t uv_str  = align_up((width * 4U) / 3U, 256U);
		const uint32_t uv_data = align_up(uv_str * align_up((height + 1U) >> 1, 16U), 4096U);
		uint32_t dpb = align_up(y_meta + y_data + uv_meta + uv_data, 4096U);
		if (dpb < 64U * 1024U) dpb = 64U * 1024U;
		out->dpb_bytes = dpb;
	} else {
		const uint32_t y_data  = align_up(out->raw.y_stride * out->raw.y_scanlines, 4096U);
		const uint32_t y_meta  = align_up(align_up(ceil_div(width, 32U), 64U) *
		                                  align_up(ceil_div(height, 8U), 16U), 4096U);
		const uint32_t uv_data = align_up(out->raw.uv_stride *
		                                  align_up(ceil_div(height, 2U), 32U), 4096U);
		const uint32_t uv_meta = align_up(align_up(ceil_div(ceil_div(width, 2U), 16U), 64U) *
		                                  align_up(ceil_div(ceil_div(height, 2U), 8U), 16U), 4096U);
		uint32_t dpb = align_up(y_data + y_meta + uv_data + uv_meta, 4096U);
		if (dpb < 64U * 1024U) dpb = 64U * 1024U;
		out->dpb_bytes = dpb;
	}

	switch (codec) {
	case BALDUR_IRIS_CODEC_H264: {
		/* PERSIST: Kaanapali VPU 4.0 requires >= 0x0C5A00 (809,472 B) for H.264 decode. */
		out->persist_bytes = align_up(512U * 288U + 3328U * 66U + 32U * 4096U, 4096U);
		if (out->persist_bytes < 0x0C5A00U) out->persist_bytes = align_up(0x0C5A00U, 4096U);
		/* BIN: HDR + RES cabac bin buffers across 2 VPP pipes (~4x YUV, >= 12 MiB). */
		uint32_t bin_sz = align_up((yuv_ref * 4U) / pipes, BALDUR_IRIS_DMA_ALIGN) * pipes;
		out->bin_bytes = align_up(bin_sz, 4096U);
		/* COMV: co-located MV + zero-flag planes per DPB slot (VPU 3x/4x uses out_cnt). */
		uint32_t col_zero = align_up(align_up(mb_w << 2, 16U) * ((mb_h + 1U) >> 1), 64U) << 1;
		col_zero = align_up(col_zero, 512U);
		uint32_t col_mv = align_up(align_up(mb_w << 7, 16U) * ((mb_h + 1U) >> 1), 64U) << 1;
		col_mv = align_up(col_mv, 512U);
		uint32_t comv_slot = col_mv + col_zero + 512U;
		out->comv_bytes = align_up(comv_slot * (out_cnt + 4U) + 4096U, 4096U);
		/* NON_COMV: exact Kaanapali H.264 BSE + VPP cmd buffers + 32 x 2048B HW_PIC
		 * (>= 311,296 B for 128x128; capped at 1 MiB for VPP cmd per VPU spec). */
		{
			const uint32_t h32 = align_up(height, 32U);
			uint32_t slices = ceil_div(h32, 16U) * 48U;
			if (slices > 1800U) slices = 1800U;
			const uint32_t size_bse = slices * 128U;
			uint32_t size_vpp = slices * 512U;
			if (size_vpp > (1U << 20)) size_vpp = (1U << 20);
			const uint32_t hw_pic = 32U * 2048U;
			const uint32_t nc = align_up(size_bse, BALDUR_IRIS_DMA_ALIGN) +
			                    align_up(size_vpp, BALDUR_IRIS_DMA_ALIGN) +
			                    align_up(hw_pic, BALDUR_IRIS_DMA_ALIGN);
			out->non_comv_bytes = align_up(nc, 4096U);
		}
		/* LINE: exact H.264 FE/SE/PE/VSP/recon/QP line buffers + OPB VPSS line buffer. */
		{
			const uint32_t w16 = align_up(width, 16U);
			const uint32_t h16 = align_up(height, 16U);
			const uint32_t fe_top_data = 640U * w16 * 3U;
			const uint32_t fe_top_ctrl = 64U * mb_w;
			const uint32_t fe_lft_ctrl = 64U * mb_h;
			const uint32_t se_top_ctrl = 16U * mb_w;
			const uint32_t se_lft_ctrl = 16U * mb_h;
			const uint32_t pe_top_data = 384U * mb_w;
			const uint32_t vsp_top     = mb_w << 7;
			const uint32_t recon_dma   = h16 * 32U;
			const uint32_t qp_sz       = ceil_div(width, 64U) * ceil_div(height, 64U) * 128U;
			uint32_t line_sz = align_up(fe_top_data, BALDUR_IRIS_DMA_ALIGN) +
			                   align_up(fe_top_ctrl, BALDUR_IRIS_DMA_ALIGN) +
			                   align_up(fe_lft_ctrl, BALDUR_IRIS_DMA_ALIGN) * pipes +
			                   align_up(se_top_ctrl, BALDUR_IRIS_DMA_ALIGN) +
			                   align_up(se_lft_ctrl, BALDUR_IRIS_DMA_ALIGN) * pipes +
			                   align_up(pe_top_data, BALDUR_IRIS_DMA_ALIGN) +
			                   align_up(vsp_top,     BALDUR_IRIS_DMA_ALIGN) +
			                   align_up(recon_dma,   BALDUR_IRIS_DMA_ALIGN) * 2U +
			                   align_up(qp_sz,       BALDUR_IRIS_DMA_ALIGN);
			line_sz = align_up(line_sz, BALDUR_IRIS_DMA_ALIGN);
			/* OPB VPSS line buffer (split mode enabled). */
			const uint32_t h8 = align_up(height, 8U);
			uint32_t opb_top = align_up((align_up(width, 32U) / 32U) * 256U, BALDUR_IRIS_DMA_ALIGN) + 31U * 256U;
			if (opb_top < 32U * h8) opb_top = 32U * h8;
			const uint32_t opb_llb = align_up((h8 / 2U) * 64U, 32U);
			const uint32_t vpss_lb = opb_top * 2U + opb_llb * 2U;
			out->line_bytes = align_up(line_sz + vpss_lb + 4096U, 4096U);
		}
		break;
	}
	case BALDUR_IRIS_CODEC_HEVC: {
		/* Kaanapali VPU 4.0 HEVC (8-bit & Main10): hfi_vpu4x_buffer_persist_h265d(0) = 733,440 B
		 * (0xB3100, includes NUM_HW_PIC_BUF * SIZE_H265D_ARP + 3D user data) -> 737,280 B 4K-aligned. */
		out->persist_bytes = align_up(0x0B3100U, 4096U);
		uint32_t bin_sz = align_up((yuv_ref * 5U) / pipes, BALDUR_IRIS_DMA_ALIGN) * pipes;
		out->bin_bytes = align_up(bin_sz, 4096U);
		out->comv_bytes = align_up(align_up(mb_w * mb_h * 256U, 512U) * (out_cnt + 4U) + 512U, 4096U);
		/* Exact HFI_BUFFER_NON_COMV_H265D (H265D_MAX_SLICE=3600: BSE + VPP + tile + LCU + HW_PIC + HDR10). */
		{
			const uint32_t lcu_grid = (aw / 16U) * (ah / 16U);
			uint32_t slices = align_up(lcu_grid * 32U, BALDUR_IRIS_DMA_ALIGN);
			if (slices > 3601U) slices = 3601U;
			const uint32_t size_bse = 2U * slices * 64U;
			uint32_t size_vpp = 2U * align_up(slices, 4U) * 256U;
			if (size_vpp > (1U << 20)) size_vpp = (1U << 20);
			const uint32_t nc = align_up(size_bse, BALDUR_IRIS_DMA_ALIGN) +
			                    align_up(size_vpp, BALDUR_IRIS_DMA_ALIGN) +
			                    align_up(32U * 20U * 22U * 4U, BALDUR_IRIS_DMA_ALIGN) +
			                    align_up(4U * lcu_grid, BALDUR_IRIS_DMA_ALIGN) +
			                    align_up(32U * 2048U, BALDUR_IRIS_DMA_ALIGN) +
			                    4096U;
			out->non_comv_bytes = align_up(nc, 4096U);
		}
		/* Exact max(HFI_BUFFER_LINE_H265D, hfi_vpu4x_buffer_line_h265d) + OPB VPSS line buffer. */
		{
			const uint32_t fe_top_data = 640U * (aw + 8U) * 2U;
			const uint32_t fe_top_ctrl = 64U * (aw / 16U);
			const uint32_t fe_lft_ctrl = 64U * (ah / 16U);
			const uint32_t se_top_ctrl = 128U * mb_w;
			const uint32_t se_lft_ctrl = ((align_up(height, 64U)) / 8U) * 16U;
			const uint32_t pe_top_data = 384U * mb_w;
			const uint32_t vsp_top     = ceil_div(width, 64U) * 128U;
			const uint32_t vsp_lft     = ceil_div(height, 64U) * 128U;
			const uint32_t recon_dma   = align_up(height, 16U) * 32U;
			const uint32_t qp_sz       = ceil_div(width, 64U) * ceil_div(height, 64U) * 128U;
			uint32_t line_iris3 = align_up(fe_top_data, BALDUR_IRIS_DMA_ALIGN) +
			                      align_up(fe_top_ctrl, BALDUR_IRIS_DMA_ALIGN) +
			                      align_up(fe_lft_ctrl, BALDUR_IRIS_DMA_ALIGN) * pipes +
			                      align_up(se_lft_ctrl, BALDUR_IRIS_DMA_ALIGN) * pipes +
			                      align_up(se_top_ctrl, BALDUR_IRIS_DMA_ALIGN) +
			                      align_up(pe_top_data, BALDUR_IRIS_DMA_ALIGN) +
			                      align_up(vsp_top,     BALDUR_IRIS_DMA_ALIGN) +
			                      align_up(vsp_lft,     BALDUR_IRIS_DMA_ALIGN) * pipes +
			                      align_up(recon_dma,   BALDUR_IRIS_DMA_ALIGN) * 4U +
			                      align_up(qp_sz,       BALDUR_IRIS_DMA_ALIGN);
			const uint32_t h8 = align_up(height, 8U);
			uint32_t opb_top = align_up((align_up(width, 32U) / 32U) * 256U, BALDUR_IRIS_DMA_ALIGN) + 31U * 256U;
			if (opb_top < 32U * h8) opb_top = 32U * h8;
			const uint32_t opb_llb = align_up((h8 / 2U) * 64U, 32U);
			uint32_t vpss_lb = opb_top * 2U + opb_llb * 2U;
			if (ten_bit) vpss_lb *= 2U;
			line_iris3 += vpss_lb;

			const uint32_t lcu = 16U;
			const uint32_t lcu_h = ceil_div(height, lcu);
			const uint32_t lcu_w = ceil_div(width, lcu);
			const uint32_t n_per_pipe = (lcu_h / pipes) + (lcu_h % pipes);
			const uint32_t fe_left = align_up(BALDUR_IRIS_DMA_ALIGN * n_per_pipe * 24U, BALDUR_IRIS_DMA_ALIGN);
			const uint32_t dpb_opb = vpu4x_size_dpb_opb(height, lcu, ten_bit) * pipes;
			const uint32_t se_left4 = align_up((align_up(height, 64U) >> 3) * 64U, BALDUR_IRIS_DMA_ALIGN);
			const uint32_t vsp_left4 = align_up(ceil_div(height, 64U) * 128U, BALDUR_IRIS_DMA_ALIGN);
			const uint32_t top_lb4 = align_up(BALDUR_IRIS_DMA_ALIGN * (lcu_w * 24U + 16U) +
			                                  align_up(aw * 8U, BALDUR_IRIS_DMA_ALIGN) + qp_sz,
			                                  BALDUR_IRIS_DMA_ALIGN);
			const uint32_t line_vpu4 = ((align_up(dpb_opb, BALDUR_IRIS_DMA_ALIGN) + se_left4 + vsp_left4) * pipes) +
			                           fe_left + top_lb4;
			/* Kaanapali VPU 4.0 HEVC 4K/8K tier floor (per-pipe FE/SE/VSP + top + QP + VPSS). */
			static const uint32_t fe_tbl[4]   = { 494592U,  740352U, 1575936U, 3148800U };
			static const uint32_t se_tbl[4]   = {   2672U,    3952U,    8304U,   16496U };
			static const uint32_t vsp_tbl[4]  = {   2560U,    3840U,    8192U,   16384U };
			static const uint32_t toph_tbl[4] = { 880640U, 1320960U, 2818048U, 5636096U };
			static const uint32_t topw_tbl[4] = { 178176U,  266496U,  566784U, 1132032U };
			const uint32_t iw = (width <= 1280U) ? 0U : (width <= 1920U) ? 1U : (width <= 4096U) ? 2U : 3U;
			const uint32_t ih = (height <= 1280U) ? 0U : (height <= 1920U) ? 1U : (height <= 4096U) ? 2U : 3U;
			const uint32_t per_p = align_up(fe_tbl[ih], BALDUR_IRIS_DMA_ALIGN) +
			                       align_up(se_tbl[ih], BALDUR_IRIS_DMA_ALIGN) +
			                       align_up(vsp_tbl[ih], BALDUR_IRIS_DMA_ALIGN);
			const uint32_t line_iris4 = align_up(per_p * pipes +
			                                     align_up(toph_tbl[ih], BALDUR_IRIS_DMA_ALIGN) +
			                                     align_up(topw_tbl[iw], BALDUR_IRIS_DMA_ALIGN) +
			                                     align_up(qp_sz, BALDUR_IRIS_DMA_ALIGN) +
			                                     vpss_lb, BALDUR_IRIS_DMA_ALIGN);
			uint32_t line_sz = line_iris3 > line_vpu4 ? line_iris3 : line_vpu4;
			if (line_iris4 > line_sz) line_sz = line_iris4;
			out->line_bytes = align_up(line_sz + (64U * 1024U), 4096U);
		}
		break;
	}
	case BALDUR_IRIS_CODEC_VP9:
	case BALDUR_IRIS_CODEC_AV1: {
		out->bin_bytes = page4(yuv_ref * 5U);
		vpx_plan(out, codec == BALDUR_IRIS_CODEC_AV1, width, height, out->comv_count, ten_bit);
		break;
	}
	default:
		return false;
	}
	return true;
}

bool baldur_iris_vpu4x_plan_decode(enum baldur_iris_codec codec,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t min_output_count,
                                   struct baldur_iris_dec_buf_plan *out)
{
	return baldur_iris_vpu4x_plan_decode_ex(codec, width, height, min_output_count, false, out);
}
