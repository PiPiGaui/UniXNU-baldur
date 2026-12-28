/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Dual Type-C USB 3.2/2.0 Controller Driver:
 *   - SM8850P DWC3 (0x0A600000, QSCRATCH 0x0A6F8800, GIC INTID 165, SMMU SID 0x40)
 *   - Bottom port0 (USB 3.2 10Gbps + DP Alt Mode) & Side port1 (USB 2.0)
 *   - TLMM GPIO 30 HS port mux (LOW = bottom port0, HIGH = side port1)
 *   - Dual FSA4480 on I2C5 (@0x43 bottom, @0x42 side; USB2 stays enabled in DP modes)
 *   - Kaanapali patch 0213 UTMI-as-PIPE clock toggle for 4-lane DP-only modes
 *   - Dual-port PMIC GLINK UCSI (owner 32779) + AltMode (owner 32780)
 *   - Runtime-adopted 26C5035r AppleUSBXDCI (Device) + AppleUSBXHCI (Host)
 *     using live OSMetaClass vtable adoption (zero fixed-VA .S bindings).
 */
#include <stdint.h>
#include <string.h>

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <machine/machine_routines.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <ptrauth.h>
#include <sys/errno.h>

#include "../BaldurHardware.h"
#include "../BaldurPlatformIpc/BaldurPlatformIpc.h"
#include "../BaldurPlatformIpc/BaldurQcomSmem.h"
#include "../BaldurPlatformIpc/BaldurQcomSmp2p.h"
#include "../BaldurPlatformIpc/BaldurQcomGlink.h"
#include "../BaldurPlatformIpc/BaldurQcomScm.h"
#include "../BaldurAudio/wuji_adsp_iface.h"
#include "BaldurQcomUcsi.h"
#include "BaldurQmpV8Tables.h"
#include "BaldurUsbDp.h"
#include "BaldurUsbSlots.h"

extern "C" {
void baldur_battery_soccp_tick(int up, unsigned pdSinks);
void baldur_battery_soccp_receive(const uint8_t *data, uint32_t len);
bool baldur_battery_soccp_busy(void);
int baldur_soccp_send(const void *data, uint32_t len);
void baldur_usb_cdc_quiesce(void) __attribute__((weak_import));
void baldur_usb_cdc_port_ready(const char *) __attribute__((weak_import));
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router) __attribute__((weak_import));
IOReturn armcpu_spi_mask(uint32_t intid, bool masked) __attribute__((weak_import));
WujiAdspChannel *wuji_adsp_channel(const char *name, uint32_t intent_size,
                                   uint32_t intent_count, int initiator,
                                   const WujiAdspClient *client, void *ctx) __attribute__((weak_import));
int  wuji_adsp_send(WujiAdspChannel *channel, const void *data, uint32_t length) __attribute__((weak_import));
bool wuji_adsp_channel_is_up(const WujiAdspChannel *channel) __attribute__((weak_import));

volatile uint32_t native_usb_stats[54];
}

static volatile uint32_t gUsbPhyTransition = 0U;

/* The primary interrupt already kicks the secondary scan on every
 * MFINDEX wrap (2.048 s) and on a port change. Back off the *fallback*
 * timer only when both powered ports are in RxDetect, with no change,
 * reset, or outstanding secondary event. Never suppress an interrupt. */
static uint32_t usbEmptyPollUs(uint32_t cmd, uint32_t p1, uint32_t p2, bool primary,
                               uint32_t pending, bool asleep)
{
	constexpr uint32_t mask = 0x80fe03ffU; // WPR, change bits, PP, PLS, PR, OCA, PED, CCS
	constexpr uint32_t rxDetect = 0x2a0U;
	if (primary && !pending && (cmd & 0x405U) == 0x405U &&
	    (p1 & mask) == rxDetect && (p2 & mask) == rxDetect)
		return asleep ? 3000000U : 500000U;
	return asleep ? 1000000U : 100000U;
}

/* AppleUSBXHCI in 26C5035r checks HCSPARAMS1.MaxIntrs >= 3 in start().
 * DWC3 exposes those event rings but Kaanapali wires only interrupter 0
 * to SPI 133. As on Iceland, expose 1 (I/O) and 2 (isochronous) as edge
 * sources and check them on a timer. Never turn them into extra GIC SPIs. */
class BaldurUsbNub : public IOService {
	OSDeclareDefaultStructors(BaldurUsbNub)
	struct Source {
		IOInterruptAction action;
		OSObject *target;
		void *refcon;
	};
	Source sources_[3] = {};
	uint32_t enabled_ = 0, registered_ = 0, attempted_ = 0, seen_ = 0;
	uint32_t lastRegister_ = 0, polls_ = 0;
	const volatile uint32_t *runtime_ = nullptr;
	const volatile uint32_t *op_ = nullptr;
	uint32_t capVer_ = 0;
	uint32_t rtsOff_ = 0, delivered_[2] = {};
	uint32_t pollOverrideMs_ = 0, lastPollMs_ = 4U;
	uint32_t irMode_ = 2U, wake_ = 0U, lastPollUs_ = 0U;
	uint64_t tickHotAbs_ = 0ULL, tickConnAbs_ = 0ULL;
	volatile uint64_t lastActiveNs_ = 0ULL;
	bool host_ = false;
	static BaldurUsbNub *volatile active_;
	static thread_call_t pollCall_;

	bool valid(int source) const { return source >= 0 && source < (host_ ? 3 : 1); }

	bool deliver(unsigned index)
	{
		if (!(__atomic_load_n(&enabled_, __ATOMIC_ACQUIRE) & (1U << index))) return false;
		Source &s = sources_[index];
		if (!s.action) return false;
		s.action(s.target, s.refcon, this, (int)index);
		return true;
	}

	static uint64_t nowNs()
	{
		uint64_t abs = 0ULL, ns = 0ULL;
		clock_get_uptime(&abs);
		absolutetime_to_nanoseconds(abs, &ns);
		return ns;
	}

	uint32_t computePollDelayMs(uint64_t now) const
	{
		if (pollOverrideMs_) return pollOverrideMs_;
		if (__atomic_load_n(&gUsbPhyTransition, __ATOMIC_ACQUIRE) != 0U) return 4U;
		if (!op_ || !(op_[0] & 1U)) return 100U;
		const uint32_t p1 = op_[0x400U / 4U];
		const uint32_t p2 = (capVer_ >> 24) >= 2U ? op_[0x410U / 4U] : 0U;
		if (((p1 | p2) & 1U) == 0U) return 100U;
		const uint64_t last = __atomic_load_n(&lastActiveNs_, __ATOMIC_RELAXED);
		const uint64_t idleMs = (now > last) ? ((now - last) / 1000000ULL) : 0ULL;
		if (idleMs < 25ULL) return 1U;
		if (idleMs < 200ULL) return 4U;
		return 20U;
	}

	static void spiHandler(void *)
	{
		native_usb_stats[11] = native_usb_stats[11] + 1U;
		BaldurUsbNub *n = __atomic_load_n(&active_, __ATOMIC_ACQUIRE);
		if (n) {
			__atomic_store_n(&n->lastActiveNs_, nowNs(), __ATOMIC_RELAXED);
			n->deliver(0U);
			if (n->irMode_ == 2U && n->host_ && pollCall_ &&
			    (__atomic_load_n(&n->enabled_, __ATOMIC_ACQUIRE) & 6U) &&
			    !__atomic_load_n(&gUsbPhyTransition, __ATOMIC_ACQUIRE)) {
				__atomic_store_n(&n->wake_, 1U, __ATOMIC_RELEASE);
				thread_call_enter(pollCall_);
			}
		}
	}

	void rearmUs(uint32_t us, uint64_t previous = 0ULL)
	{
		if (!pollCall_ || __atomic_load_n(&active_, __ATOMIC_ACQUIRE) != this ||
		    !(__atomic_load_n(&enabled_, __ATOMIC_ACQUIRE) & 6U)) return;
		__atomic_store_n(&lastPollUs_, us, __ATOMIC_RELAXED);
		__atomic_store_n(&lastPollMs_, us >= 1000U ? (us / 1000U) : 1U, __ATOMIC_RELAXED);
		uint64_t dl = 0ULL;
		const uint64_t stepAbs = (us == 500U && tickHotAbs_) ? tickHotAbs_ :
		                         (us == 1000U && tickConnAbs_) ? tickConnAbs_ : 0ULL;
		if (stepAbs && !__atomic_load_n(&gUsbPhyTransition, __ATOMIC_ACQUIRE)) {
			uint64_t t = 0ULL;
			clock_get_uptime(&t);
			dl = previous ? (previous + stepAbs) : (t + stepAbs);
			if (dl <= t) dl += ((t - dl) / stepAbs + 1ULL) * stepAbs;
			auto stamp = reinterpret_cast<thread_call_param_t>(uintptr_t(dl));
			thread_call_enter1_delayed(pollCall_, stamp, dl);
		} else {
			clock_interval_to_deadline(us, NSEC_PER_USEC, &dl);
			thread_call_enter1_delayed(pollCall_, nullptr, dl);
		}
		if (__atomic_load_n(&wake_, __ATOMIC_ACQUIRE)) {
			thread_call_enter(pollCall_);
		}
	}

	void armPoll(uint32_t delayMs = 0U)
	{
		if (!pollCall_ || __atomic_load_n(&active_, __ATOMIC_ACQUIRE) != this ||
		    !(__atomic_load_n(&enabled_, __ATOMIC_ACQUIRE) & 6U)) return;
		if (irMode_ && !pollOverrideMs_) {
			rearmUs(delayMs ? (delayMs * 1000U) : 1000U, 0ULL);
			return;
		}
		const uint32_t ms = delayMs ? delayMs : computePollDelayMs(nowNs());
		__atomic_store_n(&lastPollMs_, ms, __ATOMIC_RELAXED);
		uint64_t deadline = 0;
		clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(pollCall_, deadline);
	}

	static void pollSecondary(thread_call_param_t, thread_call_param_t stamp)
	{
		auto *n = __atomic_load_n(&active_, __ATOMIC_ACQUIRE);
		if (!n || !n->host_ || !n->runtime_) return;
		const bool fast = (n->irMode_ != 0U) && !n->pollOverrideMs_;
		if (fast) (void)__atomic_exchange_n(&n->wake_, 0U, __ATOMIC_ACQ_REL);
		if (__atomic_load_n(&gUsbPhyTransition, __ATOMIC_ACQUIRE) != 0U) {
			if (fast) n->rearmUs(4000U, 0ULL);
			else n->armPoll(n->pollOverrideMs_ ? n->pollOverrideMs_ : 4U);
			return;
		}
		// route() drains this call before resetting the core or changing roles.
		// Sample IMAN with interrupts enabled. Match clearInterruptPending():
		// IP (bit 0) is pending even if IE (bit 1) is temporarily masked.
		// Only AppleUSBXHCI acknowledges it and drains the event ring.
		const uint64_t now = nowNs();
		const uint32_t cmd = n->op_ ? n->op_[0] : 1U;
		const bool running = (cmd != UINT32_MAX) && ((cmd & 1U) != 0U);
		const uint32_t p1 = (n->op_ && running) ? n->op_[0x400U / 4U] : 0U;
		const uint32_t p2 = (n->op_ && running && (n->capVer_ >> 24) >= 2U) ? n->op_[0x410U / 4U] : 0U;
		const bool portConn = !n->op_ || (running && (((p1 | p2) & 1U) != 0U));
		const bool eint = n->op_ && running && ((n->op_[1] & (1U << 3)) != 0U);

		const uint32_t enabled = __atomic_load_n(&n->enabled_, __ATOMIC_ACQUIRE);
		uint32_t pending = 0;
		if (fast ? running : (n->pollOverrideMs_ || portConn || eint)) {
			for (unsigned i = 1; i <= 2; ++i) {
				if (!(enabled & (1U << i))) continue;
				const uint32_t iman = n->runtime_[(0x20U + i * 0x20U) / 4U];
				if (iman != UINT32_MAX && (iman & 1U)) pending |= 1U << i;
			}
		}
		if (pending) {
			__atomic_store_n(&n->lastActiveNs_, now, __ATOMIC_RELAXED);
			const boolean_t saved = ml_set_interrupts_enabled(FALSE);
			for (unsigned i = 1; i <= 2; ++i) {
				if ((pending & (1U << i)) && __atomic_load_n(&active_, __ATOMIC_ACQUIRE) == n &&
				    n->deliver(i))
					__atomic_add_fetch(&n->delivered_[i-1], 1U, __ATOMIC_RELAXED);
			}
			ml_set_interrupts_enabled(saved);
		}
		__atomic_add_fetch(&n->polls_, 1U, __ATOMIC_RELAXED);
		if (fast) {
			const uint64_t last = __atomic_load_n(&n->lastActiveNs_, __ATOMIC_RELAXED);
			const uint64_t idleNs = (now > last) ? (now - last) : 0ULL;
			const bool hot = pending || now <= last || idleNs < 25000000ULL;
			const bool asleep = (__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U) != 0U;
			const bool deepSleep = asleep && !pending && idleNs >= 1000000000ULL;
			const bool quietSleep = asleep && !pending && idleNs >= 250000000ULL;
			const bool primary = running && n->irMode_ == 2U && (enabled & 1U) &&
			    armcpu_spi_attach && armcpu_spi_mask && native_usb_stats[51] == kIOReturnSuccess;
			const uint32_t nextUs = (!running || !portConn)
			    ? usbEmptyPollUs(cmd, p1, p2, primary, pending, asleep)
			    : (hot ? 500U : (deepSleep ? 150000U : (quietSleep ? 25000U : 1000U)));
			n->rearmUs(nextUs, reinterpret_cast<uintptr_t>(stamp));
		} else {
			n->armPoll(n->computePollDelayMs(now));
		}
	}

	void syncMask()
	{
		if (armcpu_spi_mask && __atomic_load_n(&active_, __ATOMIC_ACQUIRE) == this) {
			const uint32_t mask = __atomic_load_n(&enabled_, __ATOMIC_ACQUIRE);
			(void)armcpu_spi_mask(32U + BALDUR_USB_SPI, !(mask & 1U));
		}
	}

public:
	bool bindRuntime(const volatile uint32_t *core)
	{
		// xHCI RTSOFF is a byte offset. Allow the complete IR2 block in the
		// same 32 KiB host aperture mapped by the worker and the Apple driver.
		rtsOff_ = core[0x18U / 4U] & ~31U;
		if (rtsOff_ < 0x20U || rtsOff_ > 0x8000U - 0x80U) return false;
		runtime_ = core + rtsOff_ / 4U;
		// This DWC3 occasionally completes a valid interrupt-management
		// read after XNU's 500 us diagnostic threshold on idle exit.
		// The three physical words are fixed for the life of the SoC.
		// Host role changes are serialized by the USB role worker.
		if (rtsOff_ == 0x1000U) {
			static unsigned registeredIman = 0;
			constexpr uint32_t readUs = 1200U;
			for (unsigned i = 0; i < 3; ++i) {
				if (registeredIman & (1U << i)) continue;
				const vm_offset_t pa = BALDUR_USB_DWC3_PA + rtsOff_ + 0x20U * (i + 1U);
				if (ml_io_increase_timeouts_phys(pa, sizeof(uint32_t), readUs, 0) == 0)
					registeredIman |= 1U << i;
			}
			setProperty("BaldurIMANReadMask", registeredIman, 32);
			setProperty("BaldurIMANReadTimeoutUs", readUs, 32);
			// A second idle trace identifies MFINDEX itself (RT + 0).
			// Keep IMOD, ring bases and all writes on the system policy.
			static bool mfindexRegistered = false;
			if (!mfindexRegistered)
				mfindexRegistered = ml_io_increase_timeouts_phys(
					BALDUR_USB_DWC3_PA + rtsOff_, sizeof(uint32_t), readUs, 0) == 0;
			setProperty("BaldurMFINDEXReadTimeoutUs", mfindexRegistered ? readUs : 0U, 32);
		}
		const uint32_t capLen = core[0] & 0xFFU;
		op_ = (capLen >= 0x20U && capLen <= 0x100U && !(capLen & 3U))
		    ? (core + capLen / 4U) : (core + 0x20U / 4U);
		capVer_ = core[1];
		uint32_t pollArg = 0U;
		if (PE_parse_boot_argn("usb-poll-ms", &pollArg, sizeof(pollArg)) &&
		    pollArg >= 1U && pollArg <= 1000U) {
			pollOverrideMs_ = pollArg;
		} else {
			pollOverrideMs_ = 0U;
		}
		uint32_t m = 2U;
		if (PE_parse_boot_argn("usb-ir-mode", &m, sizeof(m)) && m <= 2U) {
			irMode_ = m;
		} else {
			irMode_ = 2U;
		}
		clock_interval_to_absolutetime_interval(500U, NSEC_PER_USEC, &tickHotAbs_);
		clock_interval_to_absolutetime_interval(1000U, NSEC_PER_USEC, &tickConnAbs_);
		__atomic_store_n(&lastActiveNs_, nowNs(), __ATOMIC_RELAXED);
		return true;
	}

	void kickPoll()
	{
		__atomic_store_n(&lastActiveNs_, nowNs(), __ATOMIC_RELAXED);
		if (irMode_ && !pollOverrideMs_ && pollCall_ &&
		    __atomic_load_n(&active_, __ATOMIC_ACQUIRE) == this &&
		    (__atomic_load_n(&enabled_, __ATOMIC_ACQUIRE) & 6U)) {
			__atomic_store_n(&wake_, 1U, __ATOMIC_RELEASE);
			thread_call_enter(pollCall_);
			return;
		}
		armPoll(pollOverrideMs_ ? pollOverrideMs_ : 1U);
	}

	static void route(BaldurUsbNub *n, bool host = false)
	{
		if (armcpu_spi_mask) (void)armcpu_spi_mask(32U + BALDUR_USB_SPI, true);
		__atomic_store_n(&active_, nullptr, __ATOMIC_RELEASE);
		if (pollCall_) thread_call_cancel_wait(pollCall_);
		if (!n) return;
		n->host_ = host;
		__atomic_store_n(&active_, n, __ATOMIC_RELEASE);
		if (armcpu_spi_attach && armcpu_spi_mask) {
			static volatile uint32_t attached = 0U;
			if (!__atomic_exchange_n(&attached, 1U, __ATOMIC_ACQ_REL)) {
				IOReturn rc = armcpu_spi_attach(32U + BALDUR_USB_SPI, false, spiHandler, nullptr, nullptr, nullptr);
				native_usb_stats[51] = (uint32_t)rc;
				if (rc != kIOReturnSuccess) __atomic_store_n(&attached, 0U, __ATOMIC_RELEASE);
			}
		} else native_usb_stats[51] = (uint32_t)kIOReturnNoResources;
		n->syncMask();
		n->armPoll();
	}

	void publishIrqs()
	{
		setProperty("BaldurIRQAttach", native_usb_stats[51], 32);
		setProperty("BaldurIRQAttemptMask", attempted_, 32);
		setProperty("BaldurIRQSeenMask", seen_, 32);
		setProperty("BaldurIRQRegisteredMask", registered_, 32);
		setProperty("BaldurIRQEnabledMask", __atomic_load_n(&enabled_, __ATOMIC_ACQUIRE), 32);
		setProperty("BaldurIRQRegisterResult", lastRegister_, 32);
		setProperty("BaldurIRQCount", native_usb_stats[11], 32);
		setProperty("BaldurSecondaryPolls", __atomic_load_n(&polls_, __ATOMIC_RELAXED), 32);
		setProperty("BaldurRTSOFF", rtsOff_, 32);
		setProperty("BaldurSecondaryDelivered1", __atomic_load_n(&delivered_[0], __ATOMIC_RELAXED), 32);
		setProperty("BaldurSecondaryDelivered2", __atomic_load_n(&delivered_[1], __ATOMIC_RELAXED), 32);
		setProperty("BaldurPollIntervalMs", __atomic_load_n(&lastPollMs_, __ATOMIC_RELAXED), 32);
	}

	IOReturn getInterruptType(int source, int *type) override
	{
		if (!valid(source) || !type) return kIOReturnNoInterrupt;
		*type = source ? kIOInterruptTypeEdge : kIOInterruptTypeLevel;
		return kIOReturnSuccess;
	}

	IOReturn registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refcon) override
	{
		if (source >= 0 && source < 32) attempted_ |= 1U << source;
		IOReturn rc = kIOReturnSuccess;
		if (!valid(source) || !handler) rc = kIOReturnNoInterrupt;
		else if (sources_[source].action || (!source && native_usb_stats[51])) rc = kIOReturnNoResources;
		else if (source && !pollCall_) {
			pollCall_ = irMode_
			    ? thread_call_allocate_with_options(pollSecondary, nullptr,
			                                        THREAD_CALL_PRIORITY_HIGH,
			                                        THREAD_CALL_OPTIONS_ONCE)
			    : thread_call_allocate(pollSecondary, nullptr);
			if (!pollCall_) rc = kIOReturnNoResources;
		}
		lastRegister_ = (uint32_t)rc;
		if (rc != kIOReturnSuccess) return rc;
		sources_[source] = {handler, target, refcon};
		registered_ |= 1U << source;
		seen_ |= 1U << source;
		native_usb_stats[52] = native_usb_stats[52] + 1U;
		if (!source) syncMask();
		return kIOReturnSuccess;
	}

	IOReturn unregisterInterrupt(int source) override
	{
		if (!valid(source)) return kIOReturnNoInterrupt;
		(void)disableInterrupt(source);
		if (source && pollCall_) thread_call_cancel_wait(pollCall_);
		sources_[source] = {};
		registered_ &= ~(1U << source);
		if (source) armPoll();
		return kIOReturnSuccess;
	}

	IOReturn enableInterrupt(int source) override
	{
		if (!valid(source) || !sources_[source].action) return kIOReturnNoInterrupt;
		__atomic_fetch_or(&enabled_, 1U << source, __ATOMIC_RELEASE);
		if (source) kickPoll();
		else syncMask();
		return kIOReturnSuccess;
	}

	IOReturn disableInterrupt(int source) override
	{
		if (!valid(source)) return kIOReturnNoInterrupt;
		__atomic_fetch_and(&enabled_, ~(1U << source), __ATOMIC_RELEASE);
		if (!source) syncMask();
		return kIOReturnSuccess;
	}
};
thread_call_t BaldurUsbNub::pollCall_ = nullptr;
BaldurUsbNub *volatile BaldurUsbNub::active_ = nullptr;
OSDefineMetaClassAndStructors(BaldurUsbNub, IOService)

namespace {

constexpr uint64_t kCorePa     = BALDUR_USB_DWC3_PA;
constexpr uint64_t kAppleWinPa = BALDUR_USB_DWC3_PA + 0xC000ULL;
constexpr uint64_t kQscratchPa = BALDUR_USB_QSCRATCH_PA;
constexpr uint64_t kGccPa      = BALDUR_GCC_PA;
constexpr uint64_t kTcsrPa     = 0x01FD5000ULL;

/* SM8850P GCC USB30_PRIM & M31 eUSB2 / QMP PHY registers (gcc-kaanapali.c, tcsrcc-kaanapali.c) */
constexpr uint32_t kGccQusb2PhyBcr   = 0x00012000U; /* GCC_QUSB2PHY_PRIM_BCR */
constexpr uint32_t kGccUsb30Bcr      = 0x00039000U; /* GCC_USB30_PRIM_BCR */
constexpr uint32_t kGccUsbGdsc       = 0x00039004U; /* GCC_USB30_PRIM_GDSC */
constexpr uint32_t kGccUsbMasterCbcr = 0x00039018U;
constexpr uint32_t kGccUsbSleepCbcr  = 0x00039028U;
constexpr uint32_t kGccUsbUtmiCbcr   = 0x0003902CU;
constexpr uint32_t kGccUsbMasterRcg  = 0x00039034U;
constexpr uint32_t kGccUsbUtmiRcg    = 0x0003904CU;
constexpr uint32_t kGccUsbPipeCbcr   = 0x00039070U;
constexpr uint32_t kGccUsbPipeClkSrc = 0x00039074U;
constexpr uint32_t kGccUsbCfgNocCbcr = 0x00039090U;
constexpr uint32_t kGccUsbAggreCbcr  = 0x00039094U;
constexpr uint32_t kGccUsb3PhyGdsc   = 0x00050018U; /* GCC_USB3_PHY_GDSC */
constexpr uint32_t kGccGpll0Vote     = 0x00052020U;

/* PMIH0108 eUSB2 Repeater on SPMI Bus 1, SID 7, Base 0xFD00 (pmih0108-kaanapali.dtsi) */
constexpr uint32_t kRepeaterBus      = 1U;
constexpr uint32_t kRepeaterPpid     = 0x7FDU;
constexpr uint8_t  kRepeaterStatus   = 0x08U;
constexpr uint8_t  kRepeaterOkBit    = 0x80U;
constexpr uint8_t  kRepeaterEnCtl1   = 0x46U;
constexpr uint8_t  kRepeaterEnBit    = 0x80U;
constexpr uint8_t  kRepeaterForceEn5 = 0xE8U; /* F_CLK_19P2M_EN = BIT(6) */
constexpr uint8_t  kRepeaterForceVal5= 0xEDU; /* V_CLK_19P2M_EN = BIT(6) */

/* QSCRATCH offsets */
constexpr uint32_t kQsGenCfg    = 0x08U;
constexpr uint32_t kQsHsPhyCtrl = 0x10U;
constexpr uint32_t kQsSsPhyCtrl = 0x30U;

/* FSA4480 registers (on I2C5 @ 0x43 bottom / 0x42 side) */
constexpr uint8_t kFsaRegDevId     = 0x00U;
constexpr uint8_t kFsaRegSwEnable  = 0x04U;
constexpr uint8_t kFsaRegSwSelect  = 0x05U;
constexpr uint8_t kFsaEnableDev    = 0x80U;
constexpr uint8_t kFsaEnableSbu    = 0x60U;
constexpr uint8_t kFsaEnableUsb    = 0x18U;
constexpr uint8_t kFsaSelSbuRev    = 0x60U;
constexpr uint8_t kFsaSelUsb       = 0x18U;

/* PMIC GLINK AltMode protocol constants (owner 32780) */
constexpr uint32_t kAltOwner       = 32780U;
constexpr uint32_t kAltOpSc8180Ind = 0x13U;
constexpr uint32_t kAltOpWriteReq  = 0x15U;
constexpr uint32_t kAltOpNotifyInd = 0x16U;
constexpr uint32_t kAltCmdPanEn    = 0x10U;
constexpr uint32_t kAltCmdPanAck   = 0x11U;

struct RegWin {
	IOMemoryMap      *map = nullptr;
	volatile uint32_t *va = nullptr;
};

RegWin gGcc, gScratch, gGlobals, gCore, gHsPhy, gQmpPhy, gSmmu;
IOBufferMemoryDescriptor *gUsbSmmuTable = nullptr;
uint32_t gUsbSmmuBank = 0U, gUsbSmmuPages = 0U;
IOLock *gPhyMuxLock   = nullptr;
IOLock *gRoleLock     = nullptr;
IOLock *gUsbDpPhyLock = nullptr;
volatile uint32_t gUsbStarted = 0U;
volatile uint8_t  gActivePortMux = 0U; /* 0=bottom, 1=side */
volatile uint32_t gDpModeActive  = 0U;
volatile uint32_t gDpFourLane    = 0U;
volatile uint32_t gDpReverse     = 0U;
bool gHostOnly = false;
bool gHostProbe = false; /* usb=2: one host controller, alternating USB2 connector until attached */
bool gSuperSpeed = false;
bool gRepeaterEnabled = false;
bool gRepeaterInited = false;

enum UsbRole : int { kRoleNone = 0, kRoleDevice = 1, kRoleHost = 2 };
int gRoleWanted  = kRoleNone;
int gRoleApplied = kRoleNone;
int gCoreRole    = kRoleNone;

BaldurUsbNub *gDeviceNub = nullptr;
BaldurUsbNub *gHostNub   = nullptr;
IOService    *gDeviceObj = nullptr;
IOService    *gHostObj   = nullptr;

/* Runtime-adopted AppleUSBXDCI & AppleUSBXHCI vtables */
const OSMetaClass *gXdciMeta = nullptr;
uintptr_t gXdciOrigVt = 0, gXdciSlide = 0;
uint64_t *gXdciCustomVt = nullptr;

const OSMetaClass *gXhciMeta = nullptr;
uintptr_t gXhciOrigVt = 0, gXhciSlide = 0;
uint64_t *gXhciCustomVt = nullptr;

/* PMIC GLINK UCSI + AltMode runtime */
WujiAdspChannel *gPmicCh = nullptr;
QcomUcsi gUcsi = {};

inline void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }

bool mapWin(RegWin &w, uint64_t pa, uint64_t bytes, IOOptionBits cache = kIOMapInhibitCache)
{
	if (w.va) return true;
	IODeviceMemory *d = IODeviceMemory::withRange(pa, bytes);
	w.map = d ? d->map(kIOMapAnywhere | cache) : nullptr;
	if (d) d->release();
	w.va = w.map ? reinterpret_cast<volatile uint32_t *>(w.map->getVirtualAddress()) : nullptr;
	return w.va != nullptr;
}

bool waitBits(volatile uint32_t *reg, uint32_t mask, uint32_t want, unsigned ms)
{
	for (unsigned i = 0; i < ms * 10U; ++i) {
		if ((*reg & mask) == want) return true;
		IODelay(100);
	}
	return (*reg & mask) == want;
}

void setStage(int s)
{
	native_usb_stats[0] = (uint32_t)s;
	if (gHostProbe || s < 0) baldur_boot_log("BALDUR-USB: stage=%d\n", s);
}

/* ---- Runtime Live-Vtable Adoption Helpers ---- */
template <typename Fn>
Fn origSlot(uintptr_t origVt, const uint16_t *divs, unsigned slot)
{
	const volatile uint64_t *entries = reinterpret_cast<const volatile uint64_t *>(origVt);
	uintptr_t mod = ptrauth_blend_discriminator((void *)&entries[slot], divs[slot]);
	void *fn = ptrauth_auth_and_resign((void *)(uintptr_t)entries[slot],
	                                   ptrauth_key_function_pointer, mod,
	                                   ptrauth_key_function_pointer, 0);
	return reinterpret_cast<Fn>(fn);
}

void installSlot(uint64_t *table, const uint16_t *divs, unsigned slot, void *fn)
{
	void *stripped = ptrauth_strip(fn, ptrauth_key_function_pointer);
	uint64_t disc = ptrauth_blend_discriminator(&table[slot], divs[slot]);
	table[slot] = (uint64_t)(uintptr_t)ptrauth_sign_unauthenticated(
	    stripped, ptrauth_key_function_pointer, disc);
}

void hostStage(BaldurUsbNub *nub, const char *stage)
{
	if (!nub) return;
	nub->setProperty("BaldurXHCIStage", stage);
	nub->publishIrqs();
	if (gHostProbe) baldur_boot_log("BALDUR-USB: xhci %s\n", stage);
}

bool resolveClass(const char *clsName, const char *kextId, uint32_t wantSize,
                  uint64_t fixMetaVa, uint64_t fixVtVa, uint32_t slotCount,
                  const OSMetaClass **metaOut, uintptr_t *vtOut, uintptr_t *slideOut,
                  BaldurUsbNub *nub = nullptr)
{
	hostStage(nub, "class-lookup");
	const OSSymbol *sym = OSSymbol::withCString(clsName);
	if (!sym) {
		hostStage(nub, "no-class-symbol");
		return false;
	}
	const OSMetaClass *meta = OSMetaClass::getMetaClassWithName(sym);
	if (nub) nub->setProperty("BaldurXHCILoad", meta ? "prelinked" : "requested");
	if (!meta && kextId) {
		hostStage(nub, "kext-load");
		OSReturn lr = OSKextLoadKextWithIdentifier(kextId);
		native_usb_stats[21] = (uint32_t)lr;
		if (nub) {
			nub->setProperty("BaldurXHCILoad", "returned");
			nub->setProperty("BaldurXHCILoadResult", (uint32_t)lr, 32);
		}
		meta = OSMetaClass::getMetaClassWithName(sym);
		for (unsigned i = 0; nub && !meta && i < 20U; ++i) {
			IOSleep(100U);
			meta = OSMetaClass::getMetaClassWithName(sym);
		}
	}
	sym->release();
	if (nub) {
		nub->setProperty("BaldurXHCIMetaSize", meta ? meta->getClassSize() : 0U, 32);
		nub->setProperty("BaldurXHCIExpectedSize", wantSize, 32);
		nub->setProperty("BaldurXHCISlots", slotCount, 32);
	}
	if (!meta || meta->getClassSize() != wantSize) {
		hostStage(nub, meta ? "class-size-mismatch" : "class-not-loaded");
		return false;
	}
	uintptr_t slide = reinterpret_cast<uintptr_t>(meta) - (uintptr_t)fixMetaVa;
	uintptr_t vt = (uintptr_t)fixVtVa + slide;
	if (!vt || (vt & 7U) != 0U || (slide & 0xfffU)) {
		hostStage(nub, "class-layout-mismatch");
		return false;
	}
	hostStage(nub, "vtable-check");
	const volatile uint64_t *w = reinterpret_cast<const volatile uint64_t *>(vt);
	for (unsigned i = 0; i < slotCount; ++i) {
		uintptr_t addr = (uintptr_t)ptrauth_strip((void *)(uintptr_t)w[i], ptrauth_key_function_pointer);
		if ((addr >> 48) != 0xFFFFU || (addr & 3U) != 0U) {
			if (nub) nub->setProperty("BaldurXHCIBadSlot", i, 32);
			hostStage(nub, "invalid-vtable-slot");
			return false;
		}
	}
	*metaOut = meta;
	*vtOut = vt;
	*slideOut = slide;
	return true;
}

uint64_t *cloneVtable(uintptr_t origVt, const uint16_t *divs, uint32_t count)
{
	uint64_t *tbl = static_cast<uint64_t *>(IOMallocZeroData(sizeof(uint64_t) * count));
	if (!tbl) return nullptr;
	const uint64_t *src = reinterpret_cast<const uint64_t *>(origVt);
	for (uint32_t i = 0; i < count; ++i) {
		void *stripped = ptrauth_strip((void *)(uintptr_t)src[i], ptrauth_key_function_pointer);
		uint64_t disc = ptrauth_blend_discriminator(&tbl[i], divs[i]);
		tbl[i] = (uint64_t)(uintptr_t)ptrauth_sign_unauthenticated(
		    stripped, ptrauth_key_function_pointer, disc);
	}
	return tbl;
}

/* ---- Hardware Bring-Up ---- */
void vbusOverride(bool on)
{
	if (!gScratch.va) return;
	volatile uint32_t *hs = gScratch.va + kQsHsPhyCtrl / 4U;
	volatile uint32_t *ss = gScratch.va + kQsSsPhyCtrl / 4U;
	uint32_t v = *hs;
	if (on) {
		v |= (1U << 11) | (1U << 12) | (1U << 20) | (1U << 28);
		*ss = *ss | (1U << 24);
	} else {
		v &= ~((1U << 11) | (1U << 12) | (1U << 20) | (1U << 28));
		*ss = *ss & ~(1U << 24);
	}
	*hs = v;
	barrier();
	native_usb_stats[10] = *hs;
}

bool setGccRcg(uint32_t cmdOff, uint32_t cfgVal)
{
	if (!gGcc.va) return false;
	volatile uint32_t *c = gGcc.va + cmdOff / 4U;
	if ((c[1] & 0x71FU) == cfgVal) return true;
	c[1] = (c[1] & ~0x71FU) | cfgVal;
	barrier();
	c[0] = c[0] | 1U;
	barrier();
	return waitBits(c, 1U, 0U, 10U);
}

bool enableSm8850Clocks()
{
	uint32_t railMask = 0U;
	(void)baldur_rpmh_vote_usb_rails(&railMask);
	native_usb_stats[9] = railMask;

	if (!mapWin(gGcc, kGccPa, 0x60000ULL)) return false;
	gGcc.va[kGccGpll0Vote / 4U] = gGcc.va[kGccGpll0Vote / 4U] | 1U;
	barrier();

	/* Enable GCC_USB3_PHY_GDSC (0x50018) and GCC_USB30_PRIM_GDSC (0x39004) with RETAIN_FF */
	volatile uint32_t *phyGdsc = gGcc.va + kGccUsb3PhyGdsc / 4U;
	*phyGdsc = (*phyGdsc & ~1U) | (1U << 11);
	barrier();
	(void)waitBits(phyGdsc, 0x80000000U, 0x80000000U, 50U);
	native_usb_stats[6] = *phyGdsc;

	volatile uint32_t *gdsc = gGcc.va + kGccUsbGdsc / 4U;
	*gdsc = (*gdsc & ~1U) | (1U << 11); /* clear SW_COLLAPSE, set RETAIN_FF */
	barrier();
	(void)waitBits(gdsc, 0x80000000U, 0x80000000U, 50U);
	native_usb_stats[5] = *gdsc;

	/* Ensure Master RCG (200 MHz = GPLL0 src 2 / hid 5 on Kaanapali if unset) & Mock UTMI (19.2 MHz XO) */
	(void)setGccRcg(kGccUsbUtmiRcg, 0U);

	static const uint32_t kCbcrs[] = {
		kGccUsbMasterCbcr, kGccUsbSleepCbcr, kGccUsbUtmiCbcr,
		kGccUsbCfgNocCbcr, kGccUsbAggreCbcr,
	};
	for (unsigned i = 0; i < sizeof(kCbcrs) / sizeof(kCbcrs[0]); ++i) {
		volatile uint32_t *r = gGcc.va + kCbcrs[i] / 4U;
		*r = *r | 1U;
		barrier();
		(void)waitBits(r, 0x80000000U, 0U, 20U);
	}
	/* tcsrcc-kaanapali.c: TCSR base 0x01FC0000 + 0x1504C (USB3_CLKREF) / 0x1505C (USB2_CLKREF) */
	RegWin tcsr = {};
	if (mapWin(tcsr, kTcsrPa, 0x1000ULL)) {
		tcsr.va[0x4CU / 4U] = tcsr.va[0x4CU / 4U] | 1U;
		tcsr.va[0x5CU / 4U] = tcsr.va[0x5CU / 4U] | 1U;
		barrier();
		tcsr.map->release();
	}
	return true;
}

/* Optional PMIH0108 programming. Force the 19.2 MHz clock in host mode only. */
bool configureEusb2Repeater(bool init, bool host)
{
	int rc = 0;
	if (init) {
		rc = baldur_spmi_write8(kRepeaterBus, kRepeaterPpid, kRepeaterEnCtl1, kRepeaterEnBit);
		/* pm8550b_init_tbl (compatible = "qcom,pm8550b-eusb2-repeater" in pmih0108-kaanapali.dtsi) */
		if (rc == 0) rc = baldur_spmi_write8(kRepeaterBus, kRepeaterPpid, 0x51U, 0x08U);
		if (rc == 0) rc = baldur_spmi_write8(kRepeaterBus, kRepeaterPpid, 0x54U, 0x03U);
		if (rc == 0) rc = baldur_spmi_write8(kRepeaterBus, kRepeaterPpid, 0x57U, 0x05U);
	}
	const uint8_t force = host ? (1U << 6) : 0U;
	if (rc == 0) rc = baldur_spmi_write8(kRepeaterBus, kRepeaterPpid, kRepeaterForceEn5, force);
	if (rc == 0) rc = baldur_spmi_write8(kRepeaterBus, kRepeaterPpid, kRepeaterForceVal5, force);
	uint8_t st = 0U;
	for (unsigned i = 0; rc == 0 && i < 50U; ++i) {
		IODelay(100);
		rc = baldur_spmi_read8(kRepeaterBus, kRepeaterPpid, kRepeaterStatus, &st);
		if (st & kRepeaterOkBit) break;
	}
	if (rc == 0 && !(st & kRepeaterOkBit)) rc = -ETIMEDOUT;
	native_usb_stats[8] = (uint32_t)st | ((uint32_t)host << 8) | ((uint32_t)(rc == 0) << 16);
	baldur_boot_log("BALDUR-USB: PMIH0108 eUSB2 repeater init=%d host=%d status=0x%02x rc=%d\n",
	                init ? 1 : 0, host ? 1 : 0, (unsigned)st, rc);
	return rc == 0;
}

/* Pulse GCC_QUSB2PHY_PRIM_BCR (0x12000) and program M31 eUSB2 PHY (0x088E3000) per phy-qcom-m31-eusb2.c */
void resetAndInitM31Eusb2Phy()
{
	if (!gGcc.va) return;
	if (!gHsPhy.va && !mapWin(gHsPhy, BALDUR_USB_HSPHY_PA, 0x1000ULL)) return;

	baldur_usb_phy_lock();
	baldur_usb_phy_transition_begin();
	volatile uint32_t *bcr = gGcc.va + kGccQusb2PhyBcr / 4U;
	*bcr = *bcr | 1U;
	barrier();
	IODelay(50);
	*bcr = *bcr & ~1U;
	barrier();
	IODelay(50);

	auto rmw = [&](uint32_t off, uint32_t mask, uint32_t val) {
		volatile uint32_t *r = gHsPhy.va + off / 4U;
		*r = (*r & ~mask) | val;
		barrier();
	};
	/* 1. m31_eusb2_setup_tbl */
	rmw(0x094U, 1U << 1, 1U << 1); /* CFG0: UTMI_PHY_CMN_CTRL_OVERRIDE_EN = 1 */
	rmw(0x050U, 1U << 1, 1U << 1); /* UTMI_CTRL5: POR = 1 */
	rmw(0x054U, 1U << 0, 1U << 0); /* HS_PHY_CTRL_COMMON0: PHY_ENABLE = 1 */
	rmw(0x154U, 1U << 0, 0U);      /* CFG1: PLL_EN = 0 */
	rmw(0x0B8U, 1U << 0, 1U << 0); /* FSEL_SEL = 1 */
	/* 2. FSEL = 6 (38.4 MHz bi_tcxo_div2) */
	rmw(0x054U, 7U << 4, 6U << 4);
	/* 3. m31_eusb_phy_override_tbl */
	rmw(0x16CU, 3U << 2, 0U);      /* XCFGI_39_32: HSTX_PE = 0 */
	rmw(0x17CU, 0xFU,    7U);      /* XCFGI_71_64: HSTX_SWING = 7 */
	rmw(0x168U, 7U,      0U);      /* XCFGI_31_24: HSTX_SLEW = 0 */
	rmw(0x15CU, 3U,      0U);      /* XCFGI_7_0:   PLL_LOCK_TIME = 0 */
	/* 4. m31_eusb_phy_reset_tbl */
	rmw(0x064U, 1U << 3, 1U << 3); /* HS_PHY_CTRL2: USB2_SUSPEND_N_SEL = 1 */
	rmw(0x064U, 1U << 2, 1U << 2); /* HS_PHY_CTRL2: USB2_SUSPEND_N = 1 */
	rmw(0x03CU, 1U << 0, 1U << 0); /* UTMI_CTRL0: SLEEPM = 1 */
	rmw(0x054U, 1U << 1, 1U << 1); /* COMMON0: SIDDQ_SEL = 1 */
	rmw(0x054U, 1U << 2, 0U);      /* COMMON0: SIDDQ = 0 */
	rmw(0x050U, 1U << 1, 0U);      /* UTMI_CTRL5: POR = 0 */
	rmw(0x064U, 1U << 3, 0U);      /* HS_PHY_CTRL2: USB2_SUSPEND_N_SEL = 0 */
	rmw(0x094U, 1U << 1, 0U);      /* CFG0: UTMI_PHY_CMN_CTRL_OVERRIDE_EN = 0 */
	baldur_usb_phy_transition_end();
	baldur_usb_phy_unlock();
	IOSleep(2);
}

/* AppleUSBXHCI performs zero cache maintenance on TRB/Event rings. On SM8850 qsmmu-v500:
 *   1) S2CR TYPE=BYPASS (1<<16) reads back as FAULT in hardware!
 *   2) Cache coherency requires a Stage-1 Context Bank with MAIR0=0xFF (Normal WB Inner-Shareable)
 *      identity-mapping DRAM (2..64 GiB in 1 GiB blocks), matching QcomDwc3::smmuIdentity(). */
bool setupUsbSmmuIdentity()
{
	if (!mapWin(gSmmu, BALDUR_APPS_SMMU_PA, 0x100000ULL)) return false;
	if (baldur_apps_smmu_lock() != 0) return false;

	const uint32_t idr0 = gSmmu.va[0x20U / 4U];
	const uint32_t idr1 = gSmmu.va[0x24U / 4U];
	const uint32_t idr2 = gSmmu.va[0x28U / 4U];
	const uint32_t oas  = (idr2 >> 4) & 7U;
	uint32_t groups = idr0 & 0xFFU;
	if (groups > 128U) groups = 128U;
	const uint32_t banks = idr1 & 0xFFU;
	const uint32_t pages = 1U << (((idr1 >> 28) & 7U) + 1U);
	if ((idr1 >> 31) || !groups || banks < 2U || banks > 128U || pages > 128U ||
	    (pages + banks) * 4096U > 0x100000U) {
		baldur_apps_smmu_unlock();
		return false;
	}

	uint64_t used[2] = {};
	uint32_t slot = 0xFFFFFFFFU;
	uint32_t existingBank = 0xFFFFFFFFU;
	for (uint32_t i = 0; i < groups; ++i) {
		const uint32_t smr = gSmmu.va[(0x800U + 4U * i) / 4U];
		if (!(smr & 0x80000000U)) {
			if (slot == 0xFFFFFFFFU) slot = i;
			continue;
		}
		const uint32_t s2cr = gSmmu.va[(0xC00U + 4U * i) / 4U];
		const uint32_t mask = (smr >> 16) & 0x7FFFU;
		if (((smr ^ BALDUR_USB_SMMU_SID) & 0xFFFFU & ~mask) == 0U) {
			slot = i;
			if (((s2cr >> 16) & 3U) == 0U) existingBank = s2cr & 0x7FU;
			continue;
		}
		if (((s2cr >> 16) & 3U) == 0U) {
			const uint32_t b = s2cr & 0x7FU;
			used[b / 64U] |= (1ULL << (b % 64U));
		}
	}
	if (slot == 0xFFFFFFFFU) {
		baldur_apps_smmu_unlock();
		return false;
	}

	uint32_t bank = 0xFFFFFFFFU;
	if (existingBank < banks - 1U && ((used[existingBank / 64U] >> (existingBank % 64U)) & 1ULL) == 0ULL) {
		bank = existingBank;
	} else {
		for (uint32_t b = banks - 1U; b-- > 0U;) {
			if ((used[b / 64U] >> (b % 64U)) & 1ULL) continue;
			if (gSmmu.va[(pages + b) * 1024U] & 1U) continue;
			bank = b;
			break;
		}
	}
	if (bank == 0xFFFFFFFFU) {
		baldur_apps_smmu_unlock();
		return false;
	}

	if (!gUsbSmmuTable) {
		gUsbSmmuTable = IOBufferMemoryDescriptor::withOptions(
		    static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
		    4096U, 4096U);
		if (!gUsbSmmuTable || gUsbSmmuTable->prepare() != kIOReturnSuccess) {
			baldur_apps_smmu_unlock();
			return false;
		}
		uint64_t *tbl = static_cast<uint64_t *>(gUsbSmmuTable->getBytesNoCopy());
		bzero(tbl, 4096U);
		/* T0SZ=28 (64 GiB L1 walk): 1 GiB blocks for DRAM >= 2 GiB, AF | ISH | AP_RW | AttrIdx0(WB) | Block */
		for (uint64_t i = 2ULL; i < 64ULL; ++i) {
			tbl[i] = (i << 30) | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 1ULL;
		}
		for (uintptr_t a = reinterpret_cast<uintptr_t>(tbl); a < reinterpret_cast<uintptr_t>(tbl) + 4096U; a += 64U) {
			__asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
		}
		barrier();
	}

	const uint64_t tablePa = gUsbSmmuTable->getPhysicalSegment(0, nullptr, 0);
	volatile uint32_t *cb = gSmmu.va + (pages + bank) * 1024U;
	cb[0x00U / 4U] = 0U; /* Disable SCTLR.M before updating context bank */
	barrier();
	gSmmu.va[(0x1800U + 4U * bank) / 4U] = 1U;                               /* CBA2R: AArch64 */
	gSmmu.va[(0x1000U + 4U * bank) / 4U] = (1U << 16) | (0xFU << 12) | (3U << 8); /* CBAR: S1 + S2 bypass WB */
	cb[0x10U / 4U] = oas | (7U << 15);                                       /* TCR2 */
	cb[0x30U / 4U] = 28U | (1U << 8) | (1U << 10) | (3U << 12) | (1U << 23); /* TCR: 4K, ISH WB walks */
	cb[0x20U / 4U] = static_cast<uint32_t>(tablePa);                         /* TTBR0_LO */
	cb[0x24U / 4U] = static_cast<uint32_t>(tablePa >> 32);                   /* TTBR0_HI */
	cb[0x28U / 4U] = 0U;
	cb[0x2CU / 4U] = 0U;
	cb[0x38U / 4U] = 0xFFU;                                                  /* MAIR0: Attr0 = Normal WB-RWA */
	cb[0x3CU / 4U] = 0U;
	barrier();
	cb[0x610U / 4U] = 0U;                                                    /* TLBIASID */
	cb[0x7F0U / 4U] = 0U;                                                    /* TLBSYNC */
	barrier();
	for (unsigned i = 0; i < 1000U && (cb[0x7F4U / 4U] & 1U); ++i) IODelay(10);
	cb[0x58U / 4U] = cb[0x58U / 4U];                                         /* Clear FSR */
	cb[0x00U / 4U] = 1U | (1U << 1) | (1U << 2) | (1U << 5) | (1U << 12);    /* SCTLR: M|TRE|AFE|CFRE|ASIDPNE */
	barrier();
	gSmmu.va[(0xC00U + 4U * slot) / 4U] = bank;                              /* S2CR: TYPE=TRANSLATE to bank */
	barrier();
	gSmmu.va[(0x800U + 4U * slot) / 4U] = 0x80000000U | BALDUR_USB_SMMU_SID; /* SMR: VALID | SID 0x40 */
	barrier();

	gUsbSmmuBank  = bank;
	gUsbSmmuPages = pages;
	native_usb_stats[7] = slot | (bank << 16);
	const bool ok = ((cb[0x00U / 4U] & 1U) != 0U) &&
	                ((gSmmu.va[(0xC00U + 4U * slot) / 4U] & 0xFFU) == bank) &&
	                (gSmmu.va[(0x800U + 4U * slot) / 4U] == (0x80000000U | BALDUR_USB_SMMU_SID));
	baldur_apps_smmu_unlock();
	return ok;
}

/* ---- Runtime-Adopted AppleUSBXDCI (Device Mode) Overrides ---- */
inline uint32_t xdciRd(void *self, uint32_t off)
{
	volatile uint32_t *base = *reinterpret_cast<volatile uint32_t **>(static_cast<uint8_t *>(self) + 0x450U);
	return base ? base[off / 4U] : 0U;
}
inline void xdciWr(void *self, uint32_t off, uint32_t val)
{
	volatile uint32_t *base = *reinterpret_cast<volatile uint32_t **>(static_cast<uint8_t *>(self) + 0x450U);
	if (base) { base[off / 4U] = val; barrier(); }
}

bool xdciStart(IOService *self, IOService *provider)
{
	uint8_t *raw = reinterpret_cast<uint8_t *>(self);
	IOMemoryMap *m = provider->mapDeviceMemoryWithIndex(0, kIOMapInhibitCache);
	if (!m) return false;
	*reinterpret_cast<IOMemoryMap **>(raw + 0x448U) = m;
	*reinterpret_cast<uint64_t *>(raw + 0x450U) = m->getVirtualAddress();
	typedef bool (*StartFn)(IOService *, IOService *);
	return origSlot<StartFn>(gXdciOrigVt, baldur_xdci_slot_diversity, 190U)(self, provider);
}

bool xdciKeepConfigs(void *) { return false; }
bool xdciTransportActive(void *) { return true; }

IOReturn xdciPowerOn(void *self)
{
	native_usb_stats[12] = native_usb_stats[12] + 1U;
	vbusOverride(true);
	native_usb_stats[15] = xdciRd(self, 0x70CU);
	return kIOReturnSuccess;
}

IOReturn xdciPowerOff(void *)
{
	native_usb_stats[13] = native_usb_stats[13] + 1U;
	vbusOverride(false);
	return kIOReturnSuccess;
}

void xdciParameters(void *self)
{
	uint32_t *f = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(self) + 0x2628U);
	f[0] = 1U; f[1] = 0U; f[2] = 4U; f[3] = 4U;
}

IOReturn xdciControllerReset(void *self)
{
	typedef IOReturn (*RstFn)(void *);
	IOReturn r = origSlot<RstFn>(gXdciOrigVt, baldur_xdci_slot_diversity, 379U)(self);
	native_usb_stats[14] = (uint32_t)r;
	if (r != kIOReturnSuccess) return r;
	uint32_t *f = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(self) + 0x2628U);
	uint32_t gctl = xdciRd(self, 0x110U);
	f[1] = gctl >> 19;
	xdciWr(self, 0x110U, (gctl & ~(3U << 12)) | (2U << 12) | 1U);
	uint32_t hw0 = xdciRd(self, 0x140U);
	uint32_t hw6 = xdciRd(self, 0x158U);
	uint32_t hw7 = xdciRd(self, 0x15CU);
	uint32_t mdw = ((hw0 >> 8) & 0xFFU) | (((hw6 >> 8) & 3U) << 8);
	uint32_t ram2 = hw7 >> 16;
	uint32_t nump = (ram2 * mdw / 8U > 40U) ? ((ram2 * mdw / 8U - 40U) / 1024U) : 1U;
	f[2] = (nump > 16U) ? 16U : (nump ? nump : 1U);
	xdciWr(self, 0x200U, xdciRd(self, 0x200U) & ~((1U << 6) | (1U << 8)));
	xdciWr(self, 0x2C0U, xdciRd(self, 0x2C0U) & ~(1U << 17));
	xdciWr(self, 0x700U, xdciRd(self, 0x700U) & ~7U); /* HS/SS per PHY */
	return r;
}

uint32_t xdciPeriodicUsage(void *self)
{
	return *reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(self) + 0x58CU) != 0U;
}
void xdciPeriodicSet(void *, uint32_t) {}

IOService *allocAdoptedXdci()
{
	if (!gXdciMeta) {
		if (!resolveClass("AppleUSBXDCI", "com.apple.driver.AppleUSBXDCI",
		                  BALDUR_XDCI_INSTANCE_SIZE, BALDUR_XDCI_METACLASS_VA,
		                  BALDUR_XDCI_VTABLE_VA, BALDUR_XDCI_SLOT_COUNT,
		                  &gXdciMeta, &gXdciOrigVt, &gXdciSlide)) {
			return nullptr;
		}
		gXdciCustomVt = cloneVtable(gXdciOrigVt, baldur_xdci_slot_diversity, BALDUR_XDCI_SLOT_COUNT);
		if (!gXdciCustomVt) return nullptr;
		installSlot(gXdciCustomVt, baldur_xdci_slot_diversity, 190U, (void *)&xdciStart);
		installSlot(gXdciCustomVt, baldur_xdci_slot_diversity, 283U, (void *)&xdciKeepConfigs);
		installSlot(gXdciCustomVt, baldur_xdci_slot_diversity, 371U, (void *)&xdciTransportActive);
		installSlot(gXdciCustomVt, baldur_xdci_slot_diversity, 372U, (void *)&xdciPowerOn);
		installSlot(gXdciCustomVt, baldur_xdci_slot_diversity, 373U, (void *)&xdciPowerOff);
		installSlot(gXdciCustomVt, baldur_xdci_slot_diversity, 374U, (void *)&xdciParameters);
		installSlot(gXdciCustomVt, baldur_xdci_slot_diversity, 379U, (void *)&xdciControllerReset);
		installSlot(gXdciCustomVt, baldur_xdci_slot_diversity, 381U, (void *)&xdciPeriodicUsage);
		installSlot(gXdciCustomVt, baldur_xdci_slot_diversity, 382U, (void *)&xdciPeriodicSet);
	}
	void *mem = IOMallocZeroData(BALDUR_XDCI_INSTANCE_SIZE);
	if (!mem) return nullptr;
	typedef void (*C2Fn)(void *, const OSMetaClass *);
	uintptr_t c2Addr = (uintptr_t)BALDUR_XDCI_C2_VA + gXdciSlide;
	C2Fn c2 = reinterpret_cast<C2Fn>(ptrauth_sign_unauthenticated(
	    (void *)c2Addr, ptrauth_key_function_pointer, 0));
	c2(mem, gXdciMeta);
	uint64_t vdisc = ptrauth_blend_discriminator(mem, 0xCDA1U);
	*reinterpret_cast<uintptr_t *>(mem) = (uintptr_t)ptrauth_sign_unauthenticated(
	    gXdciCustomVt, ptrauth_key_cxx_vtable_pointer, vdisc);
	return reinterpret_cast<IOService *>(mem);
}

/* ---- Runtime-Adopted AppleUSBXHCI (Host Mode) Overrides ---- */
uint32_t xhciDesiredPower(void *) { return 3U; }

uint64_t xhciRead64(void *, void *base, uint32_t off)
{
	volatile uint32_t *at = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + off);
	uint64_t lo = at[0];
	return lo | ((uint64_t)at[1] << 32);
}

void xhciWrite32(void *, void *base, uint32_t off, uint32_t val)
{
	volatile uint32_t *at = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + off);
	const uint32_t rel = (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(base)) + off) & 0x3FFFU;
	uint32_t finalVal = val;
	if (rel == 0x420U || rel == 0x430U) {
		const uint32_t oldVal = *at;
		const bool activeConn = (oldVal & 3U) == 3U;
		const bool reqU3 = ((val & (1U << 9)) != 0U) && ((val & (1U << 16)) != 0U) && (((val >> 5) & 0xFU) == 3U);
		if (activeConn && reqU3) {
			finalVal = val & ~(1U << 16); /* U3 suspend guard on active root ports */
		}
	}
	*at = finalVal;
	barrier();
}

void xhciWrite64(void *, void *base, uint32_t off, uint64_t val)
{
	volatile uint32_t *at = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + off);
	at[1] = static_cast<uint32_t>(val >> 32);
	barrier();
	at[0] = static_cast<uint32_t>(val);
	barrier();
}

IOService *allocAdoptedXhci(BaldurUsbNub *nub)
{
	static_assert(BALDUR_XHCI_SLOT_COUNT > 421U, "AppleUSBXHCI register accessors");
	if (!gXhciCustomVt) {
		if (!resolveClass("AppleUSBXHCI", "com.apple.driver.usb.AppleUSBXHCI",
		                  BALDUR_XHCI_INSTANCE_SIZE, BALDUR_XHCI_METACLASS_VA,
		                  BALDUR_XHCI_VTABLE_VA, BALDUR_XHCI_SLOT_COUNT,
		                  &gXhciMeta, &gXhciOrigVt, &gXhciSlide, nub)) {
			return nullptr;
		}
		hostStage(nub, "clone-vtable");
		gXhciCustomVt = cloneVtable(gXhciOrigVt, baldur_xhci_slot_diversity, BALDUR_XHCI_SLOT_COUNT);
		if (!gXhciCustomVt) {
			hostStage(nub, "no-vtable-memory");
			return nullptr;
		}
		installSlot(gXhciCustomVt, baldur_xhci_slot_diversity, 292U, (void *)&xhciDesiredPower);
		/* Leave the driver's native read32 intact. In particular, never
		 * replace MaxIntrs with the number of physical interrupt lines. */
		installSlot(gXhciCustomVt, baldur_xhci_slot_diversity, 419U, (void *)&xhciRead64);
		installSlot(gXhciCustomVt, baldur_xhci_slot_diversity, 420U, (void *)&xhciWrite32);
		installSlot(gXhciCustomVt, baldur_xhci_slot_diversity, 421U, (void *)&xhciWrite64);
	} else {
		nub->setProperty("BaldurXHCILoad", "cached");
	}
	hostStage(nub, "allocate-instance");
	void *mem = IOMallocZeroData(BALDUR_XHCI_INSTANCE_SIZE);
	if (!mem) {
		hostStage(nub, "no-instance-memory");
		return nullptr;
	}
	hostStage(nub, "construct");
	typedef void (*C2Fn)(void *, const OSMetaClass *);
	uintptr_t c2Addr = (uintptr_t)BALDUR_XHCI_C2_VA + gXhciSlide;
	C2Fn c2 = reinterpret_cast<C2Fn>(ptrauth_sign_unauthenticated(
	    (void *)c2Addr, ptrauth_key_function_pointer, 0));
	c2(mem, gXhciMeta);
	uint64_t vdisc = ptrauth_blend_discriminator(mem, 0xCDA1U);
	*reinterpret_cast<uintptr_t *>(mem) = (uintptr_t)ptrauth_sign_unauthenticated(
	    gXhciCustomVt, ptrauth_key_cxx_vtable_pointer, vdisc);
	hostStage(nub, "constructed");
	return reinterpret_cast<IOService *>(mem);
}

void attachNubPower(BaldurUsbNub *nub)
{
	static IOPMPowerState kStates[2] = {
		{ 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
		{ 1, kIOPMDeviceUsable, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	};
	IOService *plat = IOService::getPlatform();
	if (!nub || !plat) return;
	nub->PMinit();
	plat->joinPMtree(nub);
	if (nub->registerPowerDriver(nub, kStates, 2) == kIOReturnSuccess) {
		nub->makeUsable();
		nub->changePowerStateTo(1);
		nub->changePowerStateToPriv(1);
	}
}

static constexpr const char *kBaldurPmForcedKey = "baldur-usb-pm-forced";

struct UsbTree {
	unsigned ports, hubs, devices, interfaces, hid;
};

static constexpr unsigned kHostIdle = ~0U;

// GPIO30 selects a single upstream USB2 path. A DP sink can advertise UFP
// without enumerating anything (R46: 0x406b0000, PORTSC 0x0e0002a0).
// Try a new UCSI hint once, then allow the ordinary 2.5 s scan on both
// connectors. CCS alone can stay set after removing a dock (0x0e0006e1).
static unsigned hostConnector(unsigned current, unsigned requested, const UsbTree &tree,
                              uint32_t port1, uint32_t port2, bool fixed, unsigned &lastHint)
{
	// Also protect the interval between port reset and IOService publication.
	const auto busy = [](uint32_t p) { return (p & 1U) && (p & 0x12U); }; // CCS && (PED || PR)
	if (requested == kHostIdle || tree.devices || tree.hubs || tree.interfaces ||
	    tree.hid || busy(port1) || busy(port2)) {
		lastHint = 0U; // reconsider the remaining partner on detach
		return current;
	}
	if (!fixed && requested == lastHint) return 0U;
	lastHint = requested;
	return requested;
}

extern "C" bool baldur_system_is_sleeping(void) __attribute__((weak_import));

void walkHostTreePower(IOService *parent, unsigned depth, UsbTree *tree = nullptr)
{
	if (!parent || depth > 14U) return;
	if (baldur_system_is_sleeping && baldur_system_is_sleeping()) return;
	OSIterator *it = parent->getChildIterator(gIOServicePlane);
	if (!it) return;
	while (OSObject *o = it->getNextObject()) {
		IOService *svc = OSDynamicCast(IOService, o);
		if (!svc || svc->isInactive() || svc->metaCast("IOUserClient")) continue;
		if (tree) {
			if (svc->metaCast("AppleUSBHostPort")) ++tree->ports;
			if (svc->metaCast("AppleUSBHub") || svc->metaCast("AppleUSBHostHub")) ++tree->hubs;
			if (svc->metaCast("IOUSBHostDevice")) ++tree->devices;
			if (svc->metaCast("IOUSBHostInterface")) ++tree->interfaces;
			// DriverKit USB HID is an AppleUserHIDDevice on macOS 27.
			if (svc->metaCast("IOUSBHostHIDDevice") || svc->metaCast("AppleUserHIDDevice")) ++tree->hid;
		}
		if (svc->getProperty("IOPowerManagement") != nullptr) {
			const bool isPort = (svc->metaCast("AppleUSBHostPort") != nullptr);
			const bool isDev  = (svc->metaCast("IOUSBHostDevice") != nullptr);
			unsigned long target = isPort ? 3UL :
			                       isDev  ? 2UL :
			                       svc->maxCapabilityForDomainState(kIOPMPowerOn);
			const bool first = (svc->getProperty(kBaldurPmForcedKey) == nullptr);
			if (target > 0UL && (first || svc->getPowerState() < target)) {
				svc->makeUsable();
				(void)svc->changePowerStateTo(target);
				(void)svc->changePowerStateToPriv(target);
				if (first) {
					if (svc->getPowerState() < target) {
						(void)svc->powerStateWillChangeTo(kIOPMPowerOn, target, svc);
						(void)svc->setPowerState(target, isDev ? parent : svc);
						(void)svc->powerStateDidChangeTo(kIOPMPowerOn, target, svc);
					}
					svc->setProperty(kBaldurPmForcedKey, kOSBooleanTrue);
				}
			}
		}
		walkHostTreePower(svc, depth + 1U, tree);
	}
	it->release();
}

bool waitXhciCnrClear()
{
	if (!gCore.va) return false;
	const uint32_t capLen = gCore.va[0] & 0xFFU;
	if (capLen < 0x20U || (capLen & 3U)) return false;
	const volatile uint32_t *op = gCore.va + capLen / 4U;
	for (unsigned t = 0; t < 200U; ++t) {
		if ((op[1] & (1U << 11)) == 0U) return true;
		IOSleep(5);
	}
	return false;
}

bool applyCoreRole(int role)
{
	if (!gGlobals.va) return false;
	if (role == gCoreRole) return true;
	const bool toHost = (role == kRoleHost);
	const bool dp4Lane = (__atomic_load_n(&gDpModeActive, __ATOMIC_ACQUIRE) != 0U) &&
	                     (__atomic_load_n(&gDpFourLane, __ATOMIC_ACQUIRE) != 0U);
	BaldurUsbNub::route(nullptr);

	/* Cleanly disarm any early CDC gadget state before switching DWC3 role */
	gGlobals.va[0x704U / 4U] &= ~(1U << 31); /* DCTL.RUN_STOP = 0 */
	gGlobals.va[0x708U / 4U] = 0U;           /* DEVTEN = 0 */
	gGlobals.va[0x408U / 4U] = 0x80000000U;  /* GEVNTSIZ0.INTMASK = 1 */
	const uint32_t evCnt = gGlobals.va[0x40CU / 4U];
	if (evCnt) gGlobals.va[0x40CU / 4U] = evCnt;
	barrier();

	if (toHost) vbusOverride(false);
	baldur_boot_log("BALDUR-USB: role=%s PMIH0108 SPMI=%d\n",
	                toHost ? "host" : "device", gRepeaterEnabled ? 1 : 0);
	if (gRepeaterEnabled) {
		gRepeaterInited = configureEusb2Repeater(!gRepeaterInited, toHost);
		/* Do not retry a failed SPMI transaction on subsequent role changes. */
		if (!gRepeaterInited) gRepeaterEnabled = false;
	}
	if (gHostProbe) setStage(10);
	resetAndInitM31Eusb2Phy();
	if (gHostProbe) setStage(11);
	if (toHost) baldur_dwc3_set_utmi_pipe(!(gSuperSpeed && !dp4Lane));

	/* DWC3 core + PHY soft-reset (matches QcomDwc3::setCoreRole) */
	baldur_usb_phy_transition_begin();
	volatile uint32_t *gctl = gGlobals.va + 0x110U / 4U;
	*gctl = *gctl | (1U << 11);
	gGlobals.va[0x200U / 4U] = gGlobals.va[0x200U / 4U] | (1U << 31);
	if (gSuperSpeed && !dp4Lane) gGlobals.va[0x2C0U / 4U] = gGlobals.va[0x2C0U / 4U] | (1U << 31);
	barrier();
	IOSleep(50);
	gGlobals.va[0x200U / 4U] = gGlobals.va[0x200U / 4U] & ~(1U << 31);
	if (gSuperSpeed && !dp4Lane) gGlobals.va[0x2C0U / 4U] = gGlobals.va[0x2C0U / 4U] & ~(1U << 31);
	barrier();
	IOSleep(50);
	*gctl = *gctl & ~(1U << 11);
	barrier();
	baldur_usb_phy_transition_end();

	/* snps,dis_u2_susphy_quirk, snps,dis_enblslpm_quirk, clear SUSPENDENABLE & UX_EXIT_PX */
	gGlobals.va[0x200U / 4U] &= ~((1U << 6) | (1U << 8));
	gGlobals.va[0x2C0U / 4U] &= ~((1U << 17) | (1U << 27));
	if (toHost) {
		*gctl |= 1U; /* GCTL.DSBLCLKGTNG */
		uint32_t g1 = gGlobals.va[0x11CU / 4U];
		g1 |= (1U << 8) | (1U << 16) | (1U << 17); /* L1_SUSPEND_THRLD, PARKMODE_DISABLE_HS/SS */
		const uint32_t ver = gGlobals.va[0x1A0U / 4U];
		if ((gGlobals.va[0x120U / 4U] >> 16) == 0x3331U && ver >= 0x3137302AU && ver != 0xFFFFFFFFU) {
			g1 = (g1 & ~(7U << 21)) | (1U << 21);  /* EL_23 inter-packet gap */
		}
		gGlobals.va[0x11CU / 4U] = g1;
		gGlobals.va[0x12CU / 4U] |= (1U << 17);    /* GUCTL.SPRSCTRLTRANSEN */
		gGlobals.va[0x1024U / 4U] |= (1U << 10);   /* DWC3_LLUCTL.FORCE_GEN1 */
	} else {
		gGlobals.va[0x1024U / 4U] &= ~(1U << 10);
	}
	*gctl = (*gctl & ~(3U << 12)) | ((toHost ? 1U : 2U) << 12);
	barrier();
	if (toHost) {
		IOSleep(20);
		const bool ready = waitXhciCnrClear();
		if (gHostProbe) {
			baldur_boot_log("BALDUR-USB: xhci ready=%u cap=%08x hcs1=%08x gctl=%08x phy=%08x\n",
			                ready ? 1U : 0U, gCore.va[0], gCore.va[1], *gctl, gGlobals.va[0x200U / 4U]);
			if (!ready || !gCore.va[1] || gCore.va[1] == 0xFFFFFFFFU || !(gCore.va[1] >> 24)) {
				setStage(-12);
				return false;
			}
		}
	}
	gCoreRole = role;
	return true;
}

void leaveRole(int role)
{
	if (role == kRoleDevice && gDeviceObj) {
		(void)gDeviceObj->changePowerStateTo(0);
		IOSleep(50);
	} else if (role == kRoleHost && gHostNub) {
		BaldurUsbNub::route(nullptr);
		gHostNub->terminate(kIOServiceSynchronous);
		gHostNub->PMstop();
		gHostNub->release();
		gHostNub = nullptr;
		gHostObj = nullptr;
	}
}

void startAppleHost(BaldurUsbNub *nub)
{
	const uint32_t cap = gCore.va[0], hcs1 = gCore.va[1];
	const uint32_t maxIntrs = (hcs1 >> 8) & 0x7ffU;
	nub->setProperty("BaldurXHCIBuild", "26C5035r");
	nub->setProperty("BaldurXHCILoad", "not-run");
	nub->setProperty("BaldurXHCIAlloc", "not-run");
	nub->setProperty("BaldurXHCIInit", "not-run");
	nub->setProperty("BaldurXHCIAttach", "not-run");
	nub->setProperty("BaldurXHCIStart", "not-run");
	nub->setProperty("BaldurHCIVersion", cap >> 16, 32);
	nub->setProperty("BaldurHCSPARAMS1", hcs1, 32);
	nub->setProperty("BaldurMaxIntrs", maxIntrs, 32);
	nub->setProperty("BaldurDWC3", native_usb_stats[1], 32);
	nub->setProperty("BaldurSMMU", native_usb_stats[7], 32);
	nub->setProperty("BaldurRails", native_usb_stats[9], 32);
	nub->setProperty("BaldurINTID", 32U + BALDUR_USB_SPI, 32);
	auto *mem = nub->getDeviceMemoryWithIndex(0);
	nub->setProperty("BaldurXHCIMemoryBytes", mem ? mem->getLength() : 0ULL, 64);
	if (!mem || mem->getLength() < 0x8000ULL) {
		hostStage(nub, "no-register-window");
		return;
	}
	const uint32_t len = cap & 0xffU;
	if (len < 0x20U || (len & 3U)) {
		hostStage(nub, "invalid-caplength");
		return;
	}
	const volatile uint32_t *op = gCore.va + len / 4U;
	nub->setProperty("BaldurHCIPages", op[2], 32);
	if (maxIntrs < 3U) {
		hostStage(nub, "insufficient-interrupters");
		return;
	}
	if (!nub->bindRuntime(gCore.va)) {
		hostStage(nub, "invalid-rtsoff");
		return;
	}
	BaldurUsbNub::route(nub, true);
	hostStage(nub, "interrupt-route");
	if (native_usb_stats[51]) {
		hostStage(nub, "interrupt-route-failed");
		return;
	}
	nub->setProperty("BaldurXHCIAlloc", "pending");
	IOService *host = allocAdoptedXhci(nub);
	nub->setProperty("BaldurXHCIAlloc", host ? 1U : 0U, 32);
	if (!host) return; /* Preserve exact resolver/allocation failure. */
	nub->setProperty("BaldurXHCIInit", "pending");
	hostStage(nub, "init");
	const bool initialized = host->init();
	nub->setProperty("BaldurXHCIInit", (unsigned)initialized, 32);
	if (!initialized) {
		hostStage(nub, "init-failed");
		return;
	}
	nub->setProperty("BaldurXHCIAttach", "pending");
	hostStage(nub, "attach");
	const bool attached = host->attach(nub);
	nub->setProperty("BaldurXHCIAttach", (unsigned)attached, 32);
	if (!attached) {
		hostStage(nub, "attach-failed");
		return;
	}
	if (gHostProbe) setStage(14);
	nub->setProperty("BaldurXHCIStart", "pending");
	hostStage(nub, "start");
	const bool started = host->start(nub);
	nub->setProperty("BaldurXHCIStart", (unsigned)started, 32);
	nub->setProperty("BaldurUSBCMD", op[0], 32);
	nub->setProperty("BaldurUSBSTS", op[1], 32);
	if (!started) {
		hostStage(nub, "start-failed");
		BaldurUsbNub::route(nullptr);
		host->detach(nub);
		return;
	}
	if (gHostProbe) setStage(15);
	gHostNub = nub;
	gHostObj = host;
	hostStage(nub, "power-on");
	host->makeUsable();
	(void)host->changePowerStateTo(3);
	(void)host->changePowerStateToPriv(3);
	for (unsigned w = 0; w < 15U && host->getPowerState() < 3UL; ++w) IOSleep(10);
	if (host->getPowerState() < 3UL) {
		(void)host->powerStateWillChangeTo(kIOPMPowerOn, 3, host);
		(void)host->setPowerState(3, host);
		(void)host->powerStateDidChangeTo(kIOPMPowerOn, 3, host);
	}
	IOSleep(100);
	if (gHostProbe) setStage(16);
	hostStage(nub, "port-power");
	walkHostTreePower(host, 0);
	native_usb_stats[46] = 1U;
	nub->setProperty("BaldurXHCIPower", host->getPowerState(), 32);
	hostStage(nub, "running");
	baldur_boot_log("BALDUR-USB: AppleUSBXHCI active port=%u ps=%lu MaxIntrs=%u\n",
	                (unsigned)gActivePortMux, (unsigned long)host->getPowerState(), maxIntrs);
}

void enterHostRole()
{
	if (!applyCoreRole(kRoleHost)) return;
	if (gHostProbe) setStage(13);
	BaldurUsbNub *nub = OSTypeAlloc(BaldurUsbNub);
	IODeviceMemory *range = IODeviceMemory::withRange(kCorePa, 0x8000ULL);
	const OSObject *rObj = range;
	OSArray *ranges = range ? OSArray::withObjects(&rObj, 1) : nullptr;
	OSData *zero = OSData::withBytes("\0\0\0\0", 4);
	if (nub && nub->init() && ranges && zero) {
		nub->setDeviceMemory(ranges);
		nub->setName("usb-host0");
		nub->setProperty("bus-number", zero);
		nub->setProperty("kUSBWakeExtraCurrentLimit", 1000ULL, 32);
		if (nub->attach(IOService::getPlatform())) {
			attachNubPower(nub);
			nub->setProperty("BaldurXHCIStage", "publishing-nub");
			nub->registerService();
			startAppleHost(nub);
		}
	}
	OSSafeReleaseNULL(ranges);
	OSSafeReleaseNULL(range);
	OSSafeReleaseNULL(zero);
}

void enterDeviceRole()
{
	if (!applyCoreRole(kRoleDevice)) return;
	if (!gDeviceObj) {
		BaldurUsbNub *nub = OSTypeAlloc(BaldurUsbNub);
		IODeviceMemory *range = IODeviceMemory::withRange(kAppleWinPa, 0x1000ULL);
		const OSObject *rObj = range;
		OSArray *ranges = range ? OSArray::withObjects(&rObj, 1) : nullptr;
		OSData *zero = OSData::withBytes("\0\0\0\0", 1);
		if (nub && nub->init() && ranges && zero) {
			nub->setDeviceMemory(ranges);
			nub->setName("usb-drd0");
			nub->setProperty("bus-number", zero);
			nub->setProperty("u1-init-disable", true);
			nub->setProperty("u2-init-disable", true);
			if (nub->attach(IOService::getPlatform())) {
				nub->registerService();
				BaldurUsbNub::route(nub);
				IOService *dev = allocAdoptedXdci();
				if (dev && dev->init() && dev->attach(nub) && dev->start(nub)) {
					gDeviceNub = nub;
					gDeviceObj = dev;
					native_usb_stats[19] = 1U;
					baldur_boot_log("BALDUR-USB: AppleUSBXDCI Device Mode active\n");
				}
			}
		}
		OSSafeReleaseNULL(ranges);
		OSSafeReleaseNULL(range);
		OSSafeReleaseNULL(zero);
	}
	if (gDeviceObj) {
		(void)gDeviceObj->changePowerStateTo(4);
	}
}

void wantRole(int r)
{
	if (!gRoleLock) return;
	IOLockLock(gRoleLock);
	gRoleWanted = r;
	IOLockWakeup(gRoleLock, &gRoleWanted, false);
	IOLockUnlock(gRoleLock);
}

/* The bootloader starts the charger firmware. Linux kaanapali.dtsi:
 * smp2p-soccp is SMEM 617 in / 616 out, remoteproc_soccp's GLINK edge
 * is in partition (0,19). Both use MPROC client 13. Poll both receivers
 * here, leaving the shared IPCC interrupt and receive FIFO to the ADSP. */
constexpr uint32_t kSoccpPid = 19U, kSoccpClient = 13U;
constexpr uint16_t kSoccpIn = 617U, kSoccpOut = 616U;
constexpr uint16_t kSoccpDesc = 478U, kSoccpTx = 479U, kSoccpRx = 480U;

struct SoccpPan {
	RegWin smemWin, mutexWin, ipccWin;
	QcomSmem smem;
	QcomSmemPartition part;
	QcomSmp2p smp;
	QcomGlink link;
	QcomGlinkChannel *channel;
	uint8_t storage[4U * 1024U];
	uint8_t pending[16];
	unsigned readPos, writePos, outstanding, waitTicks, enableTries, notices;
	bool enabled;
	uint32_t desc, descSize, tx, rx, initial[4];
	uint32_t slave, kicks, openKicks, smpKicks, lastOwner, lastOp, batteryTx, batteryRx;
	QcomUcsi ucsi;
	uint8_t ucsiPacket[QCOM_UCSI_MAX_MESSAGE];
	uint32_t ucsiPending, ucsiWait, ucsiTx, ucsiRx, ucsiMisses;
	uint32_t lastPort0, lastPort1;
	bool ucsiNotify, dpPending;
	BaldurDpAltEvent dpEvent;
	int smpResult, rxResult;
};
bool gSoccpPan = false, gSoccpBattery = false;
bool gSoccpUcsi = false, gSharedDp = false;
uint32_t gSharedHostReady = 0U;
// SoCCP publishes 0 (scan), 1/2 (try connector), or kHostIdle (hold).
// Only the host worker drives GPIO30.
uint32_t gHostConnector = 0;
SoccpPan *gSoccpSender = nullptr; /* available only inside the battery tick */

void soccpRing(SoccpPan *s, uint32_t signal)
{
	barrier();
	s->ipccWin.va[QCOM_IPCC_SEND / 4U] = qcom_ipcc_id(kSoccpClient, signal);
	barrier();
	if (signal == QCOM_IPCC_SIGNAL_SMP2P) ++s->smpKicks;
	else ++s->kicks;
}

void soccpKick(void *ctx)
{
	soccpRing(static_cast<SoccpPan *>(ctx), QCOM_IPCC_SIGNAL_GLINK_QMP);
}

void soccpState(void *ctx, QcomGlinkChannel *, int up)
{
	auto *s = static_cast<SoccpPan *>(ctx);
	s->readPos = s->writePos = s->outstanding = s->waitTicks = s->enableTries = 0U;
	s->enabled = false;
	s->dpPending = false;
	if (gSoccpUcsi) {
		__atomic_store_n(&gHostConnector, 0U, __ATOMIC_RELEASE);
		s->ucsiWait = s->ucsiMisses = 0;
		s->ucsiNotify = false;
		s->ucsiPending = up ? ucsi_start(&s->ucsi, s->ucsiPacket) : 0U;
	}
	baldur_boot_log("BALDUR-DP: PMIC_RTR_SOCCP_APPS up=%d\n", up);
	if (!up && gSoccpPan) {
		const BaldurDpAltEvent off = {};
		baldur_dp_notify_altmode(&off);
	}
}

static void soccpUcsiTick(SoccpPan *s)
{
	auto &u = s->ucsi;
	if (!s->channel->up) return;
	// Do not issue a second command while awaiting an ACK. On a lost
	// response read CCI again, never replay the command or force a role.
	if (s->ucsiWait && !--s->ucsiWait) {
		if (++s->ucsiMisses <= 3U) s->ucsiPending = ucsi_read_request(s->ucsiPacket);
		else { u.state = kUcsiFailed; u.polling = 0; }
	}
	if (u.state == kUcsiFailed)
		__atomic_store_n(&gHostConnector, 0U, __ATOMIC_RELEASE);
	if (!s->ucsiPending && !s->ucsiWait) {
		if (s->ucsiNotify && u.state == kUcsiReady) {
			u.state = kUcsiIndRead;
			s->ucsiNotify = false;
			s->ucsiPending = ucsi_read_request(s->ucsiPacket);
		} else s->ucsiPending = ucsi_tick(&u, s->ucsiPacket);
	}
	if (s->ucsiPending && qcom_glink_send(&s->link, s->channel, s->ucsiPacket,
	                                      s->ucsiPending) == QcomGlinkOk) {
		s->ucsiPending = 0;
		s->ucsiWait = 100U;
		++s->ucsiTx;
	}
}

void soccpReceive(void *ctx, QcomGlinkChannel *, const uint8_t *data, uint32_t len)
{
	if (len < 12U) return;
	auto *s = static_cast<SoccpPan *>(ctx);
	s->lastOwner = ucsi_get32(data);
	s->lastOp = ucsi_get32(data + 8);
	if (s->lastOwner == QCOM_UCSI_OWNER) {
		if (!gSoccpUcsi || !s->channel->up) return;
		auto &u = s->ucsi;
		++s->ucsiRx;
		if (s->lastOp == kUcsiOpNotify) {
			if (s->ucsiPending || s->ucsiWait || (u.state != kUcsiReady && u.state != kUcsiFailed)) {
				s->ucsiNotify = true;
				return;
			}
		} else {
			if (!s->ucsiWait || (s->lastOp != kUcsiOpWrite && s->lastOp != kUcsiOpRead)) return;
			if (s->lastOp == kUcsiOpRead && len != 64U && len != QCOM_UCSI_MAX_MESSAGE) return;
		}
		s->ucsiWait = s->ucsiMisses = 0;
		const bool wasPort0 = u.conns[1].valid && u.conns[1].connected;
		s->ucsiPending = ucsi_receive(&u, data, len, s->ucsiPacket);
		/* Physical detach is a fallback if a hub drops PAN with the cable.
		 * A USB interface or partner change must never take the SBU mux
		 * away from an active DP partner (TB323FU Linux patch 0147). */
		if (gSharedDp && wasPort0 && u.conns[1].valid && !u.conns[1].connected) {
			s->dpPending = false;
			const BaldurDpAltEvent off = {};
			baldur_dp_notify_altmode(&off);
		}
		if (u.state == kUcsiReady) {
			const auto &a = u.conns[1], &b = u.conns[2];
			const bool host0 = a.valid && a.connected && (a.power_dir ||
			    a.partner == kUcsiPartnerUfp || a.partner == kUcsiPartnerCableUfp);
			// Connector 2 may report Host even when a PC supplies power.
			const bool host1 = b.valid && b.connected && b.power_dir;
			// Prefer the powered side dock when both are present. The host
			// worker alone decides whether the current route is free.
			const unsigned pick = host1 ? 2U : host0 ? 1U : 0U;
			const bool idle = !pick && a.valid && b.valid &&
			    (!a.connected || !a.usb) && (!b.connected || !b.usb);
			const unsigned hint = idle ? kHostIdle : pick;
			if (__atomic_exchange_n(&gHostConnector, hint, __ATOMIC_ACQ_REL) != hint ||
			    a.status != s->lastPort0 || b.status != s->lastPort1) {
				s->lastPort0 = a.status;
				s->lastPort1 = b.status;
				baldur_boot_log("BALDUR-USB: UCSI connector=%u port0=%x port1=%x\n", pick, a.status, b.status);
			}
		}
		return;
	}
	if (s->lastOwner != kAltOwner) {
		if (s->lastOwner == 32778U) ++s->batteryRx;
		if (gSoccpBattery) baldur_battery_soccp_receive(data, len);
		return;
	}
	if (!gSoccpPan) return;
	const uint32_t raw = ucsi_get32(data + 8);
	const uint32_t op = raw & 0xffU;
	if (op == kAltOpWriteReq) {
		baldur_boot_log("BALDUR-DP: PAN response cmd=%x len=%u arg=%x\n",
		                s->outstanding, len, len >= 16U ? ucsi_get32(data + 12) : 0U);
		if (s->outstanding == kAltCmdPanEn) s->enabled = true;
		s->outstanding = 0U;
		return;
	}
	const bool legacy = op == kAltOpSc8180Ind;
	if ((legacy && len < 16U) || (!legacy && (op != kAltOpNotifyInd || len < 21U))) {
		baldur_boot_log("BALDUR-DP: unexpected PAN op=%08x len=%u\n", raw, len);
		return;
	}
	const unsigned port = data[12], orientation = data[13], mux = data[14];
	const unsigned svid = raw >> 16;
	/* SC8280XP+ has VID/SVID at bytes 16..19, DP extended data at 20.
	 * The SC8180X notification packs its HPD byte in the first word. */
	const unsigned note = data[legacy ? 15U : 20U];
	const bool dp = (mux == 2U || mux == 3U) && (legacy || svid == 0xff01U);
	BaldurDpAltEvent ev = {};
	ev.reverse = orientation == 1U;
	ev.mux_mode = (uint8_t)mux;
	ev.pin_assign = dp ? (uint8_t)(note & 0x3fU) : 0U;
	ev.hpd_high = dp && (note & 0x40U);
	ev.hpd_irq = dp && (note & 0x80U);
	ev.connected = ev.hpd_high && orientation <= 1U && ev.pin_assign >= 1U && ev.pin_assign <= 6U;
	++s->notices;
	baldur_boot_log("BALDUR-DP: PAN #%u op=%08x len=%u port=%u orientation=%u mux=%u pin=%u hpd=%u irq=%u\n",
	                s->notices, raw, len, port, orientation, mux, (unsigned)ev.pin_assign,
	                (unsigned)ev.hpd_high, (unsigned)ev.hpd_irq);
	if (s->writePos - s->readPos < sizeof(s->pending)) {
		s->pending[s->writePos++ % sizeof(s->pending)] = (uint8_t)port;
	} else {
		baldur_boot_log("BALDUR-DP: PAN_ACK queue full\n");
	}
	/* Acknowledge all notifications, including the USB-only side port.
	 * Only port 0's DP SVID, a mux exit or a physical removal owns HPD.
	 * An unrelated USB/PD SVID may arrive after the DP notice on a dock. */
	if (port) return;
	if (!legacy && svid != 0xff01U && mux != 0U && orientation != 2U) return;
	if (ev.connected && !((mux == 2U && (ev.pin_assign == 3U || ev.pin_assign == 5U)) ||
	                      (mux == 3U && (ev.pin_assign == 4U || ev.pin_assign == 6U)))) {
		baldur_boot_log("BALDUR-DP: ignoring mismatched mux=%u pin=%u\n", mux, (unsigned)ev.pin_assign);
		return;
	}
	if (!gSharedDp) {
		baldur_dp_notify_altmode(&ev);
		return;
	}
	/* Keep the latest boot-time HPD until the USB-only xHCI is running.
	 * A later HPD low cancels the pending probe even before host startup. */
	s->dpPending = ev.connected && !__atomic_load_n(&gSharedHostReady, __ATOMIC_ACQUIRE);
	if (s->dpPending) s->dpEvent = ev;
	else baldur_dp_notify_altmode(&ev);
}

void soccpCommand(SoccpPan *s)
{
	/* USBC_CMD_WRITE_REQ responses carry no request ID. Keep only one
	 * outstanding command and retain queued ACKs until an intent exists. */
	if (!s->channel->up) return;
	if (s->dpPending && __atomic_load_n(&gSharedHostReady, __ATOMIC_ACQUIRE)) {
		s->dpPending = false;
		baldur_dp_notify_altmode(&s->dpEvent);
	}
	if (s->outstanding) {
		if (++s->waitTicks < 100U) return;
		baldur_boot_log("BALDUR-DP: PAN response timeout cmd=%x\n", s->outstanding);
		s->outstanding = 0U;
	}
	const bool ack = s->readPos != s->writePos;
	if (!ack && (s->enabled || s->enableTries >= 3U)) return;
	/* Subscribe after UCSI's initial PPM_RESET. Never delay a PAN_ACK. */
	if (!ack && gSharedDp && !s->ucsi.ready && s->ucsi.state != kUcsiFailed) return;
	const unsigned cmd = ack ? kAltCmdPanAck : kAltCmdPanEn;
	const unsigned port = ack ? s->pending[s->readPos % sizeof(s->pending)] : 0U;
	uint8_t msg[24] = {};
	ucsi_put32(msg, kAltOwner);
	ucsi_put32(msg + 4, 1U);
	ucsi_put32(msg + 8, kAltOpWriteReq);
	ucsi_put32(msg + 12, cmd);
	ucsi_put32(msg + 16, port);
	if (qcom_glink_send(&s->link, s->channel, msg, sizeof(msg)) != QcomGlinkOk) return;
	if (ack) ++s->readPos;
	else ++s->enableTries;
	s->outstanding = cmd;
	s->waitTicks = 0U;
	baldur_boot_log("BALDUR-DP: sent PAN_%s port=%u\n", ack ? "ACK" : "EN", port);
}

void soccpStatus(const char *step, int rc)
{
	if (auto *resources = IOService::getResourceService()) {
		resources->setProperty("BaldurSoCCPStep", step);
		resources->setProperty("BaldurSoCCPResult", (uint32_t)rc, 32);
	}
	if (rc) baldur_boot_log("BALDUR-PM: SoCCP stopped at %s rc=%d\n", step, rc);
}

/* SMEM is shared with the ADSP and the running charger. Allocate AP items
 * only while holding TCSR mutex 3. Items 480 and 617 belong to the peer. */
int soccpEnsure(SoccpPan *s, uint16_t item, uint32_t bytes, uint32_t *at, uint32_t *size)
{
	int rc = qcom_smem_find(&s->smem, &s->part, item, at, size);
	if (rc != QcomSmemMissing) return rc;
	volatile uint32_t *lock = s->mutexWin.va;
	for (unsigned i = 0; i < 1000U; ++i) {
		*lock = 1U;
		barrier();
		if (*lock == 1U) {
			rc = qcom_smem_alloc(&s->smem, &s->part, item, bytes);
			barrier();
			*lock = 0U;
			barrier();
			if (rc != QcomSmemOk && rc != QcomSmemExists) return rc;
			return qcom_smem_find(&s->smem, &s->part, item, at, size);
		}
		IODelay(10U);
	}
	return -EBUSY;
}

int soccpSmpStart(SoccpPan *s)
{
	uint32_t out = 0, size = 0;
	const int rc = soccpEnsure(s, kSoccpOut, QCOM_SMP2P_ITEM_BYTES, &out, &size);
	if (rc || (out & 3U) || size < QCOM_SMP2P_ITEM_BYTES) return rc ? rc : -EINVAL;
	volatile uint32_t *words = s->smemWin.va + out / 4U;
	qcom_smp2p_init_out(&s->smp, words, QCOM_SMEM_HOST_APPS, kSoccpPid);
	/* Advertise the AP entry with zero bits. In particular never set
	 * STOP (bit 0) or change charger policy to obtain a battery reading. */
	if (qcom_smp2p_add_entry(&s->smp, "master-kernel") < 0) return -EINVAL;
	soccpRing(s, QCOM_IPCC_SIGNAL_SMP2P);
	return 0;
}

void soccpSmpPoll(SoccpPan *s)
{
	if (!s->smp.out) return;
	if (!s->smp.in) {
		uint32_t in = 0, size = 0;
		const int rc = qcom_smem_find(&s->smem, &s->part, kSoccpIn, &in, &size);
		if (rc || (in & 3U) || size < QCOM_SMP2P_ITEM_BYTES) {
			s->smpResult = rc ? rc : -EINVAL;
			return;
		}
		s->smp.in = s->smemWin.va + in / 4U;
	}
	s->smpResult = qcom_smp2p_check_in(s->smp.in, QCOM_SMEM_HOST_APPS, kSoccpPid);
	if (s->smpResult) return;
	uint32_t changed = 0;
	if (qcom_smp2p_service(&s->smp, "slave-kernel", &s->slave, &changed))
		soccpRing(s, QCOM_IPCC_SIGNAL_SMP2P);
	if (changed) baldur_boot_log("BALDUR-PM: slave-kernel=%x changed=%x\n", s->slave, changed);
}

bool soccpIndex(uint32_t pos, uint32_t bytes)
{
	return !(pos & 7U) && pos < bytes;
}

/* A warm handoff can already contain VERSION and VERSION_ACK. In
 * that case waiting for version_agreed no longer protects the following
 * OPEN. Ring only for an unchanged, unread FIFO during channel bring-up.
 * Never enqueue a duplicate message or write either remote cursor. */
struct SoccpOpenRetry {
	uint32_t head, tail, quiet, attempts;
	bool due(const QcomGlink &g, const QcomGlinkChannel &c) {
		if (g.broken || !g.version_agreed || c.up || c.open_sent != 1U) {
			*this = {};
			return false;
		}
		const uint32_t h = *g.tx.head, t = *g.tx.tail;
		if (!soccpIndex(h, g.tx.length) || !soccpIndex(t, g.tx.length) ||
		    h == t || h != head || t != tail) {
			head = h;
			tail = t;
			quiet = attempts = 0;
			return false;
		}
		// 20 ms per poll. Back off to one reminder per 30 seconds,
		// matching the existing version retry on an unresponsive peer.
		if (++quiet < (attempts < 3U ? 50U : 1500U)) return false;
		quiet = 0;
		if (attempts < 3U) ++attempts;
		return true;
	}
};

void soccpFindRx(SoccpPan *s)
{
	uint32_t offset = 0, bytes = 0;
	s->rxResult = qcom_smem_find(&s->smem, &s->part, kSoccpRx, &offset, &bytes);
	if (s->rxResult) return;
	if ((bytes & 7U) || bytes < 64U) {
		s->rxResult = -EINVAL;
		return;
	}
	s->rx = offset;
	qcom_glink_set_rx(&s->link, s->smem.base + offset, bytes);
	baldur_boot_log("BALDUR-PM: RX=%x/%x\n", offset, bytes);
}

int soccpInit(SoccpPan *s, const char **step)
{
	*step = "map";
	if (!mapWin(s->smemWin, BALDUR_SMEM_PA, BALDUR_SMEM_SIZE, kIOMapWriteCombineCache) ||
	    !mapWin(s->ipccWin, WUJI_PA_IPCC, 0x1000U) || !mapWin(s->mutexWin, WUJI_PA_TCSR_MUTEX3, 0x1000U))
		return -ENOMEM;
	s->smem = { reinterpret_cast<volatile uint8_t *>(s->smemWin.va), (uint32_t)BALDUR_SMEM_SIZE };
	*step = "SMEM-partition";
	int rc = qcom_smem_partition(&s->smem, QCOM_SMEM_HOST_APPS, kSoccpPid, &s->part);
	if (rc) return rc;
	s->smpResult = soccpSmpStart(s);
	soccpSmpPoll(s);
	/* Linux qcom_glink_smem_register allocates a 32-byte descriptor.
	 * The first four 32-bit indices also fit older 16-byte firmware items. */
	*step = "SMEM-descriptor";
	rc = soccpEnsure(s, kSoccpDesc, 32U, &s->desc, &s->descSize);
	if (rc || s->descSize < 16U || (s->desc & 3U)) return rc ? rc : -EINVAL;
	*step = "SMEM-TX";
	uint32_t bytes = 0;
	rc = soccpEnsure(s, kSoccpTx, 0x4000U, &s->tx, &bytes);
	if (rc || bytes < 64U || (bytes & 7U)) return rc ? rc : -EINVAL;

	volatile uint32_t *d = s->smemWin.va + s->desc / 4U;
	for (unsigned i = 0; i < 4U; ++i) s->initial[i] = d[i];
	/* qcom_glink_init resets the two indices AP owns. Use temporary
	 * indices to avoid transiently making a drained bootloader ring
	 * appear full to a live peer. Never write peer-owned d[0] or d[3]. */
	uint32_t head = 0, tail = 0;
	const QcomGlinkFifo txFifo = { &head, &d[0], s->smem.base + s->tx, bytes };
	const QcomGlinkFifo rxFifo = { &d[3], &tail, nullptr, 0U };
	qcom_glink_init(&s->link, txFifo, rxFifo, soccpKick, s);
	soccpFindRx(s);
	s->link.tx.head = &d[1];
	s->link.rx.tail = &d[2];
	/* Align AP's TX head to peer's live TX tail whenever peer is a valid FIFO
	 * index (no 24-byte truncation). Zeroing d[1] when peer > 24 after a hot
	 * reset would expose stale [peer..bytes) garbage to SoCCP. */
	int strictResume = 1;
	(void)PE_parse_boot_argn("baldur-soccp-strict-resume", &strictResume, sizeof(strictResume));
	const uint32_t peer = d[0];
	const bool resume = soccpIndex(peer, bytes) &&
	    (strictResume ? true : (peer == s->initial[1] || peer <= 24U));
	d[1] = resume ? peer : 0U;
	d[2] = soccpIndex(s->initial[2], s->link.rx.length) ? s->initial[2] : 0U;
	barrier();
	const QcomGlinkClient cli = { soccpState, soccpReceive };
	s->channel = qcom_glink_channel(&s->link, "PMIC_RTR_SOCCP_APPS", 1024U, 4U, s->storage, &cli, s, 0);
	baldur_boot_log("BALDUR-PM: SMEM=%x desc=%x/%x tx=%x/%x initial=%x,%x,%x,%x resume=%d smp=%d\n",
	                s->part.offset, s->desc, s->descSize, s->tx, bytes, s->initial[0], s->initial[1],
	                s->initial[2], s->initial[3], resume ? 1 : 0, s->smpResult);
	*step = "GLINK-channel";
	return s->channel ? 0 : QcomGlinkFull;
}

void soccpReport(SoccpPan *s, int poll)
{
	const QcomGlink &g = s->link;
	const QcomGlinkChannel &c = *s->channel;
	const uint32_t th = *g.tx.head, tt = *g.tx.tail, rh = *g.rx.head, rt = *g.rx.tail;
	const uint32_t space = qcom_glink_tx_avail(&g.tx);
	const char *step = "online";
	if (poll < 0) step = "GLINK-poll";
	else if (!soccpIndex(tt, g.tx.length)) step = "invalid-tx-tail";
	else if (!g.version_sent) step = "version-blocked";
	else if (!g.rx.data) step = "wait-rx";
	else if (!soccpIndex(rh, g.rx.length)) step = "invalid-rx-head";
	else if (!g.version_agreed) step = "wait-version";
	else if (!c.remote_open) step = "wait-open";
	else if (!c.open_acked) step = "wait-open-ack";
	else if (!c.up) step = "wait-intents";
	soccpStatus(step, poll < 0 ? poll : 0);
	if (auto *r = IOService::getResourceService()) {
		r->setProperty("BaldurSoCCPDesc", s->desc, 32);
		r->setProperty("BaldurSoCCPDescSize", s->descSize, 32);
		r->setProperty("BaldurSoCCPInitial", s->initial, sizeof(s->initial));
		r->setProperty("BaldurSoCCPTxSize", g.tx.length, 32);
		r->setProperty("BaldurSoCCPRxSize", g.rx.length, 32);
		r->setProperty("BaldurSoCCPTxHead", th, 32);
		r->setProperty("BaldurSoCCPTxTail", tt, 32);
		r->setProperty("BaldurSoCCPRxHead", rh, 32);
		r->setProperty("BaldurSoCCPRxTail", rt, 32);
		r->setProperty("BaldurSoCCPTxSpace", space, 32);
		r->setProperty("BaldurSoCCPRxResult", (uint32_t)s->rxResult, 32);
		r->setProperty("BaldurSoCCPSmpResult", (uint32_t)s->smpResult, 32);
		r->setProperty("BaldurSoCCPSlave", s->slave, 32);
		r->setProperty("BaldurSoCCPSmpKicks", s->smpKicks, 32);
		r->setProperty("BaldurSoCCPKicks", s->kicks, 32);
		r->setProperty("BaldurSoCCPOpenKicks", s->openKicks, 32);
		r->setProperty("BaldurSoCCPTx", g.tx_messages, 32);
		r->setProperty("BaldurSoCCPRx", g.rx_messages, 32);
		r->setProperty("BaldurSoCCPVersion", g.version_agreed, 32);
		r->setProperty("BaldurSoCCPUp", c.up, 32);
		r->setProperty("BaldurSoCCPUnknown", g.unknown_names);
		r->setProperty("BaldurSoCCPDropped", g.dropped, 32);
		r->setProperty("BaldurSoCCPOwner", s->lastOwner, 32);
		r->setProperty("BaldurSoCCPOp", s->lastOp, 32);
		r->setProperty("BaldurSoCCPBatteryTx", s->batteryTx, 32);
		r->setProperty("BaldurSoCCPBatteryRx", s->batteryRx, 32);
		r->setProperty("BaldurUcsiTx", s->ucsiTx, 32);
		r->setProperty("BaldurUcsiRx", s->ucsiRx, 32);
		r->setProperty("BaldurUcsiState", (unsigned)s->ucsi.state, 32);
		r->setProperty("BaldurUcsiPort0", s->ucsi.conns[1].status, 32);
		r->setProperty("BaldurUcsiPort1", s->ucsi.conns[2].status, 32);
		r->setProperty("BaldurSoCCPPan", s->notices, 32);
		r->setProperty("BaldurSoCCPPanEnabled", s->enabled);
	}
	baldur_boot_log("BALDUR-PM: %s slave=%x smp=%d tx=%x/%x:%x space=%x rx=%x/%x:%x rc=%d ipcc=%u/%u\n",
	                step, s->slave, s->smpResult, th, tt, g.tx.length, space, rh, rt, g.rx.length,
	                s->rxResult, s->kicks, s->smpKicks);
	baldur_boot_log("BALDUR-DP: glink ver=%u ch=%u tx=%u rx=%u pan=%u acked=%u batt=%u/%u unknown=%s\n",
	                (unsigned)g.version_agreed, (unsigned)c.up, g.tx_messages, g.rx_messages, s->notices,
	                (unsigned)s->enabled, s->batteryTx, s->batteryRx, g.unknown_names);
}

uint32_t soccpDelayMs()
{
	uint32_t stagger = 1U;
	(void)PE_parse_boot_argn("baldur-usb-stagger", &stagger, sizeof(stagger));
	return stagger ? 6000U : 15000U;
}

void soccpThread(void *, wait_result_t)
{
	IOSleep(soccpDelayMs());
	auto *s = static_cast<SoccpPan *>(IOMallocZeroData(sizeof(SoccpPan)));
	const char *step = "allocation";
	const int init = s ? soccpInit(s, &step) : -ENOMEM;
	if (init) {
		soccpStatus(step, init);
		thread_terminate(current_thread());
		return;
	}
	soccpStatus("polling", 0);
	QcomGlink &g = s->link;
	QcomGlinkChannel &c = *s->channel;
	unsigned openWait = 0, pollErrors = 0;
	const uint32_t initPeer = *g.tx.tail;
	SoccpOpenRetry retry = {};
	for (unsigned tick = 0U;; ++tick) {
		const bool wasUp = c.up;
		if (tick % 10U == 0U) {
			soccpSmpPoll(s);
			if (!g.rx.data) soccpFindRx(s);
		}
		/* Lost doorbells on a live edge are recoverable. Leave a pending
		 * VERSION in place and ring again, without duplicating the packet. */
		if (tick && !g.version_agreed && tick % (tick < 500U ? 50U : 1500U) == 0U)
			soccpKick(s);
		if (!g.version_sent && qcom_glink_tx_avail(&g.tx) < 8U) {
			const uint32_t peer = *g.tx.tail;
			if (soccpIndex(peer, g.tx.length)) {
				*g.tx.head = peer;
				barrier();
			}
		}
		/* A previously booted peer may already have issued its OPEN. Give
		 * it one second to initiate before requesting this channel locally.
		 * If peer never consumed our VERSION (stale RX VERSION caused false
		 * version_agreed), re-kick and allow version/open recovery. */
		if (g.version_agreed && !c.remote_open && c.open_sent == 2U) {
			if (++openWait >= 50U) {
				if (*g.tx.tail == initPeer) {
					soccpKick(s);
				}
				c.open_sent = 0U;
			}
		} else openWait = 0U;
		const int poll = qcom_glink_poll(&g);
		if (poll < 0) {
			/* DEF-PD-03: never permanently terminate the sole SoCCP worker on a
			 * transient GLINK error; notify down, recover cursors, and back off. */
			__atomic_store_n(&gHostConnector, 0U, __ATOMIC_RELEASE);
			if (gSoccpPan) {
				const BaldurDpAltEvent off = {};
				baldur_dp_notify_altmode(&off);
			}
			soccpReport(s, poll);
			if (gSoccpBattery) baldur_battery_soccp_tick(0, 0);
			++pollErrors;
			g.broken = 0;
			const uint32_t curPeer = *g.tx.tail;
			if (soccpIndex(curPeer, g.tx.length)) {
				*g.tx.head = curPeer;
				barrier();
			}
			if (g.rx.data && soccpIndex(*g.rx.head, g.rx.length)) {
				*g.rx.tail = *g.rx.head;
				barrier();
			}
			IOSleep(pollErrors < 5U ? 500U : 2000U);
			continue;
		}
		pollErrors = 0;
		const bool reminded = retry.due(g, c);
		if (reminded) {
			soccpKick(s);
			++s->openKicks;
		}
		if (gSoccpPan) soccpCommand(s);
		if (gSoccpUcsi) soccpUcsiTick(s);
		if (gSoccpBattery) {
			gSoccpSender = s;
			unsigned sinks = 0;
			for (unsigned port = 0; gSoccpUcsi && s->ucsi.ready && s->ucsi.state != kUcsiFailed && port < 2; ++port) {
				const auto &conn = s->ucsi.conns[port + 1];
				if (conn.valid && conn.connected && !conn.power_dir &&
				    conn.power_op_mode == kUcsiPwrOpModePd) sinks |= 1u << port;
			}
			baldur_battery_soccp_tick(c.up, sinks);
			gSoccpSender = nullptr;
		}
		if (reminded || wasUp != (bool)c.up || tick == 100U || tick % 1250U == 0U) soccpReport(s, poll);
		const bool asleep = (__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U) != 0U;
		const bool battBusy = gSoccpBattery && baldur_battery_soccp_busy();
		const bool ucsiBusy = gSoccpUcsi && s->ucsi.state != kUcsiReady &&
		    s->ucsi.state != kUcsiIdleOff && s->ucsi.state != kUcsiFailed;
		const bool soccpIdleSleep = asleep && c.up && poll == 0 && !reminded && !battBusy && !ucsiBusy;
		IOSleep(soccpIdleSleep ? 200U : 20U);
	}
}

/* Legacy USB role selection. PAN belongs exclusively to the SoCCP edge. */
void pmicOnState(void *, int up)
{
	if (!up) return;
	uint8_t out[QCOM_UCSI_MAX_MESSAGE];
	uint32_t n = ucsi_start(&gUcsi, out);
	if (n && gPmicCh && wuji_adsp_send) (void)wuji_adsp_send(gPmicCh, out, n);
}

void pmicOnRx(void *, const uint8_t *data, uint32_t len)
{
	if (!data || len < 12U) return;
	uint32_t owner = ucsi_get32(data + 0);
	if (owner == QCOM_UCSI_OWNER) {
		uint8_t out[QCOM_UCSI_MAX_MESSAGE];
		uint32_t n = ucsi_receive(&gUcsi, data, len, out);
		if (n && gPmicCh && wuji_adsp_send) (void)wuji_adsp_send(gPmicCh, out, n);
		native_usb_stats[40] = (uint32_t)gUcsi.state | (gUcsi.version << 16);
		native_usb_stats[41] = gUcsi.status;
		if (gUcsi.status_valid && gUcsi.state != kUcsiFailed) {
			/* Dual-port HS mux routing (conn 1 = bottom port0, conn 2 = side port1):
			 * Prefer whichever connector has a Host-mode peripheral (UFP/CableUfp or tablet sourcing VBUS,
			 * matching tb323fu-usb-port power_role check on port1) even if the other port is charging from a PC! */
			auto isHostPartner = [](const QcomUcsiConn &c) -> bool {
				return c.valid && c.connected &&
				       (c.partner == kUcsiPartnerUfp || c.partner == kUcsiPartnerCableUfp || c.power_dir == 1U);
			};
			const bool p0Host = isHostPartner(gUcsi.conns[1]);
			const bool p1Host = isHostPartner(gUcsi.conns[2]);
			if (p0Host) {
				baldur_usb_set_port_mux(0U);
				if (__atomic_load_n(&gDpModeActive, __ATOMIC_ACQUIRE) == 0U) {
					(void)baldur_fsa4480_set_mode(0U, 0U, false);
				}
			} else if (p1Host) {
				baldur_usb_set_port_mux(1U);
				(void)baldur_fsa4480_set_mode(1U, 0U, false);
			}
			int r = kRoleHost;
			if (!gHostOnly && !p0Host && !p1Host && gUcsi.connected && gUcsi.usb &&
			    gUcsi.partner == kUcsiPartnerDfp && gUcsi.power_dir == 0U) {
				r = kRoleDevice;
			}
			wantRole(gHostOnly ? kRoleHost : r);
		}
	}
}

/* Dedicated diagnostic connection. The host worker must not reset DWC3,
 * change the mux or claim its DMA stream while the console owns it. */
void cdcPortWorker(void *arg, wait_result_t)
{
	const uint32_t port = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
	const char *error = nullptr;
	if (!enableSm8850Clocks() || !(gGcc.va[kGccUsbGdsc / 4U] & 0x80000000U) ||
		((gGcc.va[kGccUsbMasterCbcr / 4U] | gGcc.va[kGccUsbUtmiCbcr / 4U]) & 0x80000000U)) {
		error = "clock";
	} else if (baldur_tlmm_config_gpio(BALDUR_USB_HS_PORT_SEL_GPIO, true, port != 0, 0U, 1U) != 0) {
		error = "mux";
	} else if (!mapWin(gScratch, kQscratchPa & ~0xFFFULL, 0x1000ULL)) {
		error = "scratch";
	} else {
		__atomic_store_n(&gActivePortMux, static_cast<uint8_t>(port), __ATOMIC_RELEASE);
		gScratch.va += (kQscratchPa & 0xFFFU) / 4U;
		baldur_dwc3_set_utmi_pipe(true);
		IOSleep(25);
	}
	baldur_usb_cdc_port_ready(error);
	thread_terminate(current_thread());
}

void usbWorkerThread(void *, wait_result_t)
{
	if (gHostProbe) baldur_boot_log("BALDUR-USB: usb=2 HS host in 15s, auto DP=%u\n", (unsigned)gSharedDp);
	IOSleep(gHostProbe ? 15000U : 2500U);
	/* Keep early CDC-ACM running exclusively only if explicitly forced (=2);
	 * otherwise cleanly quiesce early CDC before claiming DWC3 for USB 3.2/DP. */
	uint32_t cdcArg = 1U;
	(void)PE_parse_boot_argn("baldur-usb-cdc", &cdcArg, sizeof(cdcArg));
	if (cdcArg == 2U) {
		baldur_boot_log("BALDUR-USB: deferring DWC3 to baldur-usb-cdc=2\n");
		thread_terminate(current_thread());
		return;
	}
	if (baldur_usb_cdc_quiesce) {
		baldur_usb_cdc_quiesce();
	}
	setStage(1);
	if (!mapWin(gScratch, kQscratchPa & ~0xFFFULL, 0x1000ULL) ||
	    !mapWin(gGlobals, kAppleWinPa, 0x2000ULL) ||
	    !mapWin(gCore, kCorePa, 0x8000ULL) ||
	    !mapWin(gHsPhy, BALDUR_USB_HSPHY_PA, 0x1000ULL)) {
		setStage(-1);
		thread_terminate(current_thread());
		return;
	}
	gScratch.va += (kQscratchPa & 0xFFFU) / 4U;

	/* Keep the firmware repeater state unless explicitly testing direct SPMI access. */
	uint32_t repeaterArg = 0U;
	gRepeaterEnabled = !gHostProbe && PE_parse_boot_argn("usb-repeater", &repeaterArg, sizeof(repeaterArg)) && repeaterArg == 1U;

	setStage(2);
	if (!enableSm8850Clocks()) { setStage(-2); thread_terminate(current_thread()); return; }
	if (gHostProbe) {
		const uint32_t master = gGcc.va[kGccUsbMasterCbcr / 4U];
		const uint32_t utmi = gGcc.va[kGccUsbUtmiCbcr / 4U];
		baldur_boot_log("BALDUR-USB: rpmh=%x gdsc=%08x master=%08x utmi=%08x\n",
		                native_usb_stats[9], native_usb_stats[5], master, utmi);
		if (!(native_usb_stats[5] & 0x80000000U) || ((master | utmi) & 0x80000000U)) {
			setStage(-3);
			thread_terminate(current_thread());
			return;
		}
		const uint32_t id = gGlobals.va[0x120U / 4U];
		if ((id >> 16) != 0x3331U) {
			baldur_boot_log("BALDUR-USB: unexpected DWC3 id=%08x\n", id);
			setStage(-4);
			thread_terminate(current_thread());
			return;
		}
	}
	setStage(5);
	if (!setupUsbSmmuIdentity()) { setStage(-5); thread_terminate(current_thread()); return; }

	/* Initialize dual Type-C port mux (GPIO 30) & both FSA4480 USB2 switches */
	uint32_t defPort = 0U;
	const bool portSet = PE_parse_boot_argn("usb-port", &defPort, sizeof(defPort));
	const bool fixedPort = gHostProbe && !gSoccpUcsi && portSet && defPort <= 1U;
	baldur_usb_set_port_mux(defPort ? 1U : 0U);
	bool sideFsaReady = false;
	if (!gHostProbe) {
		(void)baldur_fsa4480_set_mode(0U, 0U, false);
		sideFsaReady = (baldur_fsa4480_set_mode(1U, 0U, false) == 0);
	} else {
		/* Under usb=2 (gHostProbe), enable side-port FSA4480 @0x42 for USB2 peripherals
		 * while leaving bottom-port @0x43 untouched for DP0 Alt-Mode AUX/SBU coexistence. */
		sideFsaReady = (baldur_fsa4480_set_mode(1U, 0U, false) == 0);
	}

	/* Verify DWC3 core ID & check whether QMP v8 USB3 PCS is actually powered & ready
	 * before switching DWC3 off the live 60 MHz UTMI clock (keeping UTMI-as-PIPE avoids
	 * xHCI USBSTS.CNR hang when QMP USB3 PCS was left unpowered by ABL). */
	uint32_t id = gGlobals.va[0x120U / 4U];
	native_usb_stats[1] = id;
	const bool qmpMapped = !gHostProbe && mapWin(gQmpPhy, BALDUR_USB_DP_QMPPHY_PA, BALDUR_USB_DP_QMPPHY_SIZE);
	bool usb3PcsReady = false;
	if (qmpMapped && gQmpPhy.va) {
		baldur_usb_phy_lock();
		volatile uint32_t *pcs = gQmpPhy.va + BALDUR_QMP8_USB3_PCS_OFF / 4U;
		usb3PcsReady = ((pcs[0x04U / 4U] & 1U) != 0U) &&
		               ((pcs[0x00U / 4U] & 1U) == 0U) &&
		               ((pcs[0x14U / 4U] & 1U) == 0U);
		baldur_usb_phy_unlock();
	}
	gSuperSpeed = usb3PcsReady;
	baldur_dwc3_set_utmi_pipe(!gSuperSpeed);
	setStage(9);

	baldur_boot_log("BALDUR-USB: DWC3 ready id=0x%08x smmu=0x%08x ss=%d port=%u\n",
	                id, native_usb_stats[7], gSuperSpeed ? 1 : 0, (unsigned)gActivePortMux);

	/* Attach PMIC GLINK channel (tries SoCCP/ADSP channel via ADSP GLINK router) */
	if (!gHostProbe && wuji_adsp_channel) {
		static const WujiAdspClient kCli = { pmicOnState, pmicOnRx };
		gPmicCh = wuji_adsp_channel("PMIC_RTR_ADSP_APPS", 1024U, 8U, 0, &kCli, nullptr);
	}

	/* Default usb-host-only=1 on macOS desktop so a charging/PC cable on one Type-C port
	 * never tears down AppleUSBXHCI Host Mode for docks/mice/keyboards on the other port! */
	uint32_t hostOnlyArg = 1U;
	(void)PE_parse_boot_argn("usb-host-only", &hostOnlyArg, sizeof(hostOnlyArg));
	gHostOnly = gHostProbe || (hostOnlyArg != 0U);

	/* Default to Host Mode on macOS desktop */
	wantRole(kRoleHost);

	uint32_t emptyScanTicks = 0U;
	unsigned lastHint = 0U;
	UsbTree lastTree = {};
	unsigned reportTicks = 0U;
	for (;;) {
		IOLockLock(gRoleLock);
		int target = gRoleWanted;
		if (target == gRoleApplied) {
			const bool asleep = (__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U) != 0U;
			uint64_t dl = 0;
			clock_interval_to_deadline(asleep ? 5000U : 500U, NSEC_PER_MSEC, &dl);
			IOLockSleepDeadline(gRoleLock, &gRoleWanted, dl, THREAD_UNINT);
			target = gRoleWanted;
		}
		IOLockUnlock(gRoleLock);

		if (target != gRoleApplied) {
			if (gRoleApplied != kRoleNone) leaveRole(gRoleApplied);
			if (target == kRoleHost) enterHostRole();
			else if (target == kRoleDevice) enterDeviceRole();
			if (gHostProbe && !gHostObj) {
				baldur_boot_log("BALDUR-USB: stop, no host stage=%d registered=%u interrupts=%u\n",
				                (int)native_usb_stats[0], native_usb_stats[52], native_usb_stats[11]);
				BaldurUsbNub::route(nullptr);
				thread_terminate(current_thread());
				return;
			}
			gRoleApplied = target;
			if (gSharedDp && target == kRoleHost && gHostObj) {
				__atomic_store_n(&gSharedHostReady, 1U, __ATOMIC_RELEASE);
				baldur_boot_log("BALDUR-DP: USB2 host ready, port0 automatic AUX enabled\n");
				baldur_dp_usb_host_ready();
			}
			emptyScanTicks = 0U;
			lastHint = 0U;
			native_usb_stats[44] = (uint32_t)gRoleApplied | ((uint32_t)target << 8) | ((uint32_t)gCoreRole << 16);
			native_usb_stats[45] = native_usb_stats[45] + 1U;
		} else if (gRoleApplied == kRoleHost && gHostObj) {
			UsbTree tree = {};
			walkHostTreePower(gHostObj, 0, gHostProbe ? &tree : nullptr);
			// Each empty route gets five polls to enumerate, including the
			// alternate route when a UCSI hint did not produce a USB device.
			if (gCore.va && __atomic_load_n(&gDpModeActive, __ATOMIC_ACQUIRE) == 0U) {
				const uint32_t capLen = gCore.va[0] & 0xFFU;
				const volatile uint32_t *op = (capLen >= 0x20U && capLen <= 0x100U && !(capLen & 3U))
				                            ? (gCore.va + capLen / 4U) : (gCore.va + 0x20U / 4U);
				const uint32_t portsc1 = op[0x400U / 4U];
				const uint32_t portsc2 = (gCore.va[1] >> 24) >= 2U ? op[0x410U / 4U] : 0U;
				native_usb_stats[47] = op[0];
				native_usb_stats[48] = op[1];
				native_usb_stats[49] = portsc1;
				native_usb_stats[50] = portsc2;
				const uint32_t pls1 = (portsc1 >> 5) & 0xFU;
				const bool connected = ((portsc1 | portsc2) & 1U) != 0U;
				const bool hasDevice = connected ||
				                       (!gHostProbe && ((portsc1 & (1U << 4)) != 0U || pls1 == 7U));
				static bool sPrevConnected = false;
				if (gHostProbe && (!reportTicks || connected != sPrevConnected ||
				                   memcmp(&tree, &lastTree, sizeof(tree)))) {
					baldur_boot_log("BALDUR-USB: mux=%u cmd=%08x sts=%08x p1=%08x p2=%08x reg=%u irq=%u "
					                "ports=%u hubs=%u devices=%u interfaces=%u hid=%u\n",
					                (unsigned)baldur_usb_get_port_mux(), op[0], op[1], portsc1, portsc2,
					                native_usb_stats[52], native_usb_stats[11], tree.ports, tree.hubs,
					                tree.devices, tree.interfaces, tree.hid);
					gHostNub->publishIrqs();
					gHostNub->setProperty("BaldurPortMux", (unsigned)baldur_usb_get_port_mux(), 32);
					gHostNub->setProperty("BaldurUSBCMD", op[0], 32);
					gHostNub->setProperty("BaldurUSBSTS", op[1], 32);
					gHostNub->setProperty("BaldurPORTSC1", portsc1, 32);
					gHostNub->setProperty("BaldurPORTSC2", portsc2, 32);
					gHostNub->setProperty("BaldurUSBPorts", tree.ports, 32);
					gHostNub->setProperty("BaldurUSBHubs", tree.hubs, 32);
					gHostNub->setProperty("BaldurUSBDevices", tree.devices, 32);
					gHostNub->setProperty("BaldurUSBInterfaces", tree.interfaces, 32);
					gHostNub->setProperty("BaldurUSBHID", tree.hid, 32);
					lastTree = tree;
				}
				reportTicks = (reportTicks + 1U) % 20U;
				if (connected != sPrevConnected) {
					sPrevConnected = connected;
					if (connected && gHostNub) gHostNub->kickPoll();
					baldur_boot_log("BALDUR-USB: root port=%u conn=%d p1=0x%08x p2=0x%08x irqs=%u\n",
					                (unsigned)baldur_usb_get_port_mux(), sPrevConnected ? 1 : 0,
					                portsc1, portsc2, native_usb_stats[11]);
				}
				const bool ucsiPinned0 = gUcsi.conns[1].valid && gUcsi.conns[1].connected &&
				    (gUcsi.conns[1].partner == kUcsiPartnerUfp || gUcsi.conns[1].partner == kUcsiPartnerCableUfp || gUcsi.conns[1].power_dir == 1U);
				const bool ucsiPinned1 = gUcsi.conns[2].valid && gUcsi.conns[2].connected &&
				    (gUcsi.conns[2].partner == kUcsiPartnerUfp || gUcsi.conns[2].partner == kUcsiPartnerCableUfp || gUcsi.conns[2].power_dir == 1U);
				const unsigned pick = fixedPort ? defPort + 1U : __atomic_load_n(&gHostConnector, __ATOMIC_ACQUIRE);
				const unsigned current = (unsigned)baldur_usb_get_port_mux() + 1U;
				const unsigned targetPort = gHostProbe ?
				    hostConnector(current, pick, tree, portsc1, portsc2, fixedPort, lastHint) : 0U;
				if (targetPort) {
					emptyScanTicks = 0U;
					if (current != targetPort) {
						baldur_usb_set_port_mux((uint8_t)(targetPort - 1U));
						if ((targetPort - 1U) == 1U && (!gHostProbe || !sideFsaReady)) {
							if (baldur_fsa4480_set_mode(1U, 0U, false) == 0) sideFsaReady = true;
						}
						baldur_boot_log("BALDUR-USB: UCSI route %u -> %u mux=%u p1=%08x p2=%08x\n",
						                current, targetPort, (unsigned)baldur_usb_get_port_mux(), portsc1, portsc2);
						reportTicks = 0U;
					}
				} else if (!gHostProbe && (hasDevice || ucsiPinned0 || ucsiPinned1)) {
					emptyScanTicks = 0U;
				} else if (++emptyScanTicks >= 5U) {
					emptyScanTicks = 0U;
					const uint8_t nextPort = (baldur_usb_get_port_mux() == 0U) ? 1U : 0U;
					baldur_usb_set_port_mux(nextPort);
					if (!gHostProbe) {
						(void)baldur_fsa4480_set_mode(nextPort, 0U, false);
					} else {
						if (nextPort == 1U && !sideFsaReady &&
						    baldur_fsa4480_set_mode(1U, 0U, false) == 0) {
							sideFsaReady = true;
						}
						reportTicks = 0U;
					}
				}
			}
		}
		if (gPmicCh && wuji_adsp_channel_is_up && wuji_adsp_channel_is_up(gPmicCh)) {
			uint8_t out[QCOM_UCSI_MAX_MESSAGE];
			uint32_t n = ucsi_tick(&gUcsi, out);
			if (n && wuji_adsp_send) (void)wuji_adsp_send(gPmicCh, out, n);
		}
	}
}

} /* namespace */

/* The battery driver runs on this edge's sole worker. Retry -1 next
 * tick when the remote has advertised another receive intent. */
extern "C" int
baldur_soccp_send(const void *data, uint32_t len)
{
	SoccpPan *s = gSoccpSender;
	if (!s || !s->channel->up) return QcomGlinkNotOpen;
	if (!data || len < 12U) return QcomGlinkArgument;
	const int rc = qcom_glink_send(&s->link, s->channel, data, len);
	if (!rc) ++s->batteryTx;
	return rc;
}

extern "C" void
baldur_usb_set_port_mux(uint8_t port)
{
	const bool side = (port != 0U);
	const int rc = baldur_tlmm_config_gpio(BALDUR_USB_HS_PORT_SEL_GPIO, true, side, 0U, 1U);
	if (rc) {
		baldur_boot_log("BALDUR-USB: GPIO30 mux=%u failed rc=%d\n", (unsigned)port, rc);
		return;
	}
	__atomic_store_n(&gActivePortMux, side ? 1U : 0U, __ATOMIC_RELEASE);
}

extern "C" uint8_t
baldur_usb_get_port_mux(void)
{
	return __atomic_load_n(&gActivePortMux, __ATOMIC_ACQUIRE);
}

extern "C" int
baldur_fsa4480_set_mode(uint8_t port, uint8_t mode, bool reverse)
{
	const uint8_t addr = (port == 0U) ? BALDUR_FSA4480_ADDR_BOTTOM : BALDUR_FSA4480_ADDR_SIDE;
	if (baldur_i2c_ensure_bus(BALDUR_I2C_BUS_5_USBC, 400U) != 0) return -ENODEV;
	/* Patch 0134: ALWAYS keep FSA4480_ENABLE_USB (0x18) set even in 4-lane DP modes C/E
	 * so USB 2.0 hubs/keyboards inside USB-C monitors stay connected! */
	uint8_t en  = kFsaEnableDev | kFsaEnableUsb;
	uint8_t sel = kFsaSelUsb;
	if (mode != 0U && port == 0U) {
		en |= kFsaEnableSbu;
		if (reverse) sel |= kFsaSelSbuRev;
	}
	int rc = baldur_i2c_reg_write8(BALDUR_I2C_BUS_5_USBC, addr, kFsaRegSwSelect, sel);
	if (rc == 0) rc = baldur_i2c_reg_write8(BALDUR_I2C_BUS_5_USBC, addr, kFsaRegSwEnable, en);
	return rc;
}

extern "C" void
baldur_usb_phy_lock(void)
{
	if (gUsbDpPhyLock) IOLockLock(gUsbDpPhyLock);
}

extern "C" void
baldur_usb_phy_unlock(void)
{
	if (gUsbDpPhyLock) IOLockUnlock(gUsbDpPhyLock);
}

extern "C" void
baldur_usb_phy_transition_begin(void)
{
	__atomic_add_fetch(&gUsbPhyTransition, 1U, __ATOMIC_ACQ_REL);
}

extern "C" void
baldur_usb_phy_transition_end(void)
{
	__atomic_sub_fetch(&gUsbPhyTransition, 1U, __ATOMIC_ACQ_REL);
}

static void
setUtmiPipeLocked(bool utmi_as_pipe)
{
	if (!gScratch.va) return;
	/* Kaanapali patch 0213: idempotent, glitch-free UTMI <-> PIPE clock mux transition */
	volatile uint32_t *cfg = gScratch.va + kQsGenCfg / 4U;
	constexpr uint32_t kPipeUtmiClkDis    = (1U << 8);
	constexpr uint32_t kPipe3PhystatusSw  = (1U << 3);
	constexpr uint32_t kPipeUtmiClkSel    = (1U << 0);
	constexpr uint32_t kPipeMuxMask       = kPipeUtmiClkDis | kPipe3PhystatusSw | kPipeUtmiClkSel;
	const uint32_t want = utmi_as_pipe ? (kPipeUtmiClkSel | kPipe3PhystatusSw) : 0U;
	if ((*cfg & kPipeMuxMask) == want) return;
	baldur_usb_phy_transition_begin();
	*cfg |= kPipeUtmiClkDis;
	barrier();
	IODelay(200);
	if (utmi_as_pipe) *cfg |= (kPipeUtmiClkSel | kPipe3PhystatusSw);
	else              *cfg &= ~(kPipeUtmiClkSel | kPipe3PhystatusSw);
	barrier();
	IODelay(200);
	*cfg &= ~kPipeUtmiClkDis;
	barrier();
	baldur_usb_phy_transition_end();
}

extern "C" void
baldur_dwc3_set_utmi_pipe(bool utmi_as_pipe)
{
	baldur_usb_phy_lock();
	setUtmiPipeLocked(utmi_as_pipe);
	baldur_usb_phy_unlock();
}

extern "C" int
baldur_qmp_set_dp_mode(bool dp_active, bool four_lane, bool reverse)
{
	if (!gPhyMuxLock || !gUsbDpPhyLock) return -ENODEV;
	if (gSharedDp) return -EBUSY; /* Never change the xHCI PIPE clock for AUX. */
	IOLockLock(gPhyMuxLock);
	baldur_usb_phy_lock();
	__atomic_store_n(&gDpModeActive, dp_active ? 1U : 0U, __ATOMIC_RELEASE);
	__atomic_store_n(&gDpFourLane, four_lane ? 1U : 0U, __ATOMIC_RELEASE);
	__atomic_store_n(&gDpReverse, reverse ? 1U : 0U, __ATOMIC_RELEASE);

	/* Kaanapali patch 0213: switch DWC3 off PIPE clock BEFORE powering down USB PCS for 4-lane DP */
	if (dp_active && four_lane) {
		setUtmiPipeLocked(true);
	}
	if (gQmpPhy.va) {
		/* QMP v8 COM_TYPEC_CTRL (0x010): bit 0 = reverse orientation */
		baldur_usb_phy_transition_begin();
		volatile uint32_t *com = gQmpPhy.va + BALDUR_QMP8_COM_OFF / 4U;
		uint32_t mode = dp_active ? (four_lane ? 2U : 3U) : 1U; /* 1=USB, 2=DP4, 3=USB+DP2 */
		com[BALDUR_QMP_COM_PHY_MODE_CTRL / 4U] = mode;
		com[BALDUR_QMP_COM_TYPEC_CTRL / 4U] = reverse ? 1U : 0U;
		barrier();
		baldur_usb_phy_transition_end();
	}
	if (!dp_active && gSuperSpeed) {
		setUtmiPipeLocked(false);
	}
	baldur_usb_phy_unlock();
	IOLockUnlock(gPhyMuxLock);
	return 0;
}

/* The HS-only host leaves the USB3 PCS alone and runs on UTMI-as-PIPE.
 * Recheck the clock source before each AUX probe (board patch 0213).
 * GPIO30 and the host interrupt path do not take this lock. */
extern "C" bool
baldur_usb_aux_acquire(uint32_t *rails)
{
	if (!gSharedDp || !rails || !__atomic_load_n(&gSharedHostReady, __ATOMIC_ACQUIRE)) return false;
	IOLockLock(gPhyMuxLock);
	const uint32_t cfg = gScratch.va[kQsGenCfg / 4U];
	*rails = native_usb_stats[9];
	if (gHostProbe && !gSuperSpeed && !gQmpPhy.va && (cfg & 0x109U) == 9U && *rails == 0xfU)
		return true;
	IOLockUnlock(gPhyMuxLock);
	baldur_boot_log("BALDUR-DP: shared AUX deferred QSCRATCH=%08x rails=%x\n", cfg, *rails);
	return false;
}

extern "C" void
baldur_usb_aux_release(void)
{
	IOLockUnlock(gPhyMuxLock);
}

extern "C" void
baldur_usb_dp_start(void)
{
	if (__atomic_exchange_n(&gUsbStarted, 1U, __ATOMIC_ACQ_REL)) return;
	gPhyMuxLock   = IOLockAlloc();
	gRoleLock     = IOLockAlloc();
	gUsbDpPhyLock = IOLockAlloc();

	uint32_t cdc = 1U, port = ~0U;
	(void)PE_parse_boot_argn("baldur-usb-cdc", &cdc, sizeof(cdc));
	uint32_t usbArg = 0U, dp = 0U, pm = 1U, battery = 1U;
	(void)PE_parse_boot_argn("usb", &usbArg, sizeof(usbArg));
	const bool explicitDp = PE_parse_boot_argn("dp", &dp, sizeof(dp));
	(void)PE_parse_boot_argn("tb-pm", &pm, sizeof(pm));
	(void)PE_parse_boot_argn("baldur-battery", &battery, sizeof(battery));
	gHostProbe = (usbArg == 2U);

	gSoccpBattery = pm && battery;
	uint32_t uc = 1U;
	(void)PE_parse_boot_argn("tb-uc", &uc, sizeof(uc));
	/* One PMIC_RTR_SOCCP_APPS worker demuxes UCSI, PAN and battery.
	 * usb=2 never enables the USB3 PCS. dp=0 retains USB-only operation.
	 * Keep all legacy SS/device modes and CDC isolated from AUX. */
	const bool allowed = pm && !cdc && gPhyMuxLock && gRoleLock && gUsbDpPhyLock;
	gSoccpUcsi = allowed && gHostProbe && uc && dp <= 2U;
	if (!explicitDp && gSoccpUcsi) dp = 2U;
	gSharedDp = gSoccpUcsi && dp != 0U;
	gSoccpPan = gSharedDp || (allowed && !usbArg && dp && dp <= 2U);
	if (dp && !gSoccpPan)
		baldur_boot_log("BALDUR-DP: need tb-pm=1 baldur-usb-cdc=0 dp=1/2 usb=0 or usb=2 tb-uc=1\n");
	if (gSoccpPan && dp == 2U) baldur_dp_start(gSharedDp);
	if (gSoccpPan || gSoccpBattery || gSoccpUcsi) {
		thread_t worker = nullptr;
		soccpStatus("delayed", 0);
		const kern_return_t kr = kernel_thread_start(soccpThread, nullptr, &worker);
		if (kr == KERN_SUCCESS) {
			thread_deallocate(worker);
			baldur_boot_log("BALDUR-PM: SoCCP in %us, battery=%d dp=%u\n",
			                soccpDelayMs() / 1000U, gSoccpBattery ? 1 : 0, gSoccpPan ? dp : 0U);
		} else soccpStatus("thread-start", kr);
	} else soccpStatus("disabled", 0);

	if (cdc == 2U && baldur_usb_cdc_port_ready &&
	    PE_parse_boot_argn("cdc-port", &port, sizeof(port)) && port <= 1U) {
		thread_t th = nullptr;
		if (kernel_thread_start(cdcPortWorker, reinterpret_cast<void *>(static_cast<uintptr_t>(port)), &th) == KERN_SUCCESS) {
			thread_deallocate(th);
		} else {
			baldur_usb_cdc_port_ready("port-thread");
		}
		return;
	}
	if (!gRoleLock || !gPhyMuxLock || !gUsbDpPhyLock) {
		baldur_boot_log("BALDUR-USB: cannot allocate controller locks\n");
		return;
	}
	if (usbArg != 0U) {
		thread_t th = nullptr;
		if (kernel_thread_start(usbWorkerThread, nullptr, &th) == KERN_SUCCESS) {
			thread_deallocate(th);
		} else {
			baldur_boot_log("BALDUR-USB: host thread start failed\n");
		}
	}
}
