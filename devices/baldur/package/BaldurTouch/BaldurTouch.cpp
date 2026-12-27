// SPDX-License-Identifier: BSD-2-Clause-Patent
// Baldur (TB323FU / SM8850P) Touch, Stylus, Physical Buttons, and Magnetic Folio Lid Driver.
//
// Hardware (verified against tb323fu-linux baldur-touch.dtsi, baldur-keys.dtsi,
// kaanapali.dtsi, and gcc-kaanapali.c):
//   - Touch/Pen IC: Novatek NT36536 TDDI on QUP4 SE0 / SPI19 (0x01A80000), 19.2 MHz
//     * QUP4 Wrapper: 0x01AC0000, GCC+0x52018 bits 22..26 (m_ahb,s_ahb,core,core2x,s0)
//     * TLMM GPIOs: 48=MISO, 49=MOSI, 50=CLK, 51=CS (func 1), INT=GPIO 158 (active-high),
//       RST=GPIO 66 (pull-up, 16mA), TVDD=L4B_E0 1.8V
//     * Firmware: novatek_ts_fw.bin from BaldurAddonFw (local NGPUADD2 injection)
//   - Physical Buttons:
//     * Power & Volume Down: PMK8850 PON (SPMI v8 SID 0, PID 0x13, RT_STS 0x10 bit7=PWR, bit6=RESIN)
//     * Volume Up: TLMM GPIO 101 (active-low, pull-up)
//     * macOS 420ms minimum power-press hold for loginwindow sleep/wake
//   - Magnetic Folio Cover Hall Switch (ROHM BU52053NVX):
//     * TLMM GPIO 65 (active-low, externally pulled up on PMH0101 LDO1 / L1B_E0 1.8V)
//     * 50ms debounce, updates native_keyboard_lid_closed, controls backlight & clamshell state

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/sched.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <stdint.h>
#include <string.h>

#include "../BaldurHardware.h"
#include "../BaldurPlatformIpc/BaldurGccArbiter.h"
#include "../BaldurPlatformIpc/BaldurPlatformIpc.h"
#include "BaldurNt36536.h"
#include "BaldurTouch.h"

extern "C" {
#include "GeniSpi.h"
kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter,
                                           integer_t priority, thread_t *new_thread);
int  baldur_addon_fw_get_cached(const char *name, const uint8_t **out_data, uint32_t *out_size) __attribute__((weak_import));
void baldur_backlight_power(bool on) __attribute__((weak_import));
void baldur_cpufreq_kick_touch(void) __attribute__((weak_import));
extern volatile uint32_t baldur_screen_state;

volatile uint32_t native_keyboard_lid_closed = 0;
}

alignas(8) static uint64_t sLastFingerMs = 0;

static int readLastFingerMs SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    const uint64_t ms = __atomic_load_n(&sLastFingerMs, __ATOMIC_ACQUIRE);
    return SYSCTL_OUT(req, &ms, sizeof(ms));
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_touch_last_ms,
            CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, readLastFingerMs, "Q",
            "Last active NT36536 finger sample in Mach uptime milliseconds");

static int readLastTouchTap SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    struct baldur_touch_tap tap = {};
    baldur_hid_get_last_tap(&tap);
    return SYSCTL_OUT(req, &tap, sizeof(tap));
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_touch_tap,
            CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, readLastTouchTap, "S,baldur_touch_tap",
            "Latest completed physical NT36536 single-finger tap record");

static int readLastTouchTapStr SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    struct baldur_touch_tap tap = {};
    baldur_hid_get_last_tap(&tap);
    char buf[160];
    snprintf(buf, sizeof(buf),
             "seq=%llu gen=%llu down_ms=%llu up_ms=%llu x_q32=0x%08x y_q32=0x%08x cid=%u flags=0x%x",
             (unsigned long long)tap.seq, (unsigned long long)tap.gen,
             (unsigned long long)tap.down_ms, (unsigned long long)tap.up_ms,
             tap.x_q32, tap.y_q32, (unsigned)tap.contact_id, (unsigned)tap.flags);
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_touch_tap_str,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, readLastTouchTapStr, "A",
            "Latest completed physical NT36536 single-finger tap summary");

extern "C" uint64_t baldur_touch_get_last_finger_ms(void)
{
    return __atomic_load_n(&sLastFingerMs, __ATOMIC_ACQUIRE);
}

namespace {

/* GCC QUP4 SE0 / SPI19 offsets & Apps-SMMU QUP4 SID 0x0523 (kaanapali.dtsi) */
constexpr uint32_t kGccGpll0Vote       = 0x52020u;
constexpr uint32_t kGccQup4VoteMask    = 0x07C00000u; /* bits 22..26 */
constexpr uint32_t kGccQup4CbcrMAhb    = 0x23548u;
constexpr uint32_t kGccQup4CbcrSAhb    = 0x2354Cu;
constexpr uint32_t kGccQup4CbcrCore    = 0x23550u;
constexpr uint32_t kGccQup4CbcrC2x     = 0x23564u;
constexpr uint32_t kGccQup4S0Cbcr      = 0xA9004u;
constexpr uint32_t kGccQup4S0CmdRcgr   = 0xA9014u;
constexpr uint32_t kGccQup4S0CfgRcgr   = 0xA9018u;
constexpr uint32_t kGccQup4S0CmdDfsr   = 0xA9028u;
constexpr uint32_t kGccQup4S0PerfCfg   = 0xA9030u;
constexpr uint32_t kGccQup4S0PerfM     = 0xA9070u;
constexpr uint32_t kGccQup4S0PerfN     = 0xA90B0u;

constexpr uint64_t kQup4WrapPa         = 0x01AC0000ULL;
constexpr uint64_t kQup4WrapSize       = 0x00004000ULL;
constexpr uint32_t kQup4SmmuSid        = 0x00000523u;
constexpr size_t   kGeniDmaBufSize     = 16384u; /* > BALDUR_NVT_XFER_CHUNK + 16 */

/* SM8850P (Kaanapali) TLMM GPIO 158 (NT36536 INT, rising-edge RAW latch; NEVER enable INTID 240). */
constexpr uint32_t kTouchPinOff        = BALDUR_TOUCH_GPIO_INT * (uint32_t)BALDUR_TLMM_PIN_STRIDE;
constexpr uint32_t kTouchCfg           = kTouchPinOff + 0x00u;
constexpr uint32_t kTouchIO            = kTouchPinOff + 0x04u;
constexpr uint32_t kTouchIntrCfg       = kTouchPinOff + 0x08u;
constexpr uint32_t kTouchIntrSts       = kTouchPinOff + 0x0Cu;

constexpr uint32_t kTouchActiveUs      = 250u;
constexpr uint32_t kTouchIdleUs        = 1000u;
constexpr uint32_t kTouchTailUs        = 50000u;
constexpr uint32_t kTouchFallbackUs    = 4000u;
constexpr uint32_t kTouchIdleReadUs    = 50000u;
constexpr uint32_t kTouchRetryUs       = 2000u;

static_assert(BALDUR_TLMM_PA == 0x0F100000ULL, "SM8850P TLMM base");
static_assert(kTouchPinOff == 0x9E000u, "GPIO 158 offset");
static_assert(kTouchIntrSts + 4u <= BALDUR_TLMM_SIZE, "GPIO 158 bounds");

struct RegWin {
    IOMemoryMap *map;
    volatile uint8_t *va;
};

struct TouchBurst {
    uint32_t hz, peakHz, edgeHz, moveHz;
    uint64_t avgUs, maxUs;
};

struct TouchStatusSnap {
    uint32_t mode;
    uint32_t bus; /* 0=gpio, 1=fifo, 2=dma */
    uint32_t seHz;
    uint32_t reqHz;
    int32_t  clockRc;
    uint32_t intCfg;
    uint32_t origCfg;
    uint32_t intSts;
    uint32_t contacts;
    uint32_t pen;
    TouchBurst last;
    uint32_t liveHz;
    uint32_t edgeHz;
    uint32_t moveHz;
    uint32_t latchFallbacks;
    uint64_t avgDtUs;
    uint64_t maxDtUs;
    uint64_t irqCount;
    uint64_t edgeCount;
    uint64_t edgeWhileLow;
    uint64_t fallbackCount;
    uint64_t readCount;
    uint64_t validFrames;
    uint64_t hidFrames;
    uint64_t uniqueFrames;
    uint64_t dupFrames;
    uint64_t spiUs;
    uint64_t spiMaxUs;
    uint64_t readUs;
    uint64_t hidUs;
    uint64_t hidMaxUs;
    uint64_t wakeLateUs;
    uint64_t wakeLateMaxUs;
    uint64_t readErrors;
    uint64_t hidErrors;
    uint64_t wdtCount;
};

struct BaldurTouchState {
    RegWin gcc;
    RegWin tlmm;
    RegWin qup4;
    RegWin se19;
    struct geni_spi spi;
    uint32_t txFifoDepth;
    IOBufferMemoryDescriptor *dmaTxDesc;
    IOBufferMemoryDescriptor *dmaRxDesc;
    uint8_t *dmaTxVirt;
    uint8_t *dmaRxVirt;
    uint64_t dmaTxPhys;
    uint64_t dmaRxPhys;
    int16_t smmuSlot;
    int16_t smmuBank;
    bool useGpioSpi;
    bool dmaReady;
    bool panelEnabled;
    bool clocksGated;
    bool allowClkGate;
    struct baldur_nvt_dev nvt;
    uint8_t *txScratch;
    uint8_t *rxScratch;
    volatile uint32_t started;
    volatile uint32_t panelAwake;
    volatile uint32_t touchFrames;
    volatile uint32_t penFrames;
    volatile uint32_t btnEvents;
    bool fwLoaded;

    /* R166 high-rate latch, scheduling & telemetry state (worker-owned unless atomic/locked). */
    IOLock *snapLock;
    volatile uint32_t pollWake;
    volatile uint32_t senseReq;
    volatile uint32_t senseLive;
    bool rawPollForced;
    uint32_t senseMode;
    uint32_t savedIntrCfg;
    uint32_t intCfg;
    uint32_t intSts;
    uint32_t contacts;
    uint32_t penPresent;
    uint32_t seHz;
    uint32_t reqHz;
    int32_t  clockRc;
    uint32_t latchFallbacks;
    bool latchOwned;
    bool releasePending;

    uint64_t lastReadUs;
    uint64_t liftDueUs;
    uint64_t fastUntilUs;
    uint64_t lastHidUs;
    uint64_t retryDueUs;

    uint64_t irqCount;
    uint64_t edgeCount;
    uint64_t edgeWhileLow;
    uint64_t fallbackCount;
    uint64_t readCount;
    uint64_t validFrames;
    uint64_t hidFrames;
    uint64_t uniqueFrames;
    uint64_t dupFrames;
    uint64_t readErrors;
    uint64_t hidErrors;
    uint64_t wdtCount;
    uint64_t spiUs;
    uint64_t spiMaxUs;
    uint64_t readUs;
    uint64_t hidUs;
    uint64_t hidMaxUs;
    uint64_t wakeLateUs;
    uint64_t wakeLateMaxUs;

    struct nvt_rate hidRate;
    struct nvt_rate edgeRate;
    struct nvt_rate moveRate;
    TouchBurst last;
    TouchStatusSnap snap;
};

static BaldurTouchState *gTs = nullptr;

inline uint32_t rd32(volatile uint8_t *b, uint32_t off)
{
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(b + off);
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

inline void wr32(volatile uint8_t *b, uint32_t off, uint32_t val)
{
    __asm__ volatile("dsb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(b + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

inline uint64_t touchNowUs(uint64_t *absOut = nullptr)
{
    const uint64_t abs = mach_absolute_time();
    if (absOut) *absOut = abs;
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(abs, &ns);
    return ns / 1000ULL;
}

bool touchLatchArm(BaldurTouchState *st)
{
    if (!st || !st->tlmm.va) return false;
    if (st->latchOwned) return true;
    volatile uint8_t *b = st->tlmm.va;
    const uint32_t pin = rd32(b, kTouchCfg);
    const uint32_t old = rd32(b, kTouchIntrCfg);
    const uint32_t sts = rd32(b, kTouchIntrSts);
    if (pin == UINT32_MAX || old == UINT32_MAX || sts == UINT32_MAX) return false;
    /* Must be GPIO function (func==0) and input (OE==0). */
    if ((pin & ((15u << 2) | (1u << 9))) != 0u) return false;
    /* Refuse if summary IRQ forwarding (bit 0) or PDC wakeup routing (bit 7) is already active. */
    if ((old & 0x81u) != 0u) return false;

    st->savedIntrCfg = old;
    const uint32_t wanted = nvt_latch_cfg(old);
    wr32(b, kTouchIntrCfg, wanted);
    const uint32_t rb = rd32(b, kTouchIntrCfg);
    if ((rb & 0x1Fu) != 0x16u || ((rb ^ old) & ~0x1Fu) != 0u) {
        wr32(b, kTouchIntrCfg, old);
        return false;
    }
    /* Clear any stale pending edge from host-download or configuration change. */
    wr32(b, kTouchIntrSts, 0u);
    st->intCfg = rb;
    st->intSts = sts;
    st->latchOwned = true;
    return true;
}

void touchLatchRestore(BaldurTouchState *st)
{
    if (!st || !st->latchOwned || !st->tlmm.va) return;
    wr32(st->tlmm.va, kTouchIntrCfg, st->savedIntrCfg);
    wr32(st->tlmm.va, kTouchIntrSts, 0u);
    st->intCfg = rd32(st->tlmm.va, kTouchIntrCfg);
    st->latchOwned = false;
}

void touchLatchAck(void *ctx, uint32_t val)
{
    BaldurTouchState *st = static_cast<BaldurTouchState *>(ctx);
    if (st && st->tlmm.va) {
        wr32(st->tlmm.va, kTouchIntrSts, val);
    }
}

void touchWaitUs(BaldurTouchState *st, uint32_t waitUs, bool active)
{
    if (waitUs == 0u) return;
    uint64_t dlAbs = 0ULL;
    clock_interval_to_deadline(waitUs, 1000ULL, &dlAbs);
    const uint64_t expectUs = touchNowUs() + waitUs;
    if (assert_wait_deadline_with_leeway(
            reinterpret_cast<event_t>(const_cast<uint32_t *>(&st->pollWake)),
            THREAD_UNINT,
            active ? TIMEOUT_URGENCY_SYS_CRITICAL : TIMEOUT_URGENCY_SYS_NORMAL,
            dlAbs,
            TIMEOUT_NO_LEEWAY) == THREAD_WAITING) {
        thread_block(THREAD_CONTINUE_NULL);
    }
    const uint64_t wokeUs = touchNowUs();
    if (wokeUs > expectUs) {
        const uint64_t late = wokeUs - expectUs;
        st->wakeLateUs = late;
        if (late > st->wakeLateMaxUs) st->wakeLateMaxUs = late;
    } else {
        st->wakeLateUs = 0ULL;
    }
}

void touchPublishSnapshot(BaldurTouchState *st, uint64_t nowUs)
{
    if (!st || !st->snapLock) return;
    TouchStatusSnap s = {};
    s.mode           = st->senseMode;
    s.bus            = st->useGpioSpi ? 0u : (st->dmaReady ? 2u : 1u);
    s.seHz           = st->seHz;
    s.reqHz          = st->reqHz;
    s.clockRc        = st->clockRc;
    s.intCfg         = st->intCfg;
    s.origCfg        = st->savedIntrCfg;
    s.intSts         = st->intSts;
    s.contacts       = st->contacts;
    s.pen            = st->penPresent;
    s.latchFallbacks = st->latchFallbacks;
    s.irqCount       = st->irqCount;
    s.edgeCount      = st->edgeCount;
    s.edgeWhileLow   = st->edgeWhileLow;
    s.fallbackCount  = st->fallbackCount;
    s.readCount      = st->readCount;
    s.validFrames    = st->validFrames;
    s.hidFrames      = st->hidFrames;
    s.uniqueFrames   = st->uniqueFrames;
    s.dupFrames      = st->dupFrames;
    s.spiUs          = st->spiUs;
    s.spiMaxUs       = st->spiMaxUs;
    s.readUs         = st->readUs;
    s.hidUs          = st->hidUs;
    s.hidMaxUs       = st->hidMaxUs;
    s.wakeLateUs     = st->wakeLateUs;
    s.wakeLateMaxUs  = st->wakeLateMaxUs;
    s.readErrors     = st->readErrors;
    s.hidErrors      = st->hidErrors;
    s.wdtCount       = st->wdtCount;
    s.last           = st->last;
    s.liveHz         = nvt_rate_get(&st->hidRate, nowUs, &s.avgDtUs, &s.maxDtUs);
    uint64_t dummyA = 0ULL, dummyM = 0ULL;
    s.edgeHz         = nvt_rate_get(&st->edgeRate, nowUs, &dummyA, &dummyM);
    s.moveHz         = nvt_rate_get(&st->moveRate, nowUs, &dummyA, &dummyM);

    IOLockLock(st->snapLock);
    st->snap = s;
    IOLockUnlock(st->snapLock);
}

bool mapWin(RegWin &w, uint64_t phys, uint64_t size)
{
    if (w.va) return true;
    IODeviceMemory *m = IODeviceMemory::withRange(phys, size);
    if (!m) return false;
    w.map = m->map(kIOMapAnywhere | kIOMapInhibitCache);
    m->release();
    if (!w.map) return false;
    w.va = reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress());
    return w.va != nullptr;
}

uint32_t spiSeRd(void *ctx, uint32_t reg)
{
    BaldurTouchState *st = static_cast<BaldurTouchState *>(ctx);
    return rd32(st->se19.va, reg);
}

void spiSeWr(void *ctx, uint32_t reg, uint32_t val)
{
    BaldurTouchState *st = static_cast<BaldurTouchState *>(ctx);
    wr32(st->se19.va, reg, val);
}

uint32_t spiWrapRd(void *ctx, uint32_t reg)
{
    BaldurTouchState *st = static_cast<BaldurTouchState *>(ctx);
    return rd32(st->qup4.va, reg);
}

void spiWrapWr(void *ctx, uint32_t reg, uint32_t val)
{
    BaldurTouchState *st = static_cast<BaldurTouchState *>(ctx);
    wr32(st->qup4.va, reg, val);
}

void spiDelayUs(void *, unsigned us)
{
    if (us > 0u) IODelay(us);
}

void geniDmaClean(void *, void *virt, size_t len)
{
    uintptr_t a = reinterpret_cast<uintptr_t>(virt) & ~63ULL;
    uintptr_t end = reinterpret_cast<uintptr_t>(virt) + len;
    for (; a < end; a += 64u) {
        __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void geniDmaCleanInval(void *, void *virt, size_t len)
{
    uintptr_t a = reinterpret_cast<uintptr_t>(virt) & ~63ULL;
    uintptr_t end = reinterpret_cast<uintptr_t>(virt) + len;
    for (; a < end; a += 64u) {
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

/* SM8850 qsmmu-v500 (apps-smmu@15000000) Stage-1 M=0 translate bypass for QUP4 SID 0x0523.
 * Note: On SM8850 qsmmu-v500, S2CR TYPE=BYPASS (1<<16) reads back as FAULT; routing S2CR
 * TYPE=TRANSLATE to an M=0 context bank (CBA2R=1, CBAR=0x10000) is required in hardware. */
bool smmuBypassQup4Sid(uint32_t sid, int16_t *slotOut, int16_t *bankOut)
{
    if (slotOut) *slotOut = -1;
    if (bankOut) *bankOut = -1;
    RegWin smmu = {};
    if (!mapWin(smmu, BALDUR_APPS_SMMU_PA, 0x100000ULL)) return false;
    if (baldur_apps_smmu_lock() != 0) {
        smmu.map->release();
        return false;
    }

    uint32_t idr0 = rd32(smmu.va, 0x20u);
    uint32_t idr1 = rd32(smmu.va, 0x24u);
    uint32_t idr2 = rd32(smmu.va, 0x28u);
    uint32_t count = idr0 & 0xFFu;
    uint32_t banks = idr1 & 0xFFu;
    uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    bool ok = false;

    if ((idr0 & (1u << 30)) && (idr2 & (1u << 12)) && !(idr1 >> 31) &&
        count > 0u && pages <= 128u && banks >= 2u && banks <= 128u &&
        (uint64_t)(pages + banks) * 4096ULL <= 0x100000ULL) {
        if (count > 128u) count = 128u;
        for (uint32_t attempt = 0u; attempt < 16u && attempt < banks - 1u; attempt++) {
            uint32_t bank = banks - 1u - attempt;
            uint32_t slot = 0xFFFFFFFFu;
            bool reuse = false, bad = false;
            uint32_t matches = 0u;
            for (uint32_t i = 0u; i < count; i++) {
                uint32_t smr = rd32(smmu.va, 0x800u + 4u * i);
                if (!(smr & 0x80000000u)) {
                    if (slot == 0xFFFFFFFFu) slot = i;
                    continue;
                }
                uint32_t s2cr = rd32(smmu.va, 0xC00u + 4u * i);
                uint32_t mask = (smr >> 16) & 0x7FFFu;
                bool match = (((smr ^ sid) & 0xFFFFu & ~mask) == 0u);
                bool ourBank = (((s2cr >> 16) & 3u) == 0u && (s2cr & 0xFFu) == bank);
                if (match) {
                    matches++;
                    if (matches > 1u || mask != 0u || !ourBank) { bad = true; break; }
                    reuse = true;
                    slot = i;
                } else if (ourBank) {
                    bad = true; break;
                }
            }
            if (bad || slot == 0xFFFFFFFFu) continue;

            uint32_t cb = (pages + bank) * 4096u;
            uint32_t sctlr = rd32(smmu.va, cb);
            if ((sctlr & 1u) != 0u) continue;
            if (reuse && (sctlr != 0u || rd32(smmu.va, 0x1000u + 4u * bank) != 0x10000u ||
                          (rd32(smmu.va, 0x1800u + 4u * bank) & ~1u) != 0u)) {
                continue;
            }
            if (!reuse) wr32(smmu.va, cb, 0u);
            if (rd32(smmu.va, cb) != 0u) continue;
            if (rd32(smmu.va, 0x1800u + 4u * bank) != 1u) wr32(smmu.va, 0x1800u + 4u * bank, 1u);
            if (!reuse) wr32(smmu.va, 0x1000u + 4u * bank, 0x10000u);
            if (rd32(smmu.va, 0x1800u + 4u * bank) != 1u ||
                rd32(smmu.va, 0x1000u + 4u * bank) != 0x10000u ||
                rd32(smmu.va, cb) != 0u) {
                continue;
            }
            if (!reuse) {
                wr32(smmu.va, 0xC00u + 4u * slot, bank);
                if (rd32(smmu.va, 0xC00u + 4u * slot) != bank) continue;
                wr32(smmu.va, 0x800u + 4u * slot, 0x80000000u | (sid & 0xFFFFu));
                if (rd32(smmu.va, 0x800u + 4u * slot) != (0x80000000u | (sid & 0xFFFFu))) continue;
            }
            if (slotOut) *slotOut = (int16_t)slot;
            if (bankOut) *bankOut = (int16_t)bank;
            ok = true;
            break;
        }
    }
    baldur_apps_smmu_unlock();
    smmu.map->release();
    return ok;
}

bool allocSpi19DmaBuffers(BaldurTouchState *st)
{
    if (st->dmaTxVirt && st->dmaRxVirt) return true;
    const IOOptionBits opts = static_cast<IOOptionBits>(kIODirectionInOut) |
                              static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
    const uint64_t dmaMask = ~static_cast<uint64_t>(PAGE_MASK);
    st->dmaTxDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, opts, kGeniDmaBufSize, dmaMask);
    st->dmaRxDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, opts, kGeniDmaBufSize, dmaMask);
    if (!st->dmaTxDesc || !st->dmaRxDesc) return false;
    if (st->dmaTxDesc->prepare(kIODirectionInOut) != kIOReturnSuccess ||
        st->dmaRxDesc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        return false;
    }
    IOByteCount txSeg = 0, rxSeg = 0;
    uint64_t txPa = st->dmaTxDesc->getPhysicalSegment(0, &txSeg);
    uint64_t rxPa = st->dmaRxDesc->getPhysicalSegment(0, &rxSeg);
    if (!txPa || !rxPa || txSeg < kGeniDmaBufSize || rxSeg < kGeniDmaBufSize) {
        return false;
    }
    st->dmaTxVirt = reinterpret_cast<uint8_t *>(st->dmaTxDesc->getBytesNoCopy());
    st->dmaRxVirt = reinterpret_cast<uint8_t *>(st->dmaRxDesc->getBytesNoCopy());
    st->dmaTxPhys = txPa;
    st->dmaRxPhys = rxPa;
    return (st->dmaTxVirt != nullptr && st->dmaRxVirt != nullptr);
}

void initGpioSpiPins()
{
    (void)baldur_tlmm_config_gpio(BALDUR_SPI19_GPIO_MISO, false, false, 0u, 5u);
    (void)baldur_tlmm_config_gpio(BALDUR_SPI19_GPIO_MOSI, true,  false, 0u, 5u);
    (void)baldur_tlmm_config_gpio(BALDUR_SPI19_GPIO_CLK,  true,  false, 0u, 5u);
    (void)baldur_tlmm_config_gpio(BALDUR_SPI19_GPIO_CS,   true,  true,  3u, 5u);
    IODelay(10);
}

int gpioSpiTransfer(BaldurTouchState *st, const uint8_t *tx, uint8_t *rx, size_t len)
{
    if (!st || !st->tlmm.va || len == 0) return -22;
    constexpr uint32_t s = (uint32_t)BALDUR_TLMM_PIN_STRIDE;
    volatile uint32_t *mosiReg = reinterpret_cast<volatile uint32_t *>(st->tlmm.va + BALDUR_SPI19_GPIO_MOSI * s + 4u);
    volatile uint32_t *clkReg  = reinterpret_cast<volatile uint32_t *>(st->tlmm.va + BALDUR_SPI19_GPIO_CLK  * s + 4u);
    volatile uint32_t *misoReg = reinterpret_cast<volatile uint32_t *>(st->tlmm.va + BALDUR_SPI19_GPIO_MISO * s + 4u);
    volatile uint32_t *csReg   = reinterpret_cast<volatile uint32_t *>(st->tlmm.va + BALDUR_SPI19_GPIO_CS   * s + 4u);

    *clkReg = 0u;
    *csReg  = 0u;
    __asm__ volatile("dsb sy" ::: "memory");
    IODelay(1);

    uint32_t prevMosi = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        uint8_t outb = tx ? tx[i] : 0u;
        uint8_t inb = 0u;
        for (int b = 7; b >= 0; b--) {
            uint32_t mbit = ((outb >> b) & 1u) ? 2u : 0u;
            if (mbit != prevMosi) {
                *mosiReg = mbit;
                prevMosi = mbit;
            }
            __asm__ volatile("nop; nop" ::: "memory");
            *clkReg = 2u;
            __asm__ volatile("nop; nop" ::: "memory");
            if ((*misoReg & 1u) != 0u) {
                inb |= (uint8_t)(1u << b);
            }
            *clkReg = 0u;
            __asm__ volatile("nop; nop" ::: "memory");
        }
        if (rx) rx[i] = inb;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    IODelay(1);
    *csReg = 2u;
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}

/* GENI SPI19 SE-DMA / FIFO transfer with glitch-free software CS (GPIO 51) framing. */
int geniSpiTransfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len)
{
    BaldurTouchState *st = static_cast<BaldurTouchState *>(ctx);
    if (!st || len == 0 || len > 0xFFFFu) {
        return -22;
    }
    const uint64_t t0 = touchNowUs();
    int rc = 0;
    if (st->useGpioSpi) {
        rc = gpioSpiTransfer(st, tx, rx, len);
    } else if (!st->se19.va || !st->tlmm.va) {
        return -22;
    } else {
        volatile uint32_t *csReg = reinterpret_cast<volatile uint32_t *>(
            st->tlmm.va + BALDUR_SPI19_GPIO_CS * (uint32_t)BALDUR_TLMM_PIN_STRIDE + 4u);
        *csReg = 0u;
        __asm__ volatile("dsb sy" ::: "memory");
        IODelay(1);
        rc = geni_spi_transfer(&st->spi, tx, rx, len, 0);
        IODelay(1);
        *csReg = 2u;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    const uint64_t dt = touchNowUs() - t0;
    st->spiUs = dt;
    if (dt > st->spiMaxUs) st->spiMaxUs = dt;
    return rc;
}

void nvtDelayMs(void *, uint32_t ms)
{
    if (ms > 0) IOSleep(ms);
}

uint32_t calcDfsSlotHz(volatile uint8_t *gcc, uint32_t idx)
{
    uint32_t pcfg = rd32(gcc, kGccQup4S0PerfCfg + 4u * idx);
    uint32_t src  = (pcfg >> 8) & 7u;
    uint32_t hdiv = (pcfg & 0x1Fu) + 1u;
    uint64_t pHz  = (src == 0u) ? 19200000ULL : (src == 6u) ? 300000000ULL : (src == 1u) ? 600000000ULL : 0ULL;
    if (!pHz || !hdiv) return 0u;
    if (((pcfg >> 12) & 3u) != 0u) {
        uint32_t m = rd32(gcc, kGccQup4S0PerfM + 4u * idx) & 0xFFFFu;
        uint32_t notNM = rd32(gcc, kGccQup4S0PerfN + 4u * idx) & 0xFFFFu;
        uint32_t n = (~notNM + m) & 0xFFFFu;
        if (m && n) return (uint32_t)((2ULL * pHz * m) / ((uint64_t)hdiv * n));
    }
    return (uint32_t)((2ULL * pHz) / hdiv);
}

bool initSpi19Hardware(BaldurTouchState *st)
{
    /* 1. Vote TVDD (L4B_E0 1.8V) via RPMh (matches baldur-touch.dtsi). */
    (void)baldur_rpmh_vote_vrm("L4B_E0", "ldob4", 1800u, 7u, true);

    /* 2. Enable GPLL0 + all 5 QUP4 SE0 clocks atomically via BaldurGccArbiter. */
    uint32_t gpll = rd32(st->gcc.va, kGccGpll0Vote);
    if (!(gpll & 1u)) {
        wr32(st->gcc.va, kGccGpll0Vote, gpll | 1u);
    }
    (void)baldur_gcc_52018_mmio_rmw(
        reinterpret_cast<volatile uint32_t *>(st->gcc.va + BALDUR_GCC_VOTE_REG_52018),
        BALDUR_GCC_OWNER_TOUCH, BALDUR_GCC_52018_QUP4_TOUCH_ALL, 0u, nullptr, nullptr);

    static const uint32_t kCbcrs[5] = {
        kGccQup4CbcrMAhb, kGccQup4CbcrSAhb, kGccQup4CbcrCore, kGccQup4CbcrC2x, kGccQup4S0Cbcr
    };
    uint32_t dfsr = rd32(st->gcc.va, kGccQup4S0CmdDfsr);
    if ((dfsr & 1u) == 0u) {
        wr32(st->gcc.va, kGccQup4S0CfgRcgr, 0u); /* bi_tcxo 19.2 MHz, div=1 */
        wr32(st->gcc.va, kGccQup4S0CmdRcgr, rd32(st->gcc.va, kGccQup4S0CmdRcgr) | 1u);
        IODelay(20);
    }
    uint32_t cbcrMask = 0x1Fu;
    for (unsigned t = 0; t < 2000u; t++) {
        cbcrMask = 0u;
        for (unsigned k = 0; k < 5u; k++) {
            if (rd32(st->gcc.va, kCbcrs[k]) & (1u << 31)) cbcrMask |= (1u << k);
        }
        if (cbcrMask == 0u) break;
        IODelay(2);
    }
    if (cbcrMask != 0u) {
        printf("BALDUR Touch: clocks not ready cbcr=%x, skipping SPI19\n", cbcrMask);
        return false;
    }

    /* 3. Configure GPIO 158 INT (input, active-high) & GPIO 66 RST (pull-up, 16mA). */
    (void)baldur_tlmm_config_gpio(BALDUR_TOUCH_GPIO_INT, false, false, 0u, 0u);
    (void)baldur_tlmm_config_gpio(BALDUR_TOUCH_GPIO_RST, false, true, 3u, 7u);

    /* Mux GPIO 48..50 (MISO/MOSI/CLK) to func 1 (qup4_se0); keep GPIO 51 (CS) as manual GPIO HIGH! */
    (void)baldur_tlmm_config_func(BALDUR_SPI19_GPIO_MISO, 1u, 0u, 3u);
    (void)baldur_tlmm_config_func(BALDUR_SPI19_GPIO_MOSI, 1u, 0u, 3u);
    (void)baldur_tlmm_config_func(BALDUR_SPI19_GPIO_CLK,  1u, 0u, 3u);
    (void)baldur_tlmm_config_gpio(BALDUR_SPI19_GPIO_CS,   true, true, 3u, 5u);
    IODelay(20);

    /* 4. Check QUP4 SE0 protocol & FIFO_IF_DISABLE; set up SM8850 Apps-SMMU bypass + SE-DMA! */
    st->smmuSlot = -1;
    st->smmuBank = -1;
    uint32_t seRev = rd32(st->se19.va, GENI_FW_REVISION_RO);
    uint32_t ifDis = rd32(st->se19.va, GENI_IF_DISABLE_RO);
    uint32_t dmaEn = rd32(st->se19.va, SE_GENI_DMA_MODE_EN);
    bool wantDma = ((ifDis & GENI_FIFO_IF_DISABLE) != 0u) || (dmaEn != 0u);
    bool dmaReady = false;
    if (wantDma) {
        if (smmuBypassQup4Sid(kQup4SmmuSid, &st->smmuSlot, &st->smmuBank) &&
            allocSpi19DmaBuffers(st)) {
            dmaReady = true;
        }
    }

    if (wantDma && !dmaReady) {
        printf("BALDUR Touch: QUP4 SE-DMA unavailable (smmu=%d/%d); using TLMM GPIO-SPI\n",
               (int)st->smmuSlot, (int)st->smmuBank);
        initGpioSpiPins();
        st->useGpioSpi = true;
        return true;
    }

    memset(&st->spi, 0, sizeof(st->spi));
    st->spi.se.ctx              = st;
    st->spi.se.rd               = spiSeRd;
    st->spi.se.wr               = spiSeWr;
    st->spi.se.delay_us         = nullptr; /* Wire-speed spin poll */
    st->spi.wrapper.ctx         = st;
    st->spi.wrapper.rd          = spiWrapRd;
    st->spi.wrapper.wr          = spiWrapWr;
    st->spi.wrapper.delay_us    = spiDelayUs;
    st->spi.allow_fifo_disabled = 1;
    st->spi.poll_only           = 2; /* Keep SE_IRQ_EN latched internally while GIC IRQ 888 stays masked */
    st->spi.poll_limit          = 2000000u;
    if (dmaReady) {
        st->spi.use_dma         = 1;
        st->spi.dma.tx_virt     = st->dmaTxVirt;
        st->spi.dma.rx_virt     = st->dmaRxVirt;
        st->spi.dma.tx_phys     = st->dmaTxPhys;
        st->spi.dma.rx_phys     = st->dmaRxPhys;
        st->spi.dma.size        = kGeniDmaBufSize;
        st->spi.dma.clean       = geniDmaClean;
        st->spi.dma.clean_inval = geniDmaCleanInval;
        st->spi.dma.inval       = geniDmaCleanInval;
    }

    int irc = geni_spi_init(&st->spi);
    st->txFifoDepth = st->spi.info.tx_fifo_depth ? st->spi.info.tx_fifo_depth : 16u;
    uint32_t selIdx = 0u, seHz = 19200000u, reqHz = 9600000u;
    if (irc == 0) {
        (void)geni_spi_setup(&st->spi, 0u, 0u);
        wr32(st->se19.va, 0x278u /* SE_SPI_PRE_POST_CMD_DLY */, 0u);
        if (dfsr & 1u) {
            /* Pick clean DFS slot <= 100 MHz and divide to <= 19.2 MHz (NT36536 max 19.2 MHz). */
            for (uint32_t i = 0u; i < 8u; i++) {
                uint32_t hz = calcDfsSlotHz(st->gcc.va, i);
                if (hz >= 9600000u && hz <= 100000000u) {
                    selIdx = i;
                    seHz = hz;
                    uint32_t div = (hz + 16000000u - 1u) / 16000000u;
                    if (div < 1u) div = 1u;
                    reqHz = hz / div;
                    if (hz == 19200000u) { reqHz = 19200000u; break; }
                }
            }
        }
        st->seHz = seHz;
        st->reqHz = reqHz;
        st->clockRc = geni_spi_set_clock(&st->spi, reqHz, seHz, selIdx);
        st->dmaReady = dmaReady;
        st->useGpioSpi = false;
    } else {
        st->seHz = seHz;
        st->reqHz = reqHz;
        st->clockRc = irc;
        st->dmaReady = false;
        initGpioSpiPins();
        st->useGpioSpi = true;
    }

    printf("BALDUR Touch: SPI19 init=%d mode=%s fw=%08x if_dis=%x smmu=%d/%d cbcr=%x dfs=%x(%u->%uHz)\n",
           irc, st->useGpioSpi ? "gpio" : (dmaReady ? "dma" : "fifo"),
           seRev, ifDis, (int)st->smmuSlot, (int)st->smmuBank, cbcrMask, dfsr, seHz, reqHz);
    return true;
}

void touchWorker(void *, wait_result_t)
{
    BaldurTouchState *st = gTs;
    thread_set_thread_name(current_thread(), "baldur-touch");

    /* Wait briefly for IOHIDFamily and PlatformIpc. */
    IOSleep(2500);
    (void)baldur_hid_init(st->panelEnabled);

    if (!initSpi19Hardware(st)) {
        printf("BALDUR Touch: SPI19 unavailable; touch loop inactive\n");
        thread_terminate(current_thread());
        return;
    }

    st->nvt.ops.ctx      = st;
    st->nvt.ops.xfer     = geniSpiTransfer;
    st->nvt.ops.delay_ms = nvtDelayMs;
    st->nvt.tx_buf       = st->txScratch;
    st->nvt.rx_buf       = st->rxScratch;

    int rc = baldur_nvt_probe_chip(&st->nvt);
    if (rc != 0) {
        /* Pulse TP_RST (GPIO 66 active-low) once if chip was left asleep across warm reset. */
        (void)baldur_tlmm_config_gpio(BALDUR_TOUCH_GPIO_RST, true, false, 3u, 7u);
        IOSleep(12);
        (void)baldur_tlmm_config_gpio(BALDUR_TOUCH_GPIO_RST, true, true, 3u, 7u);
        IOSleep(35);
        (void)baldur_tlmm_config_gpio(BALDUR_TOUCH_GPIO_RST, false, true, 3u, 7u);
        rc = baldur_nvt_probe_chip(&st->nvt);
    }
    if (rc != 0 && !st->useGpioSpi) {
        /* Fallback to pure 4-wire TLMM GPIO-SPI if QUP4 SE-DMA failed link probe. */
        printf("BALDUR Touch: GENI probe rc=%d (snap irq=%x dmtx=%x dmrx=%x); retrying via GPIO-SPI\n",
               rc, st->spi.snap_irq, st->spi.snap_dma_tx, st->spi.snap_dma_rx);
        initGpioSpiPins();
        st->useGpioSpi = true;
        rc = baldur_nvt_probe_chip(&st->nvt);
    }
    printf("BALDUR Touch: NT36536 probe rc=%d id=%02x%02x%02x%02x%02x%02x casc=%d\n",
           rc, st->nvt.trim_id[0], st->nvt.trim_id[1], st->nvt.trim_id[2],
           st->nvt.trim_id[3], st->nvt.trim_id[4], st->nvt.trim_id[5],
           st->nvt.is_cascade ? 1 : 0);
    if (rc != 0) {
        printf("BALDUR Touch: probe failed, skipping firmware download\n");
        thread_terminate(current_thread());
        return;
    }

    const uint8_t *fwData = nullptr;
    uint32_t fwSize = 0;
    if (baldur_addon_fw_get_cached &&
        baldur_addon_fw_get_cached("novatek_ts_fw.bin", &fwData, &fwSize) == 0 &&
        fwData && fwSize >= 4096u) {
        printf("BALDUR Touch: loading NT36536 firmware (%u B)\n", fwSize);
        int dl = baldur_nvt_host_download(&st->nvt, fwData, (size_t)fwSize);
        st->fwLoaded = (dl == 0);
        printf("BALDUR Touch: host-download (%u B) rc=%d fw_ver=0x%02x max=%ux%u pid=0x%04x\n",
               fwSize, dl, st->nvt.fw_ver, st->nvt.abs_x_max, st->nvt.abs_y_max, st->nvt.pid);
    } else {
        printf("BALDUR Touch: novatek_ts_fw.bin not staged in NGPUADD2; probing live FW info\n");
        if (baldur_nvt_get_fw_info(&st->nvt) == 0) {
            st->fwLoaded = true;
            printf("BALDUR Touch: live FW ver=0x%02x max=%ux%u\n",
                   st->nvt.fw_ver, st->nvt.abs_x_max, st->nvt.abs_y_max);
        }
    }

    if (!st->fwLoaded) {
        thread_terminate(current_thread());
        return;
    }

    struct baldur_touch_frame frame;
    bool sensorActive = false;
    bool hidActive = false;
    bool prevHadPen = false;
    bool loggedContact = false;
    bool wasAsleep = false;

    unsigned rawPollArg = 0u;
    (void)PE_parse_boot_argn("touch-raw-poll", &rawPollArg, sizeof(rawPollArg));
    const bool rawPoll = (rawPollArg != 0u);
    st->rawPollForced = rawPoll;

    unsigned initMode = 2u;
    (void)PE_parse_boot_argn("touch-sense", &initMode, sizeof(initMode));
    if (initMode > 3u) initMode = 0u;
    if (rawPoll) initMode = 0u;

    auto applySenseMode = [&](uint32_t req) {
        if (rawPoll) req = 0u;
        if (req > 3u) req = 0u;
        if (req == 1u || req == 2u) {
            if (!touchLatchArm(st)) {
                st->latchFallbacks++;
                req = (req == 1u) ? 0u : 3u;
            }
        } else {
            touchLatchRestore(st);
            st->intCfg = rd32(st->tlmm.va, kTouchIntrCfg);
        }
        st->senseMode = req;
        __atomic_store_n(&st->senseLive, req, __ATOMIC_RELEASE);
        st->hidRate = {};
        st->edgeRate = {};
        st->moveRate = {};
        st->lastReadUs = 0ULL;
        st->liftDueUs = 0ULL;
        st->retryDueUs = 0ULL;
        st->fastUntilUs = 0ULL;
    };

    __atomic_store_n(&st->senseReq, initMode, __ATOMIC_RELEASE);
    applySenseMode(initMode);
    printf("BALDUR Touch: sense=%u raw=%u int_cfg=0x%08x orig_cfg=0x%08x bus=%s clk=%u->%uHz(rc=%d)\n",
           st->senseMode, rawPoll ? 1u : 0u, st->intCfg, st->savedIntrCfg,
           st->useGpioSpi ? "gpio" : (st->dmaReady ? "dma" : "fifo"),
           st->seHz, st->reqHz, st->clockRc);

    unsigned badFrames = 0u;
    uint32_t idlePolls = 0u;
    uint32_t liftConfirm = 0u;
    unsigned consecStuckEdges = 0u;
    uint64_t lastSnapUs = 0ULL;

    auto resetActiveState = [&](bool cancelHid) {
        if (cancelHid) {
            if (hidActive || st->releasePending) baldur_hid_cancel_touch();
            if (prevHadPen) baldur_hid_cancel_pen();
        }
        sensorActive = false;
        hidActive = false;
        prevHadPen = false;
        st->releasePending = false;
        st->contacts = 0u;
        st->penPresent = 0u;
        st->liftDueUs = 0ULL;
        st->retryDueUs = 0ULL;
        st->fastUntilUs = 0ULL;
        idlePolls = 0u;
        liftConfirm = 0u;
        consecStuckEdges = 0u;
        st->hidRate = {};
        st->edgeRate = {};
        st->moveRate = {};
    };

    auto publishFrame = [&](uint64_t nowAbs, uint64_t nowUs, bool dedupEnabled, bool useTimedLift) {
        st->validFrames++;
        if (frame.count != 0u) {
            __atomic_store_n(&sLastFingerMs, nowUs / 1000ULL, __ATOMIC_RELEASE);
        }
        st->contacts = frame.count;
        st->penPresent = (frame.pen_valid && frame.pen.present) ? 1u : 0u;

        bool deferLift = false;
        if (useTimedLift) {
            deferLift = nvt_defer_lift(sensorActive || hidActive, frame.count, nowUs, &st->liftDueUs);
        } else {
            if (frame.count > 0u) liftConfirm = 0u;
            deferLift = (!rawPoll && (sensorActive || hidActive) && frame.count == 0u && ++liftConfirm < 2u);
            if (deferLift) idlePolls = 11u;
            else if (frame.count > 0u || sensorActive || hidActive) liftConfirm = 0u;
        }

        if (deferLift) {
            sensorActive = true;
        } else if (frame.count > 0u || hidActive || st->releasePending) {
            if (frame.count > 0u && baldur_cpufreq_kick_touch) {
                baldur_cpufreq_kick_touch();
            }
            const uint64_t h0 = touchNowUs();
            bool didSend = false, changed = false;
            const int hidRc = baldur_hid_publish_touch_ex(&frame, nowAbs, dedupEnabled, &didSend, &changed);
            const uint64_t hdt = touchNowUs() - h0;
            st->hidUs = hdt;
            if (hdt > st->hidMaxUs) st->hidMaxUs = hdt;
            if (!loggedContact && frame.count > 0u) {
                printf("BALDUR Touch: first contact count=%u HID rc=%d mode=%u\n",
                       (unsigned)frame.count, hidRc, st->senseMode);
                loggedContact = true;
            }
            if (hidRc == 0) {
                st->retryDueUs = 0ULL;
                if (didSend) {
                    __atomic_fetch_add(&st->touchFrames, 1u, __ATOMIC_RELAXED);
                    st->hidFrames++;
                    st->lastHidUs = nowUs;
                    if (frame.count > 0u) {
                        nvt_rate_push(&st->hidRate, nowUs);
                    } else {
                        st->hidRate = {};
                        st->moveRate = {};
                        st->edgeRate = {};
                    }
                    if (changed) {
                        st->uniqueFrames++;
                        if (frame.count > 0u) {
                            nvt_rate_push(&st->moveRate, nowUs);
                            st->fastUntilUs = nowUs + kTouchTailUs;
                        }
                    }
                    const auto &r = st->hidRate;
                    if (frame.count > 0u && r.n >= 2u) {
                        auto &h = st->last;
                        if (r.n == 2u) h = {};
                        h.hz = nvt_rate_get(&r, nowUs, &h.avgUs, &h.maxUs);
                        const uint32_t edge = nvt_rate_get(&st->edgeRate, nowUs, nullptr, nullptr);
                        const uint32_t move = nvt_rate_get(&st->moveRate, nowUs, nullptr, nullptr);
                        if (edge) h.edgeHz = edge;
                        if (move) h.moveHz = move;
                        if (r.n >= 17u) {
                            const uint64_t tOld = r.t[(r.head + 64u - 17u) & 63u];
                            if (nowUs > tOld) {
                                const uint64_t dt = nowUs - tOld;
                                const uint32_t hz = (uint32_t)((16000000ULL + dt / 2u) / dt);
                                if (hz > h.peakHz) h.peakHz = hz;
                            }
                        }
                    }
                } else if (frame.count > 0u) {
                    st->dupFrames++;
                }
                hidActive = (frame.count > 0u);
                st->releasePending = false;
                if (frame.count > 0u) {
                    st->fastUntilUs = nowUs + kTouchTailUs;
                }
            } else {
                st->hidErrors++;
                if (frame.count == 0u && hidActive) {
                    st->releasePending = true;
                    st->retryDueUs = nowUs + kTouchRetryUs;
                }
            }
            sensorActive = (frame.count > 0u);
        } else {
            sensorActive = false;
        }

        if (frame.pen_valid && (frame.pen.present || prevHadPen)) {
            if (frame.pen.present && baldur_cpufreq_kick_touch) {
                baldur_cpufreq_kick_touch();
            }
            if (baldur_hid_publish_pen(&frame.pen, nowAbs) == 0) {
                __atomic_fetch_add(&st->penFrames, 1u, __ATOMIC_RELAXED);
            }
            prevHadPen = (frame.pen.present != 0u);
            if (prevHadPen) st->fastUntilUs = nowUs + kTouchTailUs;
        }
    };

    for (;;) {
        if (__atomic_load_n(&native_keyboard_lid_closed, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&st->panelAwake, __ATOMIC_ACQUIRE) == 0u ||
            (__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1u) != 0u) {
            if (!wasAsleep) {
                resetActiveState(true);
                touchLatchRestore(st);
                touchPublishSnapshot(st, touchNowUs());
                if (st->allowClkGate && !st->useGpioSpi && st->gcc.va && !st->clocksGated) {
                    (void)baldur_gcc_52018_mmio_rmw(
                        reinterpret_cast<volatile uint32_t *>(st->gcc.va + BALDUR_GCC_VOTE_REG_52018),
                        BALDUR_GCC_OWNER_TOUCH, 0u, BALDUR_GCC_52018_QUP4_TOUCH_ALL, nullptr, nullptr);
                    st->clocksGated = true;
                }
                wasAsleep = true;
            }
            if (st->snapLock) {
                IOLockLock(st->snapLock);
                if (__atomic_load_n(&native_keyboard_lid_closed, __ATOMIC_ACQUIRE) != 0u ||
                    __atomic_load_n(&st->panelAwake, __ATOMIC_ACQUIRE) == 0u ||
                    (__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1u) != 0u) {
                    uint64_t dl = 0ULL;
                    clock_interval_to_deadline(10000U, NSEC_PER_MSEC, &dl);
                    (void)IOLockSleepDeadline(st->snapLock, const_cast<uint32_t *>(&st->pollWake),
                                              dl, THREAD_UNINT);
                }
                IOLockUnlock(st->snapLock);
            } else {
                IOSleep(100);
            }
            continue;
        }
        if (wasAsleep) {
            wasAsleep = false;
            if (st->clocksGated && st->gcc.va) {
                (void)baldur_gcc_52018_mmio_rmw(
                    reinterpret_cast<volatile uint32_t *>(st->gcc.va + BALDUR_GCC_VOTE_REG_52018),
                    BALDUR_GCC_OWNER_TOUCH, BALDUR_GCC_52018_QUP4_TOUCH_ALL, 0u, nullptr, nullptr);
                static const uint32_t kWakeCbcrs[5] = {
                    kGccQup4CbcrMAhb, kGccQup4CbcrSAhb, kGccQup4CbcrCore, kGccQup4CbcrC2x, kGccQup4S0Cbcr
                };
                for (unsigned t = 0u; t < 2000u; ++t) {
                    uint32_t m = 0u;
                    for (unsigned k = 0u; k < 5u; ++k) {
                        if (rd32(st->gcc.va, kWakeCbcrs[k]) & (1u << 31)) m |= (1u << k);
                    }
                    if (m == 0u) break;
                    IODelay(2);
                }
                st->clocksGated = false;
            }
            const uint32_t req = __atomic_load_n(&st->senseReq, __ATOMIC_ACQUIRE);
            applySenseMode(req);
            baldur_hid_poll_display_pairing_now(true);
        } else {
            const uint32_t req = __atomic_load_n(&st->senseReq, __ATOMIC_ACQUIRE);
            if (req != st->senseMode && !rawPoll) {
                resetActiveState(true);
                applySenseMode(req);
            }
            baldur_hid_poll_display_pairing();
        }

        const uint32_t mode = st->senseMode;
        if (mode == 2u) {
            /* R166 default: SM8850P GPIO 158 rising-edge RAW latch (INTR_ENABLE=0, ACK-before-SPI). */
            bool drainedAny = false;
            for (unsigned burst = 0u; burst < 4u; ++burst) {
                uint64_t nowAbs = 0ULL;
                const uint64_t nowUs = touchNowUs(&nowAbs);
                const bool active = sensorActive || hidActive || prevHadPen ||
                                    st->releasePending || (nowUs < st->fastUntilUs);
                uint64_t fallbackDue = st->lastReadUs
                    ? (st->lastReadUs + (active ? kTouchFallbackUs : kTouchIdleReadUs))
                    : 0ULL;
                if (st->retryDueUs != 0ULL && (fallbackDue == 0ULL || st->retryDueUs < fallbackDue)) {
                    fallbackDue = st->retryDueUs;
                }
                const uint32_t sts = rd32(st->tlmm.va, kTouchIntrSts);
                const uint32_t intLvl = rd32(st->tlmm.va, kTouchIO) & 1u;
                const int why = nvt_due(sts, nowUs, st->liftDueUs, fallbackDue);
                if (why == NVT_BAD) {
                    st->latchFallbacks++;
                    touchLatchRestore(st);
                    uint32_t exp = 2u;
                    (void)__atomic_compare_exchange_n(&st->senseReq, &exp, 3u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                    st->senseMode = 3u;
                    __atomic_store_n(&st->senseLive, 3u, __ATOMIC_RELEASE);
                    break;
                }
                if (why == NVT_WAIT) {
                    break;
                }
                drainedAny = true;
                if (why == NVT_EDGE) {
                    st->intSts = sts;
                    st->edgeCount++;
                    if (intLvl == 0u) st->edgeWhileLow++;
                    nvt_rate_push(&st->edgeRate, nowUs);
                } else if (why == NVT_FALLBACK) {
                    st->fallbackCount++;
                }

                st->readCount++;
                const uint64_t r0 = touchNowUs();
                const int frc = nvt_read_due(&st->nvt, &frame, why, touchLatchAck);
                st->readUs = touchNowUs() - r0;
                st->lastReadUs = touchNowUs(&nowAbs);

                if (why == NVT_EDGE) {
                    const uint32_t postSts = rd32(st->tlmm.va, kTouchIntrSts);
                    if ((postSts & 1u) != 0u && frame.count == 0u && !frame.pen.present) {
                        if (++consecStuckEdges >= 64u) {
                            st->latchFallbacks++;
                            touchLatchRestore(st);
                            uint32_t exp = 2u;
                            (void)__atomic_compare_exchange_n(&st->senseReq, &exp, 3u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                            st->senseMode = 3u;
                            __atomic_store_n(&st->senseLive, 3u, __ATOMIC_RELEASE);
                            break;
                        }
                    } else {
                        consecStuckEdges = 0u;
                    }
                }

                if (frc == 1) {
                    st->wdtCount++;
                    resetActiveState(true);
                    if (fwData && fwSize >= 4096u) {
                        baldur_nvt_sw_reset_idle(&st->nvt);
                        const int dlRc = baldur_nvt_host_download(&st->nvt, fwData, (size_t)fwSize);
                        if (dlRc != 0) st->readErrors++;
                        if (st->latchOwned) wr32(st->tlmm.va, kTouchIntrSts, 0u);
                    }
                    touchPublishSnapshot(st, touchNowUs());
                    IOSleep(10);
                    break;
                }
                if (frc != 0) {
                    st->readErrors++;
                    if ((sensorActive || hidActive || prevHadPen) && ++badFrames >= 25u) {
                        resetActiveState(true);
                    }
                    touchPublishSnapshot(st, touchNowUs());
                    touchWaitUs(st, 2000u, false);
                    break;
                }
                badFrames = 0u;
                publishFrame(nowAbs, st->lastReadUs, true, true);
            }

            const uint64_t nowUs = touchNowUs();
            if (drainedAny || (nowUs >= lastSnapUs + 20000ULL)) {
                touchPublishSnapshot(st, nowUs);
                lastSnapUs = nowUs;
            }
            if (st->senseMode == 2u) {
                const bool active = sensorActive || hidActive || prevHadPen ||
                                    st->releasePending || (nowUs < st->fastUntilUs);
                uint32_t waitUs = active ? kTouchActiveUs : kTouchIdleUs;
                if (st->liftDueUs > nowUs && (st->liftDueUs - nowUs) < waitUs) {
                    waitUs = (uint32_t)(st->liftDueUs - nowUs);
                }
                if (st->retryDueUs > nowUs && (st->retryDueUs - nowUs) < waitUs) {
                    waitUs = (uint32_t)(st->retryDueUs - nowUs);
                }
                if ((rd32(st->tlmm.va, kTouchIntrSts) & 1u) == 0u) {
                    touchWaitUs(st, waitUs, active);
                }
            }
            continue;
        }

        if (mode == 3u) {
            /* Timed 2 ms active / 8 ms idle SPI poll without interrupt registers + exact dedup. */
            uint64_t nowAbs = 0ULL;
            st->readCount++;
            const uint64_t r0 = touchNowUs();
            const int frc = baldur_nvt_read_frame(&st->nvt, &frame);
            st->readUs = touchNowUs() - r0;
            const uint64_t nowUs = touchNowUs(&nowAbs);
            st->lastReadUs = nowUs;
            if (frc == 1) {
                st->wdtCount++;
                resetActiveState(true);
                if (fwData && fwSize >= 4096u) {
                    baldur_nvt_sw_reset_idle(&st->nvt);
                    if (baldur_nvt_host_download(&st->nvt, fwData, (size_t)fwSize) != 0) st->readErrors++;
                }
                touchPublishSnapshot(st, touchNowUs());
                IOSleep(10);
                continue;
            }
            if (frc != 0) {
                st->readErrors++;
                if ((sensorActive || hidActive || prevHadPen) && ++badFrames >= 25u) {
                    resetActiveState(true);
                }
                touchPublishSnapshot(st, nowUs);
                touchWaitUs(st, 4000u, false);
                continue;
            }
            badFrames = 0u;
            publishFrame(nowAbs, nowUs, true, true);
            touchPublishSnapshot(st, nowUs);
            const bool active = sensorActive || hidActive || prevHadPen ||
                                st->releasePending || (nowUs < st->fastUntilUs);
            touchWaitUs(st, active ? 2000u : 8000u, active);
            continue;
        }

        /* Mode 0 (R165 baseline) and Mode 1 (Shadow: observes RAW latch edges while keeping R165 gating). */
        const uint32_t intLvl = rd32(st->tlmm.va, kTouchIO) & 1u;
        if (mode == 1u && st->latchOwned) {
            const uint32_t sts = rd32(st->tlmm.va, kTouchIntrSts);
            if (sts != UINT32_MAX && (sts & 1u) != 0u) {
                st->intSts = sts;
                st->edgeCount++;
                if (intLvl == 0u) st->edgeWhileLow++;
                nvt_rate_push(&st->edgeRate, touchNowUs());
                wr32(st->tlmm.va, kTouchIntrSts, 0u);
            }
        }
        if (!rawPoll && intLvl == 0u) {
            if (sensorActive || hidActive || prevHadPen) {
                if (++idlePolls < 12u) {
                    const uint64_t tNow = touchNowUs();
                    if (tNow >= lastSnapUs + 20000ULL) {
                        touchPublishSnapshot(st, tNow);
                        lastSnapUs = tNow;
                    }
                    IOSleep(2);
                    continue;
                }
            } else if (++idlePolls < 8u) {
                const uint64_t tNow = touchNowUs();
                if (tNow >= lastSnapUs + 20000ULL) {
                    touchPublishSnapshot(st, tNow);
                    lastSnapUs = tNow;
                }
                IOSleep(4);
                continue;
            }
            st->fallbackCount++;
        }
        idlePolls = 0u;

        st->readCount++;
        const uint64_t r0 = touchNowUs();
        const int frc = baldur_nvt_read_frame(&st->nvt, &frame);
        st->readUs = touchNowUs() - r0;
        if (frc == 1) {
            st->wdtCount++;
            resetActiveState(true);
            if (fwData && fwSize >= 4096u) {
                baldur_nvt_sw_reset_idle(&st->nvt);
                if (baldur_nvt_host_download(&st->nvt, fwData, (size_t)fwSize) != 0) st->readErrors++;
            }
            touchPublishSnapshot(st, touchNowUs());
            IOSleep(10);
            continue;
        }
        if (frc != 0) {
            st->readErrors++;
            if ((sensorActive || hidActive || prevHadPen) && ++badFrames >= 25u) {
                resetActiveState(true);
            }
            touchPublishSnapshot(st, touchNowUs());
            IOSleep(4);
            continue;
        }

        badFrames = 0u;
        uint64_t nowAbs = 0ULL;
        const uint64_t nowUs = touchNowUs(&nowAbs);
        st->lastReadUs = nowUs;
        publishFrame(nowAbs, nowUs, false, false);
        touchPublishSnapshot(st, nowUs);
        lastSnapUs = nowUs;
        IOSleep((sensorActive || hidActive || prevHadPen) ? 2u : 4u);
    }
}

void buttonsAndLidWorker(void *, wait_result_t)
{
    BaldurTouchState *st = gTs;
    thread_set_thread_name(current_thread(), "baldur-btns-lid");

    IOSleep(2800);
    (void)baldur_hid_init(st->panelEnabled);

    /* Keep Hall sensor VDDIO rail (L1B_E0 1.8V) powered (patch 0246). */
    (void)baldur_rpmh_vote_vrm("L1B_E0", "ldob1", 1800u, 7u, true);

    /* Configure Vol+ (TLMM GPIO 101, input, pull-up) and Hall Lid (GPIO 65, input, no pull). */
    (void)baldur_tlmm_config_gpio(BALDUR_VOL_UP_GPIO, false, false, 3u, 0u);
    (void)baldur_tlmm_config_gpio(BALDUR_LID_HALL_GPIO, false, false, 0u, 0u);

    uint32_t lastMask = 0;
    uint32_t pwrBtnMode = 1u; /* 1 = short tap (<1.3s) locks+sleeps display, long press forwards HID Power; 0 = legacy */
    (void)PE_parse_boot_argn("baldur-pwr-btn", &pwrBtnMode, sizeof(pwrBtnMode));
    uint64_t powerHoldUntil = 0;
    uint64_t powerHoldDelta = 0;
    uint64_t powerLongDelta = 0;
    uint64_t powerDebounceDelta = 0;
    nanoseconds_to_absolutetime(420ULL * NSEC_PER_MSEC, &powerHoldDelta);
    nanoseconds_to_absolutetime(1300ULL * NSEC_PER_MSEC, &powerLongDelta);
    nanoseconds_to_absolutetime(800ULL * NSEC_PER_MSEC, &powerDebounceDelta);
    bool prevPhysPower = false;
    bool suppressPowerUntilRelease = false;
    bool powerHolding = false;
    bool powerLongSent = false;
    uint64_t powerDownAbs = 0;
    uint64_t powerWakeBlockUntil = 0;

    bool lidClosed = false;
    uint32_t lidDebounceCnt = 0;

    printf("BALDUR Buttons/Lid: monitoring PMK8850 PON + GPIO101(Vol+) + GPIO65(Hall Lid) pwr_btn=%u\n",
           (unsigned)pwrBtnMode);

    for (;;) {
        uint32_t mask = 0;

        /* PMK8850 PON RT_STS (SID 0, PID 0x13, reg 0x10): bit7=Power, bit6=Resin(Vol-). */
        uint8_t ponSts = 0;
        if (baldur_spmi_read8(0u, BALDUR_SPMI_PON_PPID, 0x10u, &ponSts) == 0) {
            if (ponSts & 0x80u) mask |= BALDUR_BTN_POWER;
            if (ponSts & 0x40u) mask |= BALDUR_BTN_VOL_DOWN;
        }

        /* TLMM GPIO 101 Vol+ (active-low). */
        if ((rd32(st->tlmm.va, BALDUR_VOL_UP_GPIO * (uint32_t)BALDUR_TLMM_PIN_STRIDE + 4u) & 1u) == 0u) {
            mask |= BALDUR_BTN_VOL_UP;
        }

        uint64_t nowAbs = mach_absolute_time();
        const bool screenAsleep = (__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1u) != 0u;
        const bool physPower = (mask & BALDUR_BTN_POWER) != 0u;

        /* When the panel is asleep (baldur_screen_state != 0), consume the power tap as a pure
         * wake event via IOPMrootDomain::requestUserActive without forwarding HID Power. */
        if (physPower && !prevPhysPower && screenAsleep) {
            suppressPowerUntilRelease = true;
            powerHolding = false;
            powerLongSent = false;
            if (nowAbs >= powerWakeBlockUntil) {
                baldur_touch_set_panel_awake(true);
                baldur_hid_tickle_user_activity("baldur power wake");
                if (baldur_backlight_power) {
                    baldur_backlight_power(true);
                }
            }
        } else if (pwrBtnMode != 0u) {
            /* R170: Single short tap (<1.3s) while awake -> lock screen + display sleep.
             * Long press (>=1.3s) -> forward HID Power for native macOS Shut Down/Restart dialog. */
            if (physPower && !prevPhysPower && !suppressPowerUntilRelease) {
                powerHolding = true;
                powerLongSent = false;
                powerDownAbs = nowAbs;
            }
            if (powerHolding) {
                if (physPower) {
                    if (!powerLongSent && nowAbs >= powerDownAbs + powerLongDelta) {
                        powerLongSent = true;
                    }
                    if (!powerLongSent) {
                        mask &= ~BALDUR_BTN_POWER;
                    }
                } else {
                    const bool wasShort = !powerLongSent;
                    powerHolding = false;
                    powerLongSent = false;
                    if (wasShort && !screenAsleep) {
                        powerWakeBlockUntil = nowAbs + powerDebounceDelta;
                        /* Tap Ctrl+Cmd+Q (HID LeftCtrl=0x01 | LeftGUI=0x08, 'q'=0x14) without
                         * tickling UserIsActive so macOS locks the session cleanly, then request
                         * display sleep via baldur-powerd (`pmset displaysleepnow`). */
                        (void)baldur_hid_publish_key_report_ex(0x09u, 0x14u, false);
                        IOSleep(25);
                        (void)baldur_hid_publish_key_report_ex(0x00u, 0x00u, false);
                        IOSleep(100);
                        baldur_request_display_sleep(true);
                    }
                }
            }
        }
        prevPhysPower = physPower;
        if (suppressPowerUntilRelease) {
            if (physPower) {
                mask &= ~BALDUR_BTN_POWER;
                powerHoldUntil = 0ULL;
            } else {
                suppressPowerUntilRelease = false;
            }
        }

        if (pwrBtnMode == 0u) {
            /* Legacy mode: stretch brief taps to 420ms HID Power hold. */
            if ((mask & BALDUR_BTN_POWER) && !(lastMask & BALDUR_BTN_POWER)) {
                powerHoldUntil = nowAbs + powerHoldDelta;
            } else if (!(mask & BALDUR_BTN_POWER) && (lastMask & BALDUR_BTN_POWER) &&
                       powerHoldUntil != 0ULL && nowAbs < powerHoldUntil) {
                mask |= BALDUR_BTN_POWER;
            } else if (!(mask & BALDUR_BTN_POWER) || nowAbs >= powerHoldUntil) {
                if (!(mask & BALDUR_BTN_POWER)) powerHoldUntil = 0ULL;
            }
        }

        if (mask != lastMask) {
            lastMask = mask;
            if (baldur_hid_publish_buttons(mask) == 0) {
                __atomic_fetch_add(&st->btnEvents, 1u, __ATOMIC_RELAXED);
            }
        }

        /* TLMM GPIO 65 Hall Lid Switch (active-low; 2 polls asleep / 3 awake). */
        bool rawClosed = ((rd32(st->tlmm.va, BALDUR_LID_HALL_GPIO * (uint32_t)BALDUR_TLMM_PIN_STRIDE + 4u) & 1u) == 0u);
        if (rawClosed != lidClosed) {
            if (++lidDebounceCnt >= (screenAsleep ? 2u : 3u)) {
                lidClosed = rawClosed;
                lidDebounceCnt = 0u;
                __atomic_store_n(&native_keyboard_lid_closed, lidClosed ? 1u : 0u, __ATOMIC_RELEASE);
                printf("BALDUR Lid: magnetic folio %s\n", lidClosed ? "CLOSED" : "OPENED");
                baldur_touch_set_panel_awake(!lidClosed);
                baldur_hid_notify_lid(lidClosed);
                if (baldur_backlight_power) {
                    baldur_backlight_power(!lidClosed);
                }
            }
        } else {
            lidDebounceCnt = 0u;
        }

        IOSleep(screenAsleep && !physPower ? 100 : 20);
    }
}

} /* namespace */

extern "C" {

void baldur_touch_start(void)
{
    unsigned touchArg = 1u;
    if (PE_parse_boot_argn("touch", &touchArg, sizeof(touchArg)) && touchArg == 0u) {
        return;
    }
    if (!gTs) {
        gTs = static_cast<BaldurTouchState *>(IOMallocZeroData(sizeof(BaldurTouchState)));
        if (!gTs) return;
        gTs->snapLock = IOLockAlloc();
        gTs->panelAwake = 1u;
        unsigned clkGate = 1u;
        (void)PE_parse_boot_argn("baldur-touch-clk-gate", &clkGate, sizeof(clkGate));
        gTs->allowClkGate = (clkGate != 0u);
    }
    if (__atomic_exchange_n(&gTs->started, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    if (!mapWin(gTs->tlmm, BALDUR_TLMM_PA, BALDUR_TLMM_SIZE)) {
        printf("BALDUR Touch: TLMM map failed\n");
        return;
    }

    /* Keep power, volume and lid handling independent of the touch controller. */
    unsigned panel = 1u;
    (void)PE_parse_boot_argn("touch-panel", &panel, sizeof(panel));
    if (panel && mapWin(gTs->gcc, BALDUR_GCC_PA, 0xB0000ULL) &&
        mapWin(gTs->qup4, kQup4WrapPa, kQup4WrapSize) &&
        mapWin(gTs->se19, BALDUR_SPI19_PA, BALDUR_SPI19_SIZE)) {
        gTs->txScratch = static_cast<uint8_t *>(IOMallocZeroData(BALDUR_NVT_XFER_CHUNK + 16u));
        gTs->rxScratch = static_cast<uint8_t *>(IOMallocZeroData(BALDUR_NVT_XFER_CHUNK + 16u));
        gTs->panelEnabled = gTs->txScratch && gTs->rxScratch;
        thread_t t1 = nullptr;
        if (gTs->panelEnabled &&
            (kernel_thread_start_priority(touchWorker, nullptr, BASEPRI_KERNEL + 2, &t1) == KERN_SUCCESS ||
             kernel_thread_start(touchWorker, nullptr, &t1) == KERN_SUCCESS)) {
            thread_deallocate(t1);
        } else {
            gTs->panelEnabled = false;
        }
    }
    if (!gTs->panelEnabled) {
        printf("BALDUR Touch: buttons only (touch-panel=%u)\n", panel);
    }
    thread_t t2 = nullptr;
    if (kernel_thread_start(buttonsAndLidWorker, nullptr, &t2) == KERN_SUCCESS) {
        thread_deallocate(t2);
    }
}

void baldur_touch_display_power_notify(bool off)
{
    (void)off;
    if (gTs && gTs->snapLock) {
        IOLockLock(gTs->snapLock);
        __atomic_fetch_add(&gTs->pollWake, 1u, __ATOMIC_RELEASE);
        IOLockWakeup(gTs->snapLock, const_cast<uint32_t *>(&gTs->pollWake), false);
        IOLockUnlock(gTs->snapLock);
    }
}

void baldur_touch_set_panel_awake(bool awake)
{
    if (gTs) {
        __atomic_store_n(&gTs->panelAwake, awake ? 1u : 0u, __ATOMIC_RELEASE);
        if (awake) {
            baldur_touch_display_power_notify(false);
        }
    }
    if (!awake) {
        baldur_hid_release_all_keys();
    }
    baldur_hid_bump_tap_gen();
}

void baldur_touch_get_stats(uint32_t *touch_frames, uint32_t *pen_frames,
                            uint32_t *btn_events, uint32_t *lid_closed)
{
    if (touch_frames) *touch_frames = gTs ? __atomic_load_n(&gTs->touchFrames, __ATOMIC_RELAXED) : 0u;
    if (pen_frames)   *pen_frames   = gTs ? __atomic_load_n(&gTs->penFrames, __ATOMIC_RELAXED) : 0u;
    if (btn_events)   *btn_events   = gTs ? __atomic_load_n(&gTs->btnEvents, __ATOMIC_RELAXED) : 0u;
    if (lid_closed)   *lid_closed   = __atomic_load_n(&native_keyboard_lid_closed, __ATOMIC_ACQUIRE);
}

int baldur_touch_get_sense_mode(void)
{
    return gTs ? (int)__atomic_load_n(&gTs->senseLive, __ATOMIC_ACQUIRE) : -1;
}

int baldur_touch_set_sense_mode(int mode)
{
    if (!gTs || !gTs->panelEnabled) return ENODEV;
    if (gTs->rawPollForced) return EBUSY;
    if (mode < 0 || mode > 3) return EINVAL;
    __atomic_store_n(&gTs->senseReq, (uint32_t)mode, __ATOMIC_RELEASE);
    thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gTs->pollWake)));
    return 0;
}

size_t baldur_touch_format_status(char *buf, size_t cap)
{
    if (!buf || cap == 0u) return 0u;
    if (!gTs || !gTs->snapLock) {
        int n = snprintf(buf, cap, "mode=unavailable");
        return (n > 0 && (size_t)n < cap) ? (size_t)n : (n > 0 ? cap - 1u : 0u);
    }
    TouchStatusSnap s = {};
    IOLockLock(gTs->snapLock);
    s = gTs->snap;
    IOLockUnlock(gTs->snapLock);
    const char *busName = (s.bus == 2u) ? "dma" : (s.bus == 1u ? "fifo" : "gpio");
    int n = snprintf(
        buf, cap,
        "mode=%u bus=%s clk=%u->%uHz(rc=%d) irq=%llu edge_cnt=%llu edge_low=%llu fallback_cnt=%llu "
        "reads=%llu frames=%llu hid=%llu unique=%llu dup=%llu "
        "live_hz=%u edge_hz=%u move_hz=%u avg_dt_us=%llu max_dt_us=%llu "
        "last_hz=%u peak_hz=%u last_edge_hz=%u last_move_hz=%u "
        "last_avg_dt_us=%llu last_max_dt_us=%llu "
        "spi_us=%llu spi_max_us=%llu read_us=%llu hid_us=%llu hid_max_us=%llu "
        "wake_late_us=%llu wake_late_max_us=%llu "
        "int_cfg=0x%08x orig_cfg=0x%08x int_sts=0x%x contacts=%u pen=%u "
        "spi_err=%llu hid_err=%llu wdt=%llu latch_fb=%u",
        s.mode, busName, s.seHz, s.reqHz, s.clockRc,
        (unsigned long long)s.irqCount,
        (unsigned long long)s.edgeCount,
        (unsigned long long)s.edgeWhileLow,
        (unsigned long long)s.fallbackCount,
        (unsigned long long)s.readCount,
        (unsigned long long)s.validFrames,
        (unsigned long long)s.hidFrames,
        (unsigned long long)s.uniqueFrames,
        (unsigned long long)s.dupFrames,
        s.liveHz, s.edgeHz, s.moveHz,
        (unsigned long long)s.avgDtUs,
        (unsigned long long)s.maxDtUs,
        s.last.hz, s.last.peakHz, s.last.edgeHz, s.last.moveHz,
        (unsigned long long)s.last.avgUs, (unsigned long long)s.last.maxUs,
        (unsigned long long)s.spiUs,
        (unsigned long long)s.spiMaxUs,
        (unsigned long long)s.readUs,
        (unsigned long long)s.hidUs,
        (unsigned long long)s.hidMaxUs,
        (unsigned long long)s.wakeLateUs,
        (unsigned long long)s.wakeLateMaxUs,
        s.intCfg, s.origCfg, s.intSts, s.contacts, s.pen,
        (unsigned long long)s.readErrors,
        (unsigned long long)s.hidErrors,
        (unsigned long long)s.wdtCount,
        s.latchFallbacks);
    if (n < 0) return 0u;
    return ((size_t)n < cap) ? (size_t)n : (cap - 1u);
}

} /* extern "C" */
