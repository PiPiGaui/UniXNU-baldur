// SPDX-License-Identifier: BSD-2-Clause-Patent
// BALDUR macOS 27 GopFramebuffer observation and surface hooks (pl21).
//
// NativeLegacyDisplay.cpp calls these as plain C hooks. On iPadOS they came from
// the reference device's probe unit and from the family's own helpers; the macOS 27
// family helpers are prelinked kext functions this board cannot bind by address, so
// the IOSurface accessors are decoded from the reviewed 26C5035r stubs (six leaf
// loads: descriptor 0x30, width 0x58, height 0x60, stride 0x68, format 0x80,
// planes 0x98).
//
// pl47 turns the IOAV, vsync, refresh and swap-info hooks from no-ops into calls
// into the *live* IOAVFamily / IOMobileFramebufferLegacy code. Every target is
// derived from the runtime image itself (live metaclass minus the fixture VA) and
// checked before use, so a fileset that moves the code degrades to the pl46
// down-grade instead of trapping.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSet.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <ptrauth.h>
#include "GopDisplayLayout.h"
#include "GopDisplayTraits.h"
#include "NativeGOPWire.h"

namespace {
/* IOMobileFramebufferLegacy instance +0x2380 (26C5035r): the word
 * set_hotPlug_state_gated() stores and get_digital_out_state_gated() reads. */
constexpr unsigned kLegacyHotPlugState = 0x2380;

volatile uint64_t gFrames;
volatile uint64_t gTransfers;
volatile uint64_t gRetirements;
volatile uint64_t gVsyncSends;
volatile uint64_t gVsyncDelivered;
volatile uint64_t gHotplugSends;
volatile uint64_t gSwapInfoSends;
volatile uint64_t gSwapInfoDelivered;
volatile uint64_t gIoavRequests;
volatile uint64_t gIoavTimings;
volatile uint64_t gIoavColors;
volatile uint64_t gRejectedSurfaces;
volatile uint64_t gClientEntries;
volatile uint64_t gGuardHits;

/* pl52: one-shot latches. Every hook below fires hundreds of times per second
 * once the compositor is live, so each of the first occurrences prints once and
 * the totals are read back through the CDC "disp" verb instead. */
bool gClientLogged;
bool gClientObservedLogged;
bool gModeLogged[7];
bool gAcceptLogged;
bool gRejectLogged;
bool gSurfaceLogged;
bool gTransferOkLogged;
bool gTransferFailLogged;
bool gFrameLogged;
bool gRetireLogged;
uint32_t gSwapStagesSeen;

/* Relative positions in thousandths of the active image. Keep samples outside
 * the password field and report counts, never pixel values or addresses. */
struct PixelSampleRegion {
    const char *name;
    uint16_t left, right, top, bottom;
};
constexpr PixelSampleRegion kPixelSampleRegions[] = {
    {"upper-center", 420, 580, 70, 280},
    {"menu-right", 850, 985, 4, 19},
    {"center", 400, 600, 325, 420},
    {"background", 50, 180, 320, 820},
};
constexpr unsigned kPixelSampleGrid = 4;
constexpr unsigned kPixelSamplesPerRegion = kPixelSampleGrid * kPixelSampleGrid;
constexpr unsigned kPixelSampleRegionCount = sizeof(kPixelSampleRegions) / sizeof(*kPixelSampleRegions);
constexpr unsigned kPixelSampleCount = kPixelSampleRegionCount * kPixelSamplesPerRegion;
struct PixelSampleCounts {
    unsigned sourceBlack, scanoutBlack, sourceGreen, scanoutGreen;
    unsigned sourceChanged, scanoutMismatch;
};
struct PixelSampleResult {
    uint64_t frame, timeUs, sourceStride, sourceOffset, scanoutStride;
    uint32_t format, width, height;
    PixelSampleCounts counts[kPixelSampleRegionCount];
};
uint32_t gPixelSampleEnabled;
uint64_t gPixelSampleFrame;
uint32_t gPixelSampleLocked;
PixelSampleResult gPixelSampleResult;
uint64_t gPixelSampleReports;
uint64_t gPixelSampleChangedFrames;
uint64_t gPixelSampleMismatchFrames;

bool pixelSampleLayout(const volatile void *address, uint64_t length, uint64_t stride,
                       uint32_t width, uint32_t height)
{
    const uint64_t rowBytes = uint64_t(width) * sizeof(uint32_t);
    return address && width && height && rowBytes <= length && rowBytes <= stride &&
           height - 1 <= (length - rowBytes) / stride && length <= UINTPTR_MAX - uintptr_t(address);
}

void pixelSamplePoint(unsigned region, unsigned point, uint32_t width, uint32_t height,
                      uint64_t &x, uint64_t &y)
{
    const auto &r = kPixelSampleRegions[region];
    const unsigned column = point % kPixelSampleGrid;
    const unsigned row = point / kPixelSampleGrid;
    x = uint64_t(width) * (r.left + (r.right - r.left) * column / (kPixelSampleGrid - 1)) / 1000;
    y = uint64_t(height) * (r.top + (r.bottom - r.top) * row / (kPixelSampleGrid - 1)) / 1000;
}

bool pixelSampleBlack(uint32_t pixel)
{
    return (pixel & 0x00f8f8f8u) == 0;
}

bool pixelSampleGreen(uint32_t pixel)
{
    const unsigned red = (pixel >> 16) & 0xff;
    const unsigned green = (pixel >> 8) & 0xff;
    const unsigned blue = pixel & 0xff;
    return green >= 32 && green > red + 16 && green > blue + 16;
}

bool lockPixelSampleResult()
{
    return !__atomic_exchange_n(&gPixelSampleLocked, 1, __ATOMIC_ACQUIRE);
}

void unlockPixelSampleResult()
{
    __atomic_store_n(&gPixelSampleLocked, 0, __ATOMIC_RELEASE);
}

constexpr unsigned kFrameWidth = 120;
constexpr unsigned kFrameHeight = 75;
enum FrameState : uint32_t { kFrameIdle, kFrameArmed, kFrameCapturing, kFrameReady };
uint32_t gFrameState;
uint32_t gFrameCommandLock;
struct FrameCapture {
    uint64_t timeUs;
    uint32_t id, format, width, height;
    uint16_t source[kFrameHeight][kFrameWidth];
    uint16_t scanout[kFrameHeight][kFrameWidth];
};
// Owned by the kernel-lifetime GOP service, allocated only by the first arm.
FrameCapture *gFrameCapture;

bool frameCaptureRequested()
{
    uint32_t requested = 0;
    return PE_parse_boot_argn("baldur-gop-frame", &requested, sizeof(requested)) && requested == 1;
}

template <typename ReadPixel>
void frameThumbnail(uint16_t (&image)[kFrameHeight][kFrameWidth], uint32_t width, uint32_t height,
                    uint64_t stride, ReadPixel readPixel)
{
    for (unsigned y = 0; y < kFrameHeight; ++y) {
        const uint64_t rowOffset = ((2u * y + 1u) * uint64_t(height) / (2u * kFrameHeight)) * stride;
        for (unsigned x = 0; x < kFrameWidth; ++x) {
            const uint64_t offset = rowOffset + ((2u * x + 1u) * uint64_t(width) / (2u * kFrameWidth)) * 4u;
            const uint32_t pixel = readPixel(offset);
            image[y][x] = uint16_t(((pixel >> 8) & 0xf800u) | ((pixel >> 5) & 0x07e0u) | ((pixel >> 3) & 0x001fu));
        }
    }
}

bool frameReadNumber(const char *&arg, uint32_t &value)
{
    if (*arg < '0' || *arg > '9') return false;
    value = 0;
    do {
        const uint32_t digit = *arg++ - '0';
        if (value > (UINT32_MAX - digit) / 10u) return false;
        value = value * 10u + digit;
    } while (*arg >= '0' && *arg <= '9');
    return true;
}

bool frameReadArgs(const char *arg, uint32_t &id, bool &scanout, uint32_t &row)
{
    if (strncmp(arg, "read ", 5) != 0) return false;
    arg += 5;
    if (!frameReadNumber(arg, id) || *arg++ != ' ') return false;
    scanout = strncmp(arg, "dst ", 4) == 0;
    if (!scanout && strncmp(arg, "src ", 4) != 0) return false;
    arg += 4;
    return frameReadNumber(arg, row) && *arg == '\0' && row < kFrameHeight;
}

void frameCommandError(void (*emit)(const char *, size_t), const char *reason)
{
    char line[80];
    const int bytes = snprintf(line, sizeof(line), "BALDUR FRAME error reason=%s\n", reason);
    if (bytes > 0 && size_t(bytes) < sizeof(line)) emit(line, size_t(bytes));
}

/* The swap lifecycle counters live in the generated NativeLegacyDisplay
 * translation unit (extern "C" globals, so the same link unit resolves them):
 *   native_legacy_swapstat[0..15]  validated, kicks, in-flight, not-ready,
 *                                  no-head, latch-busy, fence waits, copies,
 *                                  blank frames, flips, latches, retires,
 *                                  slow (us), longest (us), total (us), depth
 *   native_legacy_formats[0..9]    'BGRA', '&BGA', 'RGhA', refused, last refused
 *                                  format, direct flips, GPU 8-bit, GPU half,
 *                                  CPU 8-bit, CPU half
 *   native_legacy_direct[0..13]    flips, mapped, map failures, slow latches,
 *                                  longest (us), total (us), released, copies,
 *                                  boot flips, GPU waits, wait total (us),
 *                                  longest wait (us), waits >= 250 ms, >= 8 ms
 *   native_legacy_surfaces[0..13]  distinct surfaces, swaps checked, then
 *                                  allocation/segments/largest for the first four
 * The definitions live in the generated NativeLegacyDisplay translation unit and
 * are declared at file scope below, outside this unnamed namespace: an extern
 * declaration inside an unnamed namespace would acquire internal linkage. */

uintptr_t surfaceField(OSObject *surface, unsigned offset, unsigned width)
{
    uintptr_t value = 0;
    if (!surface) {
        return 0;
    }
    memcpy(&value, (const unsigned char *)surface + offset, width);
    return value;
}

/* ---- pl47: live IOAVFamily element construction ----------------------------
 *
 * NativeLegacyDisplay::publishDisplayAttributes() builds the timing and colour
 * elements macOS reads the display mode from, and publishes "DisplayAttributes"
 * only when both exist. pl46 left both hooks returning nullptr, which is exactly
 * the "display attributes not published" line on COM5.
 *
 * 26C5035r evidence (prelinked IOAVFamily, disassembled from the pl45b image;
 * the fixture addresses below are that image minus its 0xf00000000 image-base
 * difference from the reviewed ABI fixture):
 *
 *   IOAVVideoTimingElement::withData (0xfffffe000a7e8d68) allocates through
 *   gMetaClass.alloc and then calls initWithData through the *live* vtable:
 *     ldr x16,[x0]            ; object vptr, pacda/0xcda1
 *     add x16,x16,#0x170      ; address-point offset
 *     ldr x8,[x16]
 *     blraa x8,x16(0xf722)
 *   i.e. initWithData is virtual at address-point offset 0x170 with slot
 *   diversity 0xf722, so the live table of the allocated object is authoritative.
 *   setColorElements is virtual at address-point offset 0x1a0 with diversity
 *   0x828c (it retains the array into +0x70 and prunes the element IDs).
 *
 *   IOAVVideoColorElement::withCapabilities (0xfffffe000a7e80c0) is NOT virtual:
 *   the 61-word colour vtable (__ZTV21IOAVVideoColorElement .. +0x1e8) contains
 *   neither it nor its initWithData, and the function itself builds an
 *   IOAVVideoColorData on the stack and calls withData/initWithData directly.
 *   It is therefore called at its live text address, after checking the arm64e
 *   prologue, and the returned object's vptr is checked against the live colour
 *   table before it is handed to the display.
 *
 * The slide comes from the two IOAV metaclasses (their fixture addresses are in
 * __DATA, which XnuPrelink does not move): live - fixture must agree for both
 * classes and be page aligned. Nothing here is called unless that holds. */
constexpr uintptr_t kIoavTimingMetaClassFixture = 0xfffffe000cc1c3d8ull;
constexpr uintptr_t kIoavColorMetaClassFixture = 0xfffffe000cc1c3b0ull;
constexpr uintptr_t kIoavTimingVtableFixture = 0xfffffe00084fd1c0ull;
constexpr uintptr_t kIoavColorVtableFixture = 0xfffffe00084fcec0ull;
constexpr uintptr_t kIoavColorFactoryFixture = 0xfffffe000a7e80c0ull;
constexpr uintptr_t kIoavTimingInitWithDataSlot = 0x170;
constexpr uint16_t kIoavTimingInitWithDataDiversity = 0xf722;
constexpr uintptr_t kIoavTimingSetColorElementsSlot = 0x1a0;
constexpr uint16_t kIoavTimingSetColorElementsDiversity = 0x828c;
constexpr uint16_t kMetaClassBaseDiversity = 0xcda1; /* "_ZTV15OSMetaClassBase" */

/* IOMobileFramebufferLegacy 26C5035r senders, same fixture base:
 *   swap_notify_dispatch_gated(self, timestamp, continuous host time, interval)
 *     sends the six-word display-refresh message to the clients queued at +0x2078;
 *     without it the render server never sees a vblank.
 *   setDisplayRefreshProperties(self) publishes IOMFBDisplayRefresh; without it
 *     WindowServer falls back to its own 1/60 s heartbeat.
 *   swap_info_notify_dispatch(self, SwapInfoBlob *) forwards swap statistics. */
constexpr uintptr_t kLegacySwapNotifyDispatchFixture = 0xfffffe000ac2e678ull;
constexpr uintptr_t kLegacyRefreshPropertiesFixture = 0xfffffe000ac329d0ull;
constexpr uintptr_t kLegacySwapInfoDispatchFixture = 0xfffffe000ac2e844ull;
constexpr unsigned kLegacyNotifyObjectOffset = 0x2108;
// 26C5035r, same Legacy family as the adjacent swap senders. See
// UniXNU-sheng/scripts/legacy-display-26C5035r.json and caihong
// PadDpuScanout.inc (padNotifyRelbuf, notification type 7).
constexpr uintptr_t kLegacyRelbufDispatchFixture = 0xfffffe000ac2e780ull;
constexpr unsigned kLegacyRelbufHeadOffset = 0x2098;

bool gIoavProbed;
bool gIoavReady;
bool gIoavSlideValid;
uintptr_t gIoavSlide;
bool gVsyncLogged;
bool gRefreshLogged;
bool gSwapInfoLogged;

const OSMetaClass *ioavMetaClass(const char *className)
{
    const OSSymbol *symbol = OSSymbol::withCString(className);
    if (!symbol) {
        return nullptr;
    }
    const OSMetaClass *meta = OSMetaClass::getMetaClassWithName(symbol);
    symbol->release();
    return meta;
}

/* A PAC-stripped or plain live address of this image: canonical kernel VA. */
bool ioavCanonical(uintptr_t address)
{
    return (address >> 48) == 0xffffull && (address & 1u) == 0;
}

/* Every target below starts with `bti c` (0xd503245f) in 26C5035r. Requiring it
 * proves the computed address is a function entry and not a data word. */
bool ioavTextLooksLive(uintptr_t address)
{
    if (!ioavCanonical(address) || (address & 3u) != 0) {
        return false;
    }
    uint32_t word = 0;
    memcpy(&word, (const void *)address, sizeof(word));
    return word == 0xd503245fu;
}

bool ioavPrepare(void)
{
    if (gIoavProbed) {
        return gIoavReady;
    }
    gIoavProbed = true;
    OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IOAVFamily");
    const OSMetaClass *timing = ioavMetaClass("IOAVVideoTimingElement");
    const OSMetaClass *color = ioavMetaClass("IOAVVideoColorElement");
    printf("BALDUR GopDisplay: IOAV load=%x meta timing=%p color=%p\n",
           loaded, (void *)timing, (void *)color);
    if (!timing || !color) {
        return false;
    }
    uintptr_t timingAddress = (uintptr_t)timing;
    uintptr_t colorAddress = (uintptr_t)color;
    if (!ioavCanonical(timingAddress) || !ioavCanonical(colorAddress)) {
        printf("BALDUR GopDisplay: IOAV metaclass outside the kernel image, attributes stay unpublished\n");
        return false;
    }
    uintptr_t timingSlide = timingAddress - kIoavTimingMetaClassFixture;
    uintptr_t colorSlide = colorAddress - kIoavColorMetaClassFixture;
    if (timingSlide != colorSlide || (timingSlide & 0x3fffull) != 0 ||
        timingSlide > 0x100000000000ull) {
        printf("BALDUR GopDisplay: IOAV slide mismatch %llx/%llx, attributes stay unpublished\n",
               (unsigned long long)timingSlide, (unsigned long long)colorSlide);
        return false;
    }
    gIoavSlide = timingSlide;
    gIoavSlideValid = true;
    gIoavReady = true;
    printf("BALDUR GopDisplay: IOAV slide=%llx\n", (unsigned long long)gIoavSlide);
    return true;
}

/* Authenticate the object's vptr exactly as the family does: ASDA key, address
 * discrimination on `this`, root discriminator 0xcda1. The strip first rejects a
 * word that is not a kernel pointer without authenticating it. */
uintptr_t ioavObjectVtable(OSObject *object)
{
    uintptr_t raw = 0;
    memcpy(&raw, (const void *)object, sizeof(raw));
    uintptr_t stripped = (uintptr_t)ptrauth_strip((void *)raw, ptrauth_key_cxx_vtable_pointer);
    if (!ioavCanonical(stripped) || (stripped & 7u) != 0) {
        return 0;
    }
    uintptr_t vtable = (uintptr_t)ptrauth_auth_data((void *)raw, ptrauth_key_cxx_vtable_pointer,
                                                    ptrauth_blend_discriminator(object, kMetaClassBaseDiversity));
    /* AUTDA of a word signed with another modifier returns a corrupted pointer
     * rather than trapping; the authenticated value must equal the stripped one. */
    if (vtable != stripped) {
        return 0;
    }
    return vtable;
}

/* One live virtual entry: signed with the slot's own address + diversity, then
 * re-signed for this call (the pattern proven in pl45b). */
template <typename Fn>
Fn ioavEntry(uintptr_t vtable, uintptr_t offset, uint16_t diversity)
{
    const volatile uint64_t *slot = (const volatile uint64_t *)(vtable + offset);
    uintptr_t signedEntry = (uintptr_t)slot[0];
    uintptr_t target = (uintptr_t)ptrauth_strip((void *)signedEntry, ptrauth_key_function_pointer);
    if (!ioavCanonical(target) || (target & 3u) != 0) {
        return nullptr;
    }
    void *entry = ptrauth_auth_and_resign((void *)signedEntry, ptrauth_key_function_pointer,
                                          ptrauth_blend_discriminator((void *)(uintptr_t)slot, diversity),
                                          ptrauth_key_function_pointer, 0);
    if ((uintptr_t)ptrauth_strip(entry, ptrauth_key_function_pointer) != target) {
        return nullptr;
    }
    return (Fn)(uintptr_t)entry;
}

template <typename Fn>
Fn legacyFamilyFunction(uintptr_t fixtureAddress)
{
    if (!ioavPrepare() || !gIoavSlideValid) {
        return nullptr;
    }
    uintptr_t address = fixtureAddress + gIoavSlide;
    if (!ioavTextLooksLive(address)) {
        return nullptr;
    }
    return reinterpret_cast<Fn>(
        ptrauth_sign_unauthenticated(reinterpret_cast<void *>(address),
                                     ptrauth_key_function_pointer, 0));
}
}  // namespace

/* Swap lifecycle counters owned by the generated NativeLegacyDisplay object.
 * extern "C" at file scope, because the definitions are extern "C" globals in
 * that translation unit. */
extern "C" {
extern volatile uint32_t native_legacy_swapstat[16];
extern volatile uint32_t native_legacy_formats[10];
extern volatile uint32_t native_legacy_direct[14];
extern volatile uint32_t native_legacy_surfaces[14];
}

extern "C" __attribute__((noreturn)) void native_legacy_backend_guard(unsigned slot, void *object, void *returnAddress)
{
    gGuardHits = gGuardHits + 1;
    panic("BALDUR GopDisplay: unowned IOMobileFramebufferLegacy slot %u entered (object %p, caller %p); "
          "the live vtable was not adopted", slot, object, returnAddress);
}

extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *surface)
{
    return (IOMemoryDescriptor *)surfaceField(surface, BALDUR_GOP_SURFACE_DESCRIPTOR,
                                              BALDUR_GOP_SURFACE_DESCRIPTOR_WIDTH);
}

extern "C" uint64_t native_legacy_surface_width(OSObject *surface)
{
    return surfaceField(surface, BALDUR_GOP_SURFACE_WIDTH, BALDUR_GOP_SURFACE_WIDTH_WIDTH);
}

extern "C" uint64_t native_legacy_surface_height(OSObject *surface)
{
    return surfaceField(surface, BALDUR_GOP_SURFACE_HEIGHT, BALDUR_GOP_SURFACE_HEIGHT_WIDTH);
}

extern "C" uint64_t native_legacy_surface_stride(OSObject *surface)
{
    uint64_t stride = surfaceField(surface, BALDUR_GOP_SURFACE_STRIDE, BALDUR_GOP_SURFACE_STRIDE_WIDTH);
    uint32_t planeCount = (uint32_t)surfaceField(surface, BALDUR_GOP_SURFACE_PLANES, BALDUR_GOP_SURFACE_PLANES_WIDTH);
    if (surface && planeCount >= 1) {
        /* 26C5035r IOSurface plane table at +0x180 (count at +0x188), 56-byte
         * entries. The entry layout was resolved symbol-for-symbol from the
         * pl92 prelinked kernel's IOSurface accessors (each loads one entry
         * word and falls back to the legacy surface field for plane 0):
         *   +0x00 getPlaneWidth        +0x08 getPlaneHeight
         *   +0x10 getPlaneBase         <- kIOSurfacePlaneBase, the baseOffset
         *   +0x18 getPlaneOffset       <- kIOSurfacePlaneOffset (secondary)
         *   +0x20 getPlaneBytesPerRow  <- the real row stride (12800)
         *   +0x28 getPlaneSize         <- kIOSurfacePlaneSize, planeAllocSize
         *   +0x30 getPlaneBytesPerElement (u16)
         * pl93-5g-srgb logged plane0_offset=26279936 because +0x28 was read as
         * the offset; that word is getPlaneSize (the allocation size), NOT the
         * baseOffset. The baseOffset is +0x10 (getPlaneBase). +0x68 on the
         * surface itself holds the pixel width (3200), so the plane table's
         * +0x20 (12800) is the stride scanout must use. */
        uintptr_t planes = surfaceField(surface, 0x180u, 8u);
        uint32_t allocCount = (uint32_t)surfaceField(surface, 0x188u, 4u);
        if (planes && (planes >> 48) == 0xffffull && allocCount >= 1) {
            const unsigned char *plane0 = (const unsigned char *)planes;
            uint64_t planeStride = 0;   /* +0x20 getPlaneBytesPerRow */
            uint64_t planeBase = 0;     /* +0x10 getPlaneBase == baseOffset */
            memcpy(&planeStride, plane0 + 0x20u, sizeof(planeStride));
            memcpy(&planeBase, plane0 + 0x10u, sizeof(planeBase));
            static bool logged = false;
            if (!logged) {
                logged = true;
                /* One-shot dump of every 64-bit word of plane[0] so the exact
                 * baseOffset is confirmed on hardware, not inferred. */
                uint64_t w[7] = {};
                for (unsigned i = 0; i < 7; ++i) {
                    memcpy(&w[i], plane0 + i * 8u, sizeof(w[i]));
                }
                printf("BALDUR GopDisplay: plane0 words +00=%llu +08=%llu +10=%llu "
                       "+18=%llu +20=%llu +28=%llu +30=%llu\n",
                       (unsigned long long)w[0], (unsigned long long)w[1],
                       (unsigned long long)w[2], (unsigned long long)w[3],
                       (unsigned long long)w[4], (unsigned long long)w[5],
                       (unsigned long long)w[6]);
                printf("BALDUR GopDisplay: planar stride raw=%llu plane0_stride=%llu "
                       "plane0_baseOffset=%llu plane0_size=%llu\n",
                       (unsigned long long)stride, (unsigned long long)planeStride,
                       (unsigned long long)planeBase, (unsigned long long)w[5]);
            }
            if (planeStride > stride) {
                stride = planeStride;
            }
        }
    }
    return stride;
}

extern "C" uint64_t native_legacy_surface_base_offset(OSObject *surface)
{
    const uint32_t planeCount = (uint32_t)surfaceField(
        surface, BALDUR_GOP_SURFACE_PLANES, BALDUR_GOP_SURFACE_PLANES_WIDTH);

    if (!surface || planeCount == 0u) return 0;
    const uintptr_t planes = surfaceField(surface, 0x180u, 8u);
    const uint32_t allocCount = (uint32_t)surfaceField(surface, 0x188u, 4u);
    if (!planes || (planes >> 48) != 0xffffull || allocCount == 0u) return UINT64_MAX;

    uint64_t baseOffset = 0;
    memcpy(&baseOffset, (const unsigned char *)planes + 0x10u, sizeof(baseOffset));
    return baseOffset;
}

extern "C" uint64_t native_legacy_surface_allocation(OSObject *surface)
{
    IOMemoryDescriptor *memory = native_legacy_surface_descriptor(surface);
    return memory ? (uint64_t)memory->getLength() : 0;
}

extern "C" uint32_t native_legacy_surface_format(OSObject *surface)
{
    return (uint32_t)surfaceField(surface, BALDUR_GOP_SURFACE_FORMAT, BALDUR_GOP_SURFACE_FORMAT_WIDTH);
}

extern "C" uint32_t native_legacy_surface_planes(OSObject *surface)
{
    return (uint32_t)surfaceField(surface, BALDUR_GOP_SURFACE_PLANES, BALDUR_GOP_SURFACE_PLANES_WIDTH);
}

extern "C" __attribute__((weak)) bool baldur_backlight_power(bool on)
{
    (void)on;
    return false;
}

namespace {
volatile uintptr_t gBootScanoutVa = 0;
uint64_t gBootScanoutBytes = 0;
}

extern "C" bool native_legacy_gop_mapping_observed(IOService *display, IOMemoryMap *mapping,
                                                   uint32_t width, uint32_t height)
{
    if (!display || !mapping || !width || !height) {
        return false;
    }
    uint32_t sample = 0;
    PE_parse_boot_argn("baldur-gop-sample", &sample, sizeof(sample));
    __atomic_store_n(&gPixelSampleEnabled, sample == 1, __ATOMIC_RELAXED);
    gBootScanoutBytes = (uint64_t)mapping->getLength();
    __atomic_store_n(&gBootScanoutVa, (uintptr_t)mapping->getVirtualAddress(), __ATOMIC_RELEASE);
    return mapping->getVirtualAddress() != 0 && mapping->getLength() != 0;
}

extern "C" void baldur_gop_blank_now(void)
{
    const uintptr_t va = __atomic_load_n(&gBootScanoutVa, __ATOMIC_ACQUIRE);
    const uint64_t bytes = gBootScanoutBytes;
    if (!va || !bytes || (bytes & 3u) != 0) {
        return;
    }
    volatile uint32_t *pixels = reinterpret_cast<volatile uint32_t *>(va);
    const uint64_t count = bytes / 4u;
    for (uint64_t i = 0; i < count; ++i) {
        pixels[i] = 0xff000000u;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

extern "C" void sheng_display_standby_notify(bool off);

extern "C" void native_legacy_power_transition(bool on)
{
    static int pmStandby = -1;
    if (pmStandby < 0) {
        int v = 1;
        (void)PE_parse_boot_argn("baldur-pm-standby", &v, sizeof(v));
        pmStandby = v != 0 ? 1 : 0;
    }
    printf("BALDUR GopDisplay: pm transition -> %s (standby=%d)\n", on ? "ON" : "OFF", pmStandby);
    if (pmStandby) {
        sheng_display_standby_notify(!on);
    } else {
        (void)baldur_backlight_power(on);
    }
}

extern "C" void native_legacy_registration_observed(IOService *display)
{
    if (display) {
        printf("BALDUR GopDisplay: registered %s\n", display->getName());
    }
}

extern "C" void native_legacy_swap_stage(unsigned stage)
{
    /* pl52: the display raises stage 1 on the flip and further stages on later
     * paths; recording which ones were reached separates "the swap never got
     * here" from "the swap got here and the scanout did not follow". */
    if (stage < 32 && !(gSwapStagesSeen & (1u << stage))) {
        gSwapStagesSeen |= 1u << stage;
        printf("BALDUR GopDisplay: swap stage %u reached\n", stage);
    }
}

extern "C" void native_legacy_client_enter(task_t task, uint32_t type)
{
    gClientEntries = gClientEntries + 1;
    if (!gClientLogged) {
        gClientLogged = true;
        printf("BALDUR GopDisplay: first user client entry type=%u task=%p\n",
               (unsigned)type, (void *)task);
    }
}

extern "C" void native_legacy_client_observed(IOReturn status, IOUserClient *client)
{
    if (!gClientObservedLogged) {
        gClientObservedLogged = true;
        printf("BALDUR GopDisplay: first user client status=%x client=%p entries=%llu\n",
               (unsigned)status, (void *)client, (unsigned long long)gClientEntries);
    }
}

extern "C" void native_legacy_mode_observed(unsigned which, uint32_t first, uint32_t second,
                                            IOReturn status)
{
    /* The six macOS IOMFB display-client entry points, in the order
     * setDigitalOutMode, setDisplayDevice, setGammaTable, setColorRemapMode,
     * getColorRemapMode, swapSetColorMatrix. A first call that answers
     * kIOReturnUnsupported here is the reason WindowServer never presents. */
    if (which < 7 && !gModeLogged[which]) {
        gModeLogged[which] = true;
        printf("BALDUR GopDisplay: first mode call %u args=%08x/%08x status=%x\n",
               which, (unsigned)first, (unsigned)second, (unsigned)status);
    }
}

extern "C" void native_legacy_pm_observed(unsigned event, IOReturn status, unsigned long ordinal)
{
    (void)event;
    (void)status;
    (void)ordinal;
}

extern "C" void native_legacy_frame_observed(unsigned kind, uint64_t count, uint64_t minx,
                                             uint64_t miny, uint64_t maxx, uint64_t maxy)
{
    gFrames = gFrames + 1;
    if (!gFrameLogged) {
        gFrameLogged = true;
        printf("BALDUR GopDisplay: first frame kind=%u count=%llu rect=%llu,%llu-%llu,%llu\n",
               (unsigned)kind, (unsigned long long)count, (unsigned long long)minx,
               (unsigned long long)miny, (unsigned long long)maxx, (unsigned long long)maxy);
    }
}

extern "C" void native_legacy_frame_colors_observed(const uint32_t *colors, const uint64_t *counts, uint64_t other)
{
    (void)colors;
    (void)counts;
    (void)other;
}

/* The pinned framebuffer exports offsets for this kernel build. Capture the
 * first accepted image and the first extra-layer request, never retain a
 * surface or follow a pointer the single-layer validator has rejected. */
extern "C" const unsigned native_legacy_request_layout[6];
static unsigned gExtraLayerRequests;
static bool gLayerShapeLogged;
static void observeLayerShape(bool accepted, unsigned reason, const void *request, const void *surface)
{
    if (!request || reason == 1 || reason == 5) return;
    const auto *bytes = static_cast<const unsigned char *>(request);
    const auto *layout = native_legacy_request_layout;
    uint32_t masks[2];
    memcpy(masks, bytes + layout[2], sizeof(masks));
    uintptr_t slots[4];
    memcpy(slots, bytes + layout[5], sizeof(slots));
    unsigned present = 0;
    for (unsigned i = 0; i != 4; ++i) if (slots[i]) present |= 1U << i;
    const unsigned extra = masks[0] & present & 0xeU;
    if (extra) {
        if (__atomic_fetch_add(&gExtraLayerRequests, 1U, __ATOMIC_RELAXED)) return;
    } else {
        if (!accepted || !surface || gLayerShapeLogged) return;
        gLayerShapeLogged = true;
    }
    const unsigned i = extra ? (unsigned)__builtin_ctz(extra) : 0U;
    uint32_t src[4], dst[4];
    memcpy(src, bytes + layout[0] + i * sizeof(src), sizeof(src));
    memcpy(dst, bytes + layout[1] + i * sizeof(dst), sizeof(dst));
    printf("BALDUR GopDisplay: layer=%u reason=%u update=%x completed=%x present=%x "
           "src=%u,%u,%u,%u dst=%u,%u,%u,%u\n", i, reason, masks[0], masks[1], present,
           src[0], src[1], src[2], src[3], dst[0], dst[1], dst[2], dst[3]);
}

extern "C" void native_legacy_swap_validation_observed(bool accepted, unsigned reason,
                                                       const void *request, const void *surface)
{
    /* Reasons: 1 gate off or no request, 2 no single surface, 3 layers/rects/
     * options/dimensions refused, 4 surface format/geometry/backing refused,
     * 5 accepted blank swap, 0 accepted. */
    observeLayerShape(accepted, reason, request, surface);
    if (accepted) {
        if (!gAcceptLogged) {
            gAcceptLogged = true;
            OSObject *object = (OSObject *)const_cast<void *>(surface);
            printf("BALDUR GopDisplay: first swap accepted reason=%u request=%p surface=%p "
                   "%llux%llu fmt=%08x planes=%u stride=%llu offset=%llu alloc=%llu\n",
                   reason, request, surface,
                   (unsigned long long)native_legacy_surface_width(object),
                   (unsigned long long)native_legacy_surface_height(object),
                   (unsigned)native_legacy_surface_format(object),
                   (unsigned)native_legacy_surface_planes(object),
                   (unsigned long long)native_legacy_surface_stride(object),
                   (unsigned long long)native_legacy_surface_base_offset(object),
                   (unsigned long long)native_legacy_surface_allocation(object));
        }
    } else if (!gRejectLogged) {
        gRejectLogged = true;
        printf("BALDUR GopDisplay: first swap rejected reason=%u request=%p surface=%p\n",
               reason, request, surface);
    }
}

extern "C" void native_legacy_surface_rejected(uint64_t width, uint64_t height, uint32_t format,
                                               uint32_t planes, uint64_t stride, uint64_t allocation,
                                               uint64_t length)
{
    gRejectedSurfaces = gRejectedSurfaces + 1;
    if (!gSurfaceLogged) {
        gSurfaceLogged = true;
        printf("BALDUR GopDisplay: first surface rejected %llux%llu fmt=%08x planes=%u "
               "stride=%llu alloc=%llu length=%llu\n",
               (unsigned long long)width, (unsigned long long)height, (unsigned)format,
               (unsigned)planes, (unsigned long long)stride,
               (unsigned long long)allocation, (unsigned long long)length);
    }
}

/* The landscape presenter rotates into the live GOP. Use the two DSI frame
 * counters for admission even when the compositor has no VBlank subscriber.
 * A pacing vote is independent of both the compositor and external DP. */
extern "C" bool baldur_dpu_pacing_vote(void (*cb)(void));
extern "C" uint32_t baldur_dpu_live_hz(void) __attribute__((weak_import));
extern "C" void baldur_a840_kick_display(void) __attribute__((weak_import));
extern "C" int baldur_a840_drag_sample(uint64_t, uint64_t, uint32_t *, uint64_t *) __attribute__((weak_import));

static uint32_t panelPeriodUs(void)
{
    uint32_t hz = baldur_dpu_live_hz ? baldur_dpu_live_hz() : 120u;
    if (hz < 30u || hz > 240u) hz = 120u;
    return (1000000u + hz / 2u) / hz;
}

static uint32_t panelWatchdogUs(void)
{
    return panelPeriodUs() + 700u;
}

static uint64_t panelBudgetTicks(void)
{
    uint64_t ticks = 0;
    const uint64_t us = (uint64_t)panelPeriodUs() * 2ull + 1000ull;
    nanoseconds_to_absolutetime(us * 1000ull, &ticks);
    return ticks;
}

static uint64_t panelWaitTicks(void)
{
    uint64_t ticks = 0;
    nanoseconds_to_absolutetime((uint64_t)panelWatchdogUs() * 1000ull, &ticks);
    return ticks;
}

static void kickGpuDisplayPreboost(uint64_t nowAbs)
{
    if (!baldur_a840_kick_display) return;
    static uint64_t gLastDispKickAbs = 0;
    const uint64_t last = __atomic_load_n(&gLastDispKickAbs, __ATOMIC_RELAXED);
    if (last && nowAbs > last) {
        uint64_t dtNs = 0;
        absolutetime_to_nanoseconds(nowAbs - last, &dtNs);
        if (dtNs < 8000000ull) return;
    }
    __atomic_store_n(&gLastDispKickAbs, nowAbs, __ATOMIC_RELAXED);
    baldur_a840_kick_display();
}
namespace {
/* SM8850P (Kaanapali / TB323FU) MDSS + DPU v13.0 offsets relative to MDSS (0x09800000):
 *   INTF_1 (DSI0 master) = 0x0018F000, INTF_FRAME_COUNT = +0x0AC -> 0x0018F0AC
 *   INTF_2 (DSI1 slave)  = 0x00190000, INTF_FRAME_COUNT = +0x0AC -> 0x001900AC
 *   CTL_0                = 0x00020000, CTL_FLUSH        = +0x018 -> 0x00020018 */
constexpr uint64_t kScanoutCtlBase = 0x09800000ull;
constexpr uint32_t kScanoutCtlBytes = 0x1c9000u;
constexpr uint32_t kIntfFrameCounter[2] = {0x18f0acu, 0x1900acu};
constexpr uint32_t kCtlFlushStatus = 0x20018u;

/* Poll stride for synchronous scanout wait; total budget scales with live Hz. */
constexpr unsigned kScanoutWaitPollUs = 250;

/* If the counters do not move for this many swaps in a row the display is not the one this
 * driver thinks it is (a different INTF layout, or scanning left off), and waiting 16 ms every
 * swap would halve the frame rate for nothing. Give up on the wait and copy straight through,
 * which is exactly the behaviour before this change. */
constexpr unsigned kScanoutGiveUpAfter = 8;

volatile uint32_t *gScanoutCtl;
uint32_t gScanoutCounter[2];
bool gScanoutCounterValid;
bool gScanoutFresh;
uint32_t gScanoutCycle; // Last awake epoch observed on the primary display gate.
extern "C" uint32_t baldur_dpu_panel_epoch(void);
bool gScanoutMapTried;
bool gScanoutDisabled;
unsigned gScanoutMisses;

// Timings are in absolute ticks on the primary display work loop. The
// pre-copy wait and the asynchronous rotation are both part of swap latency.
struct GopDuration {
    uint64_t sum, peak;
    unsigned count;
    void add(uint64_t ticks) {
        ++count;
        sum += ticks;
        if (ticks > peak) peak = ticks;
    }
    static uint64_t us(uint64_t ticks) {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(ticks, &ns);
        return ns / 1000;
    }
    uint64_t avgUs() const { return count ? us(sum) / count : 0; }
    uint64_t maxUs() const { return us(peak); }
};
struct GopTiming {
    GopDuration swap, wait, rotation;
    GopDuration queue, setup, scan, preOffer, client, gate, finish, dequeue, family, tail;
    GopDuration overlap, next;
    struct Drag {
        GopDuration client, pre, ahead, own, post;
        unsigned slow, cold, lowBW, bw11, peak, unknown, coldSlow, lowSlow;
    } drag[4];
    unsigned rejected, idle;
    void record(const BaldurPanelTimes &p, uint64_t end, uint64_t last) {
        if (!p.ordered(end)) { ++rejected; return; }
        // The next request can be validated inside the previous completion.
        // This signed distance is diagnostic, not another part of swap time.
        if (last && last <= end) {
            if (p.validated < last) overlap.add(last - p.validated);
            else if (GopDuration::us(p.validated - last) > 100000) ++idle;
            else next.add(p.validated - last);
        }
        queue.add(p.head - p.validated);
        setup.add(p.prepare - p.head);
        scan.add(p.prepared - p.prepare);
        preOffer.add(p.offer - p.prepared);
        client.add(p.callback - p.offer);
        uint32_t vote = 0;
        uint64_t parts[4] = {};
        const int q = baldur_a840_drag_sample ?
            baldur_a840_drag_sample(p.offer, p.callback, &vote, parts) : -1;
        if (q >= 0 && q < 4) {
            auto &d = drag[q];
            d.client.add(p.callback - p.offer);
            const bool slow = GopDuration::us(p.callback - p.offer) >= 2000;
            const bool cold = vote && (vote >> 8) < 826u;
            const bool low = vote && (vote & 255u) < 9u;
            d.slow += slow; d.unknown += !vote;
            d.peak += (vote >> 8) == 1200u; d.bw11 += (vote & 255u) == 11u;
            d.cold += cold; d.coldSlow += (cold && slow);
            d.lowBW += low; d.lowSlow += (low && slow);
            if (parts[2]) {
                d.pre.add(parts[0]); d.ahead.add(parts[1]);
                d.own.add(parts[2]); d.post.add(parts[3]);
            }
        }
        gate.add(p.gated - p.callback);
        finish.add(p.retire - p.gated);
        dequeue.add(p.parent - p.retire);
        family.add(p.returned - p.parent);
        tail.add(end - p.returned);
    }
    unsigned retired, gaps[6];
    unsigned intfStep[2][4], idleGaps, unsampled;
    unsigned fast, votes, edges, raced, timeout, unavailable, polled, switches;
    unsigned rechecked, rejoined, cycleChanges, sleepSkips, missedEdges;
    unsigned vigChecks, vigBlocked, vigAdmits, vigSkip, vigCross, vigMatch, vigMismatch;
    uint32_t vigMask, vigAddr[4], vigEpoch;
    GopDuration vigTime;
} gTiming;
uint64_t gRotationStart;
unsigned gPacingRequested; /* 0=poll (default), 1=blocking IRQ, 2=non-blocking IRQ/timer */
bool gPacingActive, gPacingOverride;
unsigned gPacingBackoff;
uint32_t gPacingSeq;
const void *gAsyncReq;
uint64_t gAsyncStart;
uint32_t gAsyncSeq;
bool gAsyncIrqWaiting;
IOSimpleLock *gScanoutWakeLock;
IOInterruptEventSource *gScanoutWake;
uint32_t gScanoutWakeArmed;

volatile uint32_t *scanoutCtl(void)
{
    if (gScanoutMapTried) return gScanoutCtl;
    gScanoutMapTried = true;
    unsigned mode = 2u; /* R160: default non-blocking hardware VBlank IRQ; rollback: tb-vbl=0 */
    (void)PE_parse_boot_argn("tb-vbl", &mode, sizeof(mode));
    if (!gPacingOverride && (mode == 1u || mode == 2u))
        gPacingRequested = mode;
    IOMemoryDescriptor *desc = IOMemoryDescriptor::withPhysicalAddress(
        kScanoutCtlBase, kScanoutCtlBytes, kIODirectionIn);
    if (!desc) return nullptr;
    IOMemoryMap *map = desc->map(kIOMapAnywhere | kIOMapInhibitCache);
    desc->release();
    if (!map) return nullptr;
    /* Deliberately leaked for the life of the kernel: the window is small, the display keeps it
     * for as long as it scans, and there is no unambiguous place to tear it down from. */
    gScanoutCtl = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
    return gScanoutCtl;
}

uint32_t scanoutWord(volatile uint32_t *base, uint32_t offset)
{
    return base[offset / 4u];
}

// ISR context. The display gate can be held by prepareScanout, so wake the
// waiter directly without dispatching through that same work loop.
void scanoutVblank()
{
    __atomic_fetch_add(&gPacingSeq, 1u, __ATOMIC_RELEASE);
    thread_wakeup(reinterpret_cast<event_t>(&gPacingSeq));
}

// ISR context for tb-vbl=2: one-shot non-blocking wake of the primary workloop.
void scanoutVblankAsync()
{
    __atomic_fetch_add(&gPacingSeq, 1u, __ATOMIC_RELEASE);
    if (!__atomic_exchange_n(&gScanoutWakeArmed, 0u, __ATOMIC_ACQ_REL)) return;
    IOSimpleLock *lock = __atomic_load_n(&gScanoutWakeLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(lock);
    IOInterruptEventSource *wake = __atomic_load_n(&gScanoutWake, __ATOMIC_ACQUIRE);
    if (wake) wake->interruptOccurred(nullptr, nullptr, 0);
    IOSimpleLockUnlockEnableInterrupt(lock, state);
}

extern "C" void baldur_pacing_wake_standby(void)
{
    scanoutVblankAsync();
    thread_wakeup(reinterpret_cast<event_t>(&gPacingSeq));
}

void waitScanoutVblank(volatile uint32_t *ctl, uint64_t start, uint32_t epoch)
{
    const uint32_t seq = __atomic_load_n(&gPacingSeq, __ATOMIC_ACQUIRE);
    if (!baldur_dpu_pacing_vote(&scanoutVblank)) {
        ++gTiming.unavailable;
        gPacingBackoff = 120;
        return;
    }
    ++gTiming.votes;
    // Close both races: hardware can advance while unmasking the interrupt,
    // or the ISR can run before this thread is registered on the wait queue.
    if (assert_wait_deadline(reinterpret_cast<event_t>(&gPacingSeq), THREAD_UNINT,
                             start + panelWaitTicks()) == THREAD_WAITING) {
        if (epoch != baldur_dpu_panel_epoch() ||
            __atomic_load_n(&gPacingSeq, __ATOMIC_ACQUIRE) != seq ||
            scanoutWord(ctl, kIntfFrameCounter[0]) != gScanoutCounter[0] ||
            scanoutWord(ctl, kIntfFrameCounter[1]) != gScanoutCounter[1]) {
            clear_wait(current_thread(), THREAD_AWAKENED);
            ++gTiming.raced;
        } else if (thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT) {
            ++gTiming.timeout;
            gPacingBackoff = 600;
        }
    }
    baldur_dpu_pacing_vote(nullptr);
    if (__atomic_load_n(&gPacingSeq, __ATOMIC_ACQUIRE) != seq) ++gTiming.edges;
}
} // namespace

extern "C" bool baldur_scanout_async_requested(void)
{
    unsigned mode = 2u;
    (void)PE_parse_boot_argn("tb-vbl", &mode, sizeof(mode));
    return mode == 2u;
}

extern "C" void baldur_scanout_set_wake(void *source)
{
    auto *wake = static_cast<IOInterruptEventSource *>(source);
    if (wake && !__atomic_load_n(&gScanoutWakeLock, __ATOMIC_ACQUIRE)) {
        IOSimpleLock *fresh = IOSimpleLockAlloc();
        if (!fresh) return;
        IOSimpleLock *expected = nullptr;
        if (!__atomic_compare_exchange_n(&gScanoutWakeLock, &expected, fresh, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            IOSimpleLockFree(fresh);
        }
    }
    if (!wake) {
        __atomic_store_n(&gScanoutWakeArmed, 0u, __ATOMIC_RELEASE);
        baldur_dpu_pacing_vote(nullptr);
    }
    IOSimpleLock *lock = __atomic_load_n(&gScanoutWakeLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(lock);
    __atomic_store_n(&gScanoutWake, wake, __ATOMIC_RELEASE);
    IOSimpleLockUnlockEnableInterrupt(lock, state);
}

extern "C" void native_legacy_cancel_scanout_wait(void)
{
    __atomic_store_n(&gScanoutWakeArmed, 0u, __ATOMIC_RELEASE);
    if (gAsyncIrqWaiting) {
        gAsyncIrqWaiting = false;
        baldur_dpu_pacing_vote(nullptr);
    }
    gAsyncReq = nullptr;
    gAsyncStart = 0;
}

// Called from the display work loop between swaps. R34 can measure both
// wait strategies against the same panel, clocks and WindowServer instance.
extern "C" void baldur_pacing_set_irq(bool enabled)
{
    // A request can precede the first scanoutCtl(). Do not start voting
    // until prepareScanout has observed a successful landscape rotation.
    gPacingOverride = true;
    const unsigned want = enabled ? (baldur_scanout_async_requested() ? 2u : 1u) : 0u;
    if (gPacingRequested != want) {
        ++gTiming.switches;
        gPacingRequested = want;
        gPacingBackoff = 0;
        if (!want) {
            gPacingActive = false;
            native_legacy_cancel_scanout_wait();
        }
    }
    printf("BALDUR GopDisplay: tb-vbl requested=%u\n", gPacingRequested);
}
// The two frame-counter reads can straddle one DSI boundary. When the
// previous sample was aligned and this one differs by exactly one count,
// reread only the lagging side once. Consume the newer pair only if both
// now agree. Keep the original admission policy for independent or stalled
// counters, including rollover. No additional wait or CTL write.
static void readScanoutPair(volatile uint32_t *ctl, uint32_t &left, uint32_t &right)
{
    left = scanoutWord(ctl, kIntfFrameCounter[0]);
    right = scanoutWord(ctl, kIntfFrameCounter[1]);
    if (left == right || (gScanoutCounterValid && gScanoutCounter[0] != gScanoutCounter[1]))
        return;
    if (right - left == 1u) {
        ++gTiming.rechecked;
        if (scanoutWord(ctl, kIntfFrameCounter[0]) == right) {
            left = right;
            ++gTiming.rejoined;
        }
    } else if (left - right == 1u) {
        ++gTiming.rechecked;
        if (scanoutWord(ctl, kIntfFrameCounter[1]) == left) {
            right = left;
            ++gTiming.rejoined;
        }
    }
}

// One primary display gate publishes the last observation. Readers sample
// RAM only. A zero stamp invalidates the pair during publication or a miss.
static uint64_t gScanoutStamp, gScanoutPair;
static uint32_t gScanoutEpoch;
static void publishScanout(uint64_t stamp, uint32_t epoch)
{
    __atomic_store_n(&gScanoutStamp, 0ULL, __ATOMIC_RELAXED);
    if (!stamp || !epoch || epoch != baldur_dpu_panel_epoch()) return;
    __atomic_store_n(&gScanoutEpoch, epoch, __ATOMIC_RELEASE);
    const uint64_t pair = (uint64_t(gScanoutCounter[1]) << 32) | gScanoutCounter[0];
    __atomic_store_n(&gScanoutPair, pair, __ATOMIC_RELEASE);
    __atomic_store_n(&gScanoutStamp, stamp, __ATOMIC_RELEASE);
}

extern "C" uint64_t baldur_panel_counters(uint32_t *left, uint32_t *right, uint32_t *epoch)
{
    const uint64_t a = __atomic_load_n(&gScanoutStamp, __ATOMIC_ACQUIRE);
    const uint64_t pair = __atomic_load_n(&gScanoutPair, __ATOMIC_ACQUIRE);
    const uint32_t generation = __atomic_load_n(&gScanoutEpoch, __ATOMIC_ACQUIRE);
    if (!a || !generation || a != __atomic_load_n(&gScanoutStamp, __ATOMIC_ACQUIRE) ||
        generation != baldur_dpu_panel_epoch()) return 0;
    *epoch = generation;
    *left = uint32_t(pair);
    *right = uint32_t(pair >> 32);
    return a;
}

extern "C" bool baldur_dpu_vig_window(uint64_t, uint32_t);
extern "C" int baldur_dpu_sample_vig(uint32_t, uint32_t, uint32_t, uint32_t *);

static void observeScanout(uint32_t epoch, uint32_t left, uint32_t right, uint32_t flush)
{
    auto &t = gTiming;
    ++t.vigChecks;
    if (flush & 3u) { ++t.vigBlocked; return; }
    if (t.vigAdmits++ % 60u) return;
    if (flush) { ++t.vigSkip; return; }
    uint32_t addr[4];
    const uint64_t start = mach_absolute_time();
    const int mask = baldur_dpu_sample_vig(epoch, left, right, addr);
    t.vigTime.add(mach_absolute_time() - start);
    if (mask < 0) {
        if (mask == -2) ++t.vigCross; else ++t.vigSkip;
        return;
    }
    // Preserve the latest mismatch even if a later observation agrees.
    if (mask || !t.vigMismatch) {
        t.vigEpoch = epoch;
        t.vigMask = uint32_t(mask);
        for (unsigned i = 0; i < 4; ++i) t.vigAddr[i] = addr[i];
    }
    if (mask) ++t.vigMismatch; else ++t.vigMatch;
}

static bool prepareScanout(uint64_t start, uint32_t epoch)
{
    // A sleeping panel has no useful edge. Never spend the miss budget
    // here or keep an exhausted wait policy across the next power cycle.
    // The caller still completes the request using the ordinary fallback.
    if (!epoch) return true;
    if (epoch != gScanoutCycle) {
        if (gScanoutCycle) ++gTiming.cycleChanges;
        gScanoutCycle = epoch;
        gScanoutCounterValid = gScanoutDisabled = false;
        gScanoutMisses = gPacingBackoff = 0;
    }
    if (gScanoutDisabled) return true;
    volatile uint32_t *ctl = scanoutCtl();
    if (!ctl) return true;   /* no window: keep the previous behaviour rather than fail a swap */

    // Only a completed full-resolution landscape GPU rotation enables this path.
    if (gPacingRequested == 1u && gTiming.rotation.count) gPacingActive = true;
    const bool canVote = gPacingActive && !gPacingBackoff;
    const bool observe = baldur_dpu_vig_window(start, epoch);
    if (gPacingBackoff) --gPacingBackoff;
    const unsigned maxPolls = (panelWatchdogUs() * 2u + kScanoutWaitPollUs - 1u) / kScanoutWaitPollUs;
    for (unsigned poll = 0; poll < maxPolls; ++poll) {
        if (epoch != baldur_dpu_panel_epoch()) return true;
        uint32_t left, right;
        readScanoutPair(ctl, left, right);
        const bool moved = left != gScanoutCounter[0] || right != gScanoutCounter[1];
        const bool check = gScanoutCounterValid && moved;
        const uint32_t flush = check ? scanoutWord(ctl, kCtlFlushStatus) : 0u;
        if (observe && check) observeScanout(epoch, left, right, flush);
        if (check && !(flush & 0x3u)) {
            if (!poll) ++gTiming.fast;
            gScanoutCounter[0] = left;
            gScanoutCounter[1] = right;
            gScanoutMisses = 0;
            return true;
        }
        if (!gScanoutCounterValid) {
            gScanoutCounter[0] = left;
            gScanoutCounter[1] = right;
            gScanoutCounterValid = true;
        } else if (!poll && canVote && !moved) {
            waitScanoutVblank(ctl, start, epoch);
            continue; // Always verify both counters and CTL after the wake.
        }
        if (gPacingActive && mach_absolute_time() - start >= panelBudgetTicks()) break;
        ++gTiming.polled;
        IODelay(kScanoutWaitPollUs);
    }
    /* The counters did not move. Take the frame anyway: a dropped swap shows up as a stutter,
     * while refusing here would stop the compositor entirely. If that keeps happening the wait
     * is not describing this display, so stop paying for it. */
    if (epoch != baldur_dpu_panel_epoch()) return true;
    ++gTiming.missedEdges;
    gScanoutCounter[0] = scanoutWord(ctl, kIntfFrameCounter[0]);
    gScanoutCounter[1] = scanoutWord(ctl, kIntfFrameCounter[1]);
    if (++gScanoutMisses >= kScanoutGiveUpAfter) gScanoutDisabled = true;
    return true;
}

extern "C" bool native_legacy_prepare_scanout(void)
{
    const uint64_t start = mach_absolute_time();
    kickGpuDisplayPreboost(start);
    const uint32_t epoch = baldur_dpu_panel_epoch();
    const bool ok = prepareScanout(start, epoch);
    const uint64_t stamp = mach_absolute_time();
    gTiming.wait.add(stamp - start);
    const bool awake = epoch && epoch == baldur_dpu_panel_epoch();
    if (!awake) ++gTiming.sleepSkips;
    gScanoutFresh = awake && gScanoutCounterValid && !gScanoutDisabled && !gScanoutMisses;
    publishScanout(gScanoutFresh ? stamp : 0, epoch);
    return ok;
}

// Non-blocking scanout wait for tb-vbl=2 (primary display work loop only).
// Returns: 1 = ready to offer, 0 = deferred (*retryUs > 0: arm timer; 0: keep existing wait),
// -1 = inactive (caller falls back to synchronous native_legacy_prepare_scanout()).
extern "C" int native_legacy_prepare_scanout_nb(const void *request, bool fromTimeout, uint32_t *retryUs)
{
    if (retryUs) *retryUs = 0;
    if (!request) return -1;
    volatile uint32_t *ctl = scanoutCtl();
    if (gPacingRequested != 2u) {
        if (gAsyncReq) native_legacy_cancel_scanout_wait();
        return -1;
    }
    if (gTiming.rotation.count) gPacingActive = true;
    if (!gPacingActive) return -1;

    const uint64_t now = mach_absolute_time();
    const uint32_t epoch = baldur_dpu_panel_epoch();
    const bool continuing = (gAsyncReq == request);

    if (!continuing) {
        if (gAsyncReq) native_legacy_cancel_scanout_wait();
        gAsyncReq = request;
        gAsyncStart = now;
        gAsyncIrqWaiting = false;
        kickGpuDisplayPreboost(now);
    } else if (gAsyncIrqWaiting) {
        const uint32_t curSeq = __atomic_load_n(&gPacingSeq, __ATOMIC_ACQUIRE);
        if (curSeq != gAsyncSeq) {
            ++gTiming.edges;
            __atomic_store_n(&gScanoutWakeArmed, 0u, __ATOMIC_RELEASE);
            gAsyncIrqWaiting = false;
            baldur_dpu_pacing_vote(nullptr);
        } else if (fromTimeout) {
            ++gTiming.timeout;
            gPacingBackoff = 600u;
            __atomic_store_n(&gScanoutWakeArmed, 0u, __ATOMIC_RELEASE);
            gAsyncIrqWaiting = false;
            baldur_dpu_pacing_vote(nullptr);
        }
    }

    auto finish = [&](bool fresh, uint32_t finEpoch) -> int {
        const uint64_t stamp = mach_absolute_time();
        __atomic_store_n(&gScanoutWakeArmed, 0u, __ATOMIC_RELEASE);
        if (gAsyncIrqWaiting) {
            gAsyncIrqWaiting = false;
            baldur_dpu_pacing_vote(nullptr);
        }
        gTiming.wait.add(stamp - gAsyncStart);
        gAsyncReq = nullptr;
        gAsyncStart = 0;
        const bool awake = finEpoch && finEpoch == baldur_dpu_panel_epoch();
        if (!awake) ++gTiming.sleepSkips;
        gScanoutFresh = awake && fresh && gScanoutCounterValid && !gScanoutDisabled && !gScanoutMisses;
        publishScanout(gScanoutFresh ? stamp : 0, finEpoch);
        return 1;
    };

    if (!epoch) return finish(false, 0);
    if (epoch != gScanoutCycle) {
        if (gScanoutCycle) ++gTiming.cycleChanges;
        gScanoutCycle = epoch;
        gScanoutCounterValid = gScanoutDisabled = false;
        gScanoutMisses = gPacingBackoff = 0;
    }
    if (gScanoutDisabled || !ctl) return finish(false, epoch);

    const bool observe = baldur_dpu_vig_window(gAsyncStart, epoch);
    if (!continuing && gPacingBackoff) --gPacingBackoff;

    uint32_t left = 0, right = 0;
    readScanoutPair(ctl, left, right);
    const bool hadBaseline = gScanoutCounterValid;
    const bool moved = left != gScanoutCounter[0] || right != gScanoutCounter[1];
    const bool check = hadBaseline && moved;
    const uint32_t flush = check ? scanoutWord(ctl, kCtlFlushStatus) : 0u;
    if (observe && check) observeScanout(epoch, left, right, flush);
    if (check && !(flush & 0x3u)) {
        if (!continuing) ++gTiming.fast;
        gScanoutCounter[0] = left;
        gScanoutCounter[1] = right;
        gScanoutMisses = 0;
        return finish(true, epoch);
    }
    if (!hadBaseline) {
        gScanoutCounter[0] = left;
        gScanoutCounter[1] = right;
        gScanoutCounterValid = true;
    }
    if (now - gAsyncStart >= panelBudgetTicks()) {
        if (epoch != baldur_dpu_panel_epoch()) return finish(false, epoch);
        ++gTiming.missedEdges;
        gScanoutCounter[0] = scanoutWord(ctl, kIntfFrameCounter[0]);
        gScanoutCounter[1] = scanoutWord(ctl, kIntfFrameCounter[1]);
        if (++gScanoutMisses >= kScanoutGiveUpAfter) gScanoutDisabled = true;
        return finish(false, epoch);
    }
    const uint32_t wdUs = panelWatchdogUs();
    if (gAsyncIrqWaiting) {
        /* Stale wake (e.g. from a prior raced request): re-arm ISR wake and
         * refresh remaining frame watchdog so tbVblTimer never runs unarmed. */
        __atomic_store_n(&gScanoutWakeArmed, 1u, __ATOMIC_RELEASE);
        if (retryUs) {
            uint64_t elNs = 0;
            absolutetime_to_nanoseconds(now > gAsyncStart ? now - gAsyncStart : 0, &elNs);
            const uint64_t elUs = elNs / 1000ull;
            *retryUs = (elUs + 250ull < wdUs) ? uint32_t(wdUs - elUs) : 250u;
        }
        return 0;
    }

    if (!continuing && hadBaseline && !moved && !gPacingBackoff &&
        __atomic_load_n(&gScanoutWake, __ATOMIC_ACQUIRE) != nullptr) {
        gAsyncSeq = __atomic_load_n(&gPacingSeq, __ATOMIC_ACQUIRE);
        __atomic_store_n(&gScanoutWakeArmed, 1u, __ATOMIC_RELEASE);
        if (!baldur_dpu_pacing_vote(&scanoutVblankAsync)) {
            __atomic_store_n(&gScanoutWakeArmed, 0u, __ATOMIC_RELEASE);
            ++gTiming.unavailable;
            gPacingBackoff = 120u;
        } else {
            ++gTiming.votes;
            if (epoch != baldur_dpu_panel_epoch() ||
                __atomic_load_n(&gPacingSeq, __ATOMIC_ACQUIRE) != gAsyncSeq ||
                scanoutWord(ctl, kIntfFrameCounter[0]) != gScanoutCounter[0] ||
                scanoutWord(ctl, kIntfFrameCounter[1]) != gScanoutCounter[1]) {
                __atomic_store_n(&gScanoutWakeArmed, 0u, __ATOMIC_RELEASE);
                baldur_dpu_pacing_vote(nullptr);
                if (__atomic_load_n(&gPacingSeq, __ATOMIC_ACQUIRE) != gAsyncSeq) ++gTiming.edges;
                ++gTiming.raced;
                readScanoutPair(ctl, left, right);
                const bool moved2 = left != gScanoutCounter[0] || right != gScanoutCounter[1];
                const uint32_t flush2 = moved2 ? scanoutWord(ctl, kCtlFlushStatus) : 0u;
                if (moved2 && !(flush2 & 0x3u)) {
                    gScanoutCounter[0] = left;
                    gScanoutCounter[1] = right;
                    gScanoutMisses = 0;
                    return finish(true, epoch);
                }
            } else {
                gAsyncIrqWaiting = true;
                if (retryUs) *retryUs = wdUs;
                return 0;
            }
        }
    }
    ++gTiming.polled;
    if (retryUs) *retryUs = kScanoutWaitPollUs;
    return 0;
}

extern "C" void baldur_gop_scanout_rate_reset(void)
{
    gScanoutCounterValid = false;
    gScanoutFresh = false;
    gScanoutDisabled = false;
    gScanoutMisses = 0;
    gPacingBackoff = 0;
}

static bool tbHwPaceEnabled(void)
{
    static int cached = -1;
    int state = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (state < 0) {
        unsigned mode = 1; /* R165: default HW VBlank pacing when live panel Hz matches; rollback tb-hw-pace=0 */
        (void)PE_parse_boot_argn("tb-hw-pace", &mode, sizeof(mode));
        state = (mode != 0u) ? 1 : 0;
        __atomic_store_n(&cached, state, __ATOMIC_RELEASE);
    }
    return state != 0;
}

extern "C" bool baldur_gop_hw_pace_active(unsigned vsyncHz)
{
    const uint32_t live = baldur_dpu_live_hz ? baldur_dpu_live_hz() : 120u;
    const bool hzMatch = live != 0u &&
                         (vsyncHz == live || (vsyncHz + 2u >= live && live + 2u >= vsyncHz));
    return tbHwPaceEnabled() && hzMatch &&
           baldur_dpu_panel_epoch() != 0u && gScanoutCounterValid && !gScanoutDisabled && !gScanoutMisses;
}

extern "C" void native_legacy_transfer_observed(IOReturn status, const void *request, uint64_t bytes)
{
    if (status == kIOReturnSuccess) {
        gTransfers = gTransfers + 1;
        if (!gTransferOkLogged) {
            gTransferOkLogged = true;
            printf("BALDUR GopDisplay: first transfer ok bytes=%llu request=%p transfers=%llu\n",
                   (unsigned long long)bytes, request, (unsigned long long)gTransfers);
        }
    } else if (!gTransferFailLogged) {
        gTransferFailLogged = true;
        printf("BALDUR GopDisplay: first transfer failed status=%x request=%p\n",
               (unsigned)status, request);
    }
}

volatile uint64_t gCopyCount;
volatile uint64_t gCopyTicksLast;
volatile uint64_t gCopyTicksMax;
volatile uint64_t gCopyTicksSum;
volatile uint64_t gCopyBytesLast;

extern "C" void native_legacy_copy_timing_observed(uint64_t ticks, uint64_t bytes)
{
    gCopyCount = gCopyCount + 1;
    gCopyTicksLast = ticks;
    gCopyTicksSum = gCopyTicksSum + ticks;
    gCopyBytesLast = bytes;
    if (ticks > gCopyTicksMax) {
        gCopyTicksMax = ticks;
    }

    // The internal GOP copy runs on the presentation worker. Include idle
    // time in the interval, but only count time spent copying in avg/max.
    static uint64_t start, count, total, peak, written;
    uint64_t now;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
    if (!start) start = now - ticks;
    ++count;
    total += ticks;
    written += bytes;
    if (ticks > peak) peak = ticks;
    uint64_t elapsedNs;
    absolutetime_to_nanoseconds(now - start, &elapsedNs);
    if (elapsedNs >= 5000000000ull) {
        uint64_t ns, maxNs;
        absolutetime_to_nanoseconds(total, &ns);
        absolutetime_to_nanoseconds(peak, &maxNs);
        // Average completed copies per wall-clock second, including idle
        // intervals. This is independent of the panel's refresh rate.
        const uint64_t fps100 = count * 100000000000ull / elapsedNs;
        printf("BALDUR GopDisplay: copies=%llu window_ms=%llu avg_us=%llu max_us=%llu wait_off=%u desktop_KiB=%llu copy_fps=%llu.%02u\n",
               (unsigned long long)count, (unsigned long long)(elapsedNs / 1000000),
               (unsigned long long)(ns / count / 1000), (unsigned long long)(maxNs / 1000),
               (unsigned)gScanoutDisabled, (unsigned long long)(written / count / 1024),
               (unsigned long long)(fps100 / 100), (unsigned)(fps100 % 100));
        start = now;
        count = total = peak = written = 0;
    }
}

extern "C" uint64_t native_legacy_gop_sample_begin(uint32_t *before, unsigned capacity,
    const void *source, uint64_t sourceBytes, uint64_t sourceStride,
    const volatile void *scanout, uint64_t scanoutBytes, uint64_t scanoutStride,
    uint32_t width, uint32_t height)
{
    if (!__atomic_load_n(&gPixelSampleEnabled, __ATOMIC_RELAXED)) return 0;
    const uint64_t frame = __atomic_add_fetch(&gPixelSampleFrame, 1, __ATOMIC_RELAXED);
    if (frame > 4 && frame % 16) return 0;
    if (!before || capacity < kPixelSampleCount || ((uintptr_t(scanout) | scanoutStride) & 3) != 0 ||
        !pixelSampleLayout(source, sourceBytes, sourceStride, width, height) ||
        !pixelSampleLayout(scanout, scanoutBytes, scanoutStride, width, height)) return 0;

    const auto *sourceBytesAt = static_cast<const uint8_t *>(source);
    for (unsigned region = 0; region < kPixelSampleRegionCount; ++region) {
        for (unsigned point = 0; point < kPixelSamplesPerRegion; ++point) {
            uint64_t x, y;
            pixelSamplePoint(region, point, width, height, x, y);
            memcpy(&before[region * kPixelSamplesPerRegion + point],
                   sourceBytesAt + y * sourceStride + x * sizeof(uint32_t), sizeof(uint32_t));
        }
    }
    return frame;
}

// Called after the scanout store barrier, before the swap retires and while both maps are live.
extern "C" void native_legacy_gop_sample_end(uint64_t frame, uint64_t timeUs, const uint32_t *before,
    const void *source, uint64_t sourceStride, uint64_t sourceOffset, uint32_t format,
    const volatile void *scanout, uint64_t scanoutStride, uint32_t width, uint32_t height)
{
    const auto *sourceBytesAt = static_cast<const uint8_t *>(source);
    const auto *scanoutBytesAt = static_cast<const volatile uint8_t *>(scanout);
    PixelSampleResult result = {frame, timeUs, sourceStride, sourceOffset, scanoutStride, format, width, height, {}};
    bool sourceChanged = false, scanoutMismatch = false;
    for (unsigned region = 0; region < kPixelSampleRegionCount; ++region) {
        auto &counts = result.counts[region];
        for (unsigned point = 0; point < kPixelSamplesPerRegion; ++point) {
            uint64_t x, y;
            pixelSamplePoint(region, point, width, height, x, y);
            const uint32_t first = before[region * kPixelSamplesPerRegion + point];
            uint32_t after;
            const uint64_t column = x * sizeof(uint32_t);
            memcpy(&after, sourceBytesAt + y * sourceStride + column, sizeof(after));
            const auto *target = reinterpret_cast<const volatile uint32_t *>(scanoutBytesAt + y * scanoutStride + column);
            const uint32_t scanned = *target;
            counts.sourceBlack += pixelSampleBlack(first);
            counts.scanoutBlack += pixelSampleBlack(scanned);
            counts.sourceGreen += pixelSampleGreen(first);
            counts.scanoutGreen += pixelSampleGreen(scanned);
            counts.sourceChanged += first != after;
            counts.scanoutMismatch += first == after && first != scanned;
        }
        sourceChanged |= counts.sourceChanged != 0;
        scanoutMismatch |= counts.scanoutMismatch != 0;
    }
    if (!lockPixelSampleResult()) return;
    gPixelSampleResult = result;
    ++gPixelSampleReports;
    gPixelSampleChangedFrames += sourceChanged;
    gPixelSampleMismatchFrames += scanoutMismatch;
    unlockPixelSampleResult();
}

extern "C" bool native_legacy_gop_frame_begin(const void *source, uint64_t sourceBytes, uint64_t sourceStride,
    const volatile void *scanout, uint64_t scanoutBytes, uint64_t scanoutStride, uint32_t width, uint32_t height)
{
    if (__atomic_load_n(&gFrameState, __ATOMIC_RELAXED) != kFrameArmed ||
        ((uintptr_t(scanout) | scanoutStride) & 3) != 0 ||
        !pixelSampleLayout(source, sourceBytes, sourceStride, width, height) ||
        !pixelSampleLayout(scanout, scanoutBytes, scanoutStride, width, height)) return false;

    uint32_t expected = kFrameArmed;
    if (!__atomic_compare_exchange_n(&gFrameState, &expected, kFrameCapturing, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return false;
    const auto *bytes = static_cast<const uint8_t *>(source);
    frameThumbnail(gFrameCapture->source, width, height, sourceStride, [bytes](uint64_t offset) {
        uint32_t pixel;
        memcpy(&pixel, bytes + offset, sizeof(pixel));
        return pixel;
    });
    return true;
}

// The CPU copy's error path leaves the explicit request armed for a later swap.
extern "C" void native_legacy_gop_frame_abort(void)
{
    __atomic_store_n(&gFrameState, kFrameArmed, __ATOMIC_RELEASE);
}

// Called after the scanout store barrier with the same validated mapping and geometry.
extern "C" void native_legacy_gop_frame_end(uint64_t timeUs, uint32_t format,
    const volatile void *scanout, uint64_t scanoutStride, uint32_t width, uint32_t height)
{
    const auto *bytes = static_cast<const volatile uint8_t *>(scanout);
    frameThumbnail(gFrameCapture->scanout, width, height, scanoutStride, [bytes](uint64_t offset) {
        return *reinterpret_cast<const volatile uint32_t *>(bytes + offset);
    });
    gFrameCapture->timeUs = timeUs;
    gFrameCapture->format = format;
    gFrameCapture->width = width;
    gFrameCapture->height = height;
    __atomic_store_n(&gFrameState, kFrameReady, __ATOMIC_RELEASE);
}

extern "C" void baldur_gop_frame_command(const char *arg, void (*emit)(const char *, size_t))
{
    if (!emit) return;
    if (!arg) arg = "";
    const bool arm = strcmp(arg, "arm") == 0;
    const bool status = *arg == '\0' || strcmp(arg, "status") == 0;
    uint32_t id = 0, row = 0;
    bool scanout = false;
    if (!arm && !status && !frameReadArgs(arg, id, scanout, row)) {
        frameCommandError(emit, "syntax");
        return;
    }
    const bool enabled = frameCaptureRequested();
    if (!enabled && !arm && !status) {
        frameCommandError(emit, "disabled");
        return;
    }
    // Capture writes without this lock. The display publishes immutable buffers
    // only when it sets Ready, and only the command path can rearm Ready.
    if (__atomic_exchange_n(&gFrameCommandLock, 1, __ATOMIC_ACQUIRE)) {
        frameCommandError(emit, "busy");
        return;
    }
    uint32_t state = __atomic_load_n(&gFrameState, __ATOMIC_ACQUIRE);
    char line[4 * kFrameWidth + 80];
    int bytes = 0;
    if (arm || status) {
        if (arm && enabled && (state == kFrameIdle || state == kFrameReady)) {
            if (!gFrameCapture) gFrameCapture = static_cast<FrameCapture *>(IOMallocZeroData(sizeof(FrameCapture)));
            if (!gFrameCapture) {
                __atomic_store_n(&gFrameCommandLock, 0, __ATOMIC_RELEASE);
                frameCommandError(emit, "no-memory");
                return;
            }
            if (++gFrameCapture->id == 0) ++gFrameCapture->id;
            state = kFrameArmed;
            __atomic_store_n(&gFrameState, state, __ATOMIC_RELEASE);
        }
        const char *name = !enabled ? "disabled" : state == kFrameIdle ? "idle" :
                           state == kFrameArmed ? "armed" : state == kFrameCapturing ? "capturing" : "ready";
        id = enabled && gFrameCapture ? gFrameCapture->id : 0;
        if (state == kFrameReady && enabled) {
            bytes = snprintf(line, sizeof(line), "BALDUR FRAME status state=%s id=%u w=%u h=%u "
                             "us=%llu format=%08x source_w=%u source_h=%u\n", name, id, kFrameWidth, kFrameHeight,
                             (unsigned long long)gFrameCapture->timeUs, gFrameCapture->format,
                             gFrameCapture->width, gFrameCapture->height);
        } else {
            bytes = snprintf(line, sizeof(line), "BALDUR FRAME status state=%s id=%u w=%u h=%u\n",
                             name, id, kFrameWidth, kFrameHeight);
        }
    } else if (state != kFrameReady || id != gFrameCapture->id) {
        __atomic_store_n(&gFrameCommandLock, 0, __ATOMIC_RELEASE);
        frameCommandError(emit, state != kFrameReady ? "not-ready" : "wrong-id");
        return;
    } else {
        bytes = snprintf(line, sizeof(line), "BALDUR FRAME row id=%u side=%s y=%u data=", id, scanout ? "dst" : "src", row);
        if (bytes > 0 && size_t(bytes) + kFrameWidth * 4 < sizeof(line)) {
            const auto &pixels = scanout ? gFrameCapture->scanout[row] : gFrameCapture->source[row];
            constexpr char hex[] = "0123456789abcdef";
            for (const uint16_t pixel : pixels) {
                line[bytes++] = hex[(pixel >> 12) & 15];
                line[bytes++] = hex[(pixel >> 8) & 15];
                line[bytes++] = hex[(pixel >> 4) & 15];
                line[bytes++] = hex[pixel & 15];
            }
            line[bytes++] = '\n';
        } else {
            bytes = 0;
        }
    }
    __atomic_store_n(&gFrameCommandLock, 0, __ATOMIC_RELEASE);
    if (bytes > 0 && size_t(bytes) < sizeof(line)) emit(line, size_t(bytes));
}

extern "C" void native_legacy_retirement_observed(IOService *display)
{
    gRetirements = gRetirements + 1;
    if (!gRetireLogged) {
        gRetireLogged = true;
        printf("BALDUR GopDisplay: first retirement display=%p retires=%llu\n",
               (void *)display, (unsigned long long)gRetirements);
    }
}

extern "C" size_t baldur_dpu_format_layers(char *buf, size_t cap) __attribute__((weak_import));

extern "C" void baldur_gop_display_report(void)
{
    /* pl52: the CDC "disp" verb. Everything the pl51 log could not show: how many
     * clients arrived, how many frames reached the scanout, and - the decisive
     * one - where each submitted swap stopped inside the lifecycle below. */
    printf("BALDUR GopDisplay: disp clients=%llu frames=%llu transfers=%llu retire=%llu "
           "vsync_send=%llu vsync_deliv=%llu rejected=%llu hotplug=%llu swapinfo=%llu/%llu "
           "guards=%llu\n",
           (unsigned long long)gClientEntries, (unsigned long long)gFrames,
           (unsigned long long)gTransfers, (unsigned long long)gRetirements,
           (unsigned long long)gVsyncSends, (unsigned long long)gVsyncDelivered,
           (unsigned long long)gRejectedSurfaces, (unsigned long long)gHotplugSends,
           (unsigned long long)gSwapInfoSends, (unsigned long long)gSwapInfoDelivered,
           (unsigned long long)gGuardHits);
    printf("BALDUR GopDisplay: swap validated=%u kicks=%u inflight=%u notready=%u nohead=%u "
           "latchbusy=%u fence=%u copy=%u blank=%u flips=%u latches=%u retires=%u slow=%u "
           "maxus=%u totalus=%u depth=%u\n",
           native_legacy_swapstat[0], native_legacy_swapstat[1], native_legacy_swapstat[2],
           native_legacy_swapstat[3], native_legacy_swapstat[4], native_legacy_swapstat[5],
           native_legacy_swapstat[6], native_legacy_swapstat[7], native_legacy_swapstat[8],
           native_legacy_swapstat[9], native_legacy_swapstat[10], native_legacy_swapstat[11],
           native_legacy_swapstat[12], native_legacy_swapstat[13], native_legacy_swapstat[14],
           native_legacy_swapstat[15]);
    printf("BALDUR GopDisplay: formats bgra=%u abgr=%u half=%u refused=%u lastfmt=%08x "
           "direct=%u gpu8=%u gpu16=%u cpu8=%u cpu16=%u\n",
           native_legacy_formats[0], native_legacy_formats[1], native_legacy_formats[2],
           native_legacy_formats[3], native_legacy_formats[4], native_legacy_formats[5],
           native_legacy_formats[6], native_legacy_formats[7], native_legacy_formats[8],
           native_legacy_formats[9]);
    printf("BALDUR GopDisplay: scanout flips=%u mapped=%u mapfail=%u released=%u copies=%u "
           "bootflips=%u gpuwait=%u waitus=%u maxwait=%u long250=%u miss8=%u "
           "surfaces=%u checked=%u\n",
           native_legacy_direct[0], native_legacy_direct[1], native_legacy_direct[2],
           native_legacy_direct[6], native_legacy_direct[7], native_legacy_direct[8],
           native_legacy_direct[9], native_legacy_direct[10], native_legacy_direct[11],
           native_legacy_direct[12], native_legacy_direct[13],
           native_legacy_surfaces[0], native_legacy_surfaces[1]);
    /* Whether prepare_scanout() is actually pacing the copy. counters holds the two INTF frame
     * values it last saw: if they never differ, the window it reads is not the one this display
     * advances, and the wait has switched itself off (disabled=1). */
    printf("BALDUR GopDisplay: scanoutwait counters=%u/%u valid=%u disabled=%u misses=%u\n",
           (unsigned)gScanoutCounter[0], (unsigned)gScanoutCounter[1],
           (unsigned)gScanoutCounterValid, (unsigned)gScanoutDisabled,
           (unsigned)gScanoutMisses);
    {
        uint64_t lastNs = 0, maxNs = 0, sumNs = 0;
        const uint64_t cnt = gCopyCount;
        absolutetime_to_nanoseconds(gCopyTicksLast, &lastNs);
        absolutetime_to_nanoseconds(gCopyTicksMax, &maxNs);
        absolutetime_to_nanoseconds(gCopyTicksSum, &sumNs);
        printf("BALDUR GopDisplay: copy n=%llu bytes=%llu last_us=%llu avg_us=%llu max_us=%llu\n",
               (unsigned long long)cnt, (unsigned long long)gCopyBytesLast,
               (unsigned long long)(lastNs / 1000ull),
               (unsigned long long)(cnt ? (sumNs / 1000ull) / cnt : 0ull),
               (unsigned long long)(maxNs / 1000ull));
    }

    {
        if (baldur_dpu_format_layers) {
            char lbuf[320] = {};
            if (baldur_dpu_format_layers(lbuf, sizeof(lbuf)) > 0) {
                printf("BALDUR GopDisplay: dpu-layers %s\n", lbuf);
            }
        }
    }

    if (!__atomic_load_n(&gPixelSampleEnabled, __ATOMIC_RELAXED) || !lockPixelSampleResult()) return;
    const auto sample = gPixelSampleResult;
    const uint64_t reports = gPixelSampleReports;
    const uint64_t sourceChanged = gPixelSampleChangedFrames;
    const uint64_t scanoutMismatch = gPixelSampleMismatchFrames;
    unlockPixelSampleResult();
    printf("BALDUR GopDisplay: sample reports=%llu changed_frames=%llu mismatch_frames=%llu "
           "cpu_frame=%llu us=%llu %ux%u format=%08x source_stride=%llu source_offset=%llu scanout_stride=%llu\n",
           (unsigned long long)reports, (unsigned long long)sourceChanged, (unsigned long long)scanoutMismatch,
           (unsigned long long)sample.frame, (unsigned long long)sample.timeUs, sample.width, sample.height, sample.format,
           (unsigned long long)sample.sourceStride, (unsigned long long)sample.sourceOffset, (unsigned long long)sample.scanoutStride);
    if (!reports) return;
    for (unsigned region = 0; region < kPixelSampleRegionCount; ++region) {
        const auto &counts = sample.counts[region];
        printf("BALDUR GopDisplay: sample %s points=%u black_src/dst=%u/%u green_src/dst=%u/%u changed=%u mismatch=%u\n",
               kPixelSampleRegions[region].name, kPixelSamplesPerRegion, counts.sourceBlack, counts.scanoutBlack,
               counts.sourceGreen, counts.scanoutGreen, counts.sourceChanged, counts.scanoutMismatch);
    }
}

// The panel scans 1904 x 3040. A full-size desktop pixel (x,y) maps to
// (y,3039-x), or (1903-y,x) with tb-land=3. Keep the full physical stride.
// Compare raw source bytes, including alpha, before conversion. An input
// tile always covers 16x16 output pixels (one KiB), even in the smaller mode.
template <unsigned Scale, bool Half>
static bool copyLandscapeTiles(volatile void *dst, uint64_t dstBytes, uint32_t dstStride,
                               const void *src, uint64_t srcBytes, uint32_t srcStride,
                               const uint8_t *table, uint32_t visibleRows,
                               uint8_t *previous, uint64_t previousBytes, bool compare,
                               uint32_t *changed, bool flipped)
{
    constexpr uint32_t width = 3040 / Scale, height = 1904 / Scale, edge = 16 / Scale;
    constexpr unsigned bpp = Half ? 8u : 4u;
    constexpr unsigned rowBytes = edge * bpp;
    static_assert((Scale == 1 || Scale == 2) && width % edge == 0 && height % edge == 0,
                  "incomplete landscape tiles");
    if (!dst || !src || (Half && !table) || ((uintptr_t)dst & 3u) || (dstStride & 3u) ||
        dstStride < 1904u * 4u || srcStride < width * bpp ||
        dstBytes < uint64_t(3040u - 1u) * dstStride + 1904u * 4u ||
        srcBytes < (uint64_t)(height - 1u) * srcStride + width * bpp) return false;
    if (!visibleRows || visibleRows > height || visibleRows % edge) return false;
    if (previousBytes < uint64_t(width) * visibleRows * bpp) previous = nullptr;
    auto *base = static_cast<volatile uint8_t *>(dst);
    const auto *source = static_cast<const uint8_t *>(src);
    alignas(16) uint32_t tile[edge][edge];
    uint32_t updated = 0;
    // Keep the same band of source lines hot. Never read back the WC panel.
    for (uint32_t col = 0; col < visibleRows; col += edge) {
        for (uint32_t x0 = 0; x0 < width; x0 += edge) {
            const uint32_t row = (flipped ? x0 : width - x0 - edge) * Scale;
            const uint32_t dstCol = (flipped ? height - col - edge : col) * Scale;
            const uint8_t *block = source + uint64_t(col) * srcStride + x0 * bpp;
            if (previous && compare) {
                const uint8_t *old = previous + (col * width + x0) * bpp;
                unsigned y = 0;
                for (; y < edge; ++y) {
                    // Fixed 32/64/128-byte rows. XOR/OR gives exact equality
                    // without a libc call per row or assuming source alignment.
                    const uint8_t *a = block + uint64_t(y) * srcStride;
                    const uint8_t *b = old + y * width * bpp;
                    uint64_t different = 0;
                    for (unsigned j = 0; j < rowBytes; j += 8) {
                        uint64_t left, right;
                        __builtin_memcpy(&left, a + j, sizeof(left));
                        __builtin_memcpy(&right, b + j, sizeof(right));
                        different |= left ^ right;
                    }
                    if (different) break;
                }
                if (y == edge) continue;
            }
            ++updated;
            for (unsigned y = 0; y < edge; ++y) {
                const unsigned dstY = flipped ? edge - 1u - y : y;
                const uint8_t *in = block + uint64_t(y) * srcStride;
                if (previous) {
                    uint8_t *saved = previous + ((col + y) * width + x0) * bpp;
                    __builtin_memcpy(saved, in, rowBytes);
                    in = saved;
                }
                if (Half) {
                    for (unsigned x = 0; x < edge; ++x) {
                        uint64_t p;
                        __builtin_memcpy(&p, in + 8u * x, 8u);
                        uint16_t r = (uint16_t)p, g = (uint16_t)(p >> 16), b = (uint16_t)(p >> 32);
                        tile[x][dstY] = 0xff000000u | (r < 32768 ? uint32_t(table[r]) << 16 : 0u) |
                            (g < 32768 ? uint32_t(table[g]) << 8 : 0u) | (b < 32768 ? table[b] : 0u);
                    }
                } else {
                    for (unsigned x = 0; x < edge; ++x) {
                        uint32_t p;
                        __builtin_memcpy(&p, in + 4u * x, 4u);
                        if (table) p = (p & 0xff000000u) | (uint32_t(table[(p >> 16) & 255]) << 16) |
                                        (uint32_t(table[(p >> 8) & 255]) << 8) | table[p & 255];
                        tile[x][dstY] = p;
                    }
                }
            }
            // Emit contiguous 64-byte runs. At scale 2, each 64-bit store
            // duplicates one pixel and each pair of scanlines uses one row.
            for (unsigned i = 0; i < 16; ++i) {
                auto *line = base + (uint64_t)(row + i) * dstStride + 4u * dstCol;
                const uint32_t *pixels = tile[flipped ? i / Scale : edge - 1u - i / Scale];
                if (!((uintptr_t)line & 7u)) {
                    auto *wide = reinterpret_cast<volatile uint64_t *>(line);
                    for (unsigned j = 0; j < 16; j += 2) {
                        wide[j / 2] = pixels[j / Scale] | ((uint64_t)pixels[(j + 1) / Scale] << 32);
                    }
                } else {
                    auto *narrow = reinterpret_cast<volatile uint32_t *>(line);
                    for (unsigned j = 0; j < 16; ++j) narrow[j] = pixels[j / Scale];
                }
            }
        }
    }
    if (changed) *changed = updated;
    return true;
}

// visibleRows is measured in source coordinates. 'half' describes the
// source pixel format (RGhA), independently of the halfSize desktop mode.
extern "C" bool baldur_copy_landscape(volatile void *dst, uint64_t dstBytes, uint32_t dstStride,
                                      const void *src, uint64_t srcBytes, uint32_t srcStride,
                                      bool half, const uint8_t *table, uint32_t visibleRows,
                                      uint8_t *previous, uint64_t previousBytes, bool compare,
                                      uint32_t *changed, bool halfSize, bool flipped)
{
    const auto copy = halfSize ? (half ? copyLandscapeTiles<2, true> : copyLandscapeTiles<2, false>)
                               : (half ? copyLandscapeTiles<1, true> : copyLandscapeTiles<1, false>);
    return copy(dst, dstBytes, dstStride, src, srcBytes, srcStride, table, visibleRows,
                previous, previousBytes, compare, changed, flipped);
}

extern "C" bool native_gop_gpu_offer(IOService *, void *, IOMemoryDescriptor *, uint64_t,
                                      uint32_t, uint32_t, uint32_t);
extern "C" volatile uint64_t native_gop_gpu_completions, native_gop_gpu_failures, native_gop_gpu_abandoned;
static IOService *gBaldurPresenter;

extern "C" void baldur_publish_presenter(IOService *presenter)
{
    // IOResources and the built-in display stay attached for this boot.
    presenter->retain();
    __atomic_store_n(&gBaldurPresenter, presenter, __ATOMIC_RELEASE);
}

/* Sample before waking the rotation helper, otherwise its own submission
 * can appear in the pending jobs. Only sample no-offset BGRA offers.
 * No raw addresses go to the log and the ordinary offer is never blocked. */
extern "C" bool baldur_a840_writers_enabled(void) __attribute__((weak_import));
extern "C" void baldur_a840_observe_source(uint64_t, uint64_t, uint64_t) __attribute__((weak_import));
static void sampleRotationSource(IOMemoryDescriptor *memory)
{
    if (!memory || !&baldur_a840_writers_enabled || !&baldur_a840_observe_source ||
        !baldur_a840_writers_enabled() ||
        (&baldur_a840_frame_fences_enabled && baldur_a840_frame_fences_enabled())) return;
    const uint64_t bytes = memory->getLength();
    const uint64_t pages = (bytes + 4095u) >> 12;
    if (!pages || pages > 65536) return;
    auto key = [memory](uint64_t page) -> uint64_t {
        IOByteCount len = 0;
        addr64_t pa = memory->getPhysicalSegment(page << 12, &len, kIOMemoryMapperNone);
        return len && !(pa & 4095u) ? pa : 0;
    };
    baldur_a840_observe_source(key(0), key(pages / 2), key(pages - 1));
}

extern "C" bool native_legacy_gpu_offer(void *display, IOMemoryDescriptor *memory, uint64_t stride,
                                        uint32_t width, uint32_t height, uint32_t format)
{
    IOService *presenter = __atomic_load_n(&gBaldurPresenter, __ATOMIC_ACQUIRE);
    if (!presenter || format != NGP_BGRX8888 || width != 3040 || height != 1904) return false;
    sampleRotationSource(memory);
    const uint64_t start = mach_absolute_time();
    if (!native_gop_gpu_offer(presenter, display, memory, stride, width, height, format)) return false;
    gRotationStart = start;
    static uint64_t offers;
    if ((++offers % 120) == 1)
        printf("BALDUR GopDisplay: GPU rotate offers=%llu completed=%llu failed=%llu abandoned=%llu\n",
               (unsigned long long)offers, (unsigned long long)native_gop_gpu_completions,
               (unsigned long long)native_gop_gpu_failures, (unsigned long long)native_gop_gpu_abandoned);
    return true;
}

extern "C" void baldur_gop_rotation_done(void)
{
    // Only one offer can be outstanding. This includes presenter scheduling
    // and the return to the display gate, not just shader execution.
    if (gRotationStart) gTiming.rotation.add(mach_absolute_time() - gRotationStart);
    gRotationStart = 0;
}

extern "C" void native_legacy_gpu_fallback_observed(int status)
{
    printf("BALDUR GopDisplay: GPU rotate fallback status=%x\n", status);
}

extern "C" bool baldur_gop_send_vsync(void *display, uint64_t timestamp, uint64_t continuousTime,
                                      uint64_t interval)
{
    /* The family's own display-refresh sender. The render server paces its
     * display timer by these messages; pl46's no-op left it without a vblank. */
    gVsyncSends = gVsyncSends + 1;
    typedef void (*Fn)(void *, uint64_t, uint64_t, uint64_t);
    Fn send = legacyFamilyFunction<Fn>(kLegacySwapNotifyDispatchFixture);
    if (!display || !send) {
        if (!gVsyncLogged) {
            gVsyncLogged = true;
            printf("BALDUR GopDisplay: vsync sender unavailable (display=%p slide=%llx), clients get no vblank\n",
                   (void *)display, (unsigned long long)gIoavSlide);
        }
        return false;
    }
    if (!gVsyncLogged) {
        gVsyncLogged = true;
        printf("BALDUR GopDisplay: vsync sender live (fixture %llx + slide %llx)\n",
               (unsigned long long)kLegacySwapNotifyDispatchFixture, (unsigned long long)gIoavSlide);
    }
    send(display, timestamp, continuousTime, interval);
    gVsyncDelivered = gVsyncDelivered + 1;
    return true; // The family sender returns void. This counts dispatches.
}

extern "C" void native_legacy_vsync_notify(void *display, uint64_t timestamp, uint64_t continuousTime,
                                           uint64_t interval)
{
    (void)baldur_gop_send_vsync(display, timestamp, continuousTime, interval);
}

extern "C" bool native_legacy_set_refresh_properties(void *display)
{
    /* Publishes IOMFBDisplayRefresh through slot-301 refresh words. Nothing in
     * the family calls it; without it the render server keeps its own 1/60 s
     * heartbeat, so this is pacing fidelity rather than a hard blocker. */
    typedef bool (*Fn)(void *);
    Fn publish = legacyFamilyFunction<Fn>(kLegacyRefreshPropertiesFixture);
    if (!display || !publish) {
        if (!gRefreshLogged) {
            gRefreshLogged = true;
            printf("BALDUR GopDisplay: refresh publisher unavailable (display=%p), render server keeps 1/60 s\n",
                   (void *)display);
        }
        return false;
    }
    bool ok = publish(display);
    if (!gRefreshLogged) {
        gRefreshLogged = true;
        printf("BALDUR GopDisplay: IOMFBDisplayRefresh published=%d\n", ok ? 1 : 0);
    }
    return ok;
}

extern "C" size_t baldur_dpu_format_diag(char *, size_t);
extern "C" size_t baldur_dpu_format_panel(char *, size_t, uint64_t, uint32_t, uint32_t, bool);
extern "C" size_t baldur_dpu_format_route(char *, size_t);
extern "C" size_t baldur_dpu_format_overlay(char *, size_t);
static unsigned gVsyncEvents[7];
extern "C" void native_legacy_vsync_observed(unsigned event, unsigned)
{
    // Refresh attribute queries may also arrive outside the display gate.
    if (event < 7) __atomic_fetch_add(&gVsyncEvents[event], 1u, __ATOMIC_RELAXED);
}

static uint64_t gPanelSwaps;
extern "C" uint64_t baldur_panel_swaps(void)
{
    return __atomic_load_n(&gPanelSwaps, __ATOMIC_RELAXED);
}

static bool tbVsyncProbeEnabled(void)
{
    static int cached = -1;
    int state = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (state < 0) {
        unsigned mode = 0;
        state = (PE_parse_boot_argn("tb-vsync-probe", &mode, sizeof(mode)) && mode == 1u) ? 1 : 0;
        __atomic_store_n(&cached, state, __ATOMIC_RELEASE);
    }
    return state != 0;
}

extern "C" void baldur_gop_probe_vsync_queues(const void *display, const char *tag)
{
    if (!display || !tag || !tbVsyncProbeEnabled()) return;
    static constexpr unsigned kProbeOffsets[9] = {
        0x2070u, 0x2078u, 0x2080u, 0x2088u, 0x2090u,
        kLegacyRelbufHeadOffset, 0x20a0u, 0x20a8u, kLegacyNotifyObjectOffset,
    };
    constexpr unsigned kLegacySwapInfoTimeOffset = 0x0108u;
    static_assert(kLegacySwapInfoTimeOffset + sizeof(uint64_t) <= BALDUR_GOP_INSTANCE_SIZE,
                  "swap_info_time offset out of bounds");
    static_assert(kLegacyNotifyObjectOffset + sizeof(uintptr_t) <= BALDUR_GOP_INSTANCE_SIZE,
                  "notify offset out of bounds");
    const auto *base = static_cast<const unsigned char *>(display);
    uint32_t qmask = 0;
    for (unsigned i = 0; i < 9u; ++i) {
        uintptr_t ptr = 0;
        memcpy(&ptr, base + kProbeOffsets[i], sizeof(ptr));
        if (ptr != 0) qmask |= (1u << i);
    }
    uint64_t swapInfoTime = 0;
    memcpy(&swapInfoTime, base + kLegacySwapInfoTimeOffset, sizeof(swapInfoTime));
    printf("BALDUR GopDisplay: vsync-probe tag=%s disp=%p qmask=0x%03x swap_info_time=%llu\n",
           tag, display, qmask, (unsigned long long)swapInfoTime);
}

extern "C" void baldur_gop_swap_timing(uint64_t validated, unsigned hz, bool client, bool armed, bool irq,
                                      const BaldurPanelTimes *times, const void *display)
{
    __atomic_fetch_add(&gPanelSwaps, 1ULL, __ATOMIC_RELAXED);
    static uint64_t window, last;
    static uint32_t prevIntf[2], prevCycle;
    static bool prevFresh;
    const uint64_t now = mach_absolute_time();
    if (validated && validated <= now) gTiming.swap.add(now - validated);
    if (times) gTiming.record(*times, now, last);
    if (last) {
        const uint64_t gap = GopDuration::us(now - last);
        ++gTiming.gaps[gap <= 7000 ? 0 : gap <= 11000 ? 1 : gap <= 18000 ? 2 :
                       gap <= 34000 ? 3 : gap <= 100000 ? 4 : 5];
        // Exclude only long gaps before the next request was validated.
        // A slow GPU completion for an already queued frame stays visible.
        if (gap > 100000 && validated > last && GopDuration::us(validated - last) > 100000) {
            ++gTiming.idleGaps;
        } else if (!prevFresh || !gScanoutFresh || prevCycle != gScanoutCycle) {
            ++gTiming.unsampled;
        } else {
            for (unsigned i = 0; i < 2; ++i) {
                const uint32_t step = gScanoutCounter[i] - prevIntf[i];
                ++gTiming.intfStep[i][step < 3u ? step : 3u];
            }
        }
    }
    prevIntf[0] = gScanoutCounter[0];
    prevIntf[1] = gScanoutCounter[1];
    prevFresh = gScanoutFresh;
    prevCycle = gScanoutCycle;
    gScanoutFresh = false;
    last = now;
    ++gTiming.retired;
    if (window && gTiming.retired < 600) return;

    // Never read MDSS here. Use the existing wait's last INTF samples even
    // when no client requested interrupts. Window time includes idle gaps.
    const auto &t = gTiming;
    printf("BALDUR GopDisplay: swaps=%u window_ms=%llu avg/max_us swap=%llu/%llu wait=%u:%llu/%llu "
           "rotate=%u:%llu/%llu gap_ms_le_7_11_18_34_100_over=%u/%u/%u/%u/%u/%u\n",
           t.retired, window ? GopDuration::us(now - window) / 1000 : 0ULL,
           t.swap.avgUs(), t.swap.maxUs(), t.wait.count, t.wait.avgUs(), t.wait.maxUs(),
           t.rotation.count, t.rotation.avgUs(), t.rotation.maxUs(),
           t.gaps[0], t.gaps[1], t.gaps[2], t.gaps[3], t.gaps[4], t.gaps[5]);
    // Only successful, normally retired GPU panel swaps have a complete trace.
    if (t.queue.count || t.rejected) {
        printf("BALDUR GopDisplay: stages n=%u rejected=%u avg/max_us queue=%llu/%llu setup=%llu/%llu "
               "scan=%llu/%llu preoffer=%llu/%llu client=%llu/%llu gate=%llu/%llu finish=%llu/%llu "
               "dequeue=%llu/%llu family=%llu/%llu tail=%llu/%llu\n",
               t.queue.count, t.rejected, t.queue.avgUs(), t.queue.maxUs(), t.setup.avgUs(), t.setup.maxUs(),
               t.scan.avgUs(), t.scan.maxUs(), t.preOffer.avgUs(), t.preOffer.maxUs(),
               t.client.avgUs(), t.client.maxUs(), t.gate.avgUs(), t.gate.maxUs(),
               t.finish.avgUs(), t.finish.maxUs(), t.dequeue.avgUs(), t.dequeue.maxUs(),
               t.family.avgUs(), t.family.maxUs(), t.tail.avgUs(), t.tail.maxUs());
        printf("BALDUR GopDisplay: arrival count:avg/max_us overlap=%u:%llu/%llu next=%u:%llu/%llu idle=%u\n",
               t.overlap.count, t.overlap.avgUs(), t.overlap.maxUs(),
               t.next.count, t.next.avgUs(), t.next.maxUs(), t.idle);
        for (unsigned i = 0; i < 4; ++i) {
            const auto &d = t.drag[i];
            if (d.client.count)
                printf("BALDUR drag class=%u n=%u ge2ms=%u lt826_n_slow=%u/%u ltBW9_n_slow=%u/%u bw11=%u peak1200=%u unknown=%u "
                       "client_us=%llu split_n=%u pre/ahead/own/post_us=%llu/%llu/%llu/%llu\n",
                       i, d.client.count, d.slow, d.cold, d.coldSlow, d.lowBW, d.lowSlow,
                       d.bw11, d.peak, d.unknown, d.client.avgUs(),
                       d.own.count, d.pre.avgUs(), d.ahead.avgUs(), d.own.avgUs(), d.post.avgUs());
        }
    }
    printf("BALDUR GopDisplay: intf_steps_0_1_2_3plus left=%u/%u/%u/%u right=%u/%u/%u/%u "
           "submit_idle_gt100ms=%u unsampled=%u pair_retry=%u aligned=%u\n",
           t.intfStep[0][0], t.intfStep[0][1], t.intfStep[0][2], t.intfStep[0][3],
           t.intfStep[1][0], t.intfStep[1][1], t.intfStep[1][2], t.intfStep[1][3],
           t.idleGaps, t.unsampled, t.rechecked, t.rejoined);
    if (t.cycleChanges || t.sleepSkips || t.missedEdges) {
        printf("BALDUR GopDisplay: panel epoch=%u changes=%u sleep_skips=%u edge_misses=%u\n",
               gScanoutCycle, t.cycleChanges, t.sleepSkips, t.missedEdges);
    }
    if (t.vigChecks) {
        printf("BALDUR GopDisplay: vig checks=%u blocked=%u admits=%u skip=%u cross=%u match=%u mismatch=%u "
               "saved_epoch=%u bad=%x programmed=%x/%x current=%x/%x probe_us=%u:%llu/%llu\n",
               t.vigChecks, t.vigBlocked, t.vigAdmits, t.vigSkip, t.vigCross, t.vigMatch, t.vigMismatch,
               t.vigEpoch, t.vigMask, t.vigAddr[0], t.vigAddr[1], t.vigAddr[2], t.vigAddr[3],
               t.vigTime.count, t.vigTime.avgUs(), t.vigTime.maxUs());
    }
    printf("BALDUR GopDisplay: tb-vbl active=%u fast=%u votes=%u edges=%u raced=%u "
           "timeouts=%u unavailable=%u polls=%u backoff=%u requested=%u switches=%u prepares=%u\n",
           (unsigned)gPacingActive, t.fast, t.votes, t.edges, t.raced, t.timeout,
           t.unavailable, t.polled, gPacingBackoff, (unsigned)gPacingRequested, t.switches, t.wait.count);
    unsigned v[7];
    for (unsigned i = 0; i < 7; ++i) v[i] = __atomic_load_n(&gVsyncEvents[i], __ATOMIC_RELAXED);
    const char *state = !hz ? "no-timer" : !client ? "no-client" : !armed ? "not-armed" :
                        irq ? "irq+watchdog" : "timer-only";
    printf("BALDUR GopDisplay: pacing hz=%u state=%s irq=%u arm=%u hw=%u timer=%u idle=%u "
           "late=%u start=%u refresh=%u sent=%llu intf=%u/%u valid=%u off=%u hw_pace=%u\n",
           hz, state, (unsigned)irq, v[0], v[6], v[1], v[2], v[3], v[4], v[5],
           (unsigned long long)gVsyncDelivered, gScanoutCounter[0], gScanoutCounter[1],
           (unsigned)gScanoutCounterValid, (unsigned)gScanoutDisabled,
           (unsigned)baldur_gop_hw_pace_active(hz));
    char status[256] = {};
    baldur_dpu_format_diag(status, sizeof(status));
    printf("BALDUR GopDisplay: %s BGRA=%u &BGA=%u RGhA=%u direct=%u gpu8=%u cpu8=%u\n",
           status, native_legacy_formats[0], native_legacy_formats[1], native_legacy_formats[2],
           native_legacy_formats[5], native_legacy_formats[6], native_legacy_formats[8]);
    if (baldur_dpu_format_panel(status, sizeof(status), window ? GopDuration::us(now - window) : 0ULL,
                                prevIntf[0], prevIntf[1], prevFresh))
        printf("BALDUR GopDisplay: %s\n", status);
    if (baldur_dpu_format_route(status, sizeof(status)))
        printf("BALDUR GopDisplay: %s extra_requests=%u\n", status,
               __atomic_load_n(&gExtraLayerRequests, __ATOMIC_RELAXED));
    if (baldur_dpu_format_overlay(status, sizeof(status)))
        printf("BALDUR GopDisplay: %s\n", status);
    baldur_gop_probe_vsync_queues(display, "panel");
    gTiming = {};
    window = now;
}

extern "C" void native_legacy_swap_info_dispatch(void *display, void *blob)
{
    /* The family's swap-statistics sender. It dereferences the notification
     * object at instance +0x2108 without a null check, so that pointer is tested
     * here first; a display that never started leaves it null and is skipped. */
    gSwapInfoSends = gSwapInfoSends + 1;
    typedef void (*Fn)(void *, void *);
    Fn dispatch = legacyFamilyFunction<Fn>(kLegacySwapInfoDispatchFixture);
    if (!display || !blob || !dispatch) {
        if (!gSwapInfoLogged) {
            gSwapInfoLogged = true;
            printf("BALDUR GopDisplay: swap-info sender unavailable (display=%p blob=%p)\n",
                   (void *)display, blob);
        }
        return;
    }
    uintptr_t notification = 0;
    memcpy(&notification, (const unsigned char *)display + kLegacyNotifyObjectOffset, sizeof(notification));
    if (!notification) {
        if (!gSwapInfoLogged) {
            gSwapInfoLogged = true;
            printf("BALDUR GopDisplay: swap-info sender has no notification object at +%x, skipped\n",
                   kLegacyNotifyObjectOffset);
        }
        return;
    }
    if (!gSwapInfoLogged) {
        gSwapInfoLogged = true;
        printf("BALDUR GopDisplay: swap-info sender live (fixture %llx + slide %llx)\n",
               (unsigned long long)kLegacySwapInfoDispatchFixture, (unsigned long long)gIoavSlide);
    }
    dispatch(display, blob);
    gSwapInfoDelivered = gSwapInfoDelivered + 1;
}

extern "C" void native_legacy_hotplug_notify(void *display, uint64_t state)
{
    // Main-panel bootstrap publishes the initial connected state before
    // the workloop is ready. dispext0 uses slot 382 for subsequent events.
    gHotplugSends = gHotplugSends + 1;
    if (display) {
        uint32_t value = (uint32_t)state;
        memcpy((unsigned char *)display + kLegacyHotPlugState, &value, sizeof(value));
    }
    printf("BALDUR GopDisplay: hotplug state %llu published to the family\n",
           (unsigned long long)state);
}

extern "C" OSObject *native_legacy_ioav_timing(const void *data, uint32_t standardType, uint32_t timingStandard)
{
    gIoavRequests = gIoavRequests + 1;
    if (!data) {
        printf("BALDUR GopDisplay: IOAV timing called without data\n");
        return nullptr;
    }
    if (!ioavPrepare()) {
        return nullptr;
    }
    /* withData's own sequence: allocate through the class, then initWithData
     * through the object's live vtable (slot 0x170, diversity 0xf722). */
    OSObject *timing = OSMetaClass::allocClassWithName("IOAVVideoTimingElement");
    if (!timing) {
        printf("BALDUR GopDisplay: IOAV timing allocation failed\n");
        return nullptr;
    }
    uintptr_t vtable = ioavObjectVtable(timing);
    uintptr_t expected = kIoavTimingVtableFixture + 16 + gIoavSlide;
    if (vtable != expected) {
        printf("BALDUR GopDisplay: IOAV timing vtable %p != %p, element rejected\n",
               (void *)vtable, (void *)expected);
        timing->release();
        return nullptr;
    }
    typedef bool (*Fn)(void *, const void *, uint32_t, uint32_t);
    Fn initWithData = ioavEntry<Fn>(vtable, kIoavTimingInitWithDataSlot,
                                    kIoavTimingInitWithDataDiversity);
    bool built = initWithData ? initWithData(timing, data, standardType, timingStandard) : false;
    printf("BALDUR GopDisplay: IOAV timing=%p vtable=%p initWithData=%d%s\n",
           (void *)timing, (void *)vtable, built ? 1 : 0,
           initWithData ? "" : " (slot rejected)");
    if (!built) {
        timing->release();
        return nullptr;
    }
    gIoavTimings = gIoavTimings + 1;
    return timing;
}

extern "C" void native_legacy_ioav_timing_colors(OSObject *timing, OSArray *colors)
{
    if (!timing || !colors) {
        printf("BALDUR GopDisplay: IOAV setColorElements skipped (timing=%p colors=%p)\n",
               (void *)timing, (void *)colors);
        return;
    }
    uintptr_t vtable = ioavObjectVtable(timing);
    typedef void (*Fn)(void *, OSArray *);
    Fn setColorElements = vtable ? ioavEntry<Fn>(vtable, kIoavTimingSetColorElementsSlot,
                                                 kIoavTimingSetColorElementsDiversity) : nullptr;
    if (!setColorElements) {
        printf("BALDUR GopDisplay: IOAV setColorElements unavailable (vtable=%p)\n", (void *)vtable);
        return;
    }
    setColorElements(timing, colors);
    printf("BALDUR GopDisplay: IOAV setColorElements done\n");
}

extern "C" OSObject *native_legacy_ioav_color(uint32_t standardType, uint32_t depth, uint32_t encoding,
                                              uint32_t range, uint32_t eotf, uint32_t colorimetry, bool wide,
                                              const OSDictionary *primaries, const OSDictionary *gamma,
                                              const OSDictionary *matrix, const OSSet *capabilities)
{
    gIoavRequests = gIoavRequests + 1;
    if (!ioavPrepare()) {
        return nullptr;
    }
    if (!gIoavSlideValid) {
        printf("BALDUR GopDisplay: IOAV color skipped, slide unresolved\n");
        return nullptr;
    }
    /* withCapabilities is not virtual: no colour-vtable entry exists for it, so
     * it is called at fixture + slide after the prologue check. */
    uintptr_t address = kIoavColorFactoryFixture + gIoavSlide;
    if (!ioavTextLooksLive(address)) {
        printf("BALDUR GopDisplay: IOAV color factory not at %p, color stays unpublished\n",
               (void *)address);
        return nullptr;
    }
    typedef OSObject *(*Fn)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, bool,
                            const OSDictionary *, const OSDictionary *, const OSDictionary *, const OSSet *);
    Fn withCapabilities = reinterpret_cast<Fn>(
        ptrauth_sign_unauthenticated(reinterpret_cast<void *>(address),
                                     ptrauth_key_function_pointer, 0));
    OSObject *color = withCapabilities(standardType, depth, encoding, range, eotf, colorimetry, wide,
                                       primaries, gamma, matrix, capabilities);
    uintptr_t vtable = color ? ioavObjectVtable(color) : 0;
    uintptr_t expected = kIoavColorVtableFixture + 16 + gIoavSlide;
    printf("BALDUR GopDisplay: IOAV color=%p vtable=%p expected=%p\n",
           (void *)color, (void *)vtable, (void *)expected);
    if (!color || vtable != expected) {
        if (color) {
            color->release();
        }
        return nullptr;
    }
    gIoavColors = gIoavColors + 1;
    return color;
}

using BaldurRelbufSender = IOReturn (*)(void *, uint32_t, uint64_t, uint64_t);
extern "C" bool baldur_gop_relbuf_available(void)
{
    return legacyFamilyFunction<BaldurRelbufSender>(kLegacyRelbufDispatchFixture) != nullptr;
}

extern "C" bool baldur_gop_relbuf_client(const void *display)
{
    uintptr_t head = 0;
    if (display) memcpy(&head, (const uint8_t *)display + kLegacyRelbufHeadOffset, sizeof(head));
    return head != 0;
}

// Called on the family completion path after the current, non-dropped
// request has released its source. The external DPU owns a separate copy.
// The caller already honors legacy-relbuf-info=0.
extern "C" IOReturn native_legacy_relbufinfo_notify_dispatch(void *display, uint32_t swapID,
                                                             uint64_t time1, uint64_t time2)
{
    if (!display || !swapID) return kIOReturnBadArgument;
    static uint32_t skipped, delivered, failed;
    if (!baldur_gop_relbuf_client(display)) {
        if (__atomic_add_fetch(&skipped, 1U, __ATOMIC_RELAXED) == 1U)
            printf("BALDUR GopDisplay: no release client\n");
        return kIOReturnNotReady;
    }
    const auto send = legacyFamilyFunction<BaldurRelbufSender>(kLegacyRelbufDispatchFixture);
    const auto result = send ? send(display, swapID, time1, time2) : kIOReturnUnsupported;
    if (result == kIOReturnSuccess) {
        if (__atomic_add_fetch(&delivered, 1U, __ATOMIC_RELAXED) == 1U)
            printf("BALDUR GopDisplay: release live swap=%u\n", swapID);
    } else if (__atomic_add_fetch(&failed, 1U, __ATOMIC_RELAXED) == 1U) {
        printf("BALDUR GopDisplay: release failed rc=%x\n", unsigned(result));
    }
    return result;
}

// The A840 archive supplies the strong global fence hooks. Optional weak
// hooks must never claim that a source is complete without a real fence.
extern "C" __attribute__((weak)) bool native_adreno_fences(uint32_t *submitted, uint32_t *retired)
{
    (void)submitted;
    (void)retired;
    return false;
}

extern "C" __attribute__((weak)) bool native_adreno_fences_detail(uint32_t *a, uint32_t *b, uint32_t *c)
{
    (void)a;
    (void)b;
    (void)c;
    return false;
}

extern "C" __attribute__((weak)) bool native_adreno_surface_fence(uint64_t first_pa, uint64_t mid_pa, uint64_t last_pa, void *info)
{
    (void)first_pa;
    (void)mid_pa;
    (void)last_pa;
    (void)info;
    return false;
}

extern "C" __attribute__((weak)) void native_adreno_register_display_wake(void (*cb)(void *ctx), void *ctx)
{
    (void)cb;
    (void)ctx;
}

extern "C" __attribute__((weak)) void native_adreno_arm_display_watch(uint32_t r0Target, uint32_t r1Target,
                                                                      uint32_t globalTarget, bool useSurface)
{
    (void)r0Target;
    (void)r1Target;
    (void)globalTarget;
    (void)useSurface;
}

extern "C" __attribute__((weak)) void native_adreno_disarm_display_watch(void)
{
}

extern "C" int native_gpu_trace_enabled(void)
{
    return 0;
}

extern "C" void native_gpu_trace_record(uint32_t event, uint32_t pid, const uint64_t *values, uint32_t count)
{
    (void)event;
    (void)pid;
    (void)values;
    (void)count;
}

/* M3 weak defaults for optional Adreno/DPU hooks referenced via weak_import by
 * upstream GopFramebuffer NativeLegacyDisplay.cpp. coalesce_weak_for_fixup_chains()
 * promotes these to strong when no hardware GPU/DPU archive is linked (0 chained
 * fixup imports) and defers to real drivers automatically in M4. */
extern "C" __attribute__((weak)) void sheng_gpu_note_display_wait(void)
{
}

extern "C" __attribute__((weak)) int sheng_dpu_vblank_register(void (*cb)(void *), void *ctx)
{
    (void)cb;
    (void)ctx;
    return -1;
}

extern "C" __attribute__((weak)) void sheng_dpu_vblank_arm(bool enable)
{
    (void)enable;
}

extern "C" __attribute__((weak)) uint64_t sheng_dpu_vblank_last_abs(void)
{
    return 0;
}

extern "C" __attribute__((weak)) void sheng_display_standby_notify(bool off)
{
    (void)baldur_backlight_power(!off);
}

extern "C" __attribute__((weak)) void sheng_display_standby_wait_awake(void)
{
}

extern "C" __attribute__((weak)) bool native_adreno_both_rings_fences(
    uint32_t *r0_sub, uint32_t *r0_hw, uint32_t *r1_sub, uint32_t *r1_hw)
{
    (void)r0_sub;
    (void)r0_hw;
    (void)r1_sub;
    (void)r1_hw;
    return false;
}

extern "C" __attribute__((weak)) bool native_adreno_ring_done_lockfree(
    uint32_t ring_done[2], uint32_t *recovery_epoch)
{
    (void)ring_done;
    (void)recovery_epoch;
    return false;
}

extern "C" __attribute__((weak)) void native_adreno_scanout_released(void)
{
}

extern "C" __attribute__((weak)) bool native_dpu_ubwc_ready(void)
{
    return false;
}

extern "C" __attribute__((weak)) void native_dpu_set_scanout_slot(unsigned slot, uint64_t physical)
{
    (void)slot;
    (void)physical;
}

extern "C" __attribute__((weak)) bool native_dpu_retain_ubwc_companion(
    uint64_t anchor_pa, IOMemoryDescriptor **out_comp,
    uint32_t *out_total_bytes, uint32_t *out_pixel_offset,
    uint32_t *out_pixel_pitch, uint32_t *out_flag_pitch)
{
    (void)anchor_pa;
    (void)out_comp;
    (void)out_total_bytes;
    (void)out_pixel_offset;
    (void)out_pixel_pitch;
    (void)out_flag_pitch;
    return false;
}

extern "C" __attribute__((weak)) bool native_dpu_ubwc_companion_matches(
    uint64_t anchor_pa, const IOMemoryDescriptor *comp_desc, bool cur_active)
{
    (void)anchor_pa;
    (void)comp_desc;
    (void)cur_active;
    return false;
}
