/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * SM8850P (TB323FU / baldur) DPU v13.0 + Apps-SMMU v500 + AW99706A pure helpers.
 */
#include "BaldurDpuProto.h"
#include "BaldurDpuDisplay.h"

/* Split at the physical link boundary. A source-split LM pair consumes the
 * same global coordinates on both mixers. Independent LMs use local X. */
uint32_t
baldur_dpu_split_overlay(const struct baldur_dpu_overlay *p, bool shared,
                         struct baldur_dpu_overlay_rect out[2])
{
	if (!p || !out) {
		return 0U;
	}
	const bool is_overlay = (p->iova == BALDUR_DPU_OVERLAY_FIRST ||
	                         p->iova == BALDUR_DPU_OVERLAY_FIRST + BALDUR_DPU_OVERLAY_SLOT_BYTES);
	const bool is_cursor  = (p->iova == BALDUR_DPU_CURSOR_FIRST ||
	                         p->iova == BALDUR_DPU_CURSOR_FIRST + BALDUR_DPU_CURSOR_SLOT_BYTES);
	if ((!is_overlay && !is_cursor) ||
	    !p->width || !p->height || p->width > BALDUR_PANEL_WIDTH || p->height > BALDUR_PANEL_HEIGHT ||
	    p->dst_x > BALDUR_PANEL_WIDTH - p->width || p->dst_y > BALDUR_PANEL_HEIGHT - p->height ||
	    !p->stride || p->stride > 0xFFFFU || (p->stride & 3U) ||
	    (uint64_t)p->src_x + p->width > p->stride / 4U || p->src_y > 0xFFFFU - p->height) {
		return 0U;
	}
	const uint64_t slot_limit = is_cursor ? BALDUR_DPU_CURSOR_SLOT_BYTES : BALDUR_DPU_OVERLAY_SLOT_BYTES;
	const uint64_t span = (uint64_t)(p->src_y + p->height - 1U) * p->stride +
	                      (p->src_x + p->width) * 4U;
	if (span > slot_limit ||
	    p->iova < BALDUR_SPLASH_FB_PA + BALDUR_PANEL_STRIDE * BALDUR_PANEL_HEIGHT ||
	    p->iova + span > BALDUR_SPLASH_FB_PA + BALDUR_SPLASH_FB_SIZE ||
	    (is_cursor && p->iova + span > BALDUR_DPU_OVERLAY_FIRST)) {
		return 0U;
	}

	uint32_t mask = 0U;
	const uint32_t end = p->dst_x + p->width;
	for (unsigned i = 0; i < 2U; ++i) {
		const uint32_t left = i * BALDUR_PANEL_LINK_WIDTH;
		const uint32_t right = left + BALDUR_PANEL_LINK_WIDTH;
		const uint32_t x = p->dst_x > left ? p->dst_x : left;
		const uint32_t x2 = end < right ? end : right;
		out[i] = (struct baldur_dpu_overlay_rect){0};
		if (x2 <= x) {
			continue;
		}
		out[i].size = (p->height << 16) | (x2 - x);
		out[i].src = (p->src_y << 16) | (p->src_x + x - p->dst_x);
		out[i].dst = (p->dst_y << 16) | (shared ? x : x - left);
		mask |= 1U << i;
	}
	return mask;
}

uint32_t
baldur_dpu_sspp_mdss_base(uint8_t id)
{
	switch (id) {
	case BALDUR_SSPP_DMA0: return BALDUR_DPU_DMA0 + 0U * BALDUR_DPU_DMA_STEP;
	case BALDUR_SSPP_DMA1: return BALDUR_DPU_DMA0 + 1U * BALDUR_DPU_DMA_STEP;
	case BALDUR_SSPP_DMA2: return BALDUR_DPU_DMA0 + 2U * BALDUR_DPU_DMA_STEP;
	case BALDUR_SSPP_DMA3: return BALDUR_DPU_DMA0 + 3U * BALDUR_DPU_DMA_STEP;
	case BALDUR_SSPP_DMA4: return BALDUR_DPU_DMA0 + 4U * BALDUR_DPU_DMA_STEP;
	case BALDUR_SSPP_DMA5: return BALDUR_DPU_DMA0 + 5U * BALDUR_DPU_DMA_STEP;
	case BALDUR_SSPP_VIG0: return BALDUR_DPU_VIG0 + 0U * BALDUR_DPU_VIG_STEP;
	case BALDUR_SSPP_VIG1: return BALDUR_DPU_VIG0 + 1U * BALDUR_DPU_VIG_STEP;
	case BALDUR_SSPP_VIG2: return BALDUR_DPU_VIG0 + 2U * BALDUR_DPU_VIG_STEP;
	case BALDUR_SSPP_VIG3: return BALDUR_DPU_VIG0 + 3U * BALDUR_DPU_VIG_STEP;
	default: return 0U;
	}
}

uint32_t
baldur_dpu_sspp_fetch_bit(uint8_t id)
{
	switch (id) {
	case BALDUR_SSPP_DMA0: return 1U << 0;
	case BALDUR_SSPP_DMA1: return 1U << 1;
	case BALDUR_SSPP_DMA2: return 1U << 2;
	case BALDUR_SSPP_DMA3: return 1U << 3;
	case BALDUR_SSPP_DMA4: return 1U << 4;
	case BALDUR_SSPP_DMA5: return 1U << 5;
	case BALDUR_SSPP_VIG0: return 1U << 16;
	case BALDUR_SSPP_VIG1: return 1U << 17;
	case BALDUR_SSPP_VIG2: return 1U << 18;
	case BALDUR_SSPP_VIG3: return 1U << 19;
	default: return 0U;
	}
}

uint32_t
baldur_dpu_sspp_flush_bit(uint8_t id)
{
	switch (id) {
	case BALDUR_SSPP_DMA0: return 1U << 11;
	case BALDUR_SSPP_DMA1: return 1U << 12;
	case BALDUR_SSPP_DMA2: return 1U << 24;
	case BALDUR_SSPP_DMA3: return 1U << 25;
	case BALDUR_SSPP_DMA4: return 1U << 13;
	case BALDUR_SSPP_DMA5: return 1U << 14;
	case BALDUR_SSPP_VIG0: return 1U << 0;
	case BALDUR_SSPP_VIG1: return 1U << 1;
	case BALDUR_SSPP_VIG2: return 1U << 2;
	case BALDUR_SSPP_VIG3: return 1U << 18;
	default: return 0U;
	}
}

uint8_t
baldur_dpu_sspp_src_sel(uint8_t id)
{
	switch (id) {
	case BALDUR_SSPP_DMA0: return 0x00U;
	case BALDUR_SSPP_DMA1: return 0x01U;
	case BALDUR_SSPP_DMA2: return 0x02U;
	case BALDUR_SSPP_DMA3: return 0x03U;
	case BALDUR_SSPP_DMA4: return 0x04U;
	case BALDUR_SSPP_DMA5: return 0x05U;
	case BALDUR_SSPP_VIG0: return 0x40U;
	case BALDUR_SSPP_VIG1: return 0x41U;
	case BALDUR_SSPP_VIG2: return 0x42U;
	case BALDUR_SSPP_VIG3: return 0x43U;
	default: return 0xC0U;
	}
}

bool
baldur_dpu_sspp_is_vig(uint8_t id)
{
	return id >= BALDUR_SSPP_VIG0 && id <= BALDUR_SSPP_VIG3;
}

bool
baldur_dpu_sspp_needs_int2(uint8_t id)
{
	return id == BALDUR_SSPP_VIG2 || id == BALDUR_SSPP_VIG3 || id == BALDUR_SSPP_DMA5;
}

static bool
baldur_dpu_layer_iova_valid(uint32_t iova, uint64_t span)
{
	if (!iova || (iova & 3U) != 0U || span == 0ULL) {
		return false;
	}
	/* Internal Zone 1/2: 12 x 24 MiB non-overlapping SMMU slots [0x48000000, 0x5A000000). */
	const uint64_t int_base = (uint64_t)BALDUR_DPU_INT_SLOT_BASE;
	const uint64_t int_end  = int_base + (uint64_t)BALDUR_DPU_INT_TOTAL_SLOTS * BALDUR_DPU_INT_SLOT_BYTES;
	if ((uint64_t)iova >= int_base && (uint64_t)iova < int_end) {
		const uint64_t off_in_slot = ((uint64_t)iova - int_base) % BALDUR_DPU_INT_SLOT_BYTES;
		return span <= BALDUR_DPU_INT_SLOT_BYTES - off_in_slot;
	}
	/* Zero-conflict splash cursor aperture [0xFDE20000, 0xFDEE0000), strictly below DP 0xFDF00000. */
	const uint64_t cur_base = BALDUR_DPU_CURSOR_FIRST;
	const uint64_t cur_end  = cur_base + (uint64_t)BALDUR_DPU_CURSOR_SLOTS * BALDUR_DPU_CURSOR_SLOT_BYTES;
	if ((uint64_t)iova >= cur_base && (uint64_t)iova < cur_end) {
		const uint64_t off_in_slot = ((uint64_t)iova - cur_base) % BALDUR_DPU_CURSOR_SLOT_BYTES;
		return span <= BALDUR_DPU_CURSOR_SLOT_BYTES - off_in_slot &&
		       (uint64_t)iova + span <= BALDUR_DPU_OVERLAY_FIRST;
	}
	/* Explicitly reject DP Zone 0 [0x40000000, 0x48000000), 0xFDF00000, and 0xCB800000. */
	return false;
}

bool
baldur_dpu_plan_layers(const struct baldur_dpu_layer_req *layers, unsigned count,
                       bool shared, bool dma4_ready, bool int2_ready,
                       struct baldur_dpu_scene_plan *out)
{
	if (!out) {
		return false;
	}
	struct baldur_dpu_scene_plan tmp = {0};
	for (unsigned e = 0U; e < BALDUR_DPU_MAX_EXTRA_LAYERS; ++e) {
		tmp.extra[e].pipe[0]   = BALDUR_SSPP_NONE;
		tmp.extra[e].pipe[1]   = BALDUR_SSPP_NONE;
		tmp.extra[e].lm_sel[0] = BALDUR_DPU_LM_EMPTY;
		tmp.extra[e].lm_sel[1] = BALDUR_DPU_LM_EMPTY;
		tmp.extra[e].lm_op     = BALDUR_DPU_BLEND_PREMULTI;
		tmp.extra[e].lm_alpha  = BALDUR_DPU_CONST_ALPHA_OPAQUE;
	}
	*out = tmp;
	if (count > BALDUR_DPU_MAX_EXTRA_LAYERS || (count > 0U && !layers)) {
		return false;
	}
	if (count == 0U) {
		return true;
	}

	uint8_t half_mask[BALDUR_DPU_MAX_EXTRA_LAYERS] = {0};
	struct baldur_dpu_overlay_rect rects[BALDUR_DPU_MAX_EXTRA_LAYERS][2];

	/* Pass 1: validate geometry, bounds, format, and IOVA isolation for every active layer. */
	for (unsigned e = 0U; e < count; ++e) {
		const struct baldur_dpu_layer_req *r = &layers[e];
		rects[e][0] = (struct baldur_dpu_overlay_rect){0};
		rects[e][1] = (struct baldur_dpu_overlay_rect){0};
		if (r->width == 0U && r->height == 0U && r->iova == 0U) {
			continue; /* inactive slot */
		}
		if (!r->width || !r->height ||
		    r->width > BALDUR_PANEL_WIDTH || r->height > BALDUR_PANEL_HEIGHT ||
		    r->dst_x > BALDUR_PANEL_WIDTH - r->width || r->dst_y > BALDUR_PANEL_HEIGHT - r->height ||
		    !r->stride || r->stride > 0xFFFFU || (r->stride & 3U) != 0U ||
		    (uint64_t)r->src_x + r->width > r->stride / 4U ||
		    r->src_y > 0xFFFFU - r->height ||
		    r->blend_mode > 1U || r->opaque_rgb > 1U) {
			return false;
		}
		const uint64_t span = (uint64_t)(r->src_y + r->height - 1U) * r->stride +
		                      ((uint64_t)r->src_x + r->width) * 4ULL;
		if (!baldur_dpu_layer_iova_valid(r->iova, span)) {
			return false;
		}
		const uint32_t end = r->dst_x + r->width;
		uint8_t hm = 0U;
		for (unsigned side = 0U; side < 2U; ++side) {
			const uint32_t left  = side * BALDUR_PANEL_LINK_WIDTH;
			const uint32_t right = left + BALDUR_PANEL_LINK_WIDTH;
			const uint32_t x1 = r->dst_x > left ? r->dst_x : left;
			const uint32_t x2 = end < right ? end : right;
			if (x2 <= x1) continue;
			rects[e][side].size = (r->height << 16) | (x2 - x1);
			rects[e][side].src  = (r->src_y << 16) | (r->src_x + x1 - r->dst_x);
			rects[e][side].dst  = (r->dst_y << 16) | (shared ? x1 : x1 - left);
			hm |= (uint8_t)(1U << side);
		}
		if (!hm) return false;
		half_mask[e] = hm;
	}

	/* Track allocated SSPP IDs; pre-lock VIG0/1 (L0) and DMA2/3 (External DP!). */
	uint32_t used_ids = (1U << BALDUR_SSPP_VIG0) | (1U << BALDUR_SSPP_VIG1) |
	                    (1U << BALDUR_SSPP_DMA2) | (1U << BALDUR_SSPP_DMA3);

	/* Pass 2A: assign straddling layers first to matched pipe pairs. */
	const uint8_t pairs[3][2] = {
		{ BALDUR_SSPP_DMA0, BALDUR_SSPP_DMA1 },
		{ BALDUR_SSPP_VIG2, BALDUR_SSPP_VIG3 },
		{ BALDUR_SSPP_DMA4, BALDUR_SSPP_DMA5 },
	};
	for (unsigned e = 0U; e < count; ++e) {
		if (half_mask[e] != 3U) continue;
		bool assigned = false;
		for (unsigned p = 0U; p < 3U; ++p) {
			const uint8_t pl = pairs[p][0], pr = pairs[p][1];
			if ((used_ids & ((1U << pl) | (1U << pr))) != 0U) continue;
			if ((pl == BALDUR_SSPP_DMA4 || pr == BALDUR_SSPP_DMA4) && !dma4_ready) continue;
			if ((baldur_dpu_sspp_needs_int2(pl) || baldur_dpu_sspp_needs_int2(pr)) && !int2_ready) continue;
			used_ids |= (1U << pl) | (1U << pr);
			struct baldur_dpu_layer_plan *lp = &tmp.extra[e];
			lp->pipe[0] = pl;
			lp->pipe[1] = pr;
			lp->lm_side[0] = 0U;
			lp->lm_side[1] = 1U;
			lp->pipe_count = 2U;
			lp->rect[0] = rects[e][0];
			lp->rect[1] = rects[e][1];
			assigned = true;
			break;
		}
		if (!assigned) return false;
	}

	/* Pass 2B: assign single-half layers. Prefer DMA4 first so DMA0/1 remain free
	 * for straddling layers without migrating an active cursor/HUD pipe! */
	for (unsigned e = 0U; e < count; ++e) {
		if (half_mask[e] != 1U && half_mask[e] != 2U) continue;
		const uint8_t side = (half_mask[e] == 1U) ? 0U : 1U;
		const uint8_t cands_left[6]  = {
			BALDUR_SSPP_DMA4, BALDUR_SSPP_DMA0, BALDUR_SSPP_DMA1,
			BALDUR_SSPP_DMA5, BALDUR_SSPP_VIG2, BALDUR_SSPP_VIG3
		};
		const uint8_t cands_right[6] = {
			BALDUR_SSPP_DMA4, BALDUR_SSPP_DMA1, BALDUR_SSPP_DMA0,
			BALDUR_SSPP_DMA5, BALDUR_SSPP_VIG3, BALDUR_SSPP_VIG2
		};
		const uint8_t *cands = (side == 0U) ? cands_left : cands_right;
		bool assigned = false;
		for (unsigned k = 0U; k < 6U; ++k) {
			const uint8_t pid = cands[k];
			if ((used_ids & (1U << pid)) != 0U) continue;
			if (pid == BALDUR_SSPP_DMA4 && !dma4_ready) continue;
			if (baldur_dpu_sspp_needs_int2(pid) && !int2_ready) continue;
			used_ids |= (1U << pid);
			struct baldur_dpu_layer_plan *lp = &tmp.extra[e];
			lp->pipe[0] = pid;
			lp->pipe[1] = BALDUR_SSPP_NONE;
			lp->lm_side[0] = side;
			lp->lm_side[1] = 0U;
			lp->pipe_count = 1U;
			lp->rect[0] = rects[e][side];
			assigned = true;
			break;
		}
		if (!assigned) return false;
	}

	/* Pass 3: populate LM selectors, blend ops, and CTL active/flush bitmasks. */
	for (unsigned e = 0U; e < count; ++e) {
		struct baldur_dpu_layer_plan *lp = &tmp.extra[e];
		if (lp->pipe_count == 0U) continue;
		const struct baldur_dpu_layer_req *r = &layers[e];
		lp->iova       = r->iova;
		lp->stride     = r->stride;
		lp->opaque_rgb = r->opaque_rgb;
		lp->lm_op      = (r->opaque_rgb || r->blend_mode == 1U) ? BALDUR_DPU_BLEND_OPAQUE : BALDUR_DPU_BLEND_PREMULTI;
		lp->lm_alpha   = BALDUR_DPU_CONST_ALPHA_OPAQUE;
		tmp.extra_count++;

		if (lp->pipe_count == 2U) {
			const uint8_t sl = baldur_dpu_sspp_src_sel(lp->pipe[0]);
			const uint8_t sr = baldur_dpu_sspp_src_sel(lp->pipe[1]);
			if (shared) {
				const uint32_t pair_sel = ((uint32_t)sr << 8) | (uint32_t)sl;
				lp->lm_sel[0] = pair_sel;
				lp->lm_sel[1] = pair_sel;
			} else {
				lp->lm_sel[0] = 0xC000U | (uint32_t)sl;
				lp->lm_sel[1] = 0xC000U | (uint32_t)sr;
			}
		} else {
			const uint8_t sp = baldur_dpu_sspp_src_sel(lp->pipe[0]);
			const uint32_t sel = 0xC000U | (uint32_t)sp;
			if (shared) {
				lp->lm_sel[0] = sel;
				lp->lm_sel[1] = sel;
			} else {
				lp->lm_sel[lp->lm_side[0]]     = sel;
				lp->lm_sel[lp->lm_side[0] ^ 1] = BALDUR_DPU_LM_EMPTY;
			}
		}

		for (unsigned p = 0U; p < lp->pipe_count; ++p) {
			const uint8_t pid = lp->pipe[p];
			tmp.active_pipe_mask |= baldur_dpu_sspp_fetch_bit(pid);
			tmp.pipe_flush_mask  |= baldur_dpu_sspp_flush_bit(pid);
			if (pid == BALDUR_SSPP_DMA4) tmp.used_dma4 = 1U;
			if (baldur_dpu_sspp_needs_int2(pid)) tmp.used_int2 = 1U;
		}
	}

	/* Hard safety invariant: NEVER touch DP pipes (DMA2/3), ABL pipes (VIG0/1), or unpowered INT2. */
	if ((tmp.active_pipe_mask & (BALDUR_DPU_DP_PIPE_MASK | BALDUR_DPU_FETCH_VIG01_MASK)) != 0U) {
		return false;
	}
	if (!int2_ready && (tmp.active_pipe_mask & BALDUR_DPU_INT2_PIPE_MASK) != 0U) {
		return false;
	}
	*out = tmp;
	return true;
}

uint64_t
baldur_dpu_smmu_leaf(uint64_t pa)
{
	/* ARMv8 4K stage-1 page descriptor: valid+page (3), AF (bit10), SH=Outer (2<<8),
	 * AP=RW/EL0+EL1 (1<<6), nG (bit11), PXN+UXN (3<<53), AttrIndx=0 (Normal NC). */
	return (pa & 0xFFFFFFFFF000ULL) | 3ULL | (1ULL << 10) | (2ULL << 8) |
	       (1ULL << 6) | (1ULL << 11) | (3ULL << 53);
}

uint64_t
baldur_dpu_smmu_l1_block(uint64_t pa_1g)
{
	/* ARMv8 4K stage-1 L1 1 GiB block descriptor: valid+block (1), AF, SH=Outer, RW, nG, XN, NC. */
	return (pa_1g & 0xFFFFC0000000ULL) | 1ULL | (1ULL << 10) | (2ULL << 8) |
	       (1ULL << 6) | (1ULL << 11) | (3ULL << 53);
}

bool
baldur_dpu_validate_vig_pair(uint32_t width, uint32_t height, uint32_t stride,
                             uint32_t panel_pa, const struct baldur_dpu_vig_regs vig[2])
{
	if (!vig || width == 0U || (width & 1U) != 0U || height == 0U || stride < width * 4U) {
		return false;
	}
	const uint32_t half_w = width / 2U;
	const uint32_t want_size = (height << 16) | half_w;
	for (unsigned p = 0U; p < 2U; p++) {
		if (vig[p].addr != panel_pa) {
			return false;
		}
		if ((vig[p].stride & 0xFFFFU) != (stride & 0xFFFFU)) {
			return false;
		}
		if (vig[p].size != want_size) {
			return false;
		}
		if (vig[p].xy != p * half_w) {
			return false;
		}
	}
	return true;
}

int
baldur_dpu_pick_active_ctl(const struct baldur_dpu_ctl_regs ctls[BALDUR_DPU_CTL_COUNT])
{
	if (!ctls) {
		return -1;
	}
	int best = -1;
	uint32_t best_score = 0U;
	for (int c = 0; c < (int)BALDUR_DPU_CTL_COUNT; c++) {
		if (ctls[c].top == 0xFFFFFFFFU && ctls[c].intf_active == 0xFFFFFFFFU) {
			continue;
		}
		uint32_t score = 0U;
		if ((ctls[c].fetch_active & BALDUR_DPU_FETCH_VIG01_MASK) == BALDUR_DPU_FETCH_VIG01_MASK) {
			score += 1000U;
		} else if ((ctls[c].fetch_active & BALDUR_DPU_FETCH_VIG01_MASK) != 0U) {
			score += 400U;
		}
		if (ctls[c].intf_active != 0U && ctls[c].intf_active != 0xFFFFFFFFU) {
			score += 500U;
		}
		if (ctls[c].layer0 != 0U && ctls[c].layer0 != 0xFFFFFFFFU) {
			score += 100U;
		}
		if (ctls[c].layer1 != 0U && ctls[c].layer1 != 0xFFFFFFFFU) {
			score += 100U;
		}
		if (ctls[c].top != 0U && ctls[c].top != 0xFFFFFFFFU) {
			score += 50U;
		}
		if (score > best_score) {
			best_score = score;
			best = c;
		}
	}
	return best;
}

uint32_t
baldur_dpu_find_smr_bank(const uint32_t *smrs, const uint32_t *s2crs,
                         uint32_t nsmr, uint32_t ncb, uint16_t sid,
                         uint32_t *out_smr_idx, uint32_t *out_s2cr)
{
	if (!smrs || !s2crs || nsmr == 0U || ncb == 0U) {
		return ~0U;
	}
	if (nsmr > 128U) {
		nsmr = 128U;
	}
	uint32_t found_idx = ~0U;
	uint32_t found_s2cr = 0U;
	for (uint32_t i = 0U; i < nsmr; i++) {
		const uint32_t smr = smrs[i];
		if ((smr >> 31) == 0U) {
			continue;
		}
		const uint32_t mask = (smr >> 16) & 0x7FFFU;
		const uint32_t id   = smr & 0x7FFFU;
		if ((((uint32_t)sid ^ id) & ~mask & 0x7FFFU) == 0U) {
			if (found_idx != ~0U) {
				return ~0U;
			}
			found_idx  = i;
			found_s2cr = s2crs[i];
		}
	}
	if (found_idx == ~0U) {
		return ~0U;
	}
	const uint32_t type = (found_s2cr >> 16) & 3U;
	const uint32_t bank = found_s2cr & 0xFFU;
	if (type == 0U) {
		if (bank >= ncb) {
			return ~0U;
		}
	} else if (type != 1U) {
		/* Reject FAULT/reserved S2CR types; allow TYPE=1 (bypass). */
		return ~0U;
	}
	if (out_smr_idx) {
		*out_smr_idx = found_idx;
	}
	if (out_s2cr) {
		*out_s2cr = found_s2cr;
	}
	return (type == 1U) ? BALDUR_DPU_SMMU_BYPASS_BANK : bank;
}

uint32_t
baldur_dpu_smmu_s2cr_for_bank(uint32_t old_s2cr, uint32_t new_bank)
{
	/* Switch S2CR to TYPE=0 (translation) pointing at new_bank while preserving
	 * firmware memory-attribute / privilege / shareability override fields. */
	return (old_s2cr & ~((3U << 16) | 0xFFU)) | (new_bank & 0xFFU);
}

uint32_t
baldur_dpu_pick_free_bank(const uint32_t *smrs, const uint32_t *s2crs,
                          uint32_t nsmr, const uint32_t *cb_sctlr, uint32_t ncb)
{
	if (!smrs || !s2crs || !cb_sctlr || nsmr == 0U || ncb < 3U) {
		return ~0U;
	}
	if (nsmr > 128U) {
		nsmr = 128U;
	}
	if (ncb > 128U) {
		ncb = 128U;
	}

	uint64_t used[2] = { 0ULL, 0ULL };
	for (uint32_t i = 0U; i < nsmr; i++) {
		if ((smrs[i] & 0x80000000U) == 0U) {
			continue;
		}
		if (((s2crs[i] >> 16) & 3U) != 0U) {
			continue;
		}
		const uint32_t cb = s2crs[i] & 127U;
		used[cb / 64U] |= (1ULL << (cb % 64U));
	}

	/* Scan down from ncb - 2 so UEFI's shared bypass bank (ncb - 1) and low CB0..CB2 stay untouched. */
	for (uint32_t b = ncb - 2U; b >= 3U; --b) {
		if (((used[b / 64U] >> (b % 64U)) & 1ULL) != 0ULL) {
			continue;
		}
		if ((cb_sctlr[b] & 1U) != 0U) {
			continue;
		}
		return b;
	}
	return ~0U;
}

bool
baldur_dpu_pt_init_tables(uint64_t *pt_va, uint64_t pt_pa,
                          uint32_t panel_pa, uint64_t panel_bytes)
{
	if (!pt_va || pt_pa == 0ULL || (pt_pa & 0xFFFULL) != 0ULL || panel_bytes == 0ULL) {
		return false;
	}
	const uint32_t slot_l1_idx  = BALDUR_DPU_SLOT_BASE >> 30;
	const uint32_t panel_l1_idx = panel_pa >> 30;
	if (slot_l1_idx == panel_l1_idx || panel_l1_idx >= 64U) {
		return false;
	}
	const uint32_t ext_l3 = BALDUR_DPU_PT_EXT_L3_PAGES; /* 64 */
	const uint32_t int_l3 = BALDUR_DPU_PT_INT_L3_PAGES; /* 144 */
	const uint32_t ext_l2_idx = (BALDUR_DPU_SLOT_BASE >> 21) & 0x1FFU;
	const uint32_t int_l2_idx = (BALDUR_DPU_INT_SLOT_BASE >> 21) & 0x1FFU;
	if ((BALDUR_DPU_INT_SLOT_BASE >> 30) != slot_l1_idx ||
	    ext_l2_idx + ext_l3 > int_l2_idx ||
	    int_l2_idx + int_l3 > 512U) {
		return false;
	}

	const size_t n_u64 = (size_t)BALDUR_DPU_PT_TOTAL_PAGES * 512U;
	for (size_t i = 0U; i < n_u64; i++) {
		pt_va[i] = 0ULL;
	}

	uint64_t *l1       = pt_va + (size_t)0U * 512U;
	uint64_t *l2_slots = pt_va + (size_t)1U * 512U;

	/* L1[1] Zone 0 (0x40000000..0x47FFFFFF) -> 4 x 32 MiB external DP IOSurface slots.
	 * L1[1] Zone 1/2 (0x48000000..0x59FFFFFF) -> 4 layers x 3 x 24 MiB internal layer slots.
	 * L1[2] (0x80000000..0xBFFFFFFF) -> 1 GiB identity block.
	 * L1[3] (0xC0000000..0xFFFFFFFF) -> 1 GiB identity block covering cont_splash (0xFC800000),
	 *                                   DP 64 MiB keepout (0xCB800000), and low DMA (0xD0000000). */
	l1[slot_l1_idx] = (pt_pa + 1ULL * 0x1000ULL) | 3ULL;
	l1[2U]          = baldur_dpu_smmu_l1_block(2ULL << 30);
	l1[3U]          = baldur_dpu_smmu_l1_block(3ULL << 30);
	if (panel_l1_idx != 2U && panel_l1_idx != 3U) {
		l1[panel_l1_idx] = baldur_dpu_smmu_l1_block((uint64_t)panel_l1_idx << 30);
	}

	for (uint32_t k = 0U; k < ext_l3; k++) {
		l2_slots[ext_l2_idx + k] =
		    (pt_pa + (uint64_t)(BALDUR_DPU_PT_L3_FIRST_PAGE + k) * 0x1000ULL) | 3ULL;
	}
	for (uint32_t k = 0U; k < int_l3; k++) {
		l2_slots[int_l2_idx + k] =
		    (pt_pa + (uint64_t)(BALDUR_DPU_PT_INT_L3_FIRST_PAGE + k) * 0x1000ULL) | 3ULL;
	}
	return true;
}

bool
baldur_dpu_panel_flip_init(struct baldur_dpu_panel_flip *f,
                           const uint32_t iovas[BALDUR_DPU_PANEL_FLIP_SLOTS],
                           uint32_t stride)
{
	if (!f || !iovas || stride == 0U || (stride & 3U) != 0U) {
		return false;
	}
	for (unsigned i = 0; i < BALDUR_DPU_PANEL_FLIP_SLOTS; ++i) {
		if (!iovas[i] || (iovas[i] & 0xFFFU) != 0U) return false;
		for (unsigned j = 0; j < i; ++j) {
			if (iovas[i] == iovas[j]) return false;
		}
	}
	for (unsigned i = 0; i < BALDUR_DPU_PANEL_FLIP_SLOTS; ++i) {
		f->iova[i] = iovas[i];
	}
	f->stride  = stride;
	f->scanout = 0U;
	f->pending = BALDUR_DPU_PANEL_FLIP_NONE;
	f->writing = BALDUR_DPU_PANEL_FLIP_NONE;
	f->ready   = BALDUR_DPU_PANEL_FLIP_NONE;
	f->active  = true;
	return true;
}

int
baldur_dpu_panel_flip_acquire(struct baldur_dpu_panel_flip *f)
{
	if (!f || !f->active || f->writing != BALDUR_DPU_PANEL_FLIP_NONE) {
		return -1;
	}
	/* Prefer an idle slot that is neither scanout, pending, nor ready;
	 * if a newer frame supersedes an unlatched ready slot, recycle ready (mailbox). */
	for (unsigned i = 0; i < BALDUR_DPU_PANEL_FLIP_SLOTS; ++i) {
		if (i != f->scanout && i != f->pending && i != f->ready) {
			f->writing = (uint8_t)i;
			return (int)i;
		}
	}
	if (f->ready != BALDUR_DPU_PANEL_FLIP_NONE &&
	    f->ready != f->scanout && f->ready != f->pending) {
		const uint8_t s = f->ready;
		f->ready = BALDUR_DPU_PANEL_FLIP_NONE;
		f->writing = s;
		return (int)s;
	}
	return -1;
}

bool
baldur_dpu_panel_flip_submit(struct baldur_dpu_panel_flip *f, int slot, uint32_t *program_iova)
{
	if (program_iova) *program_iova = 0U;
	if (!f || !f->active || slot < 0 || slot >= (int)BALDUR_DPU_PANEL_FLIP_SLOTS ||
	    f->writing != (uint8_t)slot) {
		return false;
	}
	f->writing = BALDUR_DPU_PANEL_FLIP_NONE;
	if (f->pending == BALDUR_DPU_PANEL_FLIP_NONE) {
		f->pending = (uint8_t)slot;
		if (program_iova) *program_iova = f->iova[slot];
	} else {
		/* A flip is already latched for the upcoming VSync; mailbox this slot as ready. */
		f->ready = (uint8_t)slot;
	}
	return true;
}

bool
baldur_dpu_panel_flip_vblank(struct baldur_dpu_panel_flip *f, uint32_t hw_current_iova,
                             uint32_t *program_iova)
{
	if (program_iova) *program_iova = 0U;
	if (!f || !f->active) {
		return false;
	}
	bool retired = false;
	if (f->pending != BALDUR_DPU_PANEL_FLIP_NONE && hw_current_iova == f->iova[f->pending]) {
		f->scanout = f->pending;
		f->pending = BALDUR_DPU_PANEL_FLIP_NONE;
		retired = true;
	}
	if (f->pending == BALDUR_DPU_PANEL_FLIP_NONE && f->ready != BALDUR_DPU_PANEL_FLIP_NONE) {
		f->pending = f->ready;
		f->ready = BALDUR_DPU_PANEL_FLIP_NONE;
		if (program_iova) *program_iova = f->iova[f->pending];
	}
	return retired;
}

uint32_t
baldur_dpu_pt_map_slot(uint64_t *pt_va, unsigned slot, const uint64_t *pages, unsigned count)
{
	if (!pt_va || !pages || slot >= BALDUR_DPU_SLOTS || count == 0U || count > BALDUR_DPU_SLOT_PAGES) {
		return 0U;
	}
	uint64_t *l3 = pt_va + (size_t)(BALDUR_DPU_PT_L3_FIRST_PAGE + slot * BALDUR_DPU_SLOT_L3_PER_SLOT) * 512U;
	for (unsigned i = 0U; i < BALDUR_DPU_SLOT_PAGES; i++) {
		l3[i] = (i < count) ? baldur_dpu_smmu_leaf(pages[i]) : 0ULL;
	}
	return BALDUR_DPU_SLOT_BASE + (uint32_t)slot * BALDUR_DPU_SLOT_BYTES;
}

uint32_t
baldur_dpu_pt_map_int_slot(uint64_t *pt_va, unsigned layer, unsigned slot,
                           const uint64_t *pages, unsigned count)
{
	if (!pt_va || layer >= BALDUR_DPU_INT_LAYERS || slot >= BALDUR_DPU_INT_SLOTS_PER_LAYER ||
	    count > BALDUR_DPU_INT_SLOT_PAGES || (count > 0U && !pages)) {
		return 0U;
	}
	const unsigned flat = layer * BALDUR_DPU_INT_SLOTS_PER_LAYER + slot;
	uint64_t *l3 = pt_va +
	    (size_t)(BALDUR_DPU_PT_INT_L3_FIRST_PAGE + flat * BALDUR_DPU_INT_SLOT_L3_PER_SLOT) * 512U;
	for (unsigned i = 0U; i < BALDUR_DPU_INT_SLOT_PAGES; ++i) {
		l3[i] = (i < count) ? baldur_dpu_smmu_leaf(pages[i]) : 0ULL;
	}
	return BALDUR_DPU_INT_SLOT_BASE + (uint32_t)flat * BALDUR_DPU_INT_SLOT_BYTES;
}

uint64_t
baldur_dpu_zc_hash_pages(const uint64_t *pages, uint32_t page_count)
{
	if (!pages || page_count == 0U) {
		return 0ULL;
	}
	uint64_t h = 0xCBF29CE484222325ULL ^ ((uint64_t)page_count * 0x9E3779B97F4A7C15ULL);
	for (uint32_t i = 0U; i < page_count; ++i) {
		h ^= pages[i];
		h *= 0x100000001B3ULL;
		h ^= (h >> 33);
	}
	return h ? h : 1ULL;
}

void
baldur_dpu_zc_init(struct baldur_dpu_zc_cache *c)
{
	if (!c) return;
	for (unsigned i = 0U; i < BALDUR_DPU_SLOTS; ++i) {
		c->slots[i].cookie     = 0ULL;
		c->slots[i].base_off   = 0ULL;
		c->slots[i].pa_hash    = 0ULL;
		c->slots[i].last_use   = 0ULL;
		c->slots[i].page_count = 0U;
		c->slots[i].iova       = 0U;
		c->slots[i].valid      = false;
	}
	c->clock             = 0ULL;
	c->shown_slot        = -1;
	c->pending_slot      = -1;
	c->hits              = 0ULL;
	c->misses            = 0ULL;
	c->evictions         = 0ULL;
	c->same_slot_rejects = 0ULL;
}

int
baldur_dpu_zc_lookup_or_pick(struct baldur_dpu_zc_cache *c,
                             uint64_t cookie, uint64_t base_off, uint32_t page_count,
                             uint64_t pa_hash, bool *out_hit)
{
	if (out_hit) *out_hit = false;
	if (!c || !cookie || !pa_hash || page_count == 0U || page_count > BALDUR_DPU_SLOT_PAGES) {
		return -1;
	}
	/* Never collide with an already-queued pending flip. */
	if (c->pending_slot >= 0) {
		return -1;
	}
	for (unsigned i = 0U; i < BALDUR_DPU_SLOTS; ++i) {
		const struct baldur_dpu_zc_entry *e = &c->slots[i];
		if (e->valid && e->cookie == cookie && e->base_off == base_off &&
		    e->page_count == page_count && e->pa_hash == pa_hash && e->iova != 0U) {
			/* Never flip to the exact slot currently being scanned by DMA2/3:
			 * returning -1 forces a clean fallback to a static double-buffer slot
			 * so hardware switches away from this surface rather than tearing in place. */
			if ((int)i == c->shown_slot) {
				c->same_slot_rejects++;
				return -1;
			}
			if (out_hit) *out_hit = true;
			return (int)i;
		}
	}
	/* Cache miss: pick an invalid slot first, else oldest LRU slot that is
	 * strictly neither shown_slot nor pending_slot. */
	int victim = -1;
	uint64_t oldest = ~0ULL;
	for (unsigned i = 0U; i < BALDUR_DPU_SLOTS; ++i) {
		if ((int)i == c->shown_slot || (int)i == c->pending_slot) {
			continue;
		}
		if (!c->slots[i].valid) {
			return (int)i;
		}
		if (victim < 0 || c->slots[i].last_use < oldest) {
			oldest = c->slots[i].last_use;
			victim = (int)i;
		}
	}
	return victim;
}

bool
baldur_dpu_zc_commit(struct baldur_dpu_zc_cache *c, int slot,
                     uint64_t cookie, uint64_t base_off, uint32_t page_count,
                     uint64_t pa_hash, uint32_t iova)
{
	if (!c || slot < 0 || slot >= (int)BALDUR_DPU_SLOTS || !cookie || !pa_hash || !iova ||
	    page_count == 0U || page_count > BALDUR_DPU_SLOT_PAGES || c->pending_slot >= 0) {
		return false;
	}
	if (slot == c->shown_slot) {
		/* Hard invariant: never overwrite or flip in-place to the live scanout slot! */
		return false;
	}
	struct baldur_dpu_zc_entry *e = &c->slots[slot];
	const bool hit = e->valid && e->cookie == cookie && e->base_off == base_off &&
	                 e->page_count == page_count && e->pa_hash == pa_hash && e->iova == iova;
	if (hit) {
		c->hits++;
	} else {
		if (e->valid) c->evictions++;
		c->misses++;
		e->cookie     = cookie;
		e->base_off   = base_off;
		e->pa_hash    = pa_hash;
		e->page_count = page_count;
		e->iova       = iova;
		e->valid      = true;
	}
	e->last_use     = ++c->clock;
	c->pending_slot = slot;
	return true;
}

int
baldur_dpu_zc_on_latched(struct baldur_dpu_zc_cache *c, int latched_slot)
{
	if (!c) return -1;
	const int prev = c->shown_slot;
	if (latched_slot >= 0 && latched_slot < (int)BALDUR_DPU_SLOTS) {
		c->shown_slot = latched_slot;
	} else {
		c->shown_slot = -1;
	}
	c->pending_slot = -1;
	return prev;
}

void
baldur_dpu_zc_cancel_pending(struct baldur_dpu_zc_cache *c)
{
	if (!c) return;
	c->pending_slot = -1;
}

void
baldur_dpu_zc_invalidate_all(struct baldur_dpu_zc_cache *c)
{
	if (!c) return;
	for (unsigned i = 0U; i < BALDUR_DPU_SLOTS; ++i) {
		c->slots[i].valid = false;
		c->slots[i].iova  = 0U;
	}
	c->shown_slot   = -1;
	c->pending_slot = -1;
}

unsigned
baldur_dpu_zc_active_count(const struct baldur_dpu_zc_cache *c)
{
	if (!c) return 0U;
	unsigned n = 0U;
	if (c->shown_slot >= 0) n++;
	if (c->pending_slot >= 0 && c->pending_slot != c->shown_slot) n++;
	return n;
}

uint32_t
baldur_dpu_compute_vfp_vtotal(uint32_t base_vtotal, uint32_t base_hz, uint32_t target_hz)
{
	if (base_vtotal < BALDUR_PANEL_HEIGHT + 30U || base_hz == 0U || target_hz == 0U) {
		return base_vtotal;
	}
	if (target_hz >= base_hz) {
		return base_vtotal;
	}
	if (target_hz < 30U) {
		target_hz = 30U;
	}
	uint64_t vt = ((uint64_t)base_vtotal * (uint64_t)base_hz + (uint64_t)(target_hz / 2U)) / (uint64_t)target_hz;
	if (vt < base_vtotal) {
		vt = base_vtotal;
	}
	if (vt > 20000ULL) {
		vt = 20000ULL;
	}
	return (uint32_t)vt;
}

uint32_t
baldur_dpu_ticks_to_us(uint64_t dt_ticks, uint64_t ticks_per_sec)
{
	if (ticks_per_sec == 0ULL) {
		return 0U;
	}
	const uint64_t whole_s = dt_ticks / ticks_per_sec;
	const uint64_t rem     = dt_ticks % ticks_per_sec;
	if (whole_s >= 4294ULL) {
		return 0xFFFFFFFFU;
	}
	const uint64_t us = whole_s * 1000000ULL + (rem * 1000000ULL) / ticks_per_sec;
	return (us > 0xFFFFFFFFULL) ? 0xFFFFFFFFU : (uint32_t)us;
}

bool
baldur_dpu_line_in_unsafe_window(uint32_t line, uint32_t vt, uint32_t guard_end, uint32_t guard_start)
{
	if (vt == 0U || vt <= guard_end + guard_start) {
		return false;
	}
	if (line >= vt) {
		return false;
	}
	return (line >= vt - guard_end) || (line < guard_start);
}

/* Stock TB323FU CSOT NT36523 fixed-link-clock (1,300,490,000 Hz) dfps_custom modes.
 * Verified against all 25 matching dtbo_a.img overlays and Lenovo msm_drm.ko.
 *   needed_prefill = 40 * max(hz, 60) / 60;
 *   start = vbp + vpw;
 *   fetch_lines = (needed <= start) ? 2 : min(vfp, needed - start); */
static const struct baldur_dpu_dfps_mode kBaldurDfpsModes[BALDUR_DPU_DFPS_MODE_COUNT] = {
	/* hz,  hbp, hfp, hpw, vbp, vfp,   vpw, htotal, vtotal, fetch_lines */
	{ 120U,  64U,  90U, 16U, 330U,    26U, 4U, 424U,  3400U,  2U },
	{ 165U,  16U,  50U, 16U,  50U,    26U, 4U, 336U,  3120U, 26U },
	{ 144U,  16U,  50U, 16U,  50U,   481U, 4U, 336U,  3575U, 42U },
	{  90U, 128U, 218U, 16U,  50U,    26U, 4U, 616U,  3120U,  6U },
	{  60U,  64U,  90U, 16U, 330U,  3426U, 4U, 424U,  6800U,  2U },
	{  30U,  64U,  90U, 16U, 330U, 10226U, 4U, 424U, 13600U,  2U },
};

static inline uint32_t
dfps_pack(uint32_t hi, uint32_t lo)
{
	return ((hi & 0xFFFFU) << 16) | (lo & 0xFFFFU);
}

const struct baldur_dpu_dfps_mode *
baldur_dpu_dfps_lookup(uint32_t hz)
{
	for (unsigned i = 0U; i < BALDUR_DPU_DFPS_MODE_COUNT; ++i) {
		if (kBaldurDfpsModes[i].hz == hz) {
			return &kBaldurDfpsModes[i];
		}
	}
	return NULL;
}

uint32_t
baldur_dpu_dfps_snap_hz(uint32_t measured_millihz)
{
	if (measured_millihz < 20000U || measured_millihz > 200000U) {
		return 0U;
	}
	uint32_t best_hz = 0U;
	uint32_t best_diff = 0xFFFFFFFFU;
	for (unsigned i = 0U; i < BALDUR_DPU_DFPS_MODE_COUNT; ++i) {
		const uint32_t nom = kBaldurDfpsModes[i].hz * 1000U;
		const uint32_t diff = (measured_millihz > nom) ? (measured_millihz - nom) : (nom - measured_millihz);
		if (diff < best_diff) {
			best_diff = diff;
			best_hz = kBaldurDfpsModes[i].hz;
		}
	}
	return (best_diff <= 6000U) ? best_hz : 0U;
}

bool
baldur_dpu_dfps_validate_baseline(const struct baldur_dpu_dsi_timing dsi[2],
                                  const struct baldur_dpu_intf_timing intf[2],
                                  uint32_t *out_w, uint32_t *out_d,
                                  uint32_t *out_mismatch)
{
	uint32_t bad = 0U;
	if (!dsi || !intf) {
		if (out_mismatch) *out_mismatch = 0xFFFFFFFFU;
		return false;
	}
	/* Bit 0: DSI0/1 timing registers must agree */
	if (dsi[0].active_h != dsi[1].active_h ||
	    dsi[0].active_v != dsi[1].active_v ||
	    dsi[0].total != dsi[1].total ||
	    dsi[0].hsync != dsi[1].hsync) {
		bad |= (1U << 0);
	}
	/* Bit 1: INTF1/2 core timing registers must agree and timing engine must be enabled */
	if (intf[0].timing_en == 0U || intf[1].timing_en == 0U ||
	    intf[0].hsync_ctl != intf[1].hsync_ctl ||
	    intf[0].vsync_period != intf[1].vsync_period ||
	    intf[0].vsync_pulse != intf[1].vsync_pulse ||
	    intf[0].disp_v_start != intf[1].disp_v_start ||
	    intf[0].disp_v_end != intf[1].disp_v_end ||
	    intf[0].disp_hctl != intf[1].disp_hctl ||
	    intf[0].config != intf[1].config ||
	    intf[0].config2 != intf[1].config2) {
		bad |= (1U << 1);
	}

	const uint32_t ah_lo = dsi[0].active_h & 0xFFFFU;
	const uint32_t ah_hi = (dsi[0].active_h >> 16) & 0xFFFFU;
	const uint32_t av_lo = dsi[0].active_v & 0xFFFFU;
	const uint32_t av_hi = (dsi[0].active_v >> 16) & 0xFFFFU;
	const uint32_t h_tot = (dsi[0].total & 0xFFFFU) + 1U;
	const uint32_t v_tot = ((dsi[0].total >> 16) & 0xFFFFU) + 1U;
	const uint32_t hpw   = ((dsi[0].hsync >> 16) & 0xFFFFU) - (dsi[0].hsync & 0xFFFFU);
	const uint32_t w     = (ah_hi > ah_lo) ? (ah_hi - ah_lo) : 0U;
	const uint32_t hbp   = (ah_lo >= hpw) ? (ah_lo - hpw) : 0xFFFFU;
	const uint32_t hfp   = (h_tot >= ah_hi) ? (h_tot - ah_hi) : 0xFFFFU;

	/* Bit 2: DSI horizontal geometry must match stock 120 Hz DSC W=254, H=424, hpw=16, hbp=64, hfp=90 */
	if (w != BALDUR_DPU_DFPS_DSC_W || h_tot != 424U || hpw != 16U || hbp != 64U || hfp != 90U) {
		bad |= (1U << 2);
	}
	/* Bit 3: DSI vertical geometry must match stock 120 Hz V=3400, Y=334..3374 */
	if (v_tot != 3400U || av_lo != 334U || av_hi != (334U + BALDUR_PANEL_HEIGHT)) {
		bad |= (1U << 3);
	}
	/* Bit 4: INTF HSYNC/VSYNC periods and pulse widths must match exact 120 Hz */
	const uint32_t intf_h = (intf[0].hsync_ctl >> 16) & 0xFFFFU;
	const uint32_t intf_hpw = intf[0].hsync_ctl & 0xFFFFU;
	if (intf_h != 424U || intf_hpw != 16U ||
	    intf[0].vsync_period != (424U * 3400U) ||
	    intf[0].vsync_pulse != (424U * 4U)) {
		bad |= (1U << 4);
	}
	/* Bit 5: INTF DISPLAY_HCTL and DISPLAY_V_START/END must match exact 120 Hz */
	const uint32_t skew = intf[0].hsync_skew;
	const uint32_t exp_hctl = dfps_pack(80U + BALDUR_DPU_DFPS_DSC_W - 1U, 80U);
	const uint32_t exp_vs   = 334U * 424U + skew;
	const uint32_t exp_ve   = (334U + BALDUR_PANEL_HEIGHT) * 424U + skew - 1U;
	if (intf[0].disp_hctl != exp_hctl ||
	    intf[0].disp_v_start != exp_vs ||
	    intf[0].disp_v_end != exp_ve) {
		bad |= (1U << 5);
	}
	/* Bit 6: If DATA_HCTL/WIDEBUS enabled in CONFIG2, verify D */
	uint32_t data_d = BALDUR_DPU_DFPS_WIDEBUS_D;
	const bool has_data = (intf[0].config2 & (BALDUR_INTF_CFG2_WIDEBUS | BALDUR_INTF_CFG2_DATA_HCTL)) != 0U;
	if (has_data) {
		const uint32_t dh_lo = intf[0].disp_data_hctl & 0xFFFFU;
		const uint32_t dh_hi = (intf[0].disp_data_hctl >> 16) & 0xFFFFU;
		if (dh_lo != 80U || dh_hi < dh_lo) {
			bad |= (1U << 6);
		} else {
			data_d = (dh_hi - dh_lo) + 1U;
			if (data_d != BALDUR_DPU_DFPS_WIDEBUS_D && data_d != BALDUR_DPU_DFPS_DSC_W) {
				bad |= (1U << 6);
			}
		}
	}
	/* Bit 7: If ACTIVE_H/V enabled in CONFIG, verify borderless match */
	if ((intf[0].config & BALDUR_INTF_CFG_ACTIVE_H) != 0U && intf[0].act_hctl != intf[0].disp_hctl) {
		bad |= (1U << 7);
	}
	if ((intf[0].config & BALDUR_INTF_CFG_ACTIVE_V) != 0U &&
	    (intf[0].act_v_start != intf[0].disp_v_start || intf[0].act_v_end != intf[0].disp_v_end)) {
		bad |= (1U << 7);
	}

	if (out_w) *out_w = w;
	if (out_d) *out_d = data_d;
	if (out_mismatch) *out_mismatch = bad;
	return bad == 0U;
}

bool
baldur_dpu_dfps_plan(const struct baldur_dpu_dsi_timing *base_dsi,
                     const struct baldur_dpu_intf_timing *base_intf,
                     uint32_t target_hz,
                     struct baldur_dpu_dfps_plan *out)
{
	if (!base_dsi || !base_intf || !out) {
		return false;
	}
	*out = (struct baldur_dpu_dfps_plan){ 0 };
	const struct baldur_dpu_dfps_mode *m = baldur_dpu_dfps_lookup(target_hz);
	if (!m) {
		return false;
	}

	const uint32_t ah_lo = base_dsi->active_h & 0xFFFFU;
	const uint32_t ah_hi = (base_dsi->active_h >> 16) & 0xFFFFU;
	const uint32_t w = (ah_hi > ah_lo) ? (ah_hi - ah_lo) : 0U;
	if (w != BALDUR_DPU_DFPS_DSC_W) {
		return false;
	}

	const bool has_data = (base_intf->config2 & (BALDUR_INTF_CFG2_WIDEBUS | BALDUR_INTF_CFG2_DATA_HCTL)) != 0U;
	uint32_t data_d = BALDUR_DPU_DFPS_WIDEBUS_D;
	if (has_data) {
		const uint32_t dh_lo = base_intf->disp_data_hctl & 0xFFFFU;
		const uint32_t dh_hi = (base_intf->disp_data_hctl >> 16) & 0xFFFFU;
		if (dh_hi < dh_lo) {
			return false;
		}
		data_d = (dh_hi - dh_lo) + 1U;
	}

	const uint32_t x = m->hpw + m->hbp;
	const uint32_t y = m->vpw + m->vbp;
	const uint32_t h = x + w + m->hfp;
	const uint32_t v = y + BALDUR_PANEL_HEIGHT + m->vfp;
	if (h != m->htotal || v != m->vtotal) {
		return false;
	}

	const uint32_t skew = base_intf->hsync_skew;
	out->target_hz          = m->hz;
	out->htotal             = h;
	out->vtotal             = v;
	out->fetch_lines        = m->fetch_lines;
	out->dsi_active_h       = dfps_pack(x + w, x);
	out->dsi_active_v       = dfps_pack(y + BALDUR_PANEL_HEIGHT, y);
	out->dsi_total          = dfps_pack(v - 1U, h - 1U);
	out->intf_hsync_ctl     = dfps_pack(h, m->hpw);
	out->intf_vsync_period  = h * v;
	out->intf_vsync_pulse   = h * m->vpw;
	out->intf_v_start       = y * h + skew;
	out->intf_v_end         = (y + BALDUR_PANEL_HEIGHT) * h + skew - 1U;
	out->intf_hctl          = dfps_pack(x + w - 1U, x);
	out->intf_data_hctl     = dfps_pack(x + data_d - 1U, x);
	out->has_active_h       = (base_intf->config & BALDUR_INTF_CFG_ACTIVE_H) != 0U;
	out->has_active_v       = (base_intf->config & BALDUR_INTF_CFG_ACTIVE_V) != 0U;
	out->has_data_hctl      = has_data;
	out->has_act_data_hctl  = has_data && (base_intf->act_data_hctl != 0U);
	out->has_flush_snap     = (base_intf->config & BALDUR_INTF_CFG_FLUSH_SNAPSHOT) != 0U;

	/* Programmable fetch: mandatory for 165/144/90 Hz (short VBP=50) and preserved
	 * whenever ABL already enabled INTF_CFG_PROG_FETCH. For 120/60/30 Hz with ABL
	 * CONFIG[31]==0, restore ABL's exact CONFIG/fetch state. */
	const bool abl_pf = (base_intf->config & BALDUR_INTF_CFG_PROG_FETCH) != 0U;
	const bool need_pf = abl_pf || (m->fetch_lines > 2U);
	out->has_prog_fetch = need_pf;
	out->intf_config = need_pf ? (base_intf->config | BALDUR_INTF_CFG_PROG_FETCH) : base_intf->config;
	const uint32_t dr_line = v - m->fetch_lines + 1U;
	out->intf_prog_dr_start    = dr_line;
	out->intf_prog_fetch_start = dr_line * h + 1U;

	if (out->has_flush_snap) {
		uint32_t lead = 0U;
		if (base_intf->vsync_period > base_intf->prog_flush_snap) {
			lead = base_intf->vsync_period - base_intf->prog_flush_snap;
		}
		out->intf_prog_flush_snap = (out->intf_vsync_period > lead)
		    ? (out->intf_vsync_period - lead) : out->intf_prog_fetch_start;
	}
	out->valid = true;
	return true;
}

bool
baldur_dpu_dfps_watchdog_ok(uint32_t target_hz, uint64_t elapsed_us,
                            uint32_t df1, uint32_t df2,
                            uint32_t ur1_delta, uint32_t ur2_delta,
                            uint32_t fifo_err_mask, uint32_t flush_pending)
{
	if (target_hz == 0U || elapsed_us < 100000ULL) {
		return false;
	}
	if (ur1_delta != 0U || ur2_delta != 0U) {
		return false;
	}
	if ((fifo_err_mask & BALDUR_DSI_FIFO_VIDEO_ERR_MASK) != 0U) {
		return false;
	}
	if (flush_pending != 0U) {
		return false;
	}
	if (df1 == 0U || df2 == 0U) {
		return false;
	}
	const uint32_t skew = (df1 > df2) ? (df1 - df2) : (df2 - df1);
	if (skew > 1U) {
		return false;
	}
	const uint64_t expected = ((uint64_t)target_hz * elapsed_us + 500000ULL) / 1000000ULL;
	const uint32_t diff1 = (df1 > expected) ? (uint32_t)(df1 - expected) : (uint32_t)(expected - df1);
	const uint32_t diff2 = (df2 > expected) ? (uint32_t)(df2 - expected) : (uint32_t)(expected - df2);
	return diff1 <= 3U && diff2 <= 3U;
}

uint16_t
baldur_bl_nits_to_level(int32_t fixed_nits_16_16, uint32_t max_nits)
{
	if (fixed_nits_16_16 <= 0 || max_nits == 0U) {
		return 0U;
	}
	const uint64_t num = (uint64_t)(uint32_t)fixed_nits_16_16 * (uint64_t)BALDUR_AW99706_MAX_BRIGHTNESS;
	const uint64_t den = (uint64_t)max_nits << 16;
	uint64_t lvl = (num + (den / 2ULL)) / den;
	if (lvl > BALDUR_AW99706_MAX_BRIGHTNESS) {
		lvl = BALDUR_AW99706_MAX_BRIGHTNESS;
	}
	return (uint16_t)lvl;
}

uint16_t
baldur_bl_millinits_to_level(int32_t milli_nits, uint32_t max_nits)
{
	if (milli_nits <= 0 || max_nits == 0U) {
		return 0U;
	}
	const uint64_t num = (uint64_t)(uint32_t)milli_nits * (uint64_t)BALDUR_AW99706_MAX_BRIGHTNESS;
	const uint64_t den = (uint64_t)max_nits * 1000ULL;
	uint64_t lvl = (num + (den / 2ULL)) / den;
	if (lvl > BALDUR_AW99706_MAX_BRIGHTNESS) {
		lvl = BALDUR_AW99706_MAX_BRIGHTNESS;
	}
	return (uint16_t)lvl;
}

uint16_t
baldur_bl_slider_to_level(int32_t fixed_frac_16_16)
{
	if (fixed_frac_16_16 <= 0) {
		return 0U;
	}
	if (fixed_frac_16_16 >= 0x10000) {
		return (uint16_t)BALDUR_AW99706_MAX_BRIGHTNESS;
	}
	/* Perceptual quadratic curve (x^2) matching Apple CoreBrightness slider feel on LCDs. */
	const uint64_t x = (uint64_t)(uint32_t)fixed_frac_16_16;
	const uint64_t x2 = (x * x) >> 16;
	uint64_t lvl = (x2 * (uint64_t)BALDUR_AW99706_MAX_BRIGHTNESS + 0x8000ULL) >> 16;
	if (lvl > BALDUR_AW99706_MAX_BRIGHTNESS) {
		lvl = BALDUR_AW99706_MAX_BRIGHTNESS;
	}
	return (uint16_t)lvl;
}
