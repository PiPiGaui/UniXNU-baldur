/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Stateful V4L2-style Iris VPU 4.0 hardware decoder media adapter for macOS 27.3
 * VideoToolbox paravirtualization (VtHost.cpp + VtParavirt.cpp).
 *
 * Bridges IrisMedia.h directly onto the verified SM8850P Iris VPU 4.0 kernel
 * runtime (BaldurIrisPhase0 + BaldurIrisHfiGen2 + BaldurIrisMmu + BaldurIrisBufVpu4x).
 * Supports H.264, HEVC (8-bit NV12 & 10-bit P010), VP9, and AV1 multi-frame
 * continuous hardware decode, PSC/DRC reconfiguration, and drain/resume.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <string.h>
#include <sys/sysctl.h>

#include "BaldurIrisBufVpu4x.h"
#include "BaldurIrisDevice.h"
#include "BaldurIrisHfiGen2.h"
#include "BaldurIrisSession.h"
#include "IrisMedia.h"

extern "C" {
volatile uint32_t iris_media_stats[14];
}

static int gAv1Quirks = 0;
SYSCTL_INT(_hw, OID_AUTO, baldur_iris_av1_quirks, CTLFLAG_RW | CTLFLAG_LOCKED,
           &gAv1Quirks, 0, "Iris AV1 quirks: b0=no_tier b1=fw_dbg b2=no_drap b3=no_dec_order");

static void onAv1DbgMsg(void *, uint32_t level, const char *msg) {
	if (msg && msg[0]) {
		IOLog("baldur-iris-av1-dbg[0x%x]: %s\n", level, msg);
	}
}

namespace {

enum : uint32_t {
	IocGFmt           = 4U,
	IocSFmt           = 5U,
	IocReqbufs        = 8U,
	IocQuerybuf       = 9U,
	IocQbuf           = 15U,
	IocStreamon       = 18U,
	IocStreamoff      = 19U,
	IocGCtrl          = 27U,
	IocSCtrl          = 28U,
	IocEnumFramesizes = 74U,
	IocSubscribeEvent = 90U,
	IocDecoderCmd     = 96U,

	TypeCaptureMplane = 9U,
	TypeOutputMplane  = 10U,
	MemoryUserPtr     = 2U,

	EventEos          = 2U,
	EventSourceChange = 5U,

	BufFlagKeyframe   = 0x00000008U,
	BufFlagError      = 0x00000040U,
	BufFlagLast       = 0x00100000U,

	CidMinBuffersForCapture = 0x00980927U,
	CidDisplayDelay         = 0x00990B8DU,
	CidDisplayDelayEnable   = 0x00990B8EU,

	DecCmdStart = 0U,
	DecCmdStop  = 1U,

	EvtError = 0U,
	EvtDqbuf = 1U,
	EvtEvent = 2U,

	FourccH264 = 0x34363248U, /* 'H264' */
	FourccHevc = 0x43564548U, /* 'HEVC' */
	FourccVp9  = 0x30395056U, /* 'VP90' */
	FourccAv1  = 0x31305641U, /* 'AV01' */
	FourccNv12 = 0x3231564EU, /* 'NV12' */
	FourccP010 = 0x30313050U, /* 'P010' */

	FrmsizeStepwise = 3U,
};

enum : int {
	Enoent = 2,
	Eio    = 5,
	Enomem = 12,
	Ebusy  = 16,
	Enodev = 19,
	Einval = 22,
	Enotty = 25,
};

struct V4l2Buffer {
	uint32_t index, type, bytesused, flags, field, pad0;
	int64_t  sec, usec;
	uint8_t  timecode[16];
	uint32_t sequence, memory;
	uint64_t m;
	uint32_t length, reserved2, request_fd, pad1;
	struct {
		uint32_t bytesused, length;
		uint64_t m;
		uint32_t data_offset, reserved[11];
	} plane;
};
static_assert(sizeof(V4l2Buffer) == 152, "v4l2_buffer + v4l2_plane ABI");

struct V4l2Format {
	uint32_t type, pad;
	uint32_t width, height, pixelformat, field, colorspace;
	struct {
		uint32_t sizeimage, bytesperline;
		uint16_t reserved[6];
	} planes[8];
	uint8_t num_planes, flags, ycbcr, quantization, xfer, reserved[7];
	uint8_t rest[8];
};
static_assert(sizeof(V4l2Format) == 208, "v4l2_format ABI");

constexpr unsigned MaxSessions = 4U;
constexpr unsigned MaxInputs   = 8U;
constexpr unsigned MaxCaptures = BALDUR_IRIS_MAX_OUT_BUFS;
constexpr unsigned RingSize    = 256U;
constexpr uint32_t MinWidth    = 96U;
constexpr uint32_t MinHeight   = 96U;
constexpr uint32_t MaxWidth    = 8192U;
constexpr uint32_t MaxHeight   = 4352U;

struct UserSlot {
	IOMemoryDescriptor *memory;
	uint32_t            iova;
	uint32_t            pageOff;
	uint32_t            length;
	uint64_t            user;
	bool                mapped;
	bool                queued;
	bool                submitted;
};

struct MediaSession {
	bool     used;
	bool     opened;
	bool     startedIn;
	bool     startedOut;
	bool     stoppedIn;
	bool     stoppedOut;
	bool     closed;
	bool     failed;
	bool     codecSet;
	bool     haveInfo;
	bool     needPscReconf;
	bool     draining;
	bool     outputPaused;
	bool     tenBit;
	bool     delayEnabled;
	uint32_t delay;
	uint32_t id;
	uint32_t hfiSid;
	enum baldur_iris_codec codec;
	uint32_t width;
	uint32_t height;
	uint32_t inSize;
	uint32_t inCount;
	uint32_t outCount;

	/* Subscribed firmware PSC/stream parameters */
	uint32_t subRes;
	uint32_t subCrop[2];
	uint32_t subBitDepth;
	uint32_t subCodedFrames;
	uint32_t subMinOut;
	uint32_t subPoc;
	uint32_t subProfile;
	uint32_t subLevel;
	uint32_t subTier;
	uint32_t subFilmGrain;
	uint32_t subSuperBlock;
	uint32_t subColorInfo;
	uint32_t fwWidth;
	uint32_t fwHeight;
	struct baldur_iris_dec_buf_plan plan;

	/* Internal & DPB kernel buffers */
	struct baldur_iris_int_list activeList;
	struct baldur_iris_int_list oldList;
	struct baldur_iris_buf_mem intBufs[BALDUR_IRIS_INT_BUF_CNT];
	struct baldur_iris_buf_mem oldIntBufs[BALDUR_IRIS_INT_BUF_CNT];
	struct baldur_iris_buf_mem dpbBufs[BALDUR_IRIS_MAX_OUT_BUFS];
	uint32_t dpbCount, activeComvCount;

	/* USERPTR queues */
	UserSlot in[MaxInputs];
	UserSlot out[MaxCaptures];
};

struct Note {
	uint32_t   kind;
	uint32_t   session;
	V4l2Buffer buffer;
	uint32_t   event;
};

MediaSession *gTable = nullptr;
Note         *gRing  = nullptr;
uint32_t      gNextId = 1U;
uint32_t      gHead   = 0U;
uint32_t      gTail   = 0U;
uint32_t      gActiveCount = 0U;
bool          gEvtThreadStarted  = false;
bool          gPumpThreadStarted = false;
int           gWaitEvent = 0;

void (*gSink)(void *, const uint8_t *, uint32_t) = nullptr;
void *gSinkContext = nullptr;

inline uint32_t alignUp(uint32_t v, uint32_t a) { return (v + a - 1U) & ~(a - 1U); }

inline uint32_t readLe32(const uint8_t *p) {
	uint32_t v = 0U;
	memcpy(&v, p, sizeof(v));
	return v;
}

bool ensureTablesLocked(IOLock *l) {
	if (gTable && gRing) return true;
	IOLockUnlock(l);
	auto *t = static_cast<MediaSession *>(IOMallocZeroData(sizeof(MediaSession) * MaxSessions));
	auto *r = static_cast<Note *>(IOMallocZeroData(sizeof(Note) * RingSize));
	IOLockLock(l);
	if (!gTable && t) { gTable = t; t = nullptr; }
	if (!gRing && r)  { gRing  = r; r = nullptr; }
	const bool ok = gTable && gRing;
	IOLockUnlock(l);
	if (t) IOFreeData(t, sizeof(MediaSession) * MaxSessions);
	if (r) IOFreeData(r, sizeof(Note) * RingSize);
	IOLockLock(l);
	return ok;
}

MediaSession *findByIdLocked(uint32_t id) {
	if (!gTable) return nullptr;
	for (unsigned i = 0U; i < MaxSessions; ++i) {
		if (gTable[i].used && gTable[i].id == id) return &gTable[i];
	}
	return nullptr;
}

MediaSession *findByHfiSidLocked(uint32_t sid) {
	if (!gTable || sid == 0U) return nullptr;
	for (unsigned i = 0U; i < MaxSessions; ++i) {
		if (gTable[i].used && gTable[i].hfiSid == sid) return &gTable[i];
	}
	return nullptr;
}

void pushNoteLocked(IOLock *l, const Note &n) {
	if (!gRing) return;
	if (gHead - gTail >= RingSize) {
		MediaSession *m = findByIdLocked(n.session);
		if (m) m->failed = true;
		iris_media_stats[6] = iris_media_stats[6] + 1U;
		return;
	}
	gRing[gHead++ % RingSize] = n;
	IOLockWakeup(l, &gRing, true);
}

void pushEventLocked(IOLock *l, MediaSession *m, uint32_t kind, uint32_t event) {
	Note n = {};
	n.kind    = kind;
	n.session = m->id;
	n.event   = event;
	pushNoteLocked(l, n);
}

void pushBufferLocked(IOLock *l, MediaSession *m, uint32_t type, uint32_t index,
                      const UserSlot &slot, uint32_t bytesused, uint32_t dataOffset,
                      uint32_t flags, uint64_t timestamp) {
	Note n = {};
	n.kind    = EvtDqbuf;
	n.session = m->id;
	V4l2Buffer &b = n.buffer;
	b.index             = index;
	b.type              = type;
	b.flags             = flags;
	b.memory            = MemoryUserPtr;
	b.length            = 1U;
	b.sec               = static_cast<int64_t>(timestamp);
	b.plane.bytesused   = bytesused;
	b.plane.length      = slot.length;
	b.plane.m           = slot.user;
	b.plane.data_offset = dataOffset;
	pushNoteLocked(l, n);
}

void unmapSlotLocked(UserSlot &s) {
	if (s.mapped) {
		if (s.iova != 0U) {
			(void)baldur_iris_dev_unmap_iova(s.iova);
		}
		if (s.memory) {
			s.memory->release();
		}
	}
	memset(&s, 0, sizeof(s));
}

void unmapQueueLocked(MediaSession *m, bool input) {
	UserSlot *slots = input ? m->in : m->out;
	const unsigned count = input ? MaxInputs : MaxCaptures;
	for (unsigned i = 0U; i < count; ++i) unmapSlotLocked(slots[i]);
}

bool queueInternalBufLocked(struct baldur_iris_hfi_state *hfi,
                            uint32_t sid, uint32_t hfiType, uint32_t port,
                            const struct baldur_iris_buf_mem *mem, bool release) {
	if (!mem || !mem->iova || !mem->size) return true;
	struct baldur_iris_hfi_buffer b;
	memset(&b, 0, sizeof(b));
	b.type         = hfiType;
	b.index        = 0U;
	b.base_address = static_cast<uint64_t>(mem->iova);
	b.buffer_size  = mem->size;
	return baldur_iris_hfi_enqueue_buffer(hfi, sid, port, &b, release);
}

bool queueIntListLocked(struct baldur_iris_hfi_state *hfi,
                        MediaSession *m,
                        const struct baldur_iris_int_list &list,
                        const struct baldur_iris_buf_mem *mem,
                        uint32_t comvCount,
                        uint32_t keepMask) {
	for (uint32_t i = 0U; i < list.count; ++i) {
		const auto &d = list.d[i];
		if (keepMask & (1U << i)) continue;
		if (!mem[i].iova || !mem[i].size) return false;
		if (d.type == BALDUR_HFI_BUF_COMV) {
			if (!comvCount ||
			    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM,
			        BALDUR_HFI_PROP_COMV_BUF_COUNT, BALDUR_HFI_PAYLOAD_U32, comvCount)) {
				return false;
			}
		}
		if (!queueInternalBufLocked(hfi, m->hfiSid, d.type, d.port, &mem[i], false)) {
			return false;
		}
	}
	return true;
}

void sendReleaseKernelBufsLocked(MediaSession *m) {
	struct baldur_iris_hfi_state *hfi = baldur_iris_dev_hfi();
	if (!hfi || !m->opened) return;
	for (uint32_t i = 0U; i < m->dpbCount; ++i) {
		if (!m->dpbBufs[i].iova) continue;
		struct baldur_iris_hfi_buffer db;
		memset(&db, 0, sizeof(db));
		db.type         = BALDUR_HFI_BUF_DPB;
		db.index        = i;
		db.base_address = static_cast<uint64_t>(m->dpbBufs[i].iova);
		db.buffer_size  = m->dpbBufs[i].size;
		(void)baldur_iris_hfi_enqueue_buffer(hfi, m->hfiSid, BALDUR_HFI_PORT_RAW, &db, true);
	}
	for (uint32_t i = 0U; i < m->activeList.count; ++i) {
		(void)queueInternalBufLocked(hfi, m->hfiSid, m->activeList.d[i].type,
		                             m->activeList.d[i].port, &m->intBufs[i], true);
	}
}

void freeKernelBufsLocked(MediaSession *m) {
	for (uint32_t i = 0U; i < m->dpbCount; ++i) {
		if (m->dpbBufs[i].handle || m->dpbBufs[i].iova) baldur_iris_dev_free_buf(&m->dpbBufs[i]);
	}
	m->dpbCount = 0U;
	for (uint32_t i = 0U; i < BALDUR_IRIS_INT_BUF_CNT; ++i) {
		if (m->intBufs[i].handle || m->intBufs[i].iova) baldur_iris_dev_free_buf(&m->intBufs[i]);
		if (m->oldIntBufs[i].handle || m->oldIntBufs[i].iova) baldur_iris_dev_free_buf(&m->oldIntBufs[i]);
	}
	m->activeList.count = 0U;
	m->oldList.count = 0U;
}

void onHfiPacketLocked(void *, uint32_t sid, uint32_t type, uint32_t flags,
                       uint32_t port, uint32_t, const uint8_t *payload, uint32_t payloadBytes,
                       const struct baldur_hfi_frame_info *info) {
	IOLock *l = baldur_iris_dev_lock();
	MediaSession *m = findByHfiSidLocked(sid);
	if (!m) return;

	if (type == BALDUR_HFI_CMD_OPEN) {
		if ((flags & BALDUR_HFI_FW_FLAGS_SUCCESS) != 0U) {
			m->opened = true;
		} else {
			m->failed = true;
			iris_media_stats[4] = iris_media_stats[4] + 1U;
			iris_media_stats[5] = type;
		}
		IOLockWakeup(l, &gWaitEvent, false);
		return;
	}

	if ((flags & BALDUR_HFI_FW_FLAGS_SESSION_ERR) != 0U ||
	    (type > BALDUR_HFI_SESS_ERR_BEGIN && type < BALDUR_HFI_SESS_ERR_END)) {
		/* VPU 4.0 quirk: ignore stale error bit on input bitstream releases (never internal buffers). */
		if (type == BALDUR_HFI_CMD_BUFFER && port == BALDUR_HFI_PORT_BITSTREAM &&
		    payload && payloadBytes >= sizeof(struct baldur_iris_hfi_buffer)) {
			struct baldur_iris_hfi_buffer b;
			memcpy(&b, payload, sizeof(b));
			if (b.type == BALDUR_HFI_BUF_BITSTREAM) {
				if (b.index < m->inCount) {
					UserSlot &slot = m->in[b.index];
					slot.queued = false;
					slot.submitted = false;
					pushBufferLocked(l, m, TypeOutputMplane, b.index, slot, 0U, 0U, 0U, b.timestamp);
				}
				return;
			}
		}
		m->failed = true;
		iris_media_stats[4] = iris_media_stats[4] + 1U;
		iris_media_stats[5] = type;
		IOLog("baldur-iris: sess=%u err type=0x%x flags=0x%x port=%u\n", sid, type, flags, port);
		pushEventLocked(l, m, EvtError, 0U);
		IOLockWakeup(l, &gWaitEvent, false);
		return;
	}

	if (type > BALDUR_HFI_PROP_BEGIN && type < BALDUR_HFI_PROP_END &&
	    (flags & BALDUR_HFI_FW_FLAGS_INFO) != 0U) {
		return;
	}

	switch (type) {
	case BALDUR_HFI_CMD_START:
		if (port == BALDUR_HFI_PORT_BITSTREAM) m->startedIn = true;
		else if (port == BALDUR_HFI_PORT_RAW) m->startedOut = true;
		IOLockWakeup(l, &gWaitEvent, false);
		break;
	case BALDUR_HFI_CMD_STOP:
		if (port == BALDUR_HFI_PORT_BITSTREAM) m->stoppedIn = true;
		else if (port == BALDUR_HFI_PORT_RAW) m->stoppedOut = true;
		IOLockWakeup(l, &gWaitEvent, false);
		break;
	case BALDUR_HFI_CMD_CLOSE:
		m->closed = true;
		IOLockWakeup(l, &gWaitEvent, false);
		break;
	case BALDUR_HFI_PROP_BITSTREAM_RES:
		if (payload && payloadBytes >= 4U) {
			const uint32_t packed = readLe32(payload);
			const uint32_t w = (packed >> 16) & 0xFFFFU;
			const uint32_t h = packed & 0xFFFFU;
			if (w >= 64U && h >= 64U) {
				m->subRes   = packed;
				m->fwWidth  = w;
				m->fwHeight = h;
			}
		}
		break;
	case BALDUR_HFI_PROP_CROP_OFFSETS:
		if (payload && payloadBytes >= 8U) {
			m->subCrop[0] = readLe32(payload);
			m->subCrop[1] = readLe32(payload + 4U);
		}
		break;
	case BALDUR_HFI_PROP_BIT_DEPTH:
		if (payload && payloadBytes >= 4U) m->subBitDepth = readLe32(payload);
		break;
	case BALDUR_HFI_PROP_CODED_FRAMES:
		if (payload && payloadBytes >= 4U) m->subCodedFrames = readLe32(payload);
		break;
	case BALDUR_HFI_PROP_BUF_FW_MIN_OUT:
		if (payload && payloadBytes >= 4U) {
			const uint32_t cnt = readLe32(payload);
			if (!cnt || cnt > MaxCaptures) {
				m->failed = true;
				pushEventLocked(l, m, EvtError, 0U);
				return;
			}
			m->subMinOut = cnt;
		}
		break;
	case BALDUR_HFI_PROP_PIC_ORDER_CNT:
		if (payload && payloadBytes >= 4U) m->subPoc = readLe32(payload);
		break;
	case BALDUR_HFI_PROP_PROFILE:
		if (payload && payloadBytes >= 4U) m->subProfile = readLe32(payload);
		break;
	case BALDUR_HFI_PROP_LEVEL:
		if (payload && payloadBytes >= 4U) m->subLevel = readLe32(payload);
		break;
	case BALDUR_HFI_PROP_TIER:
		if (payload && payloadBytes >= 4U) m->subTier = readLe32(payload);
		break;
	case BALDUR_HFI_PROP_AV1_FILM_GRAIN:
		if (payload && payloadBytes >= 4U) m->subFilmGrain = readLe32(payload);
		break;
	case BALDUR_HFI_PROP_AV1_SUPER_BLOCK:
		if (payload && payloadBytes >= 4U) m->subSuperBlock = readLe32(payload);
		break;
	case BALDUR_HFI_PROP_SIGNAL_COLOR:
		if (payload && payloadBytes >= 4U) m->subColorInfo = readLe32(payload);
		break;
	case BALDUR_HFI_CMD_SETTINGS_CHANGE:
	case BALDUR_HFI_INFO_PSC_LAST:
		if (port == BALDUR_HFI_PORT_BITSTREAM || type == BALDUR_HFI_INFO_PSC_LAST) {
			const uint32_t bd = m->subBitDepth & 0xFFFFU;
			const bool ten = (m->subBitDepth == 0x000A000AU) || (bd == 10U);
			const bool eight = (m->subBitDepth == 0x00080008U) || (bd == 8U) || (m->subBitDepth == 0U);
			const bool progressive = (m->subCodedFrames == 0U) || ((m->subCodedFrames & 1U) != 0U);
			iris_media_stats[2] = iris_media_stats[2] + 1U;
			iris_media_stats[7] = m->subBitDepth;
			iris_media_stats[8] = (m->fwWidth << 16) | (m->fwHeight & 0xFFFFU);
			if ((!eight && !ten) || !progressive) {
				iris_media_stats[3] = iris_media_stats[3] + 1U;
				m->failed = true;
				pushEventLocked(l, m, EvtError, 0U);
				break;
			}
			const uint32_t minOut = m->subMinOut ? m->subMinOut : 4U;
			struct baldur_iris_dec_buf_plan next = {};
			if (!baldur_iris_vpu4x_plan_decode_ex(m->codec, m->fwWidth, m->fwHeight, minOut, ten, &next)) {
				iris_media_stats[3] = iris_media_stats[3] + 1U;
				m->failed = true;
				pushEventLocked(l, m, EvtError, 0U);
				break;
			}
			m->plan          = next;
			m->tenBit        = ten;
			m->haveInfo      = true;
			m->needPscReconf = true;
			pushEventLocked(l, m, EvtEvent, EventSourceChange);
		}
		break;
	case BALDUR_HFI_INFO_DRAIN_LAST:
		if (m->draining) {
			m->draining     = false;
			m->outputPaused = true;
			pushEventLocked(l, m, EvtEvent, EventEos);
		}
		break;
	case BALDUR_HFI_CMD_BUFFER:
		if (payload && payloadBytes >= sizeof(struct baldur_iris_hfi_buffer)) {
			struct baldur_iris_hfi_buffer b;
			memcpy(&b, payload, sizeof(b));
			if (b.type == BALDUR_HFI_BUF_BITSTREAM) {
				if (b.index < m->inCount) {
					UserSlot &slot = m->in[b.index];
					slot.queued    = false;
					slot.submitted = false;
					pushBufferLocked(l, m, TypeOutputMplane, b.index, slot, 0U, 0U, 0U, b.timestamp);
				}
			} else if (b.type == BALDUR_HFI_BUF_RAW) {
				if (b.index < m->outCount) {
					UserSlot &slot = m->out[b.index];
					slot.queued    = false;
					slot.submitted = false;
					const bool bad = info && (info->corrupt || info->overflow);
					const bool hidden = info && ((info->picture & BALDUR_HFI_PICTURE_NOSHOW) != 0U) && !bad;
					const bool isLast = (b.flags & BALDUR_HFI_BUF_FW_FLAG_LAST) != 0U;
					uint32_t bf = 0U;
					if (bad) bf |= BufFlagError;
					if (isLast) bf |= BufFlagLast;
					uint32_t used   = hidden ? 0U : b.data_size;
					uint32_t offset = hidden ? 0U : b.data_offset;
					if (offset > slot.length || used > slot.length - offset) {
						bf |= BufFlagError;
						used = 0U;
						offset = 0U;
					}
					if (used > 0U && !(bf & BufFlagError)) {
						if (slot.memory) baldur_iris_dev_sync_desc(slot.memory, slot.length);
						iris_media_stats[11] = iris_media_stats[11] + 1U;
					}
					bool emitEos = false;
					if (isLast && m->draining) {
						m->draining     = false;
						m->outputPaused = true;
						emitEos         = true;
					}
					pushBufferLocked(l, m, TypeCaptureMplane, b.index, slot,
					                 used, offset, bf, b.timestamp);
					if (emitEos) pushEventLocked(l, m, EvtEvent, EventEos);
				}
			} else if (b.type != BALDUR_HFI_BUF_DPB &&
			           (b.flags & BALDUR_HFI_BUF_FW_FLAG_RELEASE_DONE) != 0U) {
				for (uint32_t i = 0U; i < m->oldList.count; ++i) {
					if (m->oldList.d[i].type == b.type &&
					    m->oldIntBufs[i].iova != 0U &&
					    m->oldIntBufs[i].iova == static_cast<uint32_t>(b.base_address)) {
						baldur_iris_dev_free_buf(&m->oldIntBufs[i]);
						break;
					}
				}
			}
		}
		break;
	default:
		break;
	}
}

bool waitFlagLocked(IOLock *l, const MediaSession *m, const bool *flag, uint32_t timeoutMs) {
	baldur_iris_dev_kick();
	uint64_t deadline = 0ULL;
	clock_interval_to_deadline(timeoutMs, NSEC_PER_MSEC, &deadline);
	for (;;) {
		baldur_iris_dev_drain_queues();
		struct baldur_iris_hfi_state *hfi = baldur_iris_dev_hfi();
		if (!hfi || hfi->sys_error || m->failed) return false;
		if (flag && *flag) return true;
		uint64_t now = mach_absolute_time();
		if (now >= deadline) return flag ? *flag : true;
		uint64_t step = 0ULL;
		clock_interval_to_deadline(4U, NSEC_PER_MSEC, &step);
		if (step > deadline) step = deadline;
		(void)IOLockSleepDeadline(l, &gWaitEvent, step, THREAD_UNINT);
	}
}

void pumpThread(void *, wait_result_t) {
	thread_set_thread_name(current_thread(), "baldur-iris-pump");
	for (;;) {
		IOLock *l = baldur_iris_dev_lock();
		if (!l || !baldur_iris_dev_ready()) {
			IOSleep(50);
			continue;
		}
		IOLockLock(l);
		while (gActiveCount == 0U && baldur_iris_dev_ready()) {
			IOLockSleep(l, &gActiveCount, THREAD_UNINT);
		}
		const uint32_t active = gActiveCount;
		if (active > 0U && baldur_iris_dev_ready()) {
			baldur_iris_dev_drain_queues();
		}
		IOLockUnlock(l);
		if (active > 0U) {
			(void)baldur_iris_dev_wait_irq(4U);
		}
	}
}

void eventThread(void *, wait_result_t) {
	thread_set_thread_name(current_thread(), "baldur-iris-evt");
	IOLock *l = baldur_iris_dev_lock();
	if (!l) { thread_terminate(current_thread()); return; }
	IOLockLock(l);
	for (;;) {
		while (gHead == gTail || !gRing) {
			IOLockSleep(l, &gRing, THREAD_UNINT);
		}
		const Note n = gRing[gTail++ % RingSize];
		void (*sink)(void *, const uint8_t *, uint32_t) = gSink;
		void *ctx = gSinkContext;
		IOLockUnlock(l);
		if (sink) {
			uint8_t bytes[8U + sizeof(V4l2Buffer)];
			memcpy(bytes, &n.kind, 4U);
			memcpy(bytes + 4U, &n.session, 4U);
			uint32_t size = 8U;
			if (n.kind == EvtDqbuf) {
				memcpy(bytes + 8U, &n.buffer, sizeof(n.buffer));
				size += static_cast<uint32_t>(sizeof(n.buffer));
			} else if (n.kind == EvtEvent) {
				memcpy(bytes + 8U, &n.event, 4U);
				size += 4U;
			}
			sink(ctx, bytes, size);
		}
		IOLockLock(l);
	}
}

void ensureThreadsLocked() {
	if (!gEvtThreadStarted) {
		thread_t t = THREAD_NULL;
		if (kernel_thread_start(eventThread, nullptr, &t) == KERN_SUCCESS) {
			gEvtThreadStarted = true;
			thread_deallocate(t);
		}
	}
	if (!gPumpThreadStarted) {
		thread_t t = THREAD_NULL;
		if (kernel_thread_start(pumpThread, nullptr, &t) == KERN_SUCCESS) {
			gPumpThreadStarted = true;
			thread_deallocate(t);
		}
	}
}

void closeHfiSessionLocked(IOLock *l, MediaSession *m) {
	struct baldur_iris_hfi_state *hfi = baldur_iris_dev_hfi();
	if (m->opened && hfi && !hfi->sys_error) {
		if (m->startedOut && !m->stoppedOut) {
			if (baldur_iris_hfi_enqueue_session_cmd(hfi, m->hfiSid, BALDUR_HFI_PORT_RAW, BALDUR_HFI_CMD_STOP)) {
				(void)waitFlagLocked(l, m, &m->stoppedOut, 250U);
			}
			m->startedOut = false;
		}
		if (m->startedIn && !m->stoppedIn) {
			if (baldur_iris_hfi_enqueue_session_cmd(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM, BALDUR_HFI_CMD_STOP)) {
				(void)waitFlagLocked(l, m, &m->stoppedIn, 250U);
			}
			m->startedIn = false;
		}
		/* Enqueue RELEASE for DPB/internal buffers, then wait for CMD_CLOSE BEFORE
		 * unmapping/freeing any SMMU pages (matches BaldurIrisSession.c Stage 8). */
		sendReleaseKernelBufsLocked(m);
		if (!m->closed &&
		    baldur_iris_hfi_enqueue_session_cmd(hfi, m->hfiSid, BALDUR_HFI_PORT_NONE, BALDUR_HFI_CMD_CLOSE)) {
			(void)waitFlagLocked(l, m, &m->closed, 400U);
		}
		m->opened = false;
		freeKernelBufsLocked(m);
	} else {
		freeKernelBufsLocked(m);
		m->opened = false;
	}
	if (m->codec == BALDUR_IRIS_CODEC_AV1 && hfi && ((gAv1Quirks & 2) != 0)) {
		baldur_iris_hfi_set_dbg_cb(hfi, nullptr, nullptr);
	}
	m->hfiSid = 0U;
}

int ioctlSetFormatLocked(IOLock *l, MediaSession *m, V4l2Format *f) {
	if (f->type != TypeOutputMplane) return Einval;
	if (m->startedIn || m->opened) return Ebusy;
	if (f->pixelformat == FourccH264)      m->codec = BALDUR_IRIS_CODEC_H264;
	else if (f->pixelformat == FourccHevc) m->codec = BALDUR_IRIS_CODEC_HEVC;
	else if (f->pixelformat == FourccVp9)  m->codec = BALDUR_IRIS_CODEC_VP9;
	else if (f->pixelformat == FourccAv1)  m->codec = BALDUR_IRIS_CODEC_AV1;
	else return Einval;
	if (f->width < MinWidth || f->height < MinHeight || f->width > MaxWidth || f->height > MaxHeight) return Einval;

	struct baldur_iris_hfi_state *hfi = baldur_iris_dev_hfi();
	if (!hfi || !baldur_iris_dev_ready()) return Enodev;
	baldur_iris_hfi_set_session_cb(hfi, onHfiPacketLocked, nullptr);

	const bool vpx = (m->codec == BALDUR_IRIS_CODEC_VP9 || m->codec == BALDUR_IRIS_CODEC_AV1);
	const uint32_t hintDepth = vpx ? (f->planes[0].reserved[1] ? f->planes[0].reserved[1] : 8U) : 8U;
	const uint32_t hintProfile = vpx ? f->planes[0].reserved[0] : 0U;
	if (vpx && hintDepth != 8U && hintDepth != 10U) return Einval;
	if (m->codec == BALDUR_IRIS_CODEC_VP9 &&
	    !((hintProfile == 0U && hintDepth == 8U) || (hintProfile == 2U && hintDepth == 10U))) {
		return Einval;
	}
	if (m->codec == BALDUR_IRIS_CODEC_AV1 && hintProfile != 0U) return Einval;

	const uint32_t codecAlign = (m->codec == BALDUR_IRIS_CODEC_H264) ? 16U : 32U;
	const uint32_t codedW     = alignUp(f->width, codecAlign);
	const uint32_t codedH     = alignUp(f->height, codecAlign);
	const uint32_t initialMinOut = (m->codec == BALDUR_IRIS_CODEC_AV1) ? 11U : 4U;
	if (!baldur_iris_vpu4x_plan_decode_ex(m->codec, codedW, codedH, initialMinOut, hintDepth == 10U, &m->plan)) return Einval;
	m->codecSet = true;
	m->width    = codedW;
	m->height   = codedH;
	m->fwWidth  = codedW;
	m->fwHeight = codedH;
	m->inSize   = m->plan.bitstream_bytes;
	if (m->inSize < 2U * 1024U * 1024U) m->inSize = 2U * 1024U * 1024U;
	m->inSize   = alignUp(m->inSize, 4096U);

	m->subRes         = (codedW << 16) | (codedH & 0xFFFFU);
	m->subCrop[0]     = 0U;
	m->subCrop[1]     = ((codedW - f->width) << 16) | ((codedH - f->height) & 0xFFFFU);
	m->subBitDepth    = (hintDepth == 10U) ? 0x000A000AU : 0x00080008U;
	m->subCodedFrames = 1U;
	m->subMinOut      = m->plan.min_output_count;
	m->subPoc         = 0U;
	m->subFilmGrain   = 0U;
	m->subSuperBlock  = 0U;
	if (m->codec == BALDUR_IRIS_CODEC_H264) {
		m->subProfile = 4U;
		m->subLevel   = 18U;
		m->subTier    = 0U;
	} else if (m->codec == BALDUR_IRIS_CODEC_HEVC) {
		m->subProfile = 0U;
		m->subLevel   = 11U;
		m->subTier    = 1U;
	} else if (m->codec == BALDUR_IRIS_CODEC_VP9) {
		m->subProfile = hintProfile;
		m->subLevel   = 11U;
		m->subTier    = 0U;
	} else {
		m->subProfile = 0U;
		m->subLevel   = 17U;
		m->subTier    = 0U;
	}
	m->subColorInfo   = (5U << 26);

	const int av1Quirks = (m->codec == BALDUR_IRIS_CODEC_AV1) ? gAv1Quirks : 0;
	if (av1Quirks & 2) {
		baldur_iris_hfi_set_dbg_cb(hfi, onAv1DbgMsg, nullptr);
	}
	m->hfiSid = baldur_iris_dev_next_session_id();
	if (!baldur_iris_hfi_enqueue_session_open(hfi, m->hfiSid, static_cast<uint32_t>(m->codec)) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_PROP_DEC_DEFAULT_HDR, BALDUR_HFI_PAYLOAD_U32, 0U) ||
	    !waitFlagLocked(l, m, &m->opened, 500U)) {
		closeHfiSessionLocked(l, m);
		m->codecSet = false;
		return Eio;
	}

	const uint32_t stageVal = (static_cast<uint64_t>(m->width) * m->height < 1280ULL * 720ULL) ? 1U : 2U;
	bool cfgOk =
	    baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_PROP_BITSTREAM_RES, BALDUR_HFI_PAYLOAD_U32, m->subRes) &&
	    baldur_iris_hfi_enqueue_session_prop_u64_pair(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_PROP_CROP_OFFSETS, BALDUR_HFI_PAYLOAD_64_PACKED, m->subCrop[0], m->subCrop[1]) &&
	    baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_PROP_BIT_DEPTH, BALDUR_HFI_PAYLOAD_U32, m->subBitDepth) &&
	    baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_PROP_BUF_FW_MIN_OUT, BALDUR_HFI_PAYLOAD_U32, m->subMinOut) &&
	    baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_PROP_PROFILE, BALDUR_HFI_PAYLOAD_U32_ENUM, m->subProfile) &&
	    baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM,
	        BALDUR_HFI_PROP_LEVEL, BALDUR_HFI_PAYLOAD_U32_ENUM, m->subLevel);
	if (cfgOk && m->codec == BALDUR_IRIS_CODEC_H264) {
		cfgOk = baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM,
		            BALDUR_HFI_PROP_CODED_FRAMES, BALDUR_HFI_PAYLOAD_U32, m->subCodedFrames) &&
		        baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM,
		            BALDUR_HFI_PROP_PIC_ORDER_CNT, BALDUR_HFI_PAYLOAD_U32, m->subPoc);
	}
	if (cfgOk && (m->codec == BALDUR_IRIS_CODEC_HEVC ||
	              (m->codec == BALDUR_IRIS_CODEC_AV1 && !(av1Quirks & 1)))) {
		cfgOk = baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM,
		            BALDUR_HFI_PROP_TIER, BALDUR_HFI_PAYLOAD_U32_ENUM, m->subTier);
	}
	if (cfgOk && m->codec == BALDUR_IRIS_CODEC_AV1) {
		cfgOk = baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM,
		            BALDUR_HFI_PROP_AV1_FILM_GRAIN, BALDUR_HFI_PAYLOAD_U32_ENUM, m->subFilmGrain) &&
		        baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM,
		            BALDUR_HFI_PROP_AV1_SUPER_BLOCK, BALDUR_HFI_PAYLOAD_U32_ENUM, m->subSuperBlock) &&
		        ((av1Quirks & 4) || baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM,
		            BALDUR_HFI_PROP_AV1_DRAP_CONFIG, BALDUR_HFI_PAYLOAD_U32, 0U));
	}
	if (cfgOk && m->codec != BALDUR_IRIS_CODEC_VP9) {
		cfgOk = baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM,
		            BALDUR_HFI_PROP_SIGNAL_COLOR, BALDUR_HFI_PAYLOAD_32_PACKED, m->subColorInfo);
	}
	if (cfgOk) {
		cfgOk = baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM,
		            BALDUR_HFI_PROP_BUF_HOST_MAX_CNT, BALDUR_HFI_PAYLOAD_U32, 64U) &&
		        baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_NONE,
		            BALDUR_HFI_PROP_STAGE, BALDUR_HFI_PAYLOAD_U32, stageVal) &&
		        baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_NONE,
		            BALDUR_HFI_PROP_PIPE, BALDUR_HFI_PAYLOAD_U32, BALDUR_IRIS_VPU4X_NUM_VPP_PIPE) &&
		        baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM,
		            BALDUR_HFI_PROP_DEC_RAP_START, BALDUR_HFI_PAYLOAD_U32, 1U);
	}
	if (!cfgOk) {
		closeHfiSessionLocked(l, m);
		m->codecSet = false;
		return Eio;
	}
	baldur_iris_dev_kick();

	f->num_planes             = 1U;
	f->planes[0].sizeimage    = m->inSize;
	f->planes[0].bytesperline = 0U;
	return 0;
}

int ioctlGetFormatLocked(MediaSession *m, V4l2Format *f) {
	const uint32_t type = f->type;
	memset(f, 0, sizeof(*f));
	f->type       = type;
	f->num_planes = 1U;
	if (type == TypeOutputMplane) {
		if (!m->codecSet) return Einval;
		f->width  = m->width;
		f->height = m->height;
		f->pixelformat = (m->codec == BALDUR_IRIS_CODEC_H264) ? FourccH264 :
		                 (m->codec == BALDUR_IRIS_CODEC_HEVC) ? FourccHevc :
		                 (m->codec == BALDUR_IRIS_CODEC_VP9)  ? FourccVp9 : FourccAv1;
		f->planes[0].sizeimage = m->inSize;
		return 0;
	}
	if (type != TypeCaptureMplane || !m->haveInfo) return Einval;
	f->width                  = alignUp(m->fwWidth, BALDUR_IRIS_NV12_STRIDE_ALIGN);
	f->height                 = m->plan.raw.y_scanlines;
	f->pixelformat            = m->tenBit ? FourccP010 : FourccNv12;
	f->planes[0].bytesperline = m->plan.raw.y_stride;
	f->planes[0].sizeimage    = m->plan.raw.total_bytes;
	return 0;
}

int ioctlReqbufsLocked(MediaSession *m, uint32_t *req) {
	const bool input = (req[1] == TypeOutputMplane);
	if (!input && req[1] != TypeCaptureMplane) return Einval;
	if (req[2] != MemoryUserPtr) return Einval;
	if (input ? m->startedIn : m->startedOut) return Ebusy;
	unmapQueueLocked(m, input);
	uint32_t count = req[0];
	if (input) {
		if (count > MaxInputs) count = MaxInputs;
		m->inCount = count;
	} else {
		if (count != 0U && !m->haveInfo) return Einval;
		const uint32_t minOut = m->plan.min_output_count ? m->plan.min_output_count : 4U;
		if (count != 0U && count < minOut) count = minOut;
		if (count > MaxCaptures) count = MaxCaptures;
		m->outCount = count;
	}
	req[0] = count;
	return 0;
}

int ioctlQuerybufLocked(MediaSession *m, V4l2Buffer *b) {
	const bool input = (b->type == TypeOutputMplane);
	if (!input && b->type != TypeCaptureMplane) return Einval;
	if (b->index >= (input ? m->inCount : m->outCount)) return Einval;
	b->memory       = MemoryUserPtr;
	b->length       = 1U;
	b->plane.length = input ? m->inSize : m->plan.raw.total_bytes;
	return 0;
}

bool queueOutputSlotToHfiLocked(struct baldur_iris_hfi_state *hfi, MediaSession *m, uint32_t idx) {
	UserSlot &slot = m->out[idx];
	if (!slot.mapped || !slot.queued || slot.submitted) return true;
	struct baldur_iris_hfi_buffer ob;
	memset(&ob, 0, sizeof(ob));
	ob.type         = BALDUR_HFI_BUF_RAW;
	ob.index        = idx;
	ob.base_address = static_cast<uint64_t>(slot.iova) + slot.pageOff;
	ob.buffer_size  = slot.length;
	if (!baldur_iris_hfi_enqueue_buffer(hfi, m->hfiSid, BALDUR_HFI_PORT_RAW, &ob, false)) return false;
	slot.submitted = true;
	iris_media_stats[10] = iris_media_stats[10] + 1U;
	return true;
}

int ioctlStreamOnLocked(IOLock *l, MediaSession *m, uint32_t type) {
	struct baldur_iris_hfi_state *hfi = baldur_iris_dev_hfi();
	if (!hfi || !m->opened) return Einval;

	static const uint32_t kPscH264[] = {
		BALDUR_HFI_PROP_BITSTREAM_RES, BALDUR_HFI_PROP_CROP_OFFSETS, BALDUR_HFI_PROP_BIT_DEPTH,
		BALDUR_HFI_PROP_CODED_FRAMES, BALDUR_HFI_PROP_BUF_FW_MIN_OUT, BALDUR_HFI_PROP_PIC_ORDER_CNT,
		BALDUR_HFI_PROP_PROFILE, BALDUR_HFI_PROP_LEVEL, BALDUR_HFI_PROP_SIGNAL_COLOR,
	};
	static const uint32_t kPscHevc[] = {
		BALDUR_HFI_PROP_BITSTREAM_RES, BALDUR_HFI_PROP_CROP_OFFSETS, BALDUR_HFI_PROP_BIT_DEPTH,
		BALDUR_HFI_PROP_BUF_FW_MIN_OUT, BALDUR_HFI_PROP_PROFILE, BALDUR_HFI_PROP_LEVEL,
		BALDUR_HFI_PROP_TIER, BALDUR_HFI_PROP_SIGNAL_COLOR,
	};
	static const uint32_t kPscVp9[] = {
		BALDUR_HFI_PROP_BITSTREAM_RES, BALDUR_HFI_PROP_CROP_OFFSETS, BALDUR_HFI_PROP_BIT_DEPTH,
		BALDUR_HFI_PROP_BUF_FW_MIN_OUT, BALDUR_HFI_PROP_PROFILE, BALDUR_HFI_PROP_LEVEL,
	};
	static const uint32_t kPscAv1[] = {
		BALDUR_HFI_PROP_BITSTREAM_RES, BALDUR_HFI_PROP_CROP_OFFSETS, BALDUR_HFI_PROP_BIT_DEPTH,
		BALDUR_HFI_PROP_BUF_FW_MIN_OUT, BALDUR_HFI_PROP_PROFILE, BALDUR_HFI_PROP_LEVEL,
		BALDUR_HFI_PROP_TIER, BALDUR_HFI_PROP_AV1_FILM_GRAIN, BALDUR_HFI_PROP_AV1_SUPER_BLOCK,
		BALDUR_HFI_PROP_SIGNAL_COLOR,
	};
	static const uint32_t kPscAv1NoTier[] = {
		BALDUR_HFI_PROP_BITSTREAM_RES, BALDUR_HFI_PROP_CROP_OFFSETS, BALDUR_HFI_PROP_BIT_DEPTH,
		BALDUR_HFI_PROP_BUF_FW_MIN_OUT, BALDUR_HFI_PROP_PROFILE, BALDUR_HFI_PROP_LEVEL,
		BALDUR_HFI_PROP_AV1_FILM_GRAIN, BALDUR_HFI_PROP_AV1_SUPER_BLOCK,
		BALDUR_HFI_PROP_SIGNAL_COLOR,
	};
	const int av1Quirks = (m->codec == BALDUR_IRIS_CODEC_AV1) ? gAv1Quirks : 0;
	const uint32_t *pscList = kPscH264;
	uint32_t pscCnt = static_cast<uint32_t>(sizeof(kPscH264) / sizeof(kPscH264[0]));
	if (m->codec == BALDUR_IRIS_CODEC_HEVC) {
		pscList = kPscHevc;
		pscCnt = static_cast<uint32_t>(sizeof(kPscHevc) / sizeof(kPscHevc[0]));
	} else if (m->codec == BALDUR_IRIS_CODEC_VP9) {
		pscList = kPscVp9;
		pscCnt = static_cast<uint32_t>(sizeof(kPscVp9) / sizeof(kPscVp9[0]));
	} else if (m->codec == BALDUR_IRIS_CODEC_AV1) {
		if (av1Quirks & 1) {
			pscList = kPscAv1NoTier;
			pscCnt = static_cast<uint32_t>(sizeof(kPscAv1NoTier) / sizeof(kPscAv1NoTier[0]));
		} else {
			pscList = kPscAv1;
			pscCnt = static_cast<uint32_t>(sizeof(kPscAv1) / sizeof(kPscAv1[0]));
		}
	}
	static const uint32_t kInSubProps[]  = { BALDUR_HFI_PROP_NO_OUTPUT };
	static const uint32_t kOutSubProps[] = { BALDUR_HFI_PROP_PICTURE_TYPE, BALDUR_HFI_PROP_CABAC_SESSION };

	if (type == TypeOutputMplane) {
		if (m->startedIn) return 0;
		struct baldur_iris_int_list initList = {};
		if (!baldur_iris_list(&m->plan, &initList)) return Einval;
		m->activeList = initList;
		m->activeComvCount = m->plan.comv_count;
		for (uint32_t i = 0U; i < m->activeList.count; ++i) {
			if (!m->intBufs[i].iova) {
				if (!baldur_iris_dev_alloc_buf(m->activeList.d[i].bytes, &m->intBufs[i])) return Enomem;
				memset(m->intBufs[i].va, 0, m->intBufs[i].size);
				baldur_iris_dev_sync_kva(m->intBufs[i].va, m->intBufs[i].size, false);
			}
		}
		if (m->delayEnabled && m->delay == 0U && !(av1Quirks & 8)) {
			if (!baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM,
			        BALDUR_HFI_PROP_DECODE_ORDER_OUT, BALDUR_HFI_PAYLOAD_U32, 1U)) {
				return Eio;
			}
		}
		if (!queueIntListLocked(hfi, m, m->activeList, m->intBufs, m->plan.comv_count, 0U) ||
		    !baldur_iris_hfi_enqueue_subscribe_mode(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM,
		        BALDUR_HFI_MODE_PSC, pscList, pscCnt) ||
		    !baldur_iris_hfi_enqueue_subscribe_mode(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM,
		        BALDUR_HFI_MODE_PROPERTY, kInSubProps, 1U) ||
		    !baldur_iris_hfi_enqueue_session_cmd(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM, BALDUR_HFI_CMD_START) ||
		    !waitFlagLocked(l, m, &m->startedIn, 500U)) {
			return Eio;
		}
		m->stoppedIn = false;
		return 0;
	}

	if (type != TypeCaptureMplane || !m->haveInfo) return Einval;
	if (m->startedOut) return 0;

	/* Free any previous DPB set before allocating updated geometry */
	for (uint32_t i = 0U; i < m->dpbCount; ++i) {
		if (m->dpbBufs[i].handle || m->dpbBufs[i].iova) baldur_iris_dev_free_buf(&m->dpbBufs[i]);
	}
	m->dpbCount = m->plan.dpb_count;
	if (!m->dpbCount || m->dpbCount > BALDUR_IRIS_MAX_OUT_BUFS) return Einval;
	for (uint32_t i = 0U; i < m->dpbCount; ++i) {
		if (!baldur_iris_dev_alloc_buf(m->plan.dpb_bytes, &m->dpbBufs[i])) {
			IOLog("baldur-iris: DPB %u/%u allocation failed bytes=%u\n", i, m->dpbCount, m->plan.dpb_bytes);
			return Enomem;
		}
		memset(m->dpbBufs[i].va, 0, m->dpbBufs[i].size);
		baldur_iris_dev_sync_kva(m->dpbBufs[i].va, m->dpbBufs[i].size, false);
	}

	/* Per R05: HFI LINEAR_STRIDE packs pixel-aligned pitch (y_stride / bytesPerSample) in high 16 bits. */
	const uint32_t yPixPitch  = m->plan.raw.y_stride / (m->tenBit ? 2U : 1U);
	const uint32_t uvPixPitch = m->plan.raw.uv_stride / (m->tenBit ? 2U : 1U);
	const uint32_t packedY    = (yPixPitch << 16) | (m->plan.raw.y_scanlines & 0xFFFFU);
	const uint32_t packedUv   = (uvPixPitch << 16) | (m->plan.raw.uv_scanlines & 0xFFFFU);
	const uint32_t colorFmt   = m->tenBit ? BALDUR_HFI_COLOR_FMT_P010 : BALDUR_HFI_COLOR_FMT_NV12;
	const uint32_t outStage   = (static_cast<uint64_t>(m->fwWidth) * m->fwHeight < 1280ULL * 720ULL) ? 1U : 2U;

	if (!baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_PROP_OPB_ENABLE, BALDUR_HFI_PAYLOAD_U32, 1U) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_PROP_COLOR_FORMAT, BALDUR_HFI_PAYLOAD_U32_ENUM, colorFmt) ||
	    !baldur_iris_hfi_enqueue_session_prop_u64_pair(hfi, m->hfiSid, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_PROP_LINEAR_STRIDE, BALDUR_HFI_PAYLOAD_64_PACKED, packedY, packedUv)) {
		return Eio;
	}

	if (m->needPscReconf) {
		struct baldur_iris_int_list nextList = {};
		if (!baldur_iris_list(&m->plan, &nextList)) return Einval;
		for (uint32_t i = 0U; i < BALDUR_IRIS_INT_BUF_CNT; ++i) {
			if (m->oldIntBufs[i].handle || m->oldIntBufs[i].iova) {
				baldur_iris_dev_free_buf(&m->oldIntBufs[i]);
			}
		}
		m->oldList = {};
		/* Keep unchanged AV1 work buffers owned by the firmware. In 4K the
		 * BIN alone is nearly 60 MiB. Replacing it while the release request
		 * is in flight doubles the wired allocation for no geometry change. */
		const bool reuse = m->codec == BALDUR_IRIS_CODEC_AV1 && m->fwWidth >= 3840U;
		uint32_t keep = baldur_iris_keep_mask(&m->activeList, &nextList, m->activeComvCount,
		                                      m->plan.comv_count, reuse);
		uint32_t retained = 0;
		for (uint32_t i = 0U; i < m->activeList.count; ++i) {
			const auto &d = m->activeList.d[i];
			if (keep & (1U << i)) {
				if (m->intBufs[i].iova && m->intBufs[i].size >= nextList.d[i].bytes) {
					retained += m->intBufs[i].size;
					continue;
				}
				keep &= ~(1U << i);
			}
			const uint32_t oi = m->oldList.count;
			if (oi < BALDUR_IRIS_INT_BUF_CNT) {
				m->oldList.d[oi] = d;
				m->oldIntBufs[oi] = m->intBufs[i];
				m->oldList.count++;
				memset(&m->intBufs[i], 0, sizeof(m->intBufs[i]));
				if (!queueInternalBufLocked(hfi, m->hfiSid, d.type, d.port, &m->oldIntBufs[oi], true)) {
					return Eio;
				}
			}
		}
		if (reuse) IOLog("baldur-iris: AV1 PSC keep=%x bytes=%u comv=%u/%u\n",
		                 keep, retained, m->activeComvCount, m->plan.comv_count);
		m->activeList = nextList;
		m->activeComvCount = m->plan.comv_count;
		for (uint32_t i = 0U; i < m->activeList.count; ++i) {
			if (keep & (1U << i)) continue;
			const auto &d = m->activeList.d[i];
			if (!baldur_iris_dev_alloc_buf(d.bytes, &m->intBufs[i])) {
				IOLog("baldur-iris: PSC type=%u allocation failed bytes=%u\n", d.type, d.bytes);
				return Enomem;
			}
			memset(m->intBufs[i].va, 0, m->intBufs[i].size);
			baldur_iris_dev_sync_kva(m->intBufs[i].va, m->intBufs[i].size, false);
		}
		if (!queueIntListLocked(hfi, m, m->activeList, m->intBufs, m->plan.comv_count, keep)) {
			return Eio;
		}
	}

	if (!baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_NONE,
	        BALDUR_HFI_PROP_STAGE, BALDUR_HFI_PAYLOAD_U32, outStage) ||
	    !baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_NONE,
	        BALDUR_HFI_PROP_PIPE, BALDUR_HFI_PAYLOAD_U32, BALDUR_IRIS_VPU4X_NUM_VPP_PIPE)) {
		return Eio;
	}
	if (m->needPscReconf) {
		if (!baldur_iris_hfi_enqueue_session_resume(hfi, m->hfiSid,
		        BALDUR_HFI_PORT_BITSTREAM, BALDUR_HFI_CMD_SETTINGS_CHANGE)) {
			return Eio;
		}
		m->needPscReconf = false;
	}

	const uint32_t outSubCnt = (m->codec == BALDUR_IRIS_CODEC_H264) ? 2U : 1U;
	bool rawOk =
	    baldur_iris_hfi_enqueue_subscribe_mode(hfi, m->hfiSid, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_MODE_PSC, pscList, pscCnt) &&
	    baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_PROP_BITSTREAM_RES, BALDUR_HFI_PAYLOAD_U32, m->subRes) &&
	    baldur_iris_hfi_enqueue_session_prop_u64_pair(hfi, m->hfiSid, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_PROP_CROP_OFFSETS, BALDUR_HFI_PAYLOAD_64_PACKED, m->subCrop[0], m->subCrop[1]) &&
	    baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_PROP_BIT_DEPTH, BALDUR_HFI_PAYLOAD_U32, m->subBitDepth) &&
	    baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_PROP_BUF_FW_MIN_OUT, BALDUR_HFI_PAYLOAD_U32, m->subMinOut) &&
	    baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_PROP_PROFILE, BALDUR_HFI_PAYLOAD_U32, m->subProfile) &&
	    baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_PROP_LEVEL, BALDUR_HFI_PAYLOAD_U32, m->subLevel);
	if (rawOk && m->codec == BALDUR_IRIS_CODEC_H264) {
		rawOk = baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_RAW,
		            BALDUR_HFI_PROP_CODED_FRAMES, BALDUR_HFI_PAYLOAD_U32, m->subCodedFrames) &&
		        baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_RAW,
		            BALDUR_HFI_PROP_PIC_ORDER_CNT, BALDUR_HFI_PAYLOAD_U32, m->subPoc);
	}
	if (rawOk && (m->codec == BALDUR_IRIS_CODEC_HEVC ||
	              (m->codec == BALDUR_IRIS_CODEC_AV1 && !(av1Quirks & 1)))) {
		rawOk = baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_RAW,
		            BALDUR_HFI_PROP_TIER, BALDUR_HFI_PAYLOAD_U32, m->subTier);
	}
	if (rawOk && m->codec == BALDUR_IRIS_CODEC_AV1) {
		rawOk = baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_RAW,
		            BALDUR_HFI_PROP_AV1_FILM_GRAIN, BALDUR_HFI_PAYLOAD_U32, m->subFilmGrain) &&
		        baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_RAW,
		            BALDUR_HFI_PROP_AV1_SUPER_BLOCK, BALDUR_HFI_PAYLOAD_U32, m->subSuperBlock);
	}
	if (rawOk && m->codec != BALDUR_IRIS_CODEC_VP9) {
		rawOk = baldur_iris_hfi_enqueue_session_prop_u32(hfi, m->hfiSid, BALDUR_HFI_PORT_RAW,
		            BALDUR_HFI_PROP_SIGNAL_COLOR, BALDUR_HFI_PAYLOAD_U32, m->subColorInfo);
	}
	if (!rawOk ||
	    !baldur_iris_hfi_enqueue_subscribe_mode(hfi, m->hfiSid, BALDUR_HFI_PORT_RAW,
	        BALDUR_HFI_MODE_PROPERTY, kOutSubProps, outSubCnt) ||
	    !baldur_iris_hfi_enqueue_session_cmd(hfi, m->hfiSid, BALDUR_HFI_PORT_RAW, BALDUR_HFI_CMD_START) ||
	    !waitFlagLocked(l, m, &m->startedOut, 500U)) {
		return Eio;
	}
	m->stoppedOut   = false;
	m->outputPaused = false;

	for (uint32_t i = 0U; i < m->dpbCount; ++i) {
		struct baldur_iris_hfi_buffer db;
		memset(&db, 0, sizeof(db));
		db.type         = BALDUR_HFI_BUF_DPB;
		db.index        = i;
		db.base_address = static_cast<uint64_t>(m->dpbBufs[i].iova);
		db.buffer_size  = m->dpbBufs[i].size;
		if (!baldur_iris_hfi_enqueue_buffer(hfi, m->hfiSid, BALDUR_HFI_PORT_RAW, &db, false)) return Eio;
	}
	for (uint32_t i = 0U; i < m->outCount; ++i) {
		if (!queueOutputSlotToHfiLocked(hfi, m, i)) return Eio;
	}
	baldur_iris_dev_kick();
	return 0;
}

int ioctlStreamOffLocked(IOLock *l, MediaSession *m, uint32_t type) {
	const bool input = (type == TypeOutputMplane);
	if (!input && type != TypeCaptureMplane) return Einval;
	struct baldur_iris_hfi_state *hfi = baldur_iris_dev_hfi();
	bool &on = input ? m->startedIn : m->startedOut;
	bool &stopped = input ? m->stoppedIn : m->stoppedOut;
	if (on && m->opened && hfi && !hfi->sys_error) {
		stopped = false;
		const uint32_t port = input ? BALDUR_HFI_PORT_BITSTREAM : BALDUR_HFI_PORT_RAW;
		if (!baldur_iris_hfi_enqueue_session_cmd(hfi, m->hfiSid, port, BALDUR_HFI_CMD_STOP) ||
		    !waitFlagLocked(l, m, &stopped, 300U)) {
			m->failed = true;
		}
	}
	on = false;
	UserSlot *slots = input ? m->in : m->out;
	const unsigned count = input ? m->inCount : m->outCount;
	for (unsigned i = 0U; i < count; ++i) {
		slots[i].queued    = false;
		slots[i].submitted = false;
	}
	if (!input) {
		m->draining     = false;
		m->outputPaused = false;
	}
	return 0;
}

int ioctlDecoderCmdLocked(MediaSession *m, const uint32_t *cmd) {
	struct baldur_iris_hfi_state *hfi = baldur_iris_dev_hfi();
	if (!m->opened || !hfi) return Einval;
	if (cmd[0] == DecCmdStop) {
		if (!m->startedIn || !m->startedOut) return Einval;
		if (m->draining) return 0;
		if (!baldur_iris_hfi_enqueue_session_cmd(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM, BALDUR_HFI_CMD_DRAIN)) {
			return Eio;
		}
		m->draining = true;
		baldur_iris_dev_kick();
		return 0;
	}
	if (cmd[0] == DecCmdStart) {
		if (m->outputPaused) {
			if (!baldur_iris_hfi_enqueue_session_resume(hfi, m->hfiSid, BALDUR_HFI_PORT_RAW, BALDUR_HFI_CMD_DRAIN)) {
				return Eio;
			}
			m->outputPaused = false;
		}
		for (uint32_t i = 0U; i < m->outCount; ++i) {
			if (!queueOutputSlotToHfiLocked(hfi, m, i)) return Eio;
		}
		baldur_iris_dev_kick();
		return 0;
	}
	return Einval;
}

int ioctlGetCtrlLocked(MediaSession *m, uint32_t *ctrl) {
	if (ctrl[0] != CidMinBuffersForCapture || !m->haveInfo) return Einval;
	ctrl[1] = m->plan.min_output_count ? m->plan.min_output_count : 4U;
	return 0;
}

int ioctlSetCtrlLocked(MediaSession *m, uint32_t *ctrl) {
	if (!m->opened || m->startedIn) return Einval;
	if (ctrl[0] == CidDisplayDelayEnable) { m->delayEnabled = (ctrl[1] != 0U); return 0; }
	if (ctrl[0] == CidDisplayDelay)       { m->delay = ctrl[1]; return 0; }
	return Einval;
}

int ioctlEnumFramesizes(uint32_t *sz) {
	if (sz[0] != 0U) return Einval;
	if (sz[1] != FourccH264 && sz[1] != FourccHevc && sz[1] != FourccVp9 && sz[1] != FourccAv1) return Einval;
	sz[2] = FrmsizeStepwise;
	sz[3] = MinWidth;  sz[4] = MaxWidth;  sz[5] = 1U;
	sz[6] = MinHeight; sz[7] = MaxHeight; sz[8] = 1U;
	return 0;
}

} /* namespace */

unsigned iris_media_devices(void) { return IrisMediaDevices; }

bool iris_media_is_up(unsigned device) {
	return device == IrisMediaDecoder && baldur_iris_dev_ready();
}

const char *iris_media_card(unsigned device) {
	return device == IrisMediaDecoder ? "Baldur Iris VPU4 decoder" : "";
}

void iris_media_set_sink(unsigned device, void (*sink)(void *, const uint8_t *, uint32_t), void *context) {
	if (device != IrisMediaDecoder || !baldur_iris_dev_ready()) return;
	IOLock *l = baldur_iris_dev_lock();
	if (!l) return;
	IOLockLock(l);
	(void)ensureTablesLocked(l);
	gSink        = sink;
	gSinkContext = context;
	ensureThreadsLocked();
	IOLockUnlock(l);
}

int iris_media_open(unsigned device, uint32_t *session) {
	if (!iris_media_is_up(device) || !session) return Enodev;
	IOLock *l = baldur_iris_dev_lock();
	if (!l) return Enodev;
	IOLockLock(l);
	if (!ensureTablesLocked(l)) { IOLockUnlock(l); return Enomem; }
	/* Re-check readiness after ensureTablesLocked (which may drop/reacquire l) so a
	 * warm mode=2 probe reservation under mediaLock can never race with session open. */
	if (!baldur_iris_dev_ready()) { IOLockUnlock(l); return Ebusy; }
	MediaSession *m = nullptr;
	for (unsigned i = 0U; i < MaxSessions; ++i) {
		if (!gTable[i].used) { m = &gTable[i]; break; }
	}
	if (m) {
		memset(m, 0, sizeof(*m));
		m->used = true;
		m->id   = gNextId++;
		if (gNextId == 0U) gNextId = 1U;
		*session = m->id;
		gActiveCount++;
		baldur_iris_dev_media_busy(1);
		ensureThreadsLocked();
		IOLockWakeup(l, &gActiveCount, false);
		iris_media_stats[0] = iris_media_stats[0] + 1U;
	}
	IOLockUnlock(l);
	return m ? 0 : Ebusy;
}

int iris_media_close(unsigned device, uint32_t session) {
	if (device != IrisMediaDecoder) return Enodev;
	IOLock *l = baldur_iris_dev_lock();
	if (!l) return Enodev;
	IOLockLock(l);
	MediaSession *m = findByIdLocked(session);
	if (m) {
		closeHfiSessionLocked(l, m);
		unmapQueueLocked(m, true);
		unmapQueueLocked(m, false);
		m->used = false;
		if (gActiveCount > 0U) gActiveCount--;
		baldur_iris_dev_media_busy(-1);
		iris_media_stats[1] = iris_media_stats[1] + 1U;
	}
	IOLockUnlock(l);
	return m ? 0 : Enoent;
}

int iris_media_ioctl(unsigned device, uint32_t session, uint32_t code, void *payload, uint32_t out, uint32_t in) {
	if (device != IrisMediaDecoder || !payload) return Enodev;
	IOLock *l = baldur_iris_dev_lock();
	if (!l) return Enodev;
	const uint32_t size = out > in ? out : in;
	IOLockLock(l);
	MediaSession *m = findByIdLocked(session);
	int r = Enotty;
	if (!m) r = Enoent;
	else if (m->failed && code != IocStreamoff) r = Eio;
	else switch (code) {
	case IocSFmt:           r = size >= sizeof(V4l2Format) ? ioctlSetFormatLocked(l, m, static_cast<V4l2Format *>(payload)) : Einval; break;
	case IocGFmt:           r = size >= sizeof(V4l2Format) ? ioctlGetFormatLocked(m, static_cast<V4l2Format *>(payload)) : Einval; break;
	case IocReqbufs:        r = size >= 20U ? ioctlReqbufsLocked(m, static_cast<uint32_t *>(payload)) : Einval; break;
	case IocQuerybuf:       r = size >= sizeof(V4l2Buffer) ? ioctlQuerybufLocked(m, static_cast<V4l2Buffer *>(payload)) : Einval; break;
	case IocStreamon:       r = size >= 4U ? ioctlStreamOnLocked(l, m, *static_cast<uint32_t *>(payload)) : Einval; break;
	case IocStreamoff:      r = size >= 4U ? ioctlStreamOffLocked(l, m, *static_cast<uint32_t *>(payload)) : Einval; break;
	case IocGCtrl:          r = size >= 8U ? ioctlGetCtrlLocked(m, static_cast<uint32_t *>(payload)) : Einval; break;
	case IocSCtrl:          r = size >= 8U ? ioctlSetCtrlLocked(m, static_cast<uint32_t *>(payload)) : Einval; break;
	case IocEnumFramesizes: r = size >= 44U ? ioctlEnumFramesizes(static_cast<uint32_t *>(payload)) : Einval; break;
	case IocSubscribeEvent: r = 0; break;
	case IocDecoderCmd:     r = size >= 4U ? ioctlDecoderCmdLocked(m, static_cast<uint32_t *>(payload)) : Einval; break;
	default: break;
	}
	if (r != 0) iris_media_stats[13] = (code << 16) | static_cast<uint32_t>(r);
	IOLockUnlock(l);
	return r;
}

int iris_media_qbuf(unsigned device, uint32_t session, void *v4l2_buffer, IOMemoryDescriptor *memory) {
	if (device != IrisMediaDecoder || !v4l2_buffer || !memory) return Enodev;
	IOLock *l = baldur_iris_dev_lock();
	if (!l) return Enodev;
	auto *b = static_cast<V4l2Buffer *>(v4l2_buffer);
	IOLockLock(l);
	MediaSession *m = findByIdLocked(session);
	int r = 0;
	if (!m) r = Enoent;
	else if (m->failed) r = Eio;
	else {
		const bool input = (b->type == TypeOutputMplane);
		const unsigned count = input ? m->inCount : (b->type == TypeCaptureMplane ? m->outCount : 0U);
		const uint32_t need  = input ? m->inSize : (m->haveInfo ? m->plan.raw.total_bytes : 0U);
		if (b->index >= count || need == 0U || b->plane.length < need || memory->getLength() < need) {
			r = Einval;
		} else {
			UserSlot &slot = (input ? m->in : m->out)[b->index];
			if (slot.queued) {
				r = Ebusy;
			} else {
				if (slot.mapped && slot.memory != memory) unmapSlotLocked(slot);
				if (!slot.mapped) {
					uint32_t pgOff = 0U;
					const uint32_t iova = baldur_iris_dev_map_desc(memory, need, &pgOff);
					if (iova == 0U) {
						r = Enomem;
					} else {
						memory->retain();
						slot.memory  = memory;
						slot.iova    = iova;
						slot.pageOff = pgOff;
						slot.mapped  = true;
					}
				}
				if (r == 0) {
					slot.user   = b->plane.m;
					slot.length = need;
					struct baldur_iris_hfi_state *hfi = baldur_iris_dev_hfi();
					if (input) {
						if (!m->startedIn || b->plane.bytesused > need || !hfi) {
							r = Einval;
						} else {
							baldur_iris_dev_sync_desc(memory, b->plane.bytesused);
							struct baldur_iris_hfi_buffer ib;
							memset(&ib, 0, sizeof(ib));
							ib.type         = BALDUR_HFI_BUF_BITSTREAM;
							ib.index        = b->index;
							ib.base_address = static_cast<uint64_t>(slot.iova) + slot.pageOff;
							ib.buffer_size  = need;
							ib.data_size    = b->plane.bytesused;
							ib.timestamp    = static_cast<uint64_t>(b->sec);
							if (!baldur_iris_hfi_enqueue_buffer(hfi, m->hfiSid, BALDUR_HFI_PORT_BITSTREAM, &ib, false)) {
								r = Eio;
							} else {
								slot.queued    = true;
								slot.submitted = true;
								iris_media_stats[9] = iris_media_stats[9] + 1U;
								baldur_iris_dev_kick();
							}
						}
					} else {
						/* Per R05: flush/invalidate recycled output surface before VPU RAW DMA writes it. */
						baldur_iris_dev_sync_desc(memory, need);
						slot.queued    = true;
						slot.submitted = false;
						if (m->startedOut && !m->outputPaused && hfi) {
							if (!queueOutputSlotToHfiLocked(hfi, m, b->index)) {
								slot.queued = false;
								r = Eio;
							} else {
								baldur_iris_dev_kick();
							}
						}
					}
				}
			}
		}
	}
	IOLockUnlock(l);
	return r;
}
