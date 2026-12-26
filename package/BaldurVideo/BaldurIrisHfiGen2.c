/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Clean-room Qualcomm Iris HFI Gen2 Queue & Packet Codec (Phase-0 + Phase-1).
 */
#include "BaldurIrisHfiGen2.h"
#include "BaldurHardware.h"

#include <string.h>

struct hfi_qhdr {
	uint32_t status;
	uint32_t start_addr;
	uint16_t queue_type;
	uint16_t header_type;
	uint32_t q_size;
	uint32_t pkt_size;
	uint32_t pkt_drop_cnt;
	uint32_t rx_wm;
	uint32_t tx_wm;
	uint32_t rx_req;
	uint32_t tx_req;
	uint32_t rx_irq_status;
	uint32_t tx_irq_status;
	uint32_t read_idx;
	uint32_t write_idx;
};

struct hfi_qtbl {
	uint32_t        version;
	uint32_t        size;
	uint32_t        qhdr0_offset;
	uint32_t        qhdr_size;
	uint32_t        num_q;
	uint32_t        num_active_q;
	uint64_t        device_addr;
	char            name[256];
	struct hfi_qhdr q_hdr[3];
};

struct hfi_hdr {
	uint32_t size;
	uint32_t session_id;
	uint32_t header_id;
	uint32_t reserved[4];
	uint32_t num_packets;
};

struct hfi_pkt {
	uint32_t size;
	uint32_t type;
	uint32_t flags;
	uint32_t payload_info;
	uint32_t port;
	uint32_t packet_id;
	uint32_t reserved[2];
};

_Static_assert(sizeof(struct hfi_qhdr) == 56U, "iris_hfi_queue_header");
_Static_assert(sizeof(struct hfi_qtbl) == BALDUR_IRIS_QTBL_BYTES, "iris_hfi_queue_table");
_Static_assert(sizeof(struct hfi_hdr) == 32U, "iris_hfi_header");
_Static_assert(sizeof(struct hfi_pkt) == 32U, "iris_hfi_packet");
_Static_assert(sizeof(struct baldur_iris_hfi_buffer) == 64U, "iris_hfi_buffer_64b");

static void hfi_barrier(void)
{
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#if defined(__aarch64__)
	__asm__ volatile("dsb sy" ::: "memory");
#endif
}

static void vcopy_in(volatile uint8_t *dst, const uint8_t *src, uint32_t n)
{
	for (uint32_t i = 0U; i < n; ++i) dst[i] = src[i];
}

static void vcopy_out(uint8_t *dst, const volatile uint8_t *src, uint32_t n)
{
	for (uint32_t i = 0U; i < n; ++i) dst[i] = src[i];
}

static uint32_t queue_off(uint32_t id)
{
	return (uint32_t)sizeof(struct hfi_qtbl) + id * BALDUR_IRIS_IFACEQ_QUEUE_SIZE;
}

bool baldur_iris_hfi_init_region(struct baldur_iris_hfi_state *st,
                                 volatile uint8_t *uc_va, uint32_t uc_size,
                                 uint32_t uc_iova)
{
	if (!st || !uc_va || uc_size < BALDUR_IRIS_UC_MAP_BYTES) return false;
	if (uc_iova < BALDUR_IRIS_IOVA_START ||
	    uc_iova > BALDUR_IRIS_IOVA_END - BALDUR_IRIS_UC_REGION_SIZE ||
	    (uc_iova & 0xFFFFFU) != 0U) {
		return false;
	}
	memset(st, 0, sizeof(*st));
	for (uint32_t i = 0U; i < BALDUR_IRIS_QTBL_BYTES; ++i) uc_va[i] = 0U;
	for (uint32_t i = 0U; i < BALDUR_IRIS_SFR_BYTES; ++i) uc_va[BALDUR_IRIS_SFR_OFF + i] = 0U;
	st->uc_va = uc_va;
	st->uc_iova = uc_iova;

	volatile struct hfi_qtbl *t = (volatile struct hfi_qtbl *)uc_va;
	for (uint32_t id = 0U; id < 3U; ++id) {
		volatile struct hfi_qhdr *q = &t->q_hdr[id];
		q->status        = 1U;
		q->start_addr    = uc_iova + queue_off(id);
		q->queue_type    = (uint16_t)id;
		q->header_type   = 0x0101U;
		q->q_size        = BALDUR_IRIS_IFACEQ_QUEUE_SIZE / 4U;
		q->pkt_size      = 0U;
		q->pkt_drop_cnt  = 0U;
		q->rx_wm         = 1U;
		q->tx_wm         = 1U;
		q->rx_req        = (id == 2U) ? 0U : 1U;
		q->tx_req        = 0U;
		q->rx_irq_status = 0U;
		q->tx_irq_status = 0U;
		q->read_idx      = 0U;
		q->write_idx     = 0U;
	}
	t->version      = 0U;
	t->size         = (uint32_t)sizeof(struct hfi_qtbl);
	t->qhdr0_offset = (uint32_t)(sizeof(struct hfi_qtbl) - 3U * sizeof(struct hfi_qhdr));
	t->qhdr_size    = (uint32_t)sizeof(struct hfi_qhdr);
	t->num_q        = 3U;
	t->num_active_q = 3U;
	t->device_addr  = 0ULL;
	static const char kName[] = "iris-hfi-queues";
	vcopy_in((volatile uint8_t *)t->name, (const uint8_t *)kName, (uint32_t)sizeof(kName));

	volatile uint32_t *sfr = (volatile uint32_t *)(uc_va + BALDUR_IRIS_SFR_OFF);
	sfr[0] = BALDUR_IRIS_SFR_BYTES;
	hfi_barrier();
	return true;
}

void baldur_iris_hfi_set_session_cb(struct baldur_iris_hfi_state *st,
                                    baldur_iris_hfi_session_cb_t cb,
                                    void *ctx)
{
	if (!st) return;
	st->session_cb = cb;
	st->session_cb_ctx = ctx;
}

void baldur_iris_hfi_set_dbg_cb(struct baldur_iris_hfi_state *st,
                                baldur_iris_hfi_dbg_cb_t cb,
                                void *ctx)
{
	if (!st) return;
	st->dbg_cb = cb;
	st->dbg_cb_ctx = ctx;
}

static bool cmdq_write(struct baldur_iris_hfi_state *st, const void *pkt, uint32_t bytes)
{
	if (!st || !st->uc_va || !pkt || bytes == 0U || (bytes & 3U) != 0U) return false;
	volatile struct hfi_qtbl *t = (volatile struct hfi_qtbl *)st->uc_va;
	volatile struct hfi_qhdr *q = &t->q_hdr[0];
	const uint32_t q_bytes = BALDUR_IRIS_IFACEQ_QUEUE_SIZE;
	const uint32_t wr = q->write_idx * 4U;
	const uint32_t rd = q->read_idx * 4U;
	if (wr >= q_bytes || rd >= q_bytes) return false;
	const uint32_t empty = (wr < rd) ? (rd - wr) : (q_bytes - (wr - rd));
	if (empty <= bytes) return false;

	q->tx_req = 0U;
	volatile uint8_t *ring = st->uc_va + queue_off(0U);
	uint32_t new_wr = wr + bytes;
	if (new_wr < q_bytes) {
		vcopy_in(ring + wr, (const uint8_t *)pkt, bytes);
	} else {
		const uint32_t rem = new_wr - q_bytes;
		vcopy_in(ring + wr, (const uint8_t *)pkt, bytes - rem);
		vcopy_in(ring, (const uint8_t *)pkt + (bytes - rem), rem);
		new_wr = rem;
	}
	hfi_barrier();
	q->write_idx = new_wr / 4U;
	hfi_barrier();
	return true;
}

static uint32_t append_pkt_port(uint8_t *buf, uint32_t off, uint32_t cap,
                                uint32_t type, uint32_t flags, uint32_t payload_info,
                                uint32_t port, uint32_t packet_id,
                                const void *payload, uint32_t plen)
{
	const uint32_t psz = (uint32_t)sizeof(struct hfi_pkt) + plen;
	if (!off || (plen & 3U) != 0U || off + psz > cap) return 0U;
	struct hfi_pkt p;
	memset(&p, 0, sizeof(p));
	p.size         = psz;
	p.type         = type;
	p.flags        = flags;
	p.payload_info = payload_info;
	p.port         = port;
	p.packet_id    = packet_id;
	memcpy(buf + off, &p, sizeof(p));
	if (plen && payload) memcpy(buf + off + sizeof(p), payload, plen);
	return off + psz;
}

bool baldur_iris_hfi_enqueue_sys_init(struct baldur_iris_hfi_state *st, uint32_t ubwc_hbb)
{
	if (!st || !st->uc_va) return false;
	uint8_t msg[512];
	memset(msg, 0, sizeof(msg));
	uint32_t off = (uint32_t)sizeof(struct hfi_hdr);
	const uint32_t init_flags = BALDUR_HFI_HOST_FLAGS_RESP_REQ |
	                            BALDUR_HFI_HOST_FLAGS_INTR_REQ |
	                            BALDUR_HFI_HOST_FLAGS_NON_DISCARD;
	const uint32_t arch = BALDUR_HFI_VIDEO_ARCH_LX;
	const uint32_t hbb = (ubwc_hbb >= 14U && ubwc_hbb <= 17U) ? ubwc_hbb : 16U;

	off = append_pkt_port(msg, off, sizeof(msg), BALDUR_HFI_CMD_INIT, init_flags,
	                      BALDUR_HFI_PAYLOAD_U32, BALDUR_HFI_PORT_NONE,
	                      st->packet_id++, &arch, 4U);
	const struct { uint32_t id; uint32_t val; } kUbwc[7] = {
		{ BALDUR_HFI_PROP_UBWC_MAX_CH,      8U  },
		{ BALDUR_HFI_PROP_UBWC_MAL_LEN,     32U },
		{ BALDUR_HFI_PROP_UBWC_HBB,         hbb },
		{ BALDUR_HFI_PROP_UBWC_BANK_SWZL1,  0U  },
		{ BALDUR_HFI_PROP_UBWC_BANK_SWZL2,  1U  },
		{ BALDUR_HFI_PROP_UBWC_BANK_SWZL3,  1U  },
		{ BALDUR_HFI_PROP_UBWC_BANK_SPREAD, 1U  },
	};
	for (uint32_t i = 0U; i < 7U; ++i) {
		uint32_t v = kUbwc[i].val;
		off = append_pkt_port(msg, off, sizeof(msg), kUbwc[i].id, BALDUR_HFI_HOST_FLAGS_NONE,
		                      BALDUR_HFI_PAYLOAD_U32, BALDUR_HFI_PORT_NONE,
		                      st->packet_id++, &v, 4U);
	}
	if (!off) return false;

	struct hfi_hdr hdr;
	memset(&hdr, 0, sizeof(hdr));
	hdr.size        = off;
	hdr.session_id  = 0U;
	hdr.header_id   = st->header_id++;
	hdr.num_packets = 8U;
	memcpy(msg, &hdr, sizeof(hdr));
	return cmdq_write(st, msg, off);
}

bool baldur_iris_hfi_enqueue_get_version(struct baldur_iris_hfi_state *st)
{
	if (!st || !st->uc_va) return false;
	const uint32_t flags = BALDUR_HFI_HOST_FLAGS_RESP_REQ |
	                       BALDUR_HFI_HOST_FLAGS_INTR_REQ |
	                       BALDUR_HFI_HOST_FLAGS_GET_PROP;
	return baldur_iris_hfi_enqueue_session_pkt(st, 0U, BALDUR_HFI_PROP_IMAGE_VERSION,
	                                           flags, BALDUR_HFI_PAYLOAD_NONE,
	                                           BALDUR_HFI_PORT_NONE, NULL, 0U);
}

bool baldur_iris_hfi_enqueue_ifpc(struct baldur_iris_hfi_state *st, uint32_t enable)
{
	if (!st || !st->uc_va) return false;
	const uint32_t val = enable ? 1U : 0U;
	return baldur_iris_hfi_enqueue_session_pkt(st, 0U, BALDUR_HFI_PROP_INTRA_FRAME_PC,
	                                           BALDUR_HFI_HOST_FLAGS_NONE,
	                                           BALDUR_HFI_PAYLOAD_U32,
	                                           BALDUR_HFI_PORT_NONE, &val, 4U);
}

bool baldur_iris_hfi_enqueue_debug_config(struct baldur_iris_hfi_state *st, uint32_t level_mask)
{
	if (!st || !st->uc_va) return false;
	uint8_t msg[256];
	memset(msg, 0, sizeof(msg));
	uint32_t off = (uint32_t)sizeof(struct hfi_hdr);
	const uint32_t cfg = 0U; /* route firmware debug logs to DBGQ */
	off = append_pkt_port(msg, off, sizeof(msg), BALDUR_HFI_PROP_DEBUG_CONFIG,
	                      BALDUR_HFI_HOST_FLAGS_NONE, BALDUR_HFI_PAYLOAD_U32_ENUM,
	                      BALDUR_HFI_PORT_NONE, st->packet_id++, &cfg, 4U);
	off = append_pkt_port(msg, off, sizeof(msg), BALDUR_HFI_PROP_DEBUG_LOG_LEVEL,
	                      BALDUR_HFI_HOST_FLAGS_NONE, BALDUR_HFI_PAYLOAD_U32_ENUM,
	                      BALDUR_HFI_PORT_NONE, st->packet_id++, &level_mask, 4U);
	if (!off) return false;
	struct hfi_hdr hdr;
	memset(&hdr, 0, sizeof(hdr));
	hdr.size        = off;
	hdr.session_id  = 0U;
	hdr.header_id   = st->header_id++;
	hdr.num_packets = 2U;
	memcpy(msg, &hdr, sizeof(hdr));
	return cmdq_write(st, msg, off);
}

bool baldur_iris_hfi_enqueue_session_pkt(struct baldur_iris_hfi_state *st,
                                         uint32_t hdr_session_id,
                                         uint32_t type,
                                         uint32_t flags,
                                         uint32_t payload_info,
                                         uint32_t port,
                                         const void *payload,
                                         uint32_t payload_bytes)
{
	if (!st || !st->uc_va) return false;
	if (payload_bytes > 256U || (payload_bytes & 3U) != 0U) return false;
	uint8_t msg[384];
	memset(msg, 0, sizeof(msg));
	uint32_t off = (uint32_t)sizeof(struct hfi_hdr);
	off = append_pkt_port(msg, off, sizeof(msg), type, flags, payload_info, port,
	                      st->packet_id++, payload, payload_bytes);
	if (!off) return false;

	struct hfi_hdr hdr;
	memset(&hdr, 0, sizeof(hdr));
	hdr.size        = off;
	hdr.session_id  = hdr_session_id;
	hdr.header_id   = st->header_id++;
	hdr.num_packets = 1U;
	memcpy(msg, &hdr, sizeof(hdr));
	return cmdq_write(st, msg, off);
}

bool baldur_iris_hfi_enqueue_session_open(struct baldur_iris_hfi_state *st,
                                          uint32_t session_id,
                                          uint32_t codec_type)
{
	if (!st || session_id == 0U) return false;
	const uint32_t flags = BALDUR_HFI_HOST_FLAGS_RESP_REQ | BALDUR_HFI_HOST_FLAGS_INTR_REQ;
	/* HFI Gen2 OPEN uses hdr.session_id = 0 and carries the new session_id in U32 payload. */
	if (!baldur_iris_hfi_enqueue_session_pkt(st, 0U, BALDUR_HFI_CMD_OPEN, flags,
	                                         BALDUR_HFI_PAYLOAD_U32, BALDUR_HFI_PORT_NONE,
	                                         &session_id, 4U)) {
		return false;
	}
	return baldur_iris_hfi_enqueue_session_prop_u32(st, session_id, BALDUR_HFI_PORT_NONE,
	                                                BALDUR_HFI_PROP_CODEC,
	                                                BALDUR_HFI_PAYLOAD_U32_ENUM, codec_type);
}

bool baldur_iris_hfi_enqueue_session_prop_u32(struct baldur_iris_hfi_state *st,
                                              uint32_t session_id,
                                              uint32_t port,
                                              uint32_t prop_id,
                                              uint32_t payload_info,
                                              uint32_t value)
{
	return baldur_iris_hfi_enqueue_session_pkt(st, session_id, prop_id,
	                                           BALDUR_HFI_HOST_FLAGS_NONE,
	                                           payload_info, port, &value, 4U);
}

bool baldur_iris_hfi_enqueue_session_prop_u64_pair(struct baldur_iris_hfi_state *st,
                                                   uint32_t session_id,
                                                   uint32_t port,
                                                   uint32_t prop_id,
                                                   uint32_t payload_info,
                                                   uint32_t lo,
                                                   uint32_t hi)
{
	uint32_t words[2] = { lo, hi };
	return baldur_iris_hfi_enqueue_session_pkt(st, session_id, prop_id,
	                                           BALDUR_HFI_HOST_FLAGS_NONE,
	                                           payload_info, port, words, 8U);
}

bool baldur_iris_hfi_enqueue_subscribe_mode(struct baldur_iris_hfi_state *st,
                                            uint32_t session_id,
                                            uint32_t port,
                                            uint32_t mode,
                                            const uint32_t *props,
                                            uint32_t count)
{
	if (!st || session_id == 0U || count > 24U) return false;
	uint32_t words[25];
	words[0] = mode;
	for (uint32_t i = 0U; i < count; ++i) {
		words[i + 1U] = props[i];
	}
	const uint32_t flags = BALDUR_HFI_HOST_FLAGS_RESP_REQ | BALDUR_HFI_HOST_FLAGS_INTR_REQ;
	return baldur_iris_hfi_enqueue_session_pkt(st, session_id, BALDUR_HFI_CMD_SUBSCRIBE_MODE,
	                                           flags, BALDUR_HFI_PAYLOAD_U32_ARRAY, port,
	                                           words, (count + 1U) * 4U);
}

bool baldur_iris_hfi_enqueue_session_cmd(struct baldur_iris_hfi_state *st,
                                         uint32_t session_id,
                                         uint32_t port,
                                         uint32_t cmd_id)
{
	if (!st || session_id == 0U) return false;
	uint32_t flags = BALDUR_HFI_HOST_FLAGS_RESP_REQ | BALDUR_HFI_HOST_FLAGS_INTR_REQ;
	if (cmd_id == BALDUR_HFI_CMD_STOP ||
	    cmd_id == BALDUR_HFI_CMD_DRAIN ||
	    cmd_id == BALDUR_HFI_CMD_CLOSE) {
		flags |= BALDUR_HFI_HOST_FLAGS_NON_DISCARD;
	}
	return baldur_iris_hfi_enqueue_session_pkt(st, session_id, cmd_id, flags,
	                                           BALDUR_HFI_PAYLOAD_NONE, port, NULL, 0U);
}

bool baldur_iris_hfi_enqueue_session_resume(struct baldur_iris_hfi_state *st,
                                            uint32_t session_id,
                                            uint32_t port,
                                            uint32_t resume_type)
{
	if (!st || session_id == 0U) return false;
	const uint32_t flags = BALDUR_HFI_HOST_FLAGS_RESP_REQ | BALDUR_HFI_HOST_FLAGS_INTR_REQ;
	return baldur_iris_hfi_enqueue_session_pkt(st, session_id, BALDUR_HFI_CMD_RESUME, flags,
	                                           BALDUR_HFI_PAYLOAD_U32, port, &resume_type, 4U);
}

bool baldur_iris_hfi_enqueue_buffer(struct baldur_iris_hfi_state *st,
                                    uint32_t session_id,
                                    uint32_t port,
                                    const struct baldur_iris_hfi_buffer *buf,
                                    bool release)
{
	if (!st || session_id == 0U || !buf) return false;
	struct baldur_iris_hfi_buffer wire = *buf;
	wire.flags |= BALDUR_HFI_BUF_HOST_FLAG_NON_SECURE;
	if (release) {
		wire.flags |= BALDUR_HFI_BUF_HOST_FLAG_RELEASE;
	}
	const uint32_t flags = release
	    ? (BALDUR_HFI_HOST_FLAGS_RESP_REQ | BALDUR_HFI_HOST_FLAGS_INTR_REQ)
	    : BALDUR_HFI_HOST_FLAGS_INTR_REQ;
	return baldur_iris_hfi_enqueue_session_pkt(st, session_id, BALDUR_HFI_CMD_BUFFER, flags,
	                                           BALDUR_HFI_PAYLOAD_STRUCTURE, port,
	                                           &wire, (uint32_t)sizeof(wire));
}

static int queue_read_one(struct baldur_iris_hfi_state *st, uint32_t id,
                          uint8_t *out, uint32_t cap)
{
	if (!st || !st->uc_va || (id != 1U && id != 2U)) return -1;
	volatile struct hfi_qtbl *t = (volatile struct hfi_qtbl *)st->uc_va;
	volatile struct hfi_qhdr *q = &t->q_hdr[id];
	const uint32_t q_bytes = BALDUR_IRIS_IFACEQ_QUEUE_SIZE;
	const uint32_t rx_req = (id == 1U) ? 1U : 0U;
	const uint32_t wr = q->write_idx * 4U;
	const uint32_t rd = q->read_idx * 4U;
	if (rd == wr) {
		q->rx_req = rx_req;
		hfi_barrier();
		return 0;
	}
	if (rd > q_bytes - 4U || wr >= q_bytes) return -1;
	hfi_barrier();
	volatile uint8_t *ring = st->uc_va + queue_off(id);
	uint32_t size = 0U;
	vcopy_out((uint8_t *)&size, ring + rd, 4U);
	if (size == 0U || (size & 3U) != 0U) {
		q->read_idx = wr / 4U;
		q->rx_req = rx_req;
		hfi_barrier();
		return -1;
	}
	uint32_t new_rd = rd + size;
	int ret = (int)size;
	if (size <= BALDUR_IRIS_CORE_PKT_SIZE && size <= cap) {
		if (new_rd < q_bytes) {
			vcopy_out(out, ring + rd, size);
		} else {
			const uint32_t rem = new_rd - q_bytes;
			vcopy_out(out, ring + rd, size - rem);
			vcopy_out(out + (size - rem), ring, rem);
			new_rd = rem;
		}
	} else {
		new_rd = wr;
		ret = -1;
	}
	q->rx_req = rx_req;
	q->read_idx = new_rd / 4U;
	hfi_barrier();
	return ret;
}

static bool frame_info(const uint8_t *msg,
                       const struct hfi_hdr *h,
                       struct baldur_hfi_frame_info *r)
{
	uint32_t off = (uint32_t)sizeof(*h);
	unsigned raw = 0U;
	unsigned bs = 0U;
	unsigned pictures = 0U;

	memset(r, 0, sizeof(*r));

	for (uint32_t k = 0U; k < h->num_packets; ++k) {
		struct hfi_pkt p;
		if (sizeof(p) > h->size - off)
			return false;
		memcpy(&p, msg + off, sizeof(p));
		if (p.size < sizeof(p) || (p.size & 3U) != 0U || p.size > h->size - off)
			return false;

		const uint8_t *v = msg + off + sizeof(p);
		const uint32_t n = p.size - (uint32_t)sizeof(p);

		if (p.type == BALDUR_HFI_PROP_PICTURE_TYPE) {
			if (n < 4U || ++pictures > 1U)
				return false;
			memcpy(&r->picture, v, 4U);
		} else if (p.type == BALDUR_HFI_PROP_NO_OUTPUT) {
			r->no_output = true;
		} else if (p.type == BALDUR_HFI_INFO_DATA_CORRUPT) {
			r->corrupt = true;
		} else if (p.type == BALDUR_HFI_INFO_BUFFER_OVERFLOW) {
			r->overflow = true;
		} else if (p.type == BALDUR_HFI_CMD_BUFFER) {
			struct baldur_iris_hfi_buffer b;
			if (n < sizeof(b))
				return false;
			memcpy(&b, v, sizeof(b));
			raw += (b.type == BALDUR_HFI_BUF_RAW) ? 1U : 0U;
			bs  += (b.type == BALDUR_HFI_BUF_BITSTREAM) ? 1U : 0U;
		}

		off += p.size;
	}

	return off == h->size &&
	       !(raw > 1U && (pictures || r->corrupt || r->overflow)) &&
	       !(bs > 1U && r->no_output);
}

static bool pkt_is_first_pass(uint32_t type, uint32_t flags)
{
	if ((flags & BALDUR_HFI_FW_FLAGS_SYSTEM_ERR) != 0U ||
	    (type > BALDUR_HFI_SYS_ERR_BEGIN && type < BALDUR_HFI_SYS_ERR_END)) {
		return true;
	}
	if (type == BALDUR_HFI_CMD_INIT || type == BALDUR_HFI_CMD_BUFFER) {
		return true;
	}
	return type > BALDUR_HFI_PROP_BEGIN && type < BALDUR_HFI_PROP_END;
}

uint32_t baldur_iris_hfi_drain_msgq(struct baldur_iris_hfi_state *st)
{
	if (!st || !st->uc_va) return 0U;
	uint8_t msg[BALDUR_IRIS_CORE_PKT_SIZE];
	uint32_t count = 0U;
	while (count < 64U) {
		int n = queue_read_one(st, 1U, msg, sizeof(msg));
		if (n == 0) break;
		if (n < (int)(sizeof(struct hfi_hdr) + sizeof(struct hfi_pkt))) {
			st->sys_error = true;
			break;
		}
		++count;
		++st->msg_packets;
		struct hfi_hdr hdr;
		memcpy(&hdr, msg, sizeof(hdr));
		if (hdr.size > (uint32_t)n || hdr.size < sizeof(hdr) + sizeof(struct hfi_pkt)) {
			st->sys_error = true;
			break;
		}
		struct baldur_hfi_frame_info info;
		if (!frame_info(msg, &hdr, &info)) {
			st->sys_error = true;
			break;
		}
		/* Two-pass delivery inside each validated message: properties and buffers
		 * first (so PSC sees every accompanying property and buffers precede DRAIN_LAST),
		 * then commands/info packets. Message-scoped `info` is passed to all callbacks. */
		for (unsigned pass = 0U; pass < 2U; ++pass) {
			uint32_t off = (uint32_t)sizeof(hdr);
			for (uint32_t i = 0U; i < hdr.num_packets && off + sizeof(struct hfi_pkt) <= hdr.size; ++i) {
				struct hfi_pkt p;
				memcpy(&p, msg + off, sizeof(p));
				if (p.size < sizeof(p) || (p.size & 3U) != 0U || off + p.size > hdr.size) break;
				const bool first = pkt_is_first_pass(p.type, p.flags);
				if ((pass == 0U) == first) {
					const uint32_t plen = p.size - (uint32_t)sizeof(p);
					const uint8_t *payload = msg + off + sizeof(p);
					if ((p.flags & BALDUR_HFI_FW_FLAGS_SYSTEM_ERR) != 0U ||
					    (p.type > BALDUR_HFI_SYS_ERR_BEGIN && p.type < BALDUR_HFI_SYS_ERR_END)) {
						st->sys_error = true;
						st->last_error = p.type;
					} else if (hdr.session_id == 0U && p.type == BALDUR_HFI_PROP_IMAGE_VERSION && plen > 0U) {
						const uint32_t cap = (uint32_t)sizeof(st->fw_version) - 1U;
						const uint32_t copy = plen < cap ? plen : cap;
						for (uint32_t k = 0U; k < copy; ++k) {
							uint8_t c = payload[k];
							st->fw_version[k] = (c >= 0x20U && c <= 0x7EU) ? (char)c : ' ';
						}
						uint32_t end = copy;
						while (end > 0U && st->fw_version[end - 1U] == ' ') --end;
						st->fw_version[end] = '\0';
					} else if (hdr.session_id == 0U && p.type == BALDUR_HFI_CMD_INIT) {
						if ((p.flags & BALDUR_HFI_FW_FLAGS_SUCCESS) != 0U) st->init_done = true;
						else st->init_failed = true;
					} else if (st->session_cb != NULL &&
					           (hdr.session_id != 0U || p.type == BALDUR_HFI_CMD_OPEN)) {
						st->session_cb(st->session_cb_ctx, hdr.session_id, p.type, p.flags,
						               p.port, p.payload_info, payload, plen, &info);
					}
				}
				off += p.size;
			}
		}
	}
	return count;
}

static bool dbg_looks_like_error(const char *s)
{
	if (!s || !s[0]) return false;
	for (const char *p = s; *p; ++p) {
		const char c0 = p[0];
		if ((c0 == 'E' || c0 == 'e') &&
		    (p[1] == 'R' || p[1] == 'r') &&
		    (p[2] == 'R' || p[2] == 'r')) return true;
		if ((c0 == 'F' || c0 == 'f') &&
		    (p[1] == 'A' || p[1] == 'a') &&
		    ((p[2] == 'I' || p[2] == 'i') || (p[2] == 'T' || p[2] == 't'))) return true;
		if ((c0 == 'I' || c0 == 'i') &&
		    (p[1] == 'N' || p[1] == 'n') &&
		    (p[2] == 'V' || p[2] == 'v')) return true;
		if ((c0 == 'A' || c0 == 'a') &&
		    (p[1] == 'S' || p[1] == 's') &&
		    (p[2] == 'S' || p[2] == 's') &&
		    (p[3] == 'E' || p[3] == 'e')) return true;
	}
	return false;
}

uint32_t baldur_iris_hfi_drain_dbgq(struct baldur_iris_hfi_state *st)
{
	if (!st || !st->uc_va) return 0U;
	uint8_t msg[BALDUR_IRIS_CORE_PKT_SIZE];
	uint32_t count = 0U;
	while (count < 64U) {
		int n = queue_read_one(st, 2U, msg, sizeof(msg));
		if (n <= 0) break;
		++count;
		++st->dbg_packets;
		/* Mainline HFI Gen2 debug header is 16 bytes (size, debug_level, rsv[2]) + 1 byte prefix. */
		uint32_t dbg_level = 0U;
		if ((uint32_t)n >= 8U) {
			memcpy(&dbg_level, msg + 4U, sizeof(dbg_level));
		}
		const uint32_t hdr_sz = 17U;
		const uint8_t *src = ((uint32_t)n > hdr_sz) ? (msg + hdr_sz) : msg;
		const uint32_t len = ((uint32_t)n > hdr_sz) ? ((uint32_t)n - hdr_sz) : (uint32_t)n;
		char line[128];
		size_t out = 0U;
		for (uint32_t k = 0U; k < len && out + 1U < sizeof(line); ++k) {
			uint8_t c = src[k];
			if (c == 0U) break;
			if (c >= 0x20U && c <= 0x7EU) {
				line[out++] = (char)c;
			} else if (c == '\r' || c == '\n' || c == '\t') {
				if (out > 0U && line[out - 1U] != ' ') line[out++] = ' ';
			}
		}
		while (out > 0U && line[out - 1U] == ' ') --out;
		if (out > 0U) {
			line[out] = '\0';
			memcpy(st->dbg_msg, line, out + 1U);
			if (((dbg_level & 0x09U) != 0U || dbg_looks_like_error(line)) &&
			    st->dbg_err_msg[0] == '\0') {
				memcpy(st->dbg_err_msg, line, out + 1U);
			}
			if (st->dbg_cb) {
				st->dbg_cb(st->dbg_cb_ctx, dbg_level, line);
			}
		}
	}
	return count;
}

void baldur_iris_hfi_read_sfr(struct baldur_iris_hfi_state *st)
{
	if (!st || !st->uc_va) return;
	const volatile uint8_t *sfr = st->uc_va + BALDUR_IRIS_SFR_OFF + 4U;
	size_t n = 0U;
	while (n + 1U < sizeof(st->sfr_msg) && n < BALDUR_IRIS_SFR_BYTES - 4U) {
		uint8_t c = sfr[n];
		if (c == 0U) break;
		st->sfr_msg[n] = (c >= 0x20U && c <= 0x7EU) ? (char)c : ' ';
		++n;
	}
	st->sfr_msg[n] = '\0';
}
