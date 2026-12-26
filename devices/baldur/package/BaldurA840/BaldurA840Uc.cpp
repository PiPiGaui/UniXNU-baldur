// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * BALDUR (TB323FU / SM8850P) Adreno 840v2 IOKit UserClient (NativeAdreno ABI v2).
 * Ported from UniXNU-pudding pudding_adreno_uc.cpp against pinned NativeAdrenoABI.h.
 */
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IORegistryEntry.h>
#include <kern/task.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <stdarg.h>
#include <stddef.h>
#include <string.h>
#include <sys/errno.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>

#include "BaldurA840.h"
#include "../BaldurHardware.h"
#include "NativeAdrenoABI.h"

static_assert(sizeof(baldur_a840_ib) == sizeof(NativeAdrenoAbiSubmitBuffer) &&
    offsetof(baldur_a840_ib, handle) == offsetof(NativeAdrenoAbiSubmitBuffer, handle) &&
    offsetof(baldur_a840_ib, iova) == offsetof(NativeAdrenoAbiSubmitBuffer, iova) &&
    offsetof(baldur_a840_ib, bytes) == offsetof(NativeAdrenoAbiSubmitBuffer, bytes),
    "A840 IB wire layout mismatch");

static_assert(sizeof(baldur_a840_access) == sizeof(NativeAdrenoAbiSubmitAccessLegacy) &&
    offsetof(baldur_a840_access, offset_pages) == offsetof(NativeAdrenoAbiSubmitAccessLegacy, offset_pages) &&
    offsetof(baldur_a840_access, pages_and_flags) == offsetof(NativeAdrenoAbiSubmitAccessLegacy, pages_and_flags) &&
    NativeAdrenoAccessFlagWrite == 0x80000000u && NativeAdrenoAccessPageCountMask == 0x3fffffffu &&
    NativeAdrenoAbiMaxManifestLegacyAccesses == 60 && offsetof(NativeAdrenoAbiSubmitManifest, base) == 0 &&
    offsetof(NativeAdrenoAbiSubmitManifest, accesses) + sizeof(baldur_a840_access) * 60 == sizeof(NativeAdrenoAbiSubmitManifest),
    "A840 legacy access manifest layout mismatch");

extern "C" void proc_selfname(char *, int);
extern "C" void flush_dcache64(addr64_t addr, unsigned count, int phys);

#ifndef BALDUR_A840_GOP_PRESENTER
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
#define BALDUR_A840_GOP_PRESENTER 1
#else
#define BALDUR_A840_GOP_PRESENTER 0
#endif
#endif

/* NativeGOPPresenter describes only visible pixels. A GPU BO is a whole
 * number of 4 KiB pages. The last 2048 bytes of the panel's last page
 * are padding inside the reserved splash aperture, before the first DP slot.
 * Do not round any other descriptor, subrange or arbitrary host allocation. */
static constexpr uint64_t kPanelBytes = uint64_t(BALDUR_PANEL_STRIDE) * BALDUR_PANEL_HEIGHT;
static constexpr uint64_t kPanelSpan4 = (kPanelBytes + 4095) & ~4095ULL;
static constexpr uint64_t kPanelSpan16 = (kPanelBytes + 16383) & ~16383ULL;
static_assert(kPanelSpan4 <= kPanelSpan16 && kPanelSpan16 <= BALDUR_SPLASH_FB_SIZE &&
    BALDUR_SPLASH_FB_PA + kPanelSpan16 <= 0xfde20000ULL,
    "panel import must stay inside splash memory strictly below cursor/DP slots");

#if BALDUR_A840_GOP_PRESENTER
extern "C" IOMemoryDescriptor *native_gop_handoff_memory(void);
extern "C" IOMemoryDescriptor *baldur_dp_scanout_memory(void) __attribute__((weak_import));

/* Look up an existing whole-descriptor mapping only. Never create a mapping
 * here, or let a partially overlapping range reach the VM wiring path. */
static IOReturn
baldur_find_scanout(IOMemoryDescriptor *memory, task_t owner, uint64_t address, uint64_t bytes,
    IOMemoryDescriptor **out, IOByteCount *offset, bool *panelTail)
{
	if (!memory) {
		return kIOReturnSuccess;
	}
	IOMemoryMap *map = memory->createMappingInTask(owner, 0, kIOMapAnywhere | kIOMapReference, 0, 0);
	if (!map) {
		memory->release();
		return kIOReturnSuccess;
	}
	const uint64_t base = map->getAddress(), length = map->getLength();
	map->release();
	if (address < base ? base - address >= bytes : address - base >= length) {
		memory->release();
		return kIOReturnSuccess;
	}
	const bool padded = panelTail && address == base && length == kPanelBytes &&
	    memory->getLength() == kPanelBytes &&
	    (bytes == kPanelSpan4 || bytes == kPanelSpan16) && bytes != kPanelBytes;
	if (owner != current_task() || address < base || (base & 0xfff) ||
	    length > memory->getLength() || (!padded && bytes > length - (address - base))) {
		memory->release();
		return kIOReturnBadArgument;
	}
	if (panelTail) *panelTail = padded;
	*offset = address - base;
	*out = memory; /* Transfer the presenter's retained reference to the BO. */
	return kIOReturnSuccess;
}
#endif

/* getPhysicalSegment already walks adjacent physical pages. Expand the
 * reported run once, in descriptor order (including any aliases). An
 * incomplete page is never combined with the next segment. Only the
 * previously verified whole panel mapping may end in the splash padding. */
static bool
baldur_import_pages(IOMemoryDescriptor *md, IOByteCount offset, bool panelTail, uint64_t *pages, uint32_t n)
{
	const uint64_t totalBytes = (uint64_t)n << 12;
	if (!n || !pages || (panelTail && (offset || (totalBytes != kPanelSpan4 && totalBytes != kPanelSpan16)))) return false;
	for (uint32_t i = 0; i < n;) {
		const IOByteCount pos = (IOByteCount)i << 12;
		if (offset > UINT64_MAX - pos) return false;
		IOByteCount len = 0;
		const uint64_t pa = md->getPhysicalSegment(offset + pos, &len, kIOMemoryMapperNone);
		if (!pa || (pa & 0xfff) || (panelTail && pa != BALDUR_SPLASH_FB_PA + pos)) return false;
		if (len == 4096) {
			pages[i++] = pa;
			continue;
		}
		const uint64_t left = (uint64_t)(n - i) << 12;
		uint64_t bytes = len < left ? len : left;
		if (panelTail && bytes >= kPanelBytes - pos) bytes = left;
		const uint32_t run = (uint32_t)(bytes >> 12);
		if (!run || pa > UINT64_MAX - (((uint64_t)run << 12) - 1)) return false;
		for (uint32_t j = 0; j < run; ++j)
			pages[i + j] = pa + ((uint64_t)j << 12);
		i += run;
	}
	return true;
}

#define BALDUR_GPU_OPEN_TYPE      0x4147u
#define BALDUR_GPU_TUNNEL         0x4e544e4cu  /* 'NTNL' */
#define BALDUR_GPU_PROBE          0xffffffffu
#define BALDUR_GPU_SUBMIT16_BYTES (offsetof(NativeAdrenoAbiSubmit, buffers) + 16u * sizeof(NativeAdrenoAbiSubmitBuffer))
#define BALDUR_GPU_TOKENS         BALDUR_GPU_MAX_BOS
#define BALDUR_MAX_BO_BYTES       (256ull << 20)

static_assert(offsetof(NativeAdrenoAbiSubmit, buffers) == offsetof(NativeAdrenoAbiSubmitScoped, buffers),
              "NativeAdrenoAbiSubmit and NativeAdrenoAbiSubmitScoped headers must match");

static void
uc_log(const char *fmt, ...)
{
	char buf[256];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > 0) {
		printf("%s", buf);
	}
}

static IOReturn
baldur_gpu_ret(int err)
{
	switch (err) {
	case 0: return kIOReturnSuccess;
	case EINVAL: return kIOReturnBadArgument;
	case ENOMEM: return kIOReturnNoMemory;
	case EBUSY: return kIOReturnBusy;
	case ETIMEDOUT: return kIOReturnTimeout;
	case ENXIO: return kIOReturnNotReady;
	case EEXIST: return kIOReturnBadArgument;
	default: return kIOReturnError;
	}
}

static bool
baldur_a840_uc_legacy(void)
{
	static int legacy = -1;
	if (legacy < 0) {
		int v = 0;
		(void)PE_parse_boot_argn("baldur-a840-uc-legacy", &v, sizeof(v));
		legacy = v != 0 ? 1 : 0;
	}
	return legacy != 0;
}

static bool
baldur_a840_paged_bo_enabled(void)
{
	static int enabled = -1;
	if (enabled < 0) {
		int v = 1;
		(void)PE_parse_boot_argn("baldur-a840-paged-bo", &v, sizeof(v));
		enabled = v != 0 ? 1 : 0;
	}
	return enabled != 0;
}

/* Build a kIOMemoryTypePhysical64 view over a prepared non-contiguous kernel
 * IOBufferMemoryDescriptor so clientMemoryForType maps all pages as WC via
 * populateDevicePager + VM_WIMG_WCOMB (never inheriting kernel WB alias). */
static IOMemoryDescriptor *
baldur_build_phys_view(IOMemoryDescriptor *backing, uint64_t bytes)
{
	if (!backing || !bytes || (bytes & 0xfffu)) {
		return nullptr;
	}
	uint32_t nSegs = 0;
	uint64_t firstPa = 0, curPa = 0, curLen = 0, off = 0;
	while (off < bytes) {
		IOByteCount segLen = 0;
		const uint64_t segPa = backing->getPhysicalSegment(static_cast<IOByteCount>(off),
		    &segLen, kIOMemoryMapperNone);
		if (!segPa || (segPa & 0xfffu) || segLen < 4096u) {
			return nullptr;
		}
		uint64_t take = segLen;
		if (take > bytes - off) take = bytes - off;
		take &= ~0xfffull;
		if (!take) {
			return nullptr;
		}
		if (nSegs > 0 && curPa + curLen == segPa) {
			curLen += take;
		} else {
			if (nSegs == 0) firstPa = segPa;
			curPa = segPa;
			curLen = take;
			++nSegs;
		}
		off += take;
	}
	if (nSegs == 0) {
		return nullptr;
	}
	if (nSegs == 1) {
		return IOMemoryDescriptor::withPhysicalAddress(
		    static_cast<IOPhysicalAddress>(firstPa), static_cast<IOByteCount>(bytes), kIODirectionInOut);
	}
	const size_t allocBytes = static_cast<size_t>(nSegs) * sizeof(IOAddressRange);
	IOAddressRange *ranges = static_cast<IOAddressRange *>(IOMallocData(allocBytes));
	if (!ranges) {
		return nullptr;
	}
	uint32_t idx = 0;
	off = 0;
	while (off < bytes) {
		IOByteCount segLen = 0;
		const uint64_t segPa = backing->getPhysicalSegment(static_cast<IOByteCount>(off),
		    &segLen, kIOMemoryMapperNone);
		uint64_t take = segLen;
		if (take > bytes - off) take = bytes - off;
		take &= ~0xfffull;
		if (!segPa || (segPa & 0xfffu) || !take) {
			IOFreeData(ranges, allocBytes);
			return nullptr;
		}
		if (idx > 0 && ranges[idx - 1].address + ranges[idx - 1].length == segPa) {
			ranges[idx - 1].length += take;
		} else {
			if (idx >= nSegs) {
				IOFreeData(ranges, allocBytes);
				return nullptr;
			}
			ranges[idx].address = segPa;
			ranges[idx].length = take;
			++idx;
		}
		off += take;
	}
	IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRanges(
	    ranges, idx, kIODirectionInOut, TASK_NULL);
	IOFreeData(ranges, allocBytes);
	return md;
}

/* OpenGL-over-Metal (AppleMetalOpenGLRenderer) surface broker (ported from UniXNU Adreno740).
 * IOAccelCreateSurface opens AGXAccelerator with type 0 or 0x20 ((flags >> 9) & 0x20) and issues
 * IOAccelSurface selectors (2, 6, 7, 8, 9, 10, 16, 17). NativeAdrenoMetalV2 NMV2GLDrawable opens
 * type 0 in the same process and registers both backing IOSurfaceSendRight Mach ports via selector
 * 21 so IOAccelSurfaceControl(0x14, bufIdx) exports a fresh +1 send right to WindowServer/CGL. */
enum : UInt32 {
	kBaldurGlSurfaceOpenType0 = 0u,
	kBaldurGlSurfaceOpenType2 = 0x20u,
	kBaldurGlSelGetState = 2u,
	kBaldurGlSelSetShapeBacking = 6u,
	kBaldurGlSelSetIdMode = 7u,
	kBaldurGlSelSetScale = 8u,
	kBaldurGlSelSetShape = 9u,
	kBaldurGlSelFlush = 10u,
	kBaldurGlSelControl = 16u,
	kBaldurGlSelSetShapeBackingLen = 17u,
	kBaldurGlSelBrokerQuery = 20u,
	kBaldurGlSelBrokerRegPorts = 21u,
	kBaldurGlSelBrokerUnreg = 22u,
	kBaldurGlControlGetIOSurfacePort = 0x14u,
};

struct BaldurGlSurfaceEntry {
	bool inUse;
	task_t task;
	uint32_t sid;
	uint32_t width;
	uint32_t height;
	uint32_t flags;
	uint64_t drawableMode;
	uint32_t accelRefs;
	bool drawableReg;
	uint64_t regGen;
	const void *brokerClient;
	OSObject *bufObjs[2];
};

static constexpr unsigned kMaxBaldurGlSurfaces = 64u;
static constexpr unsigned kMaxBaldurGlSurfacesPerTask = 16u;
static IOLock *gBaldurGlSurfaceLock = nullptr;
static uint64_t gBaldurGlSurfaceNextGen = 1ull;
static BaldurGlSurfaceEntry gBaldurGlSurfaces[kMaxBaldurGlSurfaces] = {};

static IOLock *
baldur_gl_surface_lock(void)
{
	IOLock *l = __atomic_load_n(&gBaldurGlSurfaceLock, __ATOMIC_ACQUIRE);
	if (l != nullptr) {
		return l;
	}
	IOLock *fresh = IOLockAlloc();
	if (fresh == nullptr) {
		return nullptr;
	}
	IOLock *expected = nullptr;
	if (__atomic_compare_exchange_n(&gBaldurGlSurfaceLock, &expected, fresh, false,
	                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		return fresh;
	}
	IOLockFree(fresh);
	return expected;
}

static BaldurGlSurfaceEntry *
baldur_gl_find_locked(task_t task, uint32_t sid, bool create)
{
	BaldurGlSurfaceEntry *freeSlot = nullptr;
	unsigned taskCount = 0;
	for (unsigned i = 0; i < kMaxBaldurGlSurfaces; ++i) {
		BaldurGlSurfaceEntry &e = gBaldurGlSurfaces[i];
		if (e.inUse) {
			if (e.task == task) {
				if (e.sid == sid) {
					return &e;
				}
				++taskCount;
			}
		} else if (!freeSlot) {
			freeSlot = &e;
		}
	}
	if (create && freeSlot && taskCount < kMaxBaldurGlSurfacesPerTask) {
		bzero(freeSlot, sizeof(*freeSlot));
		freeSlot->inUse = true;
		freeSlot->task = task;
		freeSlot->sid = sid;
		return freeSlot;
	}
	return nullptr;
}

class AGXDeviceUserClient : public IOUserClient {
	OSDeclareDefaultStructors(AGXDeviceUserClient);

public:
	int client_ = -1;
	task_t task_ = TASK_NULL;
	IOMemoryDescriptor **views_ = nullptr;
	IOLock *lock_ = nullptr;
	bool closing_ = false;
	uint32_t inflight_ = 0;
	bool glSurfaceOnly_ = false;
	bool glClosed_ = false;
	bool glBrokerUsed_ = false;
	uint32_t surfaceSid_ = 0;

	bool enterOp(int *clientOut);
	void leaveOp(void);
	void releaseViewUnlocked(IOMemoryDescriptor *view);
	void dropAllViews(void);
	void releaseGlSurfaceState(void);
	IOReturn handleGlSurfaceMethod(uint32_t selector, IOExternalMethodArguments *args);

	void free(void) override;
	IOReturn clientClose(void) override;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
	    IOMemoryDescriptor **memory) override;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;
	IOReturn method(int client, uint32_t m, const uint8_t *in, uint32_t in_len, uint8_t *out, uint32_t out_len);
};

OSDefineMetaClassAndStructors(AGXDeviceUserClient, IOUserClient);

bool
AGXDeviceUserClient::enterOp(int *clientOut)
{
	if (!lock_) {
		return false;
	}
	IOLockLock(lock_);
	if (closing_ || client_ < 0) {
		IOLockUnlock(lock_);
		return false;
	}
	++inflight_;
	if (clientOut) {
		*clientOut = client_;
	}
	IOLockUnlock(lock_);
	return true;
}

void
AGXDeviceUserClient::leaveOp(void)
{
	if (!lock_) {
		return;
	}
	IOLockLock(lock_);
	if (inflight_ > 0) {
		--inflight_;
	}
	if (closing_ && inflight_ == 0) {
		IOLockWakeup(lock_, &inflight_, false);
	}
	IOLockUnlock(lock_);
}

void
AGXDeviceUserClient::releaseViewUnlocked(IOMemoryDescriptor *view)
{
	if (!view) {
		return;
	}
	if (!baldur_a840_uc_legacy()) {
		for (;;) {
			IOMemoryMap *map = removeMappingForDescriptor(view);
			if (!map) {
				break;
			}
			map->release();
		}
	}
	view->release();
}

void
AGXDeviceUserClient::dropAllViews(void)
{
	for (;;) {
		IOMemoryDescriptor *view = nullptr;
		if (lock_) {
			IOLockLock(lock_);
		}
		if (views_ != nullptr) {
			for (unsigned i = 0; i < BALDUR_GPU_TOKENS; i++) {
				if (views_[i] != nullptr) {
					view = views_[i];
					views_[i] = nullptr;
					break;
				}
			}
		}
		if (lock_) {
			IOLockUnlock(lock_);
		}
		if (!view) {
			return;
		}
		releaseViewUnlocked(view);
	}
}

void
AGXDeviceUserClient::releaseGlSurfaceState(void)
{
	IOLock *glLock = __atomic_load_n(&gBaldurGlSurfaceLock, __ATOMIC_ACQUIRE);
	if (!glLock || !task_) {
		return;
	}
	OSObject *toDrop[kMaxBaldurGlSurfaces * 2u];
	unsigned dropCount = 0;
	IOLockLock(glLock);
	glClosed_ = true;
	if (surfaceSid_) {
		BaldurGlSurfaceEntry *e = baldur_gl_find_locked(task_, surfaceSid_, false);
		if (e) {
			if (e->accelRefs > 0) --e->accelRefs;
			if (e->accelRefs == 0 && !e->drawableReg) bzero(e, sizeof(*e));
		}
		surfaceSid_ = 0;
	}
	if (glBrokerUsed_) {
		for (unsigned i = 0; i < kMaxBaldurGlSurfaces; ++i) {
			BaldurGlSurfaceEntry &e = gBaldurGlSurfaces[i];
			if (!e.inUse || e.task != task_ || e.brokerClient != this) continue;
			for (unsigned b = 0; b < 2u; ++b) {
				if (e.bufObjs[b] && dropCount < kMaxBaldurGlSurfaces * 2u) {
					toDrop[dropCount++] = e.bufObjs[b];
				}
				e.bufObjs[b] = nullptr;
			}
			e.drawableReg = false;
			e.regGen = 0;
			e.drawableMode = 0;
			e.brokerClient = nullptr;
			if (e.accelRefs == 0) bzero(&e, sizeof(e));
		}
		glBrokerUsed_ = false;
	}
	IOLockUnlock(glLock);
	for (unsigned i = 0; i < dropCount; ++i) {
		toDrop[i]->release();
	}
}

IOReturn
AGXDeviceUserClient::handleGlSurfaceMethod(uint32_t selector, IOExternalMethodArguments *arguments)
{
	IOLock *glLock = baldur_gl_surface_lock();
	if (!arguments || !glLock) return kIOReturnNotReady;
	if (!task_ || current_task() != task_) return kIOReturnNotPrivileged;
	switch (selector) {
	case kBaldurGlSelGetState:
		if (arguments->scalarOutput && arguments->scalarOutputCount >= 1) {
			arguments->scalarOutput[0] = 1; /* kIOAccelSurfaceStateIdleBit */
			arguments->scalarOutputCount = 1;
		}
		return kIOReturnSuccess;
	case kBaldurGlSelSetIdMode: {
		if (!arguments->scalarInput || arguments->scalarInputCount < 2) return kIOReturnBadArgument;
		const uint32_t sid = (uint32_t)arguments->scalarInput[0];
		const uint32_t flags = (uint32_t)arguments->scalarInput[1];
		if (!sid) return kIOReturnBadArgument;
		IOLockLock(glLock);
		if (glClosed_) {
			IOLockUnlock(glLock);
			return kIOReturnNotOpen;
		}
		if (surfaceSid_ == sid) {
			BaldurGlSurfaceEntry *cur = baldur_gl_find_locked(task_, sid, false);
			if (cur) cur->flags = flags;
			IOLockUnlock(glLock);
			return cur ? kIOReturnSuccess : kIOReturnNotFound;
		}
		BaldurGlSurfaceEntry *e = baldur_gl_find_locked(task_, sid, true);
		if (!e) {
			IOLockUnlock(glLock);
			return kIOReturnNoResources;
		}
		if (surfaceSid_) {
			BaldurGlSurfaceEntry *prev = baldur_gl_find_locked(task_, surfaceSid_, false);
			if (prev) {
				if (prev->accelRefs > 0) --prev->accelRefs;
				if (prev->accelRefs == 0 && !prev->drawableReg) bzero(prev, sizeof(*prev));
			}
		}
		++e->accelRefs;
		surfaceSid_ = sid;
		e->flags = flags;
		IOLockUnlock(glLock);
		return kIOReturnSuccess;
	}
	case kBaldurGlSelSetScale:
	case kBaldurGlSelFlush:
		return kIOReturnSuccess;
	case kBaldurGlSelSetShapeBacking:
	case kBaldurGlSelSetShape:
	case kBaldurGlSelSetShapeBackingLen: {
		int16_t bounds[4] = {};
		const bool haveBounds = (arguments->structureInput && arguments->structureInputSize >= 12);
		if (haveBounds) {
			memcpy(bounds, static_cast<const uint8_t *>(arguments->structureInput) + 4, sizeof(bounds));
		}
		IOLockLock(glLock);
		if (glClosed_) {
			IOLockUnlock(glLock);
			return kIOReturnNotOpen;
		}
		const uint32_t sid = surfaceSid_;
		if (!sid) {
			IOLockUnlock(glLock);
			return kIOReturnNotReady;
		}
		if (haveBounds && bounds[2] > 0 && bounds[3] > 0) {
			BaldurGlSurfaceEntry *e = baldur_gl_find_locked(task_, sid, false);
			if (e) {
				e->width = (uint32_t)bounds[2];
				e->height = (uint32_t)bounds[3];
			}
		}
		IOLockUnlock(glLock);
		return kIOReturnSuccess;
	}
	case kBaldurGlSelControl: {
		if (!arguments->scalarInput || arguments->scalarInputCount < 2) return kIOReturnBadArgument;
		const uint32_t param = (uint32_t)arguments->scalarInput[0];
		const uint32_t data = (uint32_t)arguments->scalarInput[1];
		if (param != kBaldurGlControlGetIOSurfacePort) {
			if (arguments->scalarOutput && arguments->scalarOutputCount >= 1) {
				arguments->scalarOutput[0] = 0;
				arguments->scalarOutputCount = 1;
			}
			return kIOReturnSuccess;
		}
		if (!arguments->scalarOutput || arguments->scalarOutputCount < 1 || data >= 2) return kIOReturnBadArgument;
		OSObject *obj = nullptr;
		IOLockLock(glLock);
		const bool closed = glClosed_;
		if (!closed && surfaceSid_) {
			BaldurGlSurfaceEntry *e = baldur_gl_find_locked(task_, surfaceSid_, false);
			if (e && e->drawableReg && e->bufObjs[data]) {
				obj = e->bufObjs[data];
				obj->retain();
			}
		}
		IOLockUnlock(glLock);
		if (closed) return kIOReturnNotOpen;
		if (!obj) return kIOReturnNotFound;
		mach_port_name_t outPort = 0;
		const IOReturn kr = IOUserClient::copyPortNameForObjectInTask(task_, obj, &outPort);
		obj->release();
		if (kr != kIOReturnSuccess || outPort == 0) return kr ? kr : kIOReturnError;
		arguments->scalarOutput[0] = outPort;
		arguments->scalarOutputCount = 1;
		return kIOReturnSuccess;
	}
	case kBaldurGlSelBrokerQuery: {
		if (!arguments->scalarInput || arguments->scalarInputCount < 1 ||
		    !arguments->scalarOutput || arguments->scalarOutputCount < 4) return kIOReturnBadArgument;
		const uint32_t sid = (uint32_t)arguments->scalarInput[0];
		IOLockLock(glLock);
		if (glClosed_) {
			IOLockUnlock(glLock);
			return kIOReturnNotOpen;
		}
		BaldurGlSurfaceEntry *e = sid ? baldur_gl_find_locked(task_, sid, false) : nullptr;
		if (e) {
			arguments->scalarOutput[0] = 1;
			arguments->scalarOutput[1] = e->width;
			arguments->scalarOutput[2] = e->height;
			arguments->scalarOutput[3] = e->drawableMode ? e->drawableMode : e->flags;
		} else {
			arguments->scalarOutput[0] = 0;
			arguments->scalarOutput[1] = 0;
			arguments->scalarOutput[2] = 0;
			arguments->scalarOutput[3] = 0;
		}
		IOLockUnlock(glLock);
		arguments->scalarOutputCount = 4;
		return kIOReturnSuccess;
	}
	case kBaldurGlSelBrokerRegPorts: {
		if (!arguments->scalarInput || arguments->scalarInputCount < 4 ||
		    !arguments->scalarOutput || arguments->scalarOutputCount < 1) return kIOReturnBadArgument;
		const uint32_t sid = (uint32_t)arguments->scalarInput[0];
		const mach_port_name_t port0 = (mach_port_name_t)arguments->scalarInput[1];
		const mach_port_name_t port1 = (mach_port_name_t)arguments->scalarInput[2];
		const uint64_t drawableMode = arguments->scalarInput[3];
		if (!sid || !port0 || !port1) return kIOReturnBadArgument;
		OSObject *obj0 = nullptr;
		OSObject *obj1 = nullptr;
		const IOReturn kr0 = IOUserClient::copyObjectForPortNameInTask(task_, port0, &obj0);
		const IOReturn kr1 = IOUserClient::copyObjectForPortNameInTask(task_, port1, &obj1);
		if (kr0 != kIOReturnSuccess || kr1 != kIOReturnSuccess ||
		    !obj0 || !obj1 ||
		    !obj0->metaCast("IOSurfaceSendRight") || !obj1->metaCast("IOSurfaceSendRight")) {
			if (obj0) obj0->release();
			if (obj1) obj1->release();
			return kIOReturnBadArgument;
		}
		OSObject *oldObjs[2] = { nullptr, nullptr };
		uint64_t outGen = 0;
		IOReturn st = kIOReturnSuccess;
		IOLockLock(glLock);
		if (glClosed_) {
			st = kIOReturnNotOpen;
		} else {
			BaldurGlSurfaceEntry *e = baldur_gl_find_locked(task_, sid, true);
			if (!e) {
				st = kIOReturnNoResources;
			} else {
				oldObjs[0] = e->bufObjs[0];
				oldObjs[1] = e->bufObjs[1];
				e->bufObjs[0] = obj0;
				e->bufObjs[1] = obj1;
				e->drawableReg = true;
				e->brokerClient = this;
				e->drawableMode = drawableMode;
				outGen = gBaldurGlSurfaceNextGen++;
				if (gBaldurGlSurfaceNextGen == 0) gBaldurGlSurfaceNextGen = 1;
				e->regGen = outGen;
				glBrokerUsed_ = true;
			}
		}
		IOLockUnlock(glLock);
		if (st != kIOReturnSuccess) {
			obj0->release();
			obj1->release();
			return st;
		}
		for (unsigned i = 0; i < 2u; ++i) {
			if (oldObjs[i]) oldObjs[i]->release();
		}
		arguments->scalarOutput[0] = outGen;
		arguments->scalarOutputCount = 1;
		return kIOReturnSuccess;
	}
	case kBaldurGlSelBrokerUnreg: {
		if (!arguments->scalarInput || arguments->scalarInputCount < 2) return kIOReturnBadArgument;
		const uint32_t sid = (uint32_t)arguments->scalarInput[0];
		const uint64_t gen = arguments->scalarInput[1];
		if (!sid || !gen) return kIOReturnBadArgument;
		OSObject *drop[2] = { nullptr, nullptr };
		IOLockLock(glLock);
		BaldurGlSurfaceEntry *e = baldur_gl_find_locked(task_, sid, false);
		if (e && e->drawableReg && e->regGen == gen) {
			drop[0] = e->bufObjs[0];
			drop[1] = e->bufObjs[1];
			e->bufObjs[0] = nullptr;
			e->bufObjs[1] = nullptr;
			e->drawableReg = false;
			e->regGen = 0;
			e->drawableMode = 0;
			e->brokerClient = nullptr;
			if (e->accelRefs == 0) bzero(e, sizeof(*e));
		}
		IOLockUnlock(glLock);
		for (unsigned i = 0; i < 2u; ++i) {
			if (drop[i]) drop[i]->release();
		}
		return kIOReturnSuccess;
	}
	default:
		return kIOReturnUnsupported;
	}
}

void
AGXDeviceUserClient::free(void)
{
	if (glSurfaceOnly_) {
		releaseGlSurfaceState();
	}
	dropAllViews();
	if (views_ != nullptr) {
		IOFree(views_, BALDUR_GPU_TOKENS * sizeof(views_[0]));
		views_ = nullptr;
	}
	if (lock_ != nullptr) {
		IOLockFree(lock_);
		lock_ = nullptr;
	}
	IOUserClient::free();
}

IOReturn
AGXDeviceUserClient::clientClose(void)
{
	if (glSurfaceOnly_) {
		releaseGlSurfaceState();
		terminate();
		return kIOReturnSuccess;
	}
	int c = -1;
	if (lock_ != nullptr) {
		IOLockLock(lock_);
		closing_ = true;
		while (inflight_ > 0) {
			IOLockSleep(lock_, &inflight_, THREAD_UNINT);
		}
		c = client_;
		client_ = -1;
		IOLockUnlock(lock_);
	} else {
		c = client_;
		client_ = -1;
	}
	/* Tear down all user CPU mappings BEFORE releasing pool/imported BOs. */
	dropAllViews();
	if (c >= 0) {
		baldur_a840_close(c);
	}
	terminate();
	return kIOReturnSuccess;
}

IOReturn
AGXDeviceUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
    IOMemoryDescriptor **memory)
{
	if (memory) {
		*memory = nullptr;
	}
	if (glSurfaceOnly_) {
		return kIOReturnUnsupported;
	}
	if (!memory || !options) {
		return kIOReturnBadArgument;
	}
	int c = -1;
	if (!enterOp(&c)) {
		return kIOReturnNotReady;
	}
	static IOBufferMemoryDescriptor *gStatusPageDesc;
	static IOLock *gStatusPageLock;
	if (type == NativeAdrenoStatusPageType) {
		IOLock *sl = __atomic_load_n(&gStatusPageLock, __ATOMIC_ACQUIRE);
		if (!sl) {
			IOLock *fresh = IOLockAlloc();
			if (!fresh) {
				leaveOp();
				return kIOReturnNoMemory;
			}
			IOLock *exp = nullptr;
			if (__atomic_compare_exchange_n(&gStatusPageLock, &exp, fresh, false,
			                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				sl = fresh;
			} else {
				IOLockFree(fresh);
				sl = exp;
			}
		}
		IOLockLock(sl);
		if (!gStatusPageDesc) {
			IOBufferMemoryDescriptor *sd = IOBufferMemoryDescriptor::inTaskWithOptions(
			    kernel_task, kIODirectionInOut | kIOMemoryMapperNone, PAGE_SIZE, PAGE_SIZE);
			if (sd && sd->prepare() == kIOReturnSuccess) {
				if (void *sva = sd->getBytesNoCopy()) {
					bzero(sva, PAGE_SIZE);
					gStatusPageDesc = sd;
					baldur_a840_set_status_page(sva);
				} else {
					sd->complete();
					sd->release();
				}
			} else if (sd) {
				sd->release();
			}
		}
		IOBufferMemoryDescriptor *retDesc = gStatusPageDesc;
		if (retDesc) retDesc->retain();
		IOLockUnlock(sl);
		if (!retDesc) {
			leaveOp();
			return kIOReturnNoMemory;
		}
		*memory = retDesc;
		*options = (*options & ~kIOMapCacheMask) | kIOMapReadOnly;
		leaveOp();
		return kIOReturnSuccess;
	}
	uint64_t pa = 0, bytes = 0;
	void *backing = nullptr;
	if (type < 1 || type > BALDUR_GPU_TOKENS ||
	    baldur_a840_token_begin(c, type, &pa, &bytes, &backing)) {
		leaveOp();
		return kIOReturnBadArgument;
	}
	IOLockLock(lock_);
	IOMemoryDescriptor *md = views_ ? views_[type - 1] : nullptr;
	if (md != nullptr) {
		md->retain();
	}
	IOLockUnlock(lock_);
	IOMemoryDescriptor *installed = nullptr;
	if (md == nullptr) {
		IOMemoryDescriptor *created = backing != nullptr
		    ? baldur_build_phys_view(static_cast<IOMemoryDescriptor *>(backing), bytes)
		    : IOMemoryDescriptor::withPhysicalAddress(
		          (IOPhysicalAddress)pa, (IOByteCount)bytes, kIODirectionInOut);
		if (created == nullptr) {
			baldur_a840_token_end(c, type, nullptr);
			leaveOp();
			return kIOReturnNoMemory;
		}
		IOLockLock(lock_);
		if (closing_ || views_ == nullptr) {
			IOLockUnlock(lock_);
			created->release();
			baldur_a840_token_end(c, type, nullptr);
			leaveOp();
			return kIOReturnNotReady;
		}
		if (views_[type - 1] == nullptr) {
			views_[type - 1] = created;
			installed = created;
			md = created;
			md->retain();
			IOLockUnlock(lock_);
		} else {
			md = views_[type - 1];
			md->retain();
			IOLockUnlock(lock_);
			created->release();
		}
	}
	bool stillLeased = false;
	baldur_a840_token_end(c, type, &stillLeased);
	if (!stillLeased) {
		IOMemoryDescriptor *stale = nullptr;
		if (installed != nullptr) {
			IOLockLock(lock_);
			if (views_ != nullptr && views_[type - 1] == installed) {
				stale = views_[type - 1];
				views_[type - 1] = nullptr;
			}
			IOLockUnlock(lock_);
		}
		releaseViewUnlocked(stale);
		md->release();
		leaveOp();
		return kIOReturnBadArgument;
	}
	*memory = md;
	*options = (*options & ~kIOMapCacheMask) | kIOMapWriteCombineCache;
	leaveOp();
	return kIOReturnSuccess;
}

/* Exact input and output sizes per method (NativeAdrenoABI.h v2); 0xffff = not supported. */
static const uint16_t baldur_gpu_sizes[NativeAdrenoMethodSubmitManifest + 1][2] = {
	{ 0xffff, 0xffff },
	{ 0, sizeof(NativeAdrenoAbiParams) },
	{ sizeof(NativeAdrenoAbiBoAlloc), sizeof(NativeAdrenoAbiBoAllocReply) },
	{ sizeof(NativeAdrenoAbiBoMap), sizeof(NativeAdrenoAbiBoMapReply) },
	{ sizeof(NativeAdrenoAbiBoFree), 0 },
	{ sizeof(NativeAdrenoAbiSubmit), sizeof(NativeAdrenoAbiSubmitReply) },
	{ sizeof(NativeAdrenoAbiWaitFence), 0 },
	{ 0, sizeof(NativeAdrenoAbiTimestamp) },
	{ 0, sizeof(NativeAdrenoAbiStatus) },
	{ sizeof(NativeAdrenoAbiMetadata), 0 },
	{ sizeof(NativeAdrenoAbiMetadata), sizeof(NativeAdrenoAbiMetadata) },
	{ sizeof(NativeAdrenoAbiQueue), sizeof(NativeAdrenoAbiQueueReply) },
	{ sizeof(NativeAdrenoAbiQueue), 0 },
	{ sizeof(NativeAdrenoAbiBoCpuMap), sizeof(NativeAdrenoAbiBoCpuMapReply) },
	{ sizeof(NativeAdrenoAbiBoCpuUnmap), 0 },
	{ 0, sizeof(NativeAdrenoAbiDeviceInfo) },
	{ sizeof(NativeAdrenoAbiBoImport), sizeof(NativeAdrenoAbiBoAllocReply) },
	{ sizeof(NativeAdrenoAbiPriority), 0 },
	{ sizeof(NativeAdrenoAbiNote), 0 },
	{ sizeof(NativeAdrenoAbiSubmitManifest), sizeof(NativeAdrenoAbiSubmitReply) },
};

IOReturn
AGXDeviceUserClient::method(int client, uint32_t m, const uint8_t *in, uint32_t in_len, uint8_t *out, uint32_t out_len)
{
	if (m > NativeAdrenoMethodSubmitManifest || baldur_gpu_sizes[m][0] == 0xffff) {
		return kIOReturnUnsupported;
	}
	const bool submitAlt = (m == NativeAdrenoMethodSubmit) &&
	    (in_len == sizeof(NativeAdrenoAbiSubmitScoped) || in_len == BALDUR_GPU_SUBMIT16_BYTES);
	if ((in_len != baldur_gpu_sizes[m][0] && !submitAlt) || out_len != baldur_gpu_sizes[m][1]) {
		return kIOReturnBadArgument;
	}
	switch (m) {
	case NativeAdrenoMethodQuery: {
		NativeAdrenoAbiParams p = {
			NativeAdrenoAbiVersion,
			baldur_a840_input_bits(),
			36u,
			(uint32_t)NativeAdrenoParamsHostImport | (uint32_t)NativeAdrenoParamsStatusPage |
			    (baldur_a840_writers_enabled() ? (uint32_t)NativeAdrenoParamsSubmitManifest : 0u),
			BALDUR_MAX_BO_BYTES
		};
		memcpy(out, &p, sizeof(p));
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodBoAlloc: {
		NativeAdrenoAbiBoAlloc a;
		NativeAdrenoAbiBoAllocReply r = { 0 };
		memcpy(&a, in, sizeof(a));
		if (a.contiguous > 1) {
			return kIOReturnBadArgument;
		}
		int err = baldur_a840_bo_alloc(client, a.bytes, a.align_log2, &r.handle);
		if (err == ENOMEM && a.contiguous == 0 && baldur_a840_paged_bo_enabled() &&
		    baldur_a840_bo_has_slot()) {
			const uint64_t limit = UINT64_C(1) << 36;
			const char *failStage = "desc_null";
			IOBufferMemoryDescriptor *desc = nullptr;
			if (a.bytes <= (16ull << 20)) {
				desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
				    kernel_task,
				    static_cast<IOOptionBits>(kIODirectionInOut) |
				        static_cast<IOOptionBits>(kIOMemoryMapperNone),
				    static_cast<mach_vm_size_t>(a.bytes),
				    (limit - 1ull) & ~static_cast<uint64_t>(PAGE_MASK));
			}
			if (desc == nullptr && a.bytes <= (64ull << 20)) {
				/* Retry unconstrained kernel-wired allocation for medium buffers; every
				 * physical page is verified below against the 36-bit SMMU output limit. */
				desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
				    kernel_task,
				    static_cast<IOOptionBits>(kIODirectionInOut) |
				        static_cast<IOOptionBits>(kIOMemoryMapperNone),
				    static_cast<mach_vm_size_t>(a.bytes),
				    0);
			}
			if (desc == nullptr) {
				/* Large (>64 MiB, up to 256 MiB) non-contiguous buffers exceed XNU's
				 * non-pageable kernel_map single-allocation cap. Back them with a
				 * TASK_NULL kIOMemoryPageable zero-filled VM object wired on prepare(),
				 * consuming zero KVA and mapping to userspace via baldur_build_phys_view. */
				desc = IOBufferMemoryDescriptor::inTaskWithOptions(
				    TASK_NULL,
				    static_cast<IOOptionBits>(kIODirectionInOut) |
				        static_cast<IOOptionBits>(kIOMemoryPageable) |
				        static_cast<IOOptionBits>(kIOMemoryMapperNone),
				    static_cast<mach_vm_size_t>(a.bytes),
				    static_cast<mach_vm_size_t>(PAGE_SIZE));
			}
			if (desc != nullptr) {
				if (desc->prepare() == kIOReturnSuccess) {
					const uint32_t n = (uint32_t)(a.bytes >> 12);
					uint64_t *pages = (uint64_t *)IOMallocData(n * sizeof(uint64_t));
					bool ok = (pages != nullptr && desc->getLength() == a.bytes &&
					    baldur_import_pages(desc, 0, false, pages, n));
					if (!ok) failStage = pages ? "import_pages" : "pages_oom";
					for (uint32_t i = 0; ok && i < n; ++i) {
						if (pages[i] >= limit) {
							ok = false;
							failStage = "pa_limit";
						}
					}
					if (ok) {
						if (void *kv = desc->getBytesNoCopy()) {
							bzero(kv, static_cast<size_t>(a.bytes));
						}
						baldur_a840_flush_pages(pages, n);
						err = baldur_a840_bo_alloc_paged(client, pages, n, desc, &r.handle);
						if (err != 0) failStage = "register";
					}
					if (err != 0) {
						if (pages) IOFreeData(pages, n * sizeof(uint64_t));
						baldur_a840_release_ref(desc, false);
					}
				} else {
					failStage = "prepare";
					desc->release();
				}
			}
			if (err != 0) {
				baldur_a840_bo_paged_fail();
				static uint32_t pfail_logs = 0;
				if (++pfail_logs <= 8u) {
					uc_log("[BALDUR-A840-UC] paged BO fail #%u c=%d bytes=%llu align=%u stage=%s err=%d\n",
					    pfail_logs, client, (unsigned long long)a.bytes, a.align_log2, failStage, err);
				}
			}
		}
		memcpy(out, &r, sizeof(r));
		return baldur_gpu_ret(err);
	}
	case NativeAdrenoMethodBoMap: {
		NativeAdrenoAbiBoMap a;
		memcpy(&a, in, sizeof(a));
		if (a.reserved || a.writeback || a.shareability != 2) {
			return kIOReturnUnsupported;
		}
		NativeAdrenoAbiBoMapReply r = { a.iova };
		memcpy(out, &r, sizeof(r));
		return baldur_gpu_ret(baldur_a840_bo_map(client, a.handle, a.iova, a.permissions));
	}
	case NativeAdrenoMethodBoFree: {
		NativeAdrenoAbiBoFree a;
		memcpy(&a, in, sizeof(a));
		return baldur_gpu_ret(baldur_a840_bo_free(client, a.handle));
	}
	case NativeAdrenoMethodSubmitManifest:
	case NativeAdrenoMethodSubmit: {
		const void *accesses = nullptr;
		uint32_t count = 0;
		bool complete = false;
		if (m == NativeAdrenoMethodSubmitManifest) {
			if (!baldur_a840_writers_enabled()) return kIOReturnUnsupported;
			uint32_t flags;
			memcpy(&flags, in + offsetof(NativeAdrenoAbiSubmitManifest, manifest_flags), sizeof(flags));
			memcpy(&count, in + offsetof(NativeAdrenoAbiSubmitManifest, access_count), sizeof(count));
			if (!(flags & NativeAdrenoManifestFlagHasManifest) ||
			    (flags & (NativeAdrenoManifestFlagHasCpuTags | ~NativeAdrenoManifestFlagKnownMask)) ||
			    count > NativeAdrenoAbiMaxManifestLegacyAccesses) return kIOReturnBadArgument;
			accesses = in + offsetof(NativeAdrenoAbiSubmitManifest, accesses);
			complete = (flags & NativeAdrenoManifestFlagComplete) &&
			    !(flags >> NativeAdrenoManifestReasonShift);
			/* The tail is not an array of indirect buffers. */
			in_len = sizeof(NativeAdrenoAbiSubmit);
		}
		NativeAdrenoAbiSubmit a;
		const size_t head = offsetof(NativeAdrenoAbiSubmit, buffers);
		memcpy(&a, in, head);
		const uint32_t max = (uint32_t)((in_len - head) / sizeof(NativeAdrenoAbiSubmitBuffer));
		if (!a.buffer_count || a.buffer_count > max || a.queue > 1) {
			return kIOReturnBadArgument;
		}
		if (a.reserved != 0) {
			if (accesses || (a.reserved & NativeAdrenoSubmitScopedImports) == 0 ||
			    (a.reserved & ~(NativeAdrenoSubmitScopedImports | NativeAdrenoSubmitScopedImportMask)) != 0) {
				return kIOReturnBadArgument;
			}
			const uint32_t import_count = a.reserved & NativeAdrenoSubmitScopedImportMask;
			if (import_count > max - a.buffer_count) {
				return kIOReturnBadArgument;
			}
		}
		if (a.wait_fence && baldur_a840_wait(a.wait_fence, a.wait_timeout_ns)) {
			return kIOReturnTimeout;
		}
		/* externalMethod accepts inline inputs only. Consume just the IBs, not trailing imports. */
		NativeAdrenoAbiSubmitReply r = { 0 };
		const int err = baldur_a840_submit_traced(client, in + head, a.buffer_count, &r.fence,
		    accesses, count, complete);
		memcpy(out, &r, sizeof(r));
		return baldur_gpu_ret(err);
	}
	case NativeAdrenoMethodWaitFence: {
		NativeAdrenoAbiWaitFence a;
		memcpy(&a, in, sizeof(a));
		return baldur_gpu_ret(baldur_a840_wait(a.fence, a.timeout_ns));
	}
	case NativeAdrenoMethodGetStatus: {
		NativeAdrenoAbiStatus r = { 0, 0 };
		baldur_a840_status_counts(&r.faults, &r.suspends);
		memcpy(out, &r, sizeof(r));
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodGetTimestamp: {
		NativeAdrenoAbiTimestamp r = { baldur_a840_timestamp() };
		memcpy(out, &r, sizeof(r));
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodSetMetadata:
	case NativeAdrenoMethodGetMetadata: {
		NativeAdrenoAbiMetadata a;
		memcpy(&a, in, sizeof(a));
		bool set = m == NativeAdrenoMethodSetMetadata;
		if (a.reserved || (set && a.bytes > NativeAdrenoAbiMetadataBytes)) {
			return kIOReturnBadArgument;
		}
		uint32_t len = set ? a.bytes : 0;
		int err = baldur_a840_bo_meta(client, a.handle, set, a.text, &len);
		if (set && err == EINVAL && a.bytes > 0) {
			static uint32_t meta_logs = 0;
			if (++meta_logs <= 128u) {
				char pname[32] = {};
				proc_selfname(pname, sizeof(pname));
				uc_log("[BALDUR-A840-META] %s: %.*s\n", pname, (int)a.bytes, a.text);
			}
		}
		if (!set && !err) {
			if (len > a.bytes) {
				return kIOReturnNoSpace;
			}
			a.bytes = len;
			memcpy(out, &a, sizeof(a));
		}
		return baldur_gpu_ret(err);
	}
	case NativeAdrenoMethodCreateQueue: {
		NativeAdrenoAbiQueue a;
		memcpy(&a, in, sizeof(a));
		if (a.queue != 0) {
			return kIOReturnBadArgument;
		}
		NativeAdrenoAbiQueueReply r = { 1 };
		memcpy(out, &r, sizeof(r));
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodCloseQueue: {
		NativeAdrenoAbiQueue a;
		memcpy(&a, in, sizeof(a));
		if (a.queue != 1) {
			return kIOReturnBadArgument;
		}
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodBoCpuMap: {
		NativeAdrenoAbiBoCpuMap a;
		NativeAdrenoAbiBoCpuMapReply r = { 0, 0, 0 };
		uint32_t leases = 0;
		memcpy(&a, in, sizeof(a));
		int err = baldur_a840_bo_lease(client, a.handle, 1, &r.token, &r.bytes, &leases);
		memcpy(out, &r, sizeof(r));
		return baldur_gpu_ret(err);
	}
	case NativeAdrenoMethodBoCpuUnmap: {
		NativeAdrenoAbiBoCpuUnmap a;
		uint32_t token = 0, leases = 0;
		memcpy(&a, in, sizeof(a));
		if (a.reserved) {
			return kIOReturnBadArgument;
		}
		int err = baldur_a840_bo_unmap_lease(client, a.handle, a.token, &token, &leases);
		if (!err && !leases && token >= 1 && token <= BALDUR_GPU_TOKENS) {
			IOMemoryDescriptor *view = nullptr;
			IOLockLock(lock_);
			if (views_ != nullptr) {
				view = views_[token - 1];
				views_[token - 1] = nullptr;
			}
			IOLockUnlock(lock_);
			releaseViewUnlocked(view);
		}
		return baldur_gpu_ret(err);
	}
	case NativeAdrenoMethodBoImport: {
		NativeAdrenoAbiBoImport a;
		NativeAdrenoAbiBoAllocReply r = { 0 };
		memcpy(&a, in, sizeof(a));
		if (!a.bytes || ((a.address | a.bytes) & 0xfff) || a.bytes > BALDUR_MAX_BO_BYTES ||
		    a.address > UINT64_MAX - a.bytes) {
			return kIOReturnBadArgument;
		}
		IOByteCount offset = 0;
		bool panelTail = false;
		IOMemoryDescriptor *md = nullptr;
#if BALDUR_A840_GOP_PRESENTER
		IOReturn lookup = baldur_find_scanout(native_gop_handoff_memory(), task_, a.address, a.bytes, &md, &offset, &panelTail);
		if (lookup == kIOReturnSuccess && !md && &baldur_dp_scanout_memory) {
			lookup = baldur_find_scanout(baldur_dp_scanout_memory(), task_, a.address, a.bytes, &md, &offset, nullptr);
		}
		if (lookup != kIOReturnSuccess) {
			return lookup;
		}
#endif
		const bool scanout = md != nullptr;
		bool readonly = false;
		if (!scanout) {
			md = IOMemoryDescriptor::withAddressRange((mach_vm_address_t)a.address,
			    (mach_vm_size_t)a.bytes, kIODirectionInOut, task_);
			if (md == nullptr) {
				return kIOReturnNoMemory;
			}
			IOReturn ret = md->prepare();
			if (ret == KERN_PROTECTION_FAILURE) {
				md->release();
				md = IOMemoryDescriptor::withAddressRange((mach_vm_address_t)a.address,
				    (mach_vm_size_t)a.bytes, kIODirectionOut, task_);
				if (md == nullptr) {
					return kIOReturnNoMemory;
				}
				ret = md->prepare();
				readonly = true;
			}
			if (ret != kIOReturnSuccess) {
				md->release();
				return ret;
			}
		}
		const uint32_t n = (uint32_t)(a.bytes >> 12);
		uint64_t *pages = (uint64_t *)IOMallocData(n * sizeof(uint64_t));
		int err = !pages ? ENOMEM :
		    !baldur_import_pages(md, offset, panelTail, pages, n) ? EINVAL :
		    baldur_a840_bo_import(client, pages, n, md, readonly, scanout, &r.handle);
		if (err) {
			if (pages) IOFreeData(pages, n * sizeof(uint64_t));
			baldur_a840_release_ref(md, scanout);
		}
		if (scanout) {
			uc_log("[BALDUR-A840-UC] client %d scanout import pages=%u err=%d panelTail=%u\n", client, n, err, (unsigned)panelTail);
		}
		memcpy(out, &r, sizeof(r));
		return baldur_gpu_ret(err);
	}
	case NativeAdrenoMethodGetDeviceInfo: {
		NativeAdrenoAbiDeviceInfo d = {};
		d.chip_id = baldur_a840_chip_id();
		d.gmem_bytes = 18u << 20;
		d.gmem_base = 64ull << 20;
		d.uche_trap_base = 0x1fffffffff000ull;
		baldur_a840_window(client, &d.va_start, &d.va_size);
		d.highest_bank_bit = 16;
		d.ubwc_swizzle = 6;
		d.macrotile_mode = 1;
		d.ubwc_version = 6;
		d.flags = NativeAdrenoDeviceClientIova;
		memcpy(out, &d, sizeof(d));
		return kIOReturnSuccess;
	}
	case NativeAdrenoMethodSetPriority:
	case NativeAdrenoMethodNote:
		return kIOReturnSuccess;
	}
	return kIOReturnUnsupported;
}

IOReturn
AGXDeviceUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target, __unused void *reference)
{
	if (glSurfaceOnly_) {
		return handleGlSurfaceMethod(selector, args);
	}
	if (!args || args->scalarInputCount || args->scalarOutputCount ||
	    args->structureInputDescriptor != nullptr || args->structureOutputDescriptor != nullptr) {
		return kIOReturnBadArgument;
	}
	int c = -1;
	if (!enterOp(&c)) {
		return kIOReturnNotReady;
	}
	const uint8_t *in = (const uint8_t *)args->structureInput;
	uint32_t in_len = args->structureInputSize, m = selector, magic = 0;
	if (in_len >= 8) {
		memcpy(&magic, in, 4);
	}
	if (magic == BALDUR_GPU_TUNNEL) {
		memcpy(&m, in + 4, 4);
		in += 8;
		in_len -= 8;
		if (m == BALDUR_GPU_PROBE) {
			args->structureOutputSize = 0;
			leaveOp();
			return kIOReturnSuccess;
		}
	}
	uint8_t out[sizeof(NativeAdrenoAbiMetadata)];
	uint32_t out_len = args->structureOutputSize;
	if (out_len > sizeof(out)) {
		leaveOp();
		return kIOReturnBadArgument;
	}
	IOReturn ret = method(c, m, in, in_len, out, out_len);
	if (ret == kIOReturnSuccess && out_len) {
		memcpy(args->structureOutput, out, out_len);
	}
	if (ret == kIOReturnTimeout && m == NativeAdrenoMethodWaitFence) {
		NativeAdrenoAbiWaitFence w = { 0, 0 };
		if (in_len >= sizeof(w)) {
			memcpy(&w, in, sizeof(w));
		}
		static uint32_t polls, waits;
		if (w.timeout_ns > 0 && w.timeout_ns <= 2000000ull) {
			if ((++polls % 1000) == 1) {
				uc_log("[BALDUR-A840-UC] client %d short fence polls timed out %u times\n", c, polls);
			}
		} else if (++waits <= 20 || (waits % 100) == 0) {
			uc_log("[BALDUR-A840-UC] client %d fence %llu timeout %llu ms (%u long waits)\n",
			    c, (unsigned long long)w.fence,
			    (unsigned long long)(w.timeout_ns / 1000000ull), waits);
		}
	} else if (ret != kIOReturnSuccess) {
		uc_log("[BALDUR-A840-UC] client %d method %u in %u out %u -> 0x%x\n", c, m, in_len, out_len,
		    (unsigned)ret);
	}
	leaveOp();
	return ret;
}

class BaldurAdrenoGpu : public IOService {
	OSDeclareDefaultStructors(BaldurAdrenoGpu);

public:
	bool start(IOService *provider) override;
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
	    IOUserClient **handler) override;
};

OSDefineMetaClassAndStructors(BaldurAdrenoGpu, IOService);

static BaldurAdrenoGpu *gPublishedGpu = nullptr;

bool
BaldurAdrenoGpu::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setName("NativeAdrenoGpu");
#if BALDUR_A840_GOP_PRESENTER
	setProperty("NativeSandboxGrantProcess", "baldur-rotate");
#endif
	setProperty("NativeAdrenoCoherentImports", 0ULL, 32);
	setProperty("NativeAdrenoImportClean", 1ULL, 32);
	registerService();
	uc_log("[BALDUR-A840-UC] BaldurAdrenoGpu registered as NativeAdrenoGpu (ABI v%u, 128/160-IB)\n",
	    (unsigned)NativeAdrenoAbiVersion);
	return true;
}

IOReturn
BaldurAdrenoGpu::newUserClient(task_t owningTask, void *securityID, UInt32 type,
    OSDictionary *properties, IOUserClient **handler)
{
	return baldur_a840_new_client(this, owningTask, securityID, type, properties, handler);
}

extern "C" IOService *
baldur_a840_published_service(void)
{
	return __atomic_load_n(&gPublishedGpu, __ATOMIC_ACQUIRE);
}

extern "C" IOReturn
baldur_a840_new_client(IOService *owner, task_t owningTask, void *securityID,
    UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
	(void)properties;
	if (handler) {
		*handler = nullptr;
	} else {
		return kIOReturnBadArgument;
	}
	if ((type & 0xffff0000u) == 0x41470000u) {
		static uint32_t mark_logs = 0;
		if (++mark_logs <= 128u) {
			char mname[32] = {};
			proc_selfname(mname, sizeof(mname));
			uc_log("[BALDUR-A840-MARK] %s 0x%04x\n", mname, (unsigned)(type & 0xffffu));
		}
		return kIOReturnUnsupported;
	}
	if (owningTask != kernel_task &&
	    (type == kBaldurGlSurfaceOpenType0 || type == kBaldurGlSurfaceOpenType2)) {
		if (!baldur_gl_surface_lock()) {
			return kIOReturnNoMemory;
		}
		AGXDeviceUserClient *uc = OSTypeAlloc(AGXDeviceUserClient);
		if (uc == nullptr || !uc->initWithTask(owningTask, securityID, type)) {
			if (uc != nullptr) uc->release();
			return kIOReturnNoMemory;
		}
		uc->client_ = -1;
		uc->task_ = owningTask;
		uc->glSurfaceOnly_ = true;
		uc->setProperty("NativeSandboxGrant", kOSBooleanTrue);
		if (!uc->attach(owner) || !uc->start(owner)) {
			uc->detach(owner);
			uc->clientClose();
			uc->release();
			return kIOReturnError;
		}
		*handler = uc;
		return kIOReturnSuccess;
	}
	if (type != BALDUR_GPU_OPEN_TYPE) {
		return kIOReturnUnsupported;
	}
	int c = baldur_a840_open();
	if (c < 0) {
		uc_log("[BALDUR-A840-UC] open refused (GPU not ready or no free window)\n");
		return kIOReturnNotReady;
	}
	AGXDeviceUserClient *uc = OSTypeAlloc(AGXDeviceUserClient);
	void *views = IOMallocZero(BALDUR_GPU_TOKENS * sizeof(IOMemoryDescriptor *));
	IOLock *lock = IOLockAlloc();
	if (uc == nullptr || views == nullptr || lock == nullptr || !uc->initWithTask(owningTask, securityID, type)) {
		if (lock != nullptr) {
			IOLockFree(lock);
		}
		if (views != nullptr) {
			IOFree(views, BALDUR_GPU_TOKENS * sizeof(IOMemoryDescriptor *));
		}
		if (uc != nullptr) {
			uc->release();
		}
		baldur_a840_close(c);
		return kIOReturnNoMemory;
	}
	uc->client_ = c;
	uc->task_ = owningTask;
	uc->views_ = (IOMemoryDescriptor **)views;
	uc->lock_ = lock;
	if (!uc->attach(owner) || !uc->start(owner)) {
		uc->detach(owner);
		uc->clientClose();
		uc->release();
		return kIOReturnError;
	}
	char name[32] = {};
	proc_selfname(name, sizeof(name));
	uc_log("[BALDUR-A840-UC] client %d opened by %s through %s\n", c, name, owner->getMetaClass()->getClassName());
	*handler = uc;
	return kIOReturnSuccess;
}

extern "C" void
baldur_a840_uc_publish(void)
{
	static uint32_t started = 0;
	if (__atomic_exchange_n(&started, 1u, __ATOMIC_ACQ_REL)) {
		return;
	}
	IOService *root = IOService::getServiceRoot();
	BaldurAdrenoGpu *gpu = OSTypeAlloc(BaldurAdrenoGpu);
	if (gpu != nullptr) {
		if (!gpu->init() || root == nullptr || !gpu->attach(root) || !gpu->start(root)) {
			uc_log("[BALDUR-A840-UC] BaldurAdrenoGpu start failed\n");
			gpu->release();
		} else {
			__atomic_store_n(&gPublishedGpu, gpu, __ATOMIC_RELEASE);
		}
	}
}

extern "C" void
baldur_a840_release_ref(void *ref, bool scanout)
{
	IOMemoryDescriptor *md = (IOMemoryDescriptor *)ref;
	if (md != nullptr) {
		if (!scanout) {
			md->complete();
		}
		md->release();
	}
}

extern "C" void
baldur_a840_io_free_data(void *ptr, uint32_t len)
{
	if (ptr && len) {
		IOFreeData(ptr, (vm_size_t)len);
	}
}

extern "C" uint64_t
baldur_a840_alloc_contig(uint64_t bytes, uint64_t *pa)
{
	if (!bytes || !pa) {
		return 0;
	}
	const uint64_t allocBytes = (bytes + static_cast<uint64_t>(PAGE_MASK)) & ~static_cast<uint64_t>(PAGE_MASK);
	/* Keep below XNU k27 vm_map_kernel_max_simple_mappable_size (2 GiB - PAGE_SIZE) and within 36-bit SMMU OAS. */
	if (allocBytes == 0 || allocBytes >= ((UINT64_C(2) << 30) - static_cast<uint64_t>(PAGE_SIZE))) {
		return 0;
	}
	const uint64_t limit = UINT64_C(1) << 36;
	IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task,
	    static_cast<IOOptionBits>(kIODirectionInOut) |
	        static_cast<IOOptionBits>(kIOMemoryMapperNone) |
	        static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
	    static_cast<mach_vm_size_t>(allocBytes),
	    (limit - 1ull) & ~static_cast<uint64_t>(PAGE_MASK));
	if (desc == nullptr) {
		return 0;
	}
	if (desc->prepare() != kIOReturnSuccess) {
		desc->release();
		return 0;
	}
	IOByteCount segLen = 0, tailLen = 0;
	const addr64_t first = desc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
	const addr64_t last = desc->getPhysicalSegment(static_cast<IOByteCount>(allocBytes - 4096ull),
	    &tailLen, kIOMemoryMapperNone);
	void *virt = desc->getBytesNoCopy();
	if (!first || (first & 4095ull) || !virt || (reinterpret_cast<uintptr_t>(virt) & 4095ull) ||
	    last != first + allocBytes - 4096ull || first >= limit || allocBytes > limit - first ||
	    desc->getLength() != allocBytes) {
		(void)desc->complete();
		desc->release();
		return 0;
	}
	bzero(virt, static_cast<size_t>(allocBytes));
	/* Permanently wired for the lifetime of the kernel GPU driver (mirrors KMA_PERMANENT). */
	*pa = static_cast<uint64_t>(first);
	return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(virt));
}

extern "C" uint32_t
baldur_a840_read_paged_u32(void *ref, uint64_t off, uint64_t pa)
{
	IOBufferMemoryDescriptor *desc = static_cast<IOBufferMemoryDescriptor *>(ref);
	if (!desc || !pa || (off & 3ull) || off > desc->getLength() || desc->getLength() - off < 4ull) {
		return 0;
	}
	const uint8_t *base = static_cast<const uint8_t *>(desc->getBytesNoCopy());
	if (!base) {
		return 0;
	}
	flush_dcache64(static_cast<addr64_t>(pa), 4u, TRUE);
	const uint32_t val = *reinterpret_cast<const volatile uint32_t *>(base + off);
	flush_dcache64(static_cast<addr64_t>(pa), 4u, TRUE);
	return val;
}
