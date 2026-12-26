// SPDX-License-Identifier: BSD-2-Clause-Patent
// Baldur (TB323FU / SM8850P) macOS 27.3 (26C5035r) IOHIDDevice Runtime-Adopted Bridge.
//
// Built-in display-bound fingers, physical pen and hardware buttons each have
// their own IOHIDDevice. macOS handles touch gestures and the system keyboard.
//
// Uses runtime live-vtable adoption against prelinked IOHIDFamily (exact same XnuPrelink-safe
// arm64e PAC pattern proven in BaldurEthernet.cpp and GopDisplayStart.cpp), requiring zero
// external IOHIDFamily headers and zero fixed-VA .S bindings.

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
#include <IOKit/pwr_mgt/RootDomain.h>
#endif
#include <kern/clock.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <ptrauth.h>
#include <stdint.h>
#include <string.h>

#include "BaldurHidSlots.h"
#include "BaldurNt36536.h"
#include "BaldurTouch.h"

extern kmod_info_t g_kernel_kmod_info;

namespace {

constexpr uint16_t kMetaClassBaseDiversity = 0xcda1;

/* Verified 26C5035r IOHIDDevice vtable slots & PAC diversities (hid-device-26C5035r.json). */
constexpr unsigned kSlotGetMetaClass     = 7;   /* 0xfffc */
constexpr unsigned kSlotFree             = 22;  /* 0xedc5 */
constexpr unsigned kSlotInitDict         = 77;  /* 0x43aa */
constexpr unsigned kSlotStart            = 190; /* 0x3c68 */
constexpr unsigned kSlotStop             = 191; /* 0xb085 */
constexpr unsigned kSlotHandleOpen       = 195; /* 0x55eb */
constexpr unsigned kSlotNewTransport     = 275; /* 0x6be3 */
constexpr unsigned kSlotNewProduct       = 277; /* 0x4f55 */
constexpr unsigned kSlotNewVendorID      = 278; /* 0x4897 */
constexpr unsigned kSlotNewProductID     = 279; /* 0x01c8 */
constexpr unsigned kSlotNewPrimaryUsage  = 282; /* 0x3fbc */
constexpr unsigned kSlotNewPrimaryPage   = 283; /* 0x4e1a */
constexpr unsigned kSlotNewReportDesc    = 284; /* 0x3f76 (pure virtual) */
constexpr unsigned kSlotHandleReport     = 285; /* 0xd548 */
constexpr unsigned kSlotNewLocationID    = 296; /* 0x54cf */
constexpr unsigned kSlotHandleReportTime = 301; /* 0xfc7f */

enum HidRole : uint8_t {
    kRolePen     = 1,
    kRoleButtons = 2,
    kRoleDirect  = 5,
};

/* --- Compact USB HID Report Descriptors --- */

/* Consumer Buttons (Report ID 2, 2 bytes: Menu, Power, Vol+, Vol-). */
static const uint8_t kButtonsReportDesc[] = {
    0x05, 0x0C,                   /* Usage Page (Consumer) */
    0x09, 0x01,                   /* Usage (Consumer Control) */
    0xA1, 0x01,                   /* Collection (Application) */
      0x85, 0x02,                 /*   Report ID (2) */
      0x09, 0x40,                 /*   Menu */
      0x09, 0x30,                 /*   Power */
      0x09, 0xE9,                 /*   Volume Increment */
      0x09, 0xEA,                 /*   Volume Decrement */
      0x15, 0x00, 0x25, 0x01,
      0x75, 0x01, 0x95, 0x04,
      0x81, 0x02,
      0x75, 0x04, 0x95, 0x01,
      0x81, 0x03,
    0xC0
};

static constexpr unsigned kBufRingSize = 4u;

struct BaldurHidObj {
    uint8_t familyStorage[BALDUR_HID_INSTANCE_SIZE];
    HidRole role;
    uint8_t pad[3];
    uint32_t ringIdx;
    IOBufferMemoryDescriptor *bufs[kBufRingSize];
};

static_assert(offsetof(BaldurHidObj, role) == BALDUR_HID_INSTANCE_SIZE,
              "Family storage must match 26C5035r IOHIDDevice instance size");

class BaldurHidMetaClass final : public OSMetaClass {
public:
    static void *operator new(size_t, void *p) noexcept { return p; }
    BaldurHidMetaClass(const char *name, const OSMetaClass *superClass, unsigned int size)
        : OSMetaClass(name, superClass, size) {}
    OSObject *alloc() const override { return nullptr; }
};

alignas(BaldurHidMetaClass) unsigned char gHidMetaStorage[sizeof(BaldurHidMetaClass)];
const OSMetaClass *gHidMeta;
const volatile uint64_t *gLiveHidVtable;
uint64_t gAdoptedHidVtable[BALDUR_HID_SLOT_COUNT];
uintptr_t gHidC2Addr;
uint32_t gHidInited;

BaldurHidObj *gDirectDev;
static baldur_touch_frame directPrevious;
static uint64_t directLastSentUs;
static uint64_t directDuplicateFrames;
BaldurHidObj *gPenDev;
BaldurHidObj *gBtnDev;
volatile uint64_t gLastActivityMs;

uint32_t landscapeMode()
{
    static uint32_t mode = 4u;
    uint32_t current = __atomic_load_n(&mode, __ATOMIC_ACQUIRE);
    if (current == 4u) {
        uint32_t wanted = 0;
        PE_parse_boot_argn("tb-land", &wanted, sizeof(wanted));
        // Half-size rendering is expanded onto the same panel. Absolute
        // ranges, touch and pen coordinates stay in panel units.
        current = wanted <= 3u ? wanted : 0u;
        __atomic_store_n(&mode, current, __ATOMIC_RELEASE);
    }
    return current;
}

/* Inverse of the scanout rotation, in tenths of a panel pixel. */
static void landscapePoint(uint16_t &x, uint16_t &y, bool flipped)
{
    const uint16_t px = x < 19040u ? x : 19039u;
    const uint16_t py = y < 30400u ? y : 30399u;
    x = flipped ? py : 30399u - py;
    y = flipped ? 19039u - px : px;
}

bool canonicalKernelVa(uintptr_t addr)
{
    return (addr >> 48) == 0xffffull && (addr & 1u) == 0;
}

template <typename Fn>
Fn hidSlot(unsigned slot)
{
    const volatile uint64_t *entryPtr = &gLiveHidVtable[slot];
    uintptr_t signedEntry = (uintptr_t)entryPtr[0];
    uint16_t div = baldur_hid_slot_diversity[slot];
    void *resigned = ptrauth_auth_and_resign(
        (void *)signedEntry,
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator((void *)(uintptr_t)entryPtr, div),
        ptrauth_key_function_pointer,
        0);
    return reinterpret_cast<Fn>(resigned);
}

void installHidOverride(unsigned slot, void *fn)
{
    uint16_t div = baldur_hid_slot_diversity[slot];
    void *raw = ptrauth_strip(fn, ptrauth_key_function_pointer);
    void *signedPtr = ptrauth_sign_unauthenticated(
        raw,
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator((void *)&gAdoptedHidVtable[slot], div));
    gAdoptedHidVtable[slot] = (uint64_t)(uintptr_t)signedPtr;
}

const OSMetaClass *hid_getMetaClass(const void *) { return gHidMeta; }

// Mirror NativeLegacyDisplay::containerID. The framebuffer may start after HID.
// macOS matches the digitizer's displayUUID with IOMFBUUID and the container
// with the DisplayID 0x29 block. Never associate an external HID or the pen.
static void directDisplayID(IORegistryEntry *device)
{
    uint64_t seed = 0;
    if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
        OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
        if (id && id->getLength() >= sizeof(seed)) memcpy(&seed, id->getBytesNoCopy(), sizeof(seed));
        chosen->release();
    }
    uint64_t h = 0xcbf29ce484222325ULL;
    for (unsigned i = 0; i < 8; ++i) h = (h ^ ((seed >> (8*i)) & 255)) * 0x100000001b3ULL;
    uint8_t u[16];
    for (unsigned half = 0; half < 2; ++half) {
        for (const char *c = "builtin-display-container"; *c; ++c) h = (h ^ (uint8_t)*c) * 0x100000001b3ULL;
        h = (h ^ half) * 0x100000001b3ULL;
        for (unsigned i = 0; i < 8; ++i) u[8*half+i] = (uint8_t)(h >> (8*i));
    }
    u[6] = (u[6] & 15u) | 0x50u;
    u[8] = (u[8] & 63u) | 0x80u;
    char uuid[37];
    snprintf(uuid, sizeof(uuid), "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
             u[0],u[1],u[2],u[3],u[4],u[5],u[6],u[7],u[8],u[9],u[10],u[11],u[12],u[13],u[14],u[15]);
    device->setProperty("displayUUID", uuid);
    device->setProperty("kUSBContainerID", uuid);
}

// User HID services match asynchronously. Propagate pairing properties on
// this device's interface and event service only, even after a rematch.
static void directPairChildren(IORegistryEntry *parent, OSObject *uuid, bool isPen, unsigned depth)
{
    OSBoolean *wantDispatch = isPen ? kOSBooleanFalse : kOSBooleanTrue;
    const uint64_t wantUsage = isPen ? 0x02ULL : 0x04ULL;
    OSIterator *it = parent->getChildIterator(gIOServicePlane);
    if (!it) return;
    while (OSObject *child = it->getNextObject()) {
        IORegistryEntry *entry = OSDynamicCast(IORegistryEntry, child);
        if (!entry) continue;
        bool iface = entry->metaCast("IOHIDInterface") != nullptr;
        if (!iface && !entry->metaCast("IOHIDEventService") && !entry->metaCast("AppleUserHIDEventService")) continue;
        OSObject *display = entry->getProperty("displayUUID");
        OSObject *container = entry->getProperty("kUSBContainerID");
        if (!display || !container || !uuid->isEqualTo(display) || !uuid->isEqualTo(container) ||
            entry->getProperty("DigitizerCollectionDispatch") != wantDispatch) {
            entry->setProperty("Built-In", kOSBooleanTrue);
            entry->setProperty("DisplayIntegrated", kOSBooleanTrue);
            entry->setProperty("DigitizerCollectionDispatch", wantDispatch);
            entry->setProperty("PrimaryUsagePage", 0x0DULL, 32);
            entry->setProperty("PrimaryUsage", wantUsage, 32);
            entry->setProperty("kUSBContainerID", uuid);
            entry->setProperty("displayUUID", uuid);
        }
        if (iface && depth) directPairChildren(entry, uuid, isPen, depth - 1);
    }
    it->release();
}

bool hid_init(void *self, OSDictionary *dict)
{
    typedef bool (*InitFn)(void *, OSDictionary *);
    if (!hidSlot<InitFn>(kSlotInitDict)(self, dict)) {
        return false;
    }
    BaldurHidObj *obj = reinterpret_cast<BaldurHidObj *>(self);
    IOService *svc = reinterpret_cast<IOService *>(self);
    svc->setProperty("Built-In", kOSBooleanTrue);
    svc->setProperty("HIDDefaultBehavior", "");
    if (obj->role == kRoleDirect) {
        directDisplayID(svc);
        svc->setProperty("DisplayIntegrated", kOSBooleanTrue);
        svc->setProperty("DigitizerCollectionDispatch", kOSBooleanTrue);
        svc->setProperty("PrimaryUsagePage", 0x0DULL, 32);
        svc->setProperty("PrimaryUsage", 0x04ULL, 32);
        svc->setProperty("VendorID", 0x0603ULL, 32);
        svc->setProperty("ProductID", 0x653AULL, 32);
        svc->setProperty("LocationID", 0x01A80005ULL, 32);
        svc->setProperty("ReportInterval", 4000ULL, 32);
        svc->setProperty("BatchInterval", 0ULL, 32);
        svc->setProperty("MaxContactCount", (uint64_t)BALDUR_TOUCH_MAX_FINGERS, 32);
        svc->setProperty("BaldurDirectEnabled", kOSBooleanTrue);
    } else if (obj->role == kRolePen) {
        directDisplayID(svc);
        svc->setProperty("DisplayIntegrated", kOSBooleanTrue);
        svc->setProperty("DigitizerCollectionDispatch", kOSBooleanFalse);
        svc->setProperty("PrimaryUsagePage", 0x0DULL, 32);
        svc->setProperty("PrimaryUsage", 0x02ULL, 32);
        svc->setProperty("VendorID", 0x0603ULL, 32);
        svc->setProperty("ProductID", 0x6537ULL, 32);  /* NT36536 Pen */
        svc->setProperty("LocationID", 0x01A80001ULL, 32);
    } else {
        svc->setProperty("PrimaryUsagePage", 0x0CULL, 32);
        svc->setProperty("PrimaryUsage", 0x01ULL, 32);
        svc->setProperty("VendorID", 0x17EFULL, 32);   /* Lenovo */
        svc->setProperty("ProductID", 0x323FULL, 32);  /* TB323FU Buttons */
        svc->setProperty("LocationID", 0x01A80002ULL, 32);
    }
    return true;
}

bool hid_start(void *self, IOService *provider)
{
    BaldurHidObj *obj = reinterpret_cast<BaldurHidObj *>(self);
    size_t cap = (obj->role == kRoleDirect) ? BALDUR_HID_TOUCH_RPT_LEN
               : (obj->role == kRolePen)    ? BALDUR_HID_PEN_RPT_LEN
               : BALDUR_HID_BTN_RPT_LEN;
    for (unsigned i = 0; i < kBufRingSize; i++) {
        obj->bufs[i] = IOBufferMemoryDescriptor::withCapacity(cap, kIODirectionOutIn, false);
        if (!obj->bufs[i]) {
            return false;
        }
        obj->bufs[i]->setLength(cap);
    }
    typedef bool (*StartFn)(void *, IOService *);
    return hidSlot<StartFn>(kSlotStart)(self, provider);
}

void hid_stop(void *self, IOService *provider)
{
    typedef void (*StopFn)(void *, IOService *);
    hidSlot<StopFn>(kSlotStop)(self, provider);
}

void hid_free(void *self)
{
    BaldurHidObj *obj = reinterpret_cast<BaldurHidObj *>(self);
    for (unsigned i = 0; i < kBufRingSize; i++) {
        OSSafeReleaseNULL(obj->bufs[i]);
    }
    typedef void (*FreeFn)(void *);
    hidSlot<FreeFn>(kSlotFree)(self);
}

bool hid_handleOpen(void *self, IOService *client, IOOptionBits options, void *arg)
{
    typedef bool (*OpenFn)(void *, IOService *, IOOptionBits, void *);
    bool ok = hidSlot<OpenFn>(kSlotHandleOpen)(self, client, options, arg);
    if (ok) {
        const BaldurHidObj *obj = reinterpret_cast<const BaldurHidObj *>(self);
        if (obj->role == kRoleDirect && client && client->metaCast("IOHIDInterface")) {
            IOService *svc = reinterpret_cast<IOService *>(self);
            if (OSObject *uuid = svc->getProperty("displayUUID")) {
                client->setProperty("kUSBContainerID", uuid);
                client->setProperty("displayUUID", uuid);
            }
        }
        const char *rname = (obj->role == kRoleDirect) ? "direct"
                          : (obj->role == kRolePen)    ? "pen"
                                                       : "buttons";
        const char *cname = (client && client->getMetaClass())
                          ? client->getMetaClass()->getClassName() : "?";
        printf("BALDUR HID: %s opened by %s\n", rname, cname);
    }
    return ok;
}

OSString *hid_newTransportString(const void *self)
{
    const BaldurHidObj *obj = reinterpret_cast<const BaldurHidObj *>(self);
    return OSString::withCString(obj->role == kRoleButtons ? "Virtual" : "FIFO");
}

OSString *hid_newProductString(const void *self)
{
    const BaldurHidObj *obj = reinterpret_cast<const BaldurHidObj *>(self);
    if (obj->role == kRoleDirect) return OSString::withCString("Lenovo Y700 NT36536 Touch Screen");
    if (obj->role == kRolePen)    return OSString::withCString("Lenovo Tab Pen Plus (NT36536)");
    return OSString::withCString("Lenovo Legion Y700 Hardware Buttons");
}

OSNumber *hid_newVendorID(const void *self)
{
    const BaldurHidObj *obj = reinterpret_cast<const BaldurHidObj *>(self);
    return OSNumber::withNumber(obj->role == kRoleButtons ? 0x17EFULL : 0x0603ULL, 32);
}

OSNumber *hid_newProductID(const void *self)
{
    const BaldurHidObj *obj = reinterpret_cast<const BaldurHidObj *>(self);
    uint32_t pid = (obj->role == kRoleDirect) ? 0x653au
                 : (obj->role == kRolePen)    ? 0x6537u
                                              : 0x323Fu;
    return OSNumber::withNumber((uint64_t)pid, 32);
}

OSNumber *hid_newPrimaryUsagePage(const void *self)
{
    const BaldurHidObj *obj = reinterpret_cast<const BaldurHidObj *>(self);
    uint64_t pg = (obj->role == kRoleButtons) ? 0x0CULL
                                              : 0x0DULL;
    return OSNumber::withNumber(pg, 32);
}

OSNumber *hid_newPrimaryUsage(const void *self)
{
    const BaldurHidObj *obj = reinterpret_cast<const BaldurHidObj *>(self);
    uint32_t u = (obj->role == kRoleDirect) ? 0x04u :
                 (obj->role == kRoleButtons) ? 0x01u : 0x02u;
    return OSNumber::withNumber((uint64_t)u, 32);
}

OSNumber *hid_newLocationID(const void *self)
{
    const BaldurHidObj *obj = reinterpret_cast<const BaldurHidObj *>(self);
    return OSNumber::withNumber(0x01A80000ULL + (uint64_t)obj->role, 32);
}

// ID 1, ten parallel Finger collections, contact count and 100-us scan time.
// Match the NT36536 six-byte contact encoder, including explicit release records.
static IOReturn directDescriptor(IOMemoryDescriptor **outDesc)
{
    constexpr uint8_t head[] = {0x05,0x0d, 0x09,0x04, 0xa1,1, 0x85,1};
    const uint16_t w = landscapeMode() ? 30399 : 19039;
    const uint16_t h = landscapeMode() ? 19039 : 30399;
    const uint8_t mmX = landscapeMode() ? 190 : 118, mmY = landscapeMode() ? 118 : 190;
    const uint8_t finger[] = {
        0x09,0x22, 0xa1,2,                            // Finger
        0x15,0, 0x25,1, 0x75,1, 0x95,3,
        0x09,0x42, 0x09,0x32, 0x09,0x47, 0x81,2,    // tip, in range, confidence
        0x95,1, 0x75,5, 0x81,3,
        0x09,0x51, 0x25,10, 0x75,8, 0x81,2,         // contact ID 1..10, 0 unused
        0xa4, 0x05,1, 0x75,16, 0x35,0, 0x65,0x11, 0x55,0x0f, // push, SI length, 0.1 cm
        0x09,0x30, 0x26,(uint8_t)w,(uint8_t)(w>>8), 0x46,mmX,0, 0x81,2,
        0x09,0x31, 0x26,(uint8_t)h,(uint8_t)(h>>8), 0x46,mmY,0, 0x81,2,
        0xb4, 0xc0
    };
    constexpr uint8_t tail[] = {
        0x09,0x54, 0x25,10, 0x75,8, 0x81,2,
        0x09,0x56, 0x27,0xff,0xff,0,0, 0x55,0x0c, 0x66,0x01,0x10, 0x75,16, 0x81,2, 0xc0
    };
    static_assert(BALDUR_HID_TOUCH_RPT_LEN == 4 + BALDUR_TOUCH_MAX_FINGERS * 6, "contact capacity");
    uint8_t desc[sizeof(head) + sizeof(finger)*BALDUR_TOUCH_MAX_FINGERS + sizeof(tail)];
    memcpy(desc, head, sizeof(head));
    for (unsigned i = 0; i < BALDUR_TOUCH_MAX_FINGERS; ++i)
        memcpy(desc + sizeof(head) + i * sizeof(finger), finger, sizeof(finger));
    memcpy(desc + sizeof(desc) - sizeof(tail), tail, sizeof(tail));
    *outDesc = IOBufferMemoryDescriptor::withBytes(desc, sizeof(desc), kIODirectionOutIn);
    return *outDesc ? kIOReturnSuccess : kIOReturnNoMemory;
}

/* Pen Digitizer (Report ID 1, 12 bytes: flags, X, Y, Pressure 0..4095, TiltX/Y, TransducerIdx)
 * with 190 x 118 mm active panel physical dimensions so dual-screen desktop binds to internal panel. */
static IOReturn penDescriptor(IOMemoryDescriptor **outDesc)
{
    const uint16_t w = landscapeMode() ? 30399 : 19039;
    const uint16_t h = landscapeMode() ? 19039 : 30399;
    const uint8_t mmX = landscapeMode() ? 190 : 118;
    const uint8_t mmY = landscapeMode() ? 118 : 190;
    const uint8_t desc[] = {
        0x05, 0x0D,                   /* Usage Page (Digitizer) */
        0x09, 0x02,                   /* Usage (Pen) */
        0xA1, 0x01,                   /* Collection (Application) */
          0x85, 0x01,                 /*   Report ID (1) */
          0x09, 0x20,                 /*   Usage (Stylus) */
          0xA1, 0x00,                 /*   Collection (Physical) */
            0x09, 0x42,               /*     Tip Switch */
            0x09, 0x44,               /*     Barrel Switch */
            0x09, 0x5A,               /*     Secondary Barrel Switch */
            0x09, 0x32,               /*     In Range */
            0x15, 0x00, 0x25, 0x01,
            0x75, 0x01, 0x95, 0x04,
            0x81, 0x02,
            0x75, 0x04, 0x95, 0x01,   /*     4-bit pad */
            0x81, 0x03,
            0xA4,                     /*     Push */
            0x05, 0x01,               /*     Usage Page (Generic Desktop) */
            0x15, 0x00, 0x35, 0x00,   /*     Logical Min (0), Physical Min (0) */
            0x65, 0x11, 0x55, 0x0F,   /*     Unit (SI Linear cm), Exp (-1 = 0.1 cm) */
            0x75, 0x10, 0x95, 0x01,
            0x09, 0x30,               /*     X */
            0x26, (uint8_t)w, (uint8_t)(w >> 8),
            0x46, mmX, 0x00,
            0x81, 0x02,
            0x09, 0x31,               /*     Y */
            0x26, (uint8_t)h, (uint8_t)(h >> 8),
            0x46, mmY, 0x00,
            0x81, 0x02,
            0xB4,                     /*     Pop (restores Digitizer page & resets Unit/Phys) */
            0x09, 0x30,               /*     Tip Pressure (0..4095) */
            0x15, 0x00, 0x26, 0xFF, 0x0F,
            0x75, 0x10, 0x95, 0x01,
            0x81, 0x02,
            0x09, 0x3D,               /*     X Tilt (-60..60) */
            0x09, 0x3E,               /*     Y Tilt (-60..60) */
            0x15, 0xC4, 0x25, 0x3C,
            0x75, 0x08, 0x95, 0x02,
            0x81, 0x02,
            0x09, 0x38,               /*     Transducer Index (0..1) */
            0x15, 0x00, 0x25, 0x01,
            0x75, 0x10, 0x95, 0x01,
            0x81, 0x02,
          0xC0,
        0xC0
    };
    static_assert(BALDUR_HID_PEN_RPT_LEN == 12u, "pen report size");
    *outDesc = IOBufferMemoryDescriptor::withBytes(desc, sizeof(desc), kIODirectionOutIn);
    return *outDesc ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn hid_newReportDescriptor(const void *self, IOMemoryDescriptor **outDesc)
{
    if (!outDesc) return kIOReturnBadArgument;
    const BaldurHidObj *obj = reinterpret_cast<const BaldurHidObj *>(self);
    if (obj->role == kRoleDirect) return directDescriptor(outDesc);
    if (obj->role == kRolePen) return penDescriptor(outDesc);
    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::withBytes(
        kButtonsReportDesc, sizeof(kButtonsReportDesc), kIODirectionOutIn);
    if (!md) return kIOReturnNoMemory;
    *outDesc = md;
    return kIOReturnSuccess;
}

BaldurHidObj *spawnHidDevice(HidRole role, const char *name, IOService *provider)
{
    BaldurHidObj *obj = (BaldurHidObj *)OSObject::operator new(sizeof(BaldurHidObj));
    if (!obj) return nullptr;
    memset(obj, 0, sizeof(BaldurHidObj));
    obj->role = role;

    typedef void (*C2Fn)(void *, const OSMetaClass *);
    C2Fn c2 = reinterpret_cast<C2Fn>(
        ptrauth_sign_unauthenticated((void *)gHidC2Addr, ptrauth_key_function_pointer, 0));
    c2(obj, gHidMeta);

    void *signedVptr = ptrauth_sign_unauthenticated(
        (void *)gAdoptedHidVtable,
        ptrauth_key_cxx_vtable_pointer,
        ptrauth_blend_discriminator((void *)obj, kMetaClassBaseDiversity));
    memcpy(obj, &signedVptr, sizeof(signedVptr));

    IOService *svc = reinterpret_cast<IOService *>(obj);
    if (!svc->init()) {
        svc->release();
        return nullptr;
    }
    svc->setName(name);
    if (!svc->attach(provider)) {
        svc->release();
        return nullptr;
    }
    if (!svc->start(provider)) {
        svc->detach(provider);
        svc->release();
        return nullptr;
    }
    svc->registerService();
    return obj;
}

int dispatchReport(BaldurHidObj *dev, const uint8_t *report, size_t len, uint64_t tsAbs)
{
    if (!dev || !gLiveHidVtable) return -19;
    uint32_t idx = __atomic_fetch_add(&dev->ringIdx, 1u, __ATOMIC_RELAXED) % kBufRingSize;
    IOBufferMemoryDescriptor *md = dev->bufs[idx];
    if (!md || !md->getBytesNoCopy()) return -12;
    memcpy(md->getBytesNoCopy(), report, len);
    md->setLength(len);
    if (tsAbs != 0ULL) {
        typedef IOReturn (*RptTimeFn)(void *, uint64_t, IOMemoryDescriptor *, uint32_t, IOOptionBits);
        IOReturn rc = hidSlot<RptTimeFn>(kSlotHandleReportTime)(dev, tsAbs, md, 0u, 0u);
        return (rc == kIOReturnSuccess) ? 0 : (int)rc;
    }
    typedef IOReturn (*RptFn)(void *, IOMemoryDescriptor *, uint32_t, IOOptionBits);
    IOReturn rc = hidSlot<RptFn>(kSlotHandleReport)(dev, md, 0u, 0u);
    return (rc == kIOReturnSuccess) ? 0 : (int)rc;
}

const OSMetaClass *findMetaClass(const char *name)
{
    const OSSymbol *sym = OSSymbol::withCString(name);
    if (!sym) return nullptr;
    const OSMetaClass *meta = OSMetaClass::getMetaClassWithName(sym);
    sym->release();
    return meta;
}

} /* namespace */

extern "C" {

// Retain the display archive ABI without drawing an input overlay over macOS.
bool baldur_touch_keyboard_visible(void) { return false; }
uint32_t baldur_touch_keyboard_overlay(volatile void *, uint32_t) { return 0; }

static int registerInputDevices(bool panelEnabled)
{

    const OSMetaClass *ioHidMeta = findMetaClass("IOHIDDevice");
    if (!ioHidMeta) {
        (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
        (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDEventDriver");
        for (unsigned i = 0; i < 20 && !ioHidMeta; ++i) {
            ioHidMeta = findMetaClass("IOHIDDevice");
            if (!ioHidMeta) IOSleep(100);
        }
    }
    if (!ioHidMeta || ioHidMeta->getClassSize() != BALDUR_HID_INSTANCE_SIZE) {
        printf("BALDUR HID: IOHIDDevice meta=%p size=0x%x expected=0x%x\n",
               (const void *)ioHidMeta,
               ioHidMeta ? ioHidMeta->getClassSize() : 0u,
               (unsigned)BALDUR_HID_INSTANCE_SIZE);
        return -19;
    }

    uintptr_t slide = (uintptr_t)ioHidMeta - BALDUR_HID_METACLASS_VA;
    if ((slide & 0x3FFFull) != 0) {
        printf("BALDUR HID: unaligned slide %llx\n", (unsigned long long)slide);
        return -22;
    }
    uintptr_t liveVtableAddr = BALDUR_HID_VTABLE_VA + slide;
    uintptr_t c2Addr = BALDUR_HID_C2_VA + slide;
    if (!canonicalKernelVa(liveVtableAddr) || !canonicalKernelVa(c2Addr)) {
        return -14;
    }
    uint32_t c2Prologue = 0;
    memcpy(&c2Prologue, (const void *)c2Addr, sizeof(c2Prologue));
    if (c2Prologue != 0xd503245fu) {
        printf("BALDUR HID: C2 prologue %08x != bti c\n", c2Prologue);
        return -22;
    }

    const volatile uint64_t *liveVtable = (const volatile uint64_t *)liveVtableAddr;
    for (unsigned s = 0; s < BALDUR_HID_SLOT_COUNT; s++) {
        uintptr_t target = (uintptr_t)ptrauth_strip((void *)(uintptr_t)liveVtable[s],
                                                      ptrauth_key_function_pointer);
        if (!canonicalKernelVa(target) || (target & 3u) != 0) {
            printf("BALDUR HID: invalid live vtable slot %u\n", s);
            return -22;
        }
    }
    gLiveHidVtable = liveVtable;
    gHidC2Addr = c2Addr;

    void *modHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    BaldurHidMetaClass *metaObj = new (gHidMetaStorage) BaldurHidMetaClass(
        "BaldurHidDevice", ioHidMeta, (unsigned int)sizeof(BaldurHidObj));
    (void)OSMetaClass::postModLoad(modHandle);
    gHidMeta = metaObj;

    for (unsigned s = 0; s < BALDUR_HID_SLOT_COUNT; s++) {
        uint16_t div = baldur_hid_slot_diversity[s];
        void *resigned = ptrauth_auth_and_resign(
            (void *)(uintptr_t)liveVtable[s],
            ptrauth_key_function_pointer,
            ptrauth_blend_discriminator((void *)(uintptr_t)&liveVtable[s], div),
            ptrauth_key_function_pointer,
            ptrauth_blend_discriminator((void *)&gAdoptedHidVtable[s], div));
        gAdoptedHidVtable[s] = (uint64_t)(uintptr_t)resigned;
    }

    installHidOverride(kSlotGetMetaClass,    (void *)&hid_getMetaClass);
    installHidOverride(kSlotFree,            (void *)&hid_free);
    installHidOverride(kSlotInitDict,        (void *)&hid_init);
    installHidOverride(kSlotStart,           (void *)&hid_start);
    installHidOverride(kSlotStop,            (void *)&hid_stop);
    installHidOverride(kSlotHandleOpen,      (void *)&hid_handleOpen);
    installHidOverride(kSlotNewTransport,    (void *)&hid_newTransportString);
    installHidOverride(kSlotNewProduct,      (void *)&hid_newProductString);
    installHidOverride(kSlotNewVendorID,     (void *)&hid_newVendorID);
    installHidOverride(kSlotNewProductID,    (void *)&hid_newProductID);
    installHidOverride(kSlotNewPrimaryUsage, (void *)&hid_newPrimaryUsage);
    installHidOverride(kSlotNewPrimaryPage,  (void *)&hid_newPrimaryUsagePage);
    installHidOverride(kSlotNewReportDesc,   (void *)&hid_newReportDescriptor);
    installHidOverride(kSlotNewLocationID,   (void *)&hid_newLocationID);

    OSDictionary *match = IOService::serviceMatching("IOHIDResource");
    IOService *provider = match ? IOService::waitForMatchingService(match, 5000000000ULL) : nullptr;
    if (match) match->release();
    if (!provider) {
        provider = IOService::getResourceService();
        if (provider) provider->retain();
    }
    if (!provider) {
        printf("BALDUR HID: no provider\n");
        return -19;
    }

    if (panelEnabled) {
        gDirectDev = spawnHidDevice(kRoleDirect, "BaldurDirectHid", provider);
        gPenDev = spawnHidDevice(kRolePen, "BaldurPenHid", provider);
    }
    gBtnDev = spawnHidDevice(kRoleButtons, "BaldurButtonsHid", provider);
    provider->release();
    printf("BALDUR HID: registered direct=%p pen=%p buttons=%p\n",
           (void *)gDirectDev, (void *)gPenDev, (void *)gBtnDev);
    return (gBtnDev && (!panelEnabled || gDirectDev)) ? 0 : -12;
}

int baldur_hid_init(bool panelEnabled)
{
    /* Both touch and buttons may reach this while IOHIDResource is starting. */
    uint32_t idle = 0;
    if (__atomic_compare_exchange_n(&gHidInited, &idle, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        const int rc = registerInputDevices(panelEnabled);
        __atomic_store_n(&gHidInited, rc ? 3u : 2u, __ATOMIC_RELEASE);
        return rc;
    }
    while (__atomic_load_n(&gHidInited, __ATOMIC_ACQUIRE) == 1u) IOSleep(5);
    return __atomic_load_n(&gHidInited, __ATOMIC_ACQUIRE) == 2u ? 0 : -19;
}

void baldur_hid_tickle_user_activity(const char *reason)
{
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    if (__atomic_load_n(&native_keyboard_lid_closed, __ATOMIC_ACQUIRE) != 0u) {
        return;
    }
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    uint64_t ms = (ns / 1000000ULL) | 1ULL;
    uint64_t prev = __atomic_load_n(&gLastActivityMs, __ATOMIC_ACQUIRE);
    if (prev && ms >= prev && (ms - prev) < 3000ULL) {
        return;
    }
    if (!__atomic_compare_exchange_n(&gLastActivityMs, &prev, ms, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        return;
    }
    if (IOPMrootDomain *root = IOService::getPMRootDomain()) {
        IOService *src = gDirectDev ? reinterpret_cast<IOService *>(gDirectDev)
                                   : static_cast<IOService *>(root);
        root->requestUserActive(src, reason ? reason : "baldur hid");
    }
#else
    (void)reason;
#endif
}

// The controller omits lifted fingers. Include their last coordinates once,
// with Tip and InRange clear. A live contact and a lift never share an ID.
static int directTouch(const baldur_touch_frame &frame, uint64_t ts,
                       bool dedupEnabled, bool *didSend, bool *changed)
{
    if (didSend) *didSend = false;
    if (changed) *changed = false;
    baldur_touch_frame next = {};
    baldur_touch_frame packet = {};
    const bool same = nvt_prepare_direct(&frame, &directPrevious, &next, &packet);
    if (!packet.count) return 0;
    if (!ts) ts = mach_absolute_time();
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(ts, &ns);
    const uint64_t nowUs = ns / 1000ULL;
    if (dedupEnabled && same && directLastSentUs != 0ULL &&
        nowUs >= directLastSentUs && (nowUs - directLastSentUs) < 32000ULL) {
        ++directDuplicateFrames;
        return 0;
    }
    uint8_t report[BALDUR_HID_TOUCH_RPT_LEN];
    baldur_nvt_encode_touch_hid(&packet, (uint16_t)(ns / 100000ULL), report);
    int rc = dispatchReport(gDirectDev, report, sizeof(report), ts);
    // The worker skips subsequent empty frames. Give a transiently rejected
    // final release a second chance with a fresh descriptor.
    if (rc && !next.count) rc = dispatchReport(gDirectDev, report, sizeof(report), mach_absolute_time());
    static uint32_t frames, peak, failures;
    if (rc) ++failures;
    else {
        directPrevious = next;
        directLastSentUs = next.count ? nowUs : 0ULL;
        ++frames;
        if (didSend) *didSend = true;
        if (changed) *changed = !same;
    }
    if (rc ? (failures == 1 || failures % 240u == 0) :
             (frames == 1 || next.count > peak || frames % 240u == 0 || !next.count)) {
        if (next.count > peak) peak = next.count;
        IOService *svc = reinterpret_cast<IOService *>(gDirectDev);
        svc->setProperty("BaldurDirectFrames", (uint64_t)frames, 32);
        svc->setProperty("BaldurDirectMaxContacts", (uint64_t)peak, 32);
        svc->setProperty("BaldurDirectFailures", (uint64_t)failures, 32);
    }
    return rc;
}

static bool sPrevPenPresent = false;
static bool sPrevPenTip = false;
static uint16_t sPrevPenX = 0, sPrevPenY = 0;

void baldur_hid_cancel_touch(void)
{
    if (gDirectDev && directPrevious.count) {
        const baldur_touch_frame empty = {};
        (void)directTouch(empty, mach_absolute_time(), false, nullptr, nullptr);
    }
}

void baldur_hid_cancel_pen(void)
{
    if (gPenDev && (sPrevPenPresent || sPrevPenTip)) {
        const struct baldur_pen_state empty = {};
        (void)baldur_hid_publish_pen(&empty, mach_absolute_time());
    }
}

void baldur_hid_poll_display_pairing_now(bool force)
{
    if (!gDirectDev && !gPenDev) return;
    static uint64_t firstUs = 0ULL;
    static uint64_t lastUs = 0ULL;
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    const uint64_t nowUs = ns / 1000ULL;
    if (firstUs == 0ULL) firstUs = nowUs;
    const uint64_t intervalUs = (nowUs >= firstUs && (nowUs - firstUs) < 15000000ULL)
                                ? 250000ULL : 2000000ULL;
    if (!force && lastUs != 0ULL && nowUs >= lastUs && (nowUs - lastUs) < intervalUs) {
        return;
    }
    lastUs = nowUs;
    if (gDirectDev) {
        IOService *svc = reinterpret_cast<IOService *>(gDirectDev);
        if (OSObject *uuid = svc->getProperty("displayUUID")) directPairChildren(svc, uuid, false, 1);
    }
    if (gPenDev) {
        IOService *svc = reinterpret_cast<IOService *>(gPenDev);
        if (OSObject *uuid = svc->getProperty("displayUUID")) directPairChildren(svc, uuid, true, 1);
    }
}

void baldur_hid_poll_display_pairing(void)
{
    baldur_hid_poll_display_pairing_now(false);
}

int baldur_hid_publish_touch_ex(const struct baldur_touch_frame *frame, uint64_t ts_abs,
                                bool dedup_enabled, bool *did_send, bool *changed)
{
    if (did_send) *did_send = false;
    if (changed) *changed = false;
    if (!gDirectDev || !frame) return -19;
    const uint32_t landscape = landscapeMode();
    struct baldur_touch_frame logical;
    if (landscape && frame->count) {
        logical = *frame;
        for (unsigned i = 0; i < logical.count && i < BALDUR_TOUCH_MAX_FINGERS; ++i)
            landscapePoint(logical.contacts[i].x, logical.contacts[i].y, landscape == 3u);
        frame = &logical;
    }
    if (frame->count) baldur_hid_tickle_user_activity("baldur touch");
    return directTouch(*frame, ts_abs, dedup_enabled, did_send, changed);
}

int baldur_hid_publish_touch(const struct baldur_touch_frame *frame, uint16_t scan_time, uint64_t ts_abs)
{
    (void)scan_time;
    return baldur_hid_publish_touch_ex(frame, ts_abs, false, nullptr, nullptr);
}

int baldur_hid_publish_pen(const struct baldur_pen_state *pen, uint64_t ts_abs)
{
    if (!gPenDev || !pen) return -19;
    struct baldur_pen_state logical = *pen;
    const auto clampTilt = [](int v) -> int {
        return v < -60 ? -60 : (v > 60 ? 60 : v);
    };
    const int tx = clampTilt(pen->tilt_x);
    const int ty = clampTilt(pen->tilt_y);
    const uint32_t landscape = landscapeMode();
    if (landscape) {
        const bool flipped = landscape == 3u;
        landscapePoint(logical.x, logical.y, flipped);
        logical.tilt_x = (int8_t)(flipped ? ty : -ty);
        logical.tilt_y = (int8_t)(flipped ? -tx : tx);
    } else {
        logical.tilt_x = (int8_t)tx;
        logical.tilt_y = (int8_t)ty;
    }
    pen = &logical;

    if (!pen->present && sPrevPenTip) {
        /* Ensure button-up while still InRange=1 before leaving proximity. */
        struct baldur_pen_state rel = *pen;
        rel.present = 1u;
        rel.tip = 0u;
        rel.pressure = 0u;
        rel.x = sPrevPenX;
        rel.y = sPrevPenY;
        uint8_t rr[BALDUR_HID_PEN_RPT_LEN];
        baldur_nvt_encode_pen_hid(&rel, rr);
        (void)dispatchReport(gPenDev, rr, sizeof(rr), ts_abs);
    }
    if (pen->present) {
        sPrevPenX = pen->x;
        sPrevPenY = pen->y;
    }
    sPrevPenTip = (pen->tip != 0u);
    sPrevPenPresent = (pen->present != 0u);

    uint8_t rpt[BALDUR_HID_PEN_RPT_LEN];
    baldur_nvt_encode_pen_hid(pen, rpt);
    int rc = dispatchReport(gPenDev, rpt, sizeof(rpt), ts_abs ? (ts_abs + 1ULL) : 0ULL);
    if (rc == 0 && pen->present) {
        baldur_hid_tickle_user_activity("baldur pen");
    }
    return rc;
}

int baldur_hid_publish_buttons(uint32_t mask)
{
    if (!gBtnDev) return -19;
    uint8_t rpt[BALDUR_HID_BTN_RPT_LEN];
    rpt[0] = 2u;
    rpt[1] = (uint8_t)(mask & 0x0Fu);
    int rc = dispatchReport(gBtnDev, rpt, sizeof(rpt), 0ULL);
    if (rc == 0 && mask != 0u) {
        baldur_hid_tickle_user_activity("baldur button");
    }
    return rc;
}

void baldur_hid_notify_lid(bool closed)
{
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    if (IOPMrootDomain *root = IOService::getPMRootDomain()) {
        root->setProperty("AppleClamshellState", closed ? kOSBooleanTrue : kOSBooleanFalse);
        if (!closed) {
            root->requestUserActive(root, "baldur lid open");
        }
    }
#else
    (void)closed;
#endif
}

} /* extern "C" */
