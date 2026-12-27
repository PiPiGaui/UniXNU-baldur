// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB323FU battery gauge -> IOPMPowerSource. The PMIC owns charging.
#include <stdint.h>
#include <sys/sysctl.h>
#include <kern/clock.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
#include <IOKit/pwr_mgt/IOPMPrivate.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#endif
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>

extern "C" volatile uint32_t baldur_screen_state __attribute__((weak_import));

class BaldurBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(BaldurBattery)

    // updateStatus copies every cached key to the registry. Invalidate both
    // copies if a later gauge snapshot lacks an optional measurement.
    void forget(const OSSymbol *key)
    {
        if (key && properties->getObject(key)) {
            properties->removeObject(key);
            removeProperty(key);
            settingsChangedSinceUpdate = true;
        }
    }

#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    int rootAC = -1;
#endif
    int lastPercent = -1, lastCharging = -1, lastExternal = -1;
    uint64_t lastPublishAbs = 0ULL;

public:
    void publish(int percent, int charging, int external, int millivolts, int milliamps)
    {
        const bool first = lastPercent < 0;
        if (first) {
            setBatteryInstalled(true);
            // Normalized capacity pair. No raw mAh, design capacity or
            // battery health can be inferred from a percentage alone.
            setMaxCapacity(100);
            setTimeRemaining(0xffff); // Smart Battery unknown time
        }
        setCurrentCapacity(static_cast<unsigned>(percent));
        if (charging >= 0) setIsCharging(charging != 0);
        else forget(chargingKey);
        if (external >= 0) setExternalConnected(external != 0);
        else forget(externalConnectedKey);
        // A connected source need not be able to charge the battery.
        if (external == 0 || charging == 1) setExternalChargeCapable(charging == 1);
        else forget(externalChargeCapableKey);
        if (millivolts > 0) setVoltage(static_cast<unsigned>(millivolts));
        else forget(voltageKey);
        if (milliamps != INT32_MIN) setAmperage(milliamps);
        else forget(amperageKey);

        // macOS powerd also uses this key when following a rising charge.
        if (const OSSymbol *raw = OSSymbol::withCString("AppleRawExternalConnected")) {
            if (external >= 0) setPSProperty(raw, external ? kOSBooleanTrue : kOSBooleanFalse);
            else forget(raw);
            raw->release();
        }
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
        // Synchronize the initial state too, including a boot on battery.
        if (external >= 0 && external != rootAC) {
            if (IOPMrootDomain *root = IOService::getPMRootDomain()) {
                UInt32 notification = kIOPMSetACAdaptorConnected;
                if (external) notification |= kIOPMSetValue;
                if (root->receivePowerNotification(notification) == kIOReturnSuccess)
                    rootAC = external;
            }
        }
#endif
        // On first match powerd must already see a complete registry snapshot.
        // While screen is off, throttle unchanged gauge refreshes to 30 s so powerd
        // is not woken every ~5.75 s for no-op battery samples.
        const bool stateChanged = first || lastPercent != percent ||
            lastCharging != charging || lastExternal != external;
        const bool asleep = (&baldur_screen_state != nullptr) &&
            ((__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U) != 0U);
        const uint64_t nowAbs = mach_absolute_time();
        uint64_t elapsedNs = 0ULL;
        if (lastPublishAbs != 0ULL && nowAbs > lastPublishAbs) {
            absolutetime_to_nanoseconds(nowAbs - lastPublishAbs, &elapsedNs);
        }
        if (stateChanged || !asleep || lastPublishAbs == 0ULL || elapsedNs >= 30ULL * NSEC_PER_SEC) {
            updateStatus();
            lastPublishAbs = nowAbs;
        }
        if (first) registerService();
        if (lastPercent != percent || lastCharging != charging || lastExternal != external) {
            IOLog("BALDUR Battery: %d%% charging=%d external=%d\n", percent, charging, external);
            lastPercent = percent;
            lastCharging = charging;
            lastExternal = external;
        }
    }
};

OSDefineMetaClassAndStructors(BaldurBattery, IOPMPowerSource)

// Read-only registry snapshot. Control is an administrator-only boolean.
// The firmware and the single GLINK worker retain ownership of all values.
static BaldurBattery *source;
static int baldurPdAuto;
static int baldurPdMinPct = 50;
static int baldurPdMinPctInit = 0;
static int gBaldurExtPower = -1; /* -1=unknown(treat as AC at boot), 0=battery, 1=external(AC/charging/bypass) */
static int gBaldurPdBypass = 0;  /* 1=PD auto-bypass holding/limited */
static int gBaldurBattMv = 0;
static int gBaldurBattMa = INT32_MIN;

extern "C" int
baldur_power_source_state(void)
{
    return __atomic_load_n(&gBaldurExtPower, __ATOMIC_ACQUIRE);
}

extern "C" int
baldur_power_bypass_active(void)
{
    return __atomic_load_n(&gBaldurPdBypass, __ATOMIC_ACQUIRE);
}

extern "C" void
baldur_battery_last_mv_ma(int *mv, int *ma)
{
    if (mv) *mv = __atomic_load_n(&gBaldurBattMv, __ATOMIC_ACQUIRE);
    if (ma) *ma = __atomic_load_n(&gBaldurBattMa, __ATOMIC_ACQUIRE);
}
static int pdAutoControl SYSCTL_HANDLER_ARGS
{
    (void)oidp; (void)arg1; (void)arg2;
    int value = __atomic_load_n(&baldurPdAuto, __ATOMIC_ACQUIRE), changed = 0;
    if (req->newptr && req->newlen != sizeof(value)) return EINVAL;
    int err = sysctl_io_number(req, value, sizeof(value), &value, &changed);
    if (err || !changed) return err;
    if (value != 0 && value != 1) return EINVAL;
    __atomic_store_n(&baldurPdAuto, value, __ATOMIC_RELEASE);
    return 0;
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_pd_auto, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, pdAutoControl, "I", "Maintain low battery current on negotiated PD fast input");

static int pdMinPctControl SYSCTL_HANDLER_ARGS
{
    (void)oidp; (void)arg1; (void)arg2;
    int value = __atomic_load_n(&baldurPdMinPct, __ATOMIC_ACQUIRE), changed = 0;
    if (req->newptr && req->newlen != sizeof(value)) return EINVAL;
    int err = sysctl_io_number(req, value, sizeof(value), &value, &changed);
    if (err || !changed) return err;
    if (value < 0 || value > 95) return EINVAL;
    __atomic_store_n(&baldurPdMinPct, value, __ATOMIC_RELEASE);
    return 0;
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_pd_min_pct, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, pdMinPctControl, "I", "Minimum SoC percent before screen-on PD bypass activates (0..95, default 50)");

// Called by the single battery worker, outside the GLINK receive callback.
// Missing fields: charging/external -1, voltage 0, current INT32_MIN.
// Keep the last valid sample across a failed read. A measured 0% is valid.
extern "C" void baldur_cpufreq_wake_now(void) __attribute__((weak_import));
extern "C" void baldur_pm_state_notify(void) __attribute__((weak_import));

extern "C" int baldur_battery_publish(int percent, int charging, int external,
                                      int millivolts, int milliamps)
{
    if (percent < 0 || percent > 100) return -22;
    if (charging < 0 || charging > 1) charging = -1;
    if (external < 0 || external > 1) external = -1;
    // Status and USB online are separate reads. If a cable change straddles
    // them, keep the gauge reading but wait for a consistent power state.
    if (charging == 1 && external == 0) charging = external = -1;


    if (!source) {
        IOService *platform = IOService::getPlatform();
        if (!platform) return -19;
        BaldurBattery *battery = OSTypeAlloc(BaldurBattery);
        if (!battery) return -12;
        if (!battery->init() || !battery->attach(platform)) {
            battery->release();
            return -19;
        }
        source = battery;
        battery->release(); // The permanent platform attachment retains it.
    }
    if (millivolts > 0) __atomic_store_n(&gBaldurBattMv, millivolts, __ATOMIC_RELEASE);
    if (milliamps != INT32_MIN) __atomic_store_n(&gBaldurBattMa, milliamps, __ATOMIC_RELEASE);
    if (external >= 0) {
        const int nextExt = external ? 1 : 0;
        const int prevExt = __atomic_exchange_n(&gBaldurExtPower, nextExt, __ATOMIC_ACQ_REL);
        if (prevExt != nextExt) {
            if (&baldur_cpufreq_wake_now) baldur_cpufreq_wake_now();
            if (&baldur_pm_state_notify) baldur_pm_state_notify();
        }
    }
    source->publish(percent, charging, external, millivolts, milliamps);
    return 0;
}

#include "BaldurBatteryClient.h"
