/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * TB323FU SoCCP PMIC_RTR_SOCCP_APPS. Only the GLINK worker owns this object.
 * SM8350 wire IDs, TB323FU Linux patches 0107 (sign) and 0132 (FCC).
 * The sole write is a lower battery FCC, or returning our own override.
 */
#ifndef BALDUR_BATTERY_PROTOCOL_H
#define BALDUR_BATTERY_PROTOCOL_H
#include <stdint.h>

/* R171 bypass-charging SoC policy (shared by kernel BaldurBatteryClient.h & host tests).
 * - Below minPct (default 50%) with screen ON: stay on normal fast charge.
 * - Below max(80%, minPct) with screen OFF: stay on normal fast charge (DEF-PD-04).
 * - While already holding bypass, apply 2% downward hysteresis to avoid 49%<->50% chatter,
 *   while replugging below minPct (alreadyHolding==false) always fast-charges immediately.
 */
static inline bool baldur_pd_should_enable(bool autoEnabled, int minPct, int percent,
                                           bool screenOff, bool alreadyHolding) {
    if (!autoEnabled || percent < 0) return false;
    if (minPct < 0) minPct = 0;
    if (minPct > 95) minPct = 95;
    if (screenOff) {
        const int enterPct = (minPct > 80) ? minPct : 80;
        const int exitPct = (enterPct >= 2) ? (enterPct - 2) : 0;
        return alreadyHolding ? (percent >= exitPct) : (percent >= enterPct);
    }
    if (minPct == 0) return true;
    const int exitPct = (minPct >= 2) ? (minPct - 2) : 0;
    return alreadyHolding ? (percent >= exitPct) : (percent >= minPct);
}

struct BaldurBatteryProtocol {
    int percent, charging, external, millivolts, milliamps;
    uint32_t requests, replies, successes, timeouts, lastOp, lastProperty;
    int lastStatus;
    enum : uint32_t {
        Owner = 32778, RequestResponse = 1, BatteryGet = 0x30, BatterySet = 0x31, UsbGet = 0x32,
        ReplyTicks = 50, RetryTicks = 100, PollTicks = 250, HoldUA = 100000
    };
    enum Field : uint32_t {
        Capacity, Status, Online, Voltage, Current, Temperature, UsbVoltage,
        UsbCurrent, UsbType, Adapter, Maximum, Limit, Count
    };
    uint32_t field, waitTicks, pauseTicks, valid, raw[Count];
    uint32_t pending, saved, writes, stable, held, deficit, retries, cooldown;
    uint32_t path, ownerPath, backoff, deficitTrips;
    int setResult;
    bool enabled, restoring, changed, bootChecked;
    const char *state;

    static inline uint32_t load32(const uint8_t *p) {
        return uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
               (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
    }
    bool has(Field f) const { return valid & (1u << f); }
    int value(Field f) const { return has(f) ? int32_t(raw[f]) : INT32_MIN; }

    void receive(const void *data, uint32_t len) {
        if (!waitTicks || !data || len < 24u) return;
        const uint8_t *p = static_cast<const uint8_t *>(data);
        if (load32(p) != Owner || load32(p + 4) != RequestResponse ||
            load32(p + 8) != lastOp || load32(p + 12) != lastProperty) return;
        ++replies;
        waitTicks = 0;
        lastStatus = int32_t(load32(p + 20));
        // Even a successful SET must be followed by a fresh independent GET.
        if (lastOp == BatterySet) { setResult = lastStatus; return; }
        if (!lastStatus) {
            raw[field] = load32(p + 16);
            if (field == Capacity && raw[Capacity] > 10000u) lastStatus = -4;
            else valid |= 1u << field;
        }
        ++field;
    }

    // A complete poll is the decision boundary. Never change USB ICL,
    // SOC thresholds, PD negotiation, temperature limits or data roles.
    const char *policy() {
        int fcc = value(Limit), max = value(Maximum), uv = value(UsbVoltage);
        const bool pd = (path == 1 || path == 2) && external == 1 && uv >= 6000000 && uv <= 22000000;
        const bool measured = milliamps != INT32_MIN && millivolts > 0;
        // The stock PPS adapter reports 0 uA in USB3 even while the
        // cell takes +9.6 A. Never infer input power from this field.
        // Verify a PD sink AND measured high VBUS. With zero current,
        // also require explicit adapter type PD, PD_DRP or PD_PPS.
        const int adapter = value(Adapter), input = value(UsbCurrent);
        const bool fast = pd && measured &&
            (input > 0 || (input == 0 && adapter >= 6 && adapter <= 8));
        if (cooldown) --cooldown;
        /* DEF-PD-01: recover an orphan 100 mA FCC left in SoCCP across a hot reset. */
        if (!saved && !bootChecked && has(Limit) && has(Maximum) && has(Temperature)) {
            bootChecked = true;
            const int temp = value(Temperature);
            if (fcc == int(HoldUA) && max > int(HoldUA) && max <= 30000000 &&
                temp >= 1500 && temp <= 4300) {
                saved = uint32_t(max);
                restoring = true;
                retries = backoff = 0;
            }
        }
        if (saved) {
            if (fcc <= 0 || max <= 0) {
                // A missing limit during detach does not release our override.
                restoring = true;
                held = 0;
                return "restore-wait";
            }
            if (fcc != int(HoldUA)) {
                // The original value is back, or firmware took ownership.
                bool ok = fcc == int(saved) ||
                    (max > int(HoldUA) && uint32_t(max) < saved && fcc == max);
                bool wasRestoring = restoring;
                saved = ownerPath = retries = deficit = held = backoff = 0;
                restoring = false;
                if (!wasRestoring || !ok) cooldown = 12;
                return ok ? (wasRestoring ? "restored" : "not-applied") : "external-change";
            }
            if (!enabled || !fast || path != ownerPath)
                restoring = true;
            // A sustained deficit means the adapter cannot cover this load.
            // Only count deficit while actively holding/limiting on the same fast PD path,
            // never during physical detach/restore (avoids fake 62s cooldown on replug).
            if (!restoring && fast && path == ownerPath) {
                if (milliamps != INT32_MIN && milliamps < -500) {
                    deficit = 3;
                } else if (milliamps != INT32_MIN && milliamps < -300) {
                    ++deficit;
                } else {
                    deficit = 0;
                }
                if (deficit >= 3) {
                    restoring = true;
                    if (deficitTrips < 5u) ++deficitTrips;
                    const unsigned shift = deficitTrips > 1u ? (deficitTrips - 1u < 4u ? deficitTrips - 1u : 4u) : 0u;
                    cooldown = 12u << shift;
                }
            } else {
                deficit = 0;
            }
            if (restoring) {
                held = 0;
                /* DEF-PD-02: clamp restore target to current firmware max if JEITA lowered it. */
                if (fcc != int(HoldUA) || max <= int(HoldUA)) return "restore-wait";
                const uint32_t target = uint32_t(max) < saved ? uint32_t(max) : saved;
                // After three attempts without a matching
                // readback, wait twelve polls. Recheck actual FCC and
                // the firmware maximum before each subsequent retry.
                if (retries >= 3) {
                    if (++backoff <= 12) return "restore-backoff";
                    backoff = 0;
                }
                pending = target;
                return "restoring";
            }
            if (milliamps >= -300 && milliamps <= 300) {
                if (held < 3) ++held;
            } else held = 0;
            return held >= 3 ? "holding" : "limited";
        }
        if (deficitTrips >= 3u) {
            stable = 0;
            return !enabled ? "monitor" : !pd ? "no-fast-pd" : "adapter-weak";
        }
        if (enabled && !cooldown && fast && charging == 1 && milliamps > 300 &&
            fcc > int(HoldUA) && fcc <= max && max <= 30000000) {
            if (++stable >= 2) {
                stable = 0;
                pending = HoldUA;
                return "applying";
            }
            return "qualifying";
        }
        stable = 0;
        return !enabled ? "monitor" : !pd ? "no-fast-pd" : cooldown ? "backoff" : "waiting";
    }

    // One outstanding request. Keep the lock-free hotplug pump responsive.
    bool tick(int up, int (*send)(const void *, uint32_t), bool enable = false, unsigned sink = 0) {
        if (sink != path) {
            deficitTrips = 0;
        }
        if (!up || enable != enabled || sink != path) {
            enabled = enable;
            path = sink;
            stable = pauseTicks = pending = 0;
            if (saved) { restoring = true; retries = backoff = 0; }
            changed = true;
        }
        if (!up) {
            field = valid = waitTicks = 0;
            return false;
        }
        if (pauseTicks && --pauseTicks) return false;
        if (waitTicks) {
            if (--waitTicks) return false;
            ++timeouts;
            lastStatus = -3;
            if (lastOp != BatterySet) ++field;
            else setResult = -3;
        }
        if (changed) {
            field = valid = 0;
            changed = false;
        }
        if (field && !has(Capacity) && !saved) {
            field = valid = stable = 0;
            pauseTicks = RetryTicks;
            return false;
        }
        if (field == Count) {
            percent = has(Capacity) ? int(raw[Capacity] / 100u) : -1;
            charging = has(Status) && raw[Status] >= 1u && raw[Status] <= 4u
                       ? int(raw[Status] == 1u) : -1;
            external = has(Online) && raw[Online] <= 2u ? int(raw[Online] != 0u) : -1;
            millivolts = value(Voltage) > 0 ? int(raw[Voltage] / 1000u) : 0;
            milliamps = value(Current) != INT32_MIN ? -(value(Current) / 1000) : INT32_MIN;
            state = policy();
            field = 0;
            pauseTicks = pending ? 0 : PollTicks;
            if (percent < 0) return false;
            ++successes;
            return true;
        }

        // Little-endian ARM64. A nonzero pending value always targets BAT10.
        static const uint8_t properties[Count] = {4, 0, 0, 7, 9, 12, 1, 3, 6, 7, 11, 10};
        if (!field && !pending) valid = 0;
        lastOp = pending ? BatterySet :
            (field == Online || (field >= UsbVoltage && field <= Adapter)) ? UsbGet : BatteryGet;
        lastProperty = pending ? 10 : properties[field];
        const uint32_t packet[6] = {Owner, RequestResponse, lastOp, 0, lastProperty, pending};
        const int rc = send(packet, sizeof(packet));
        if (rc) {
            lastStatus = rc;
            // A busy ring has not accepted the request. Requalify a
            // deferred SET with new readings rather than sending it late.
            if (pending || rc != -1) {
                field = valid = stable = pending = 0;
                pauseTicks = RetryTicks;
            }
            return false;
        }
        waitTicks = ReplyTicks;
        ++requests;
        if (pending) {
            if (pending == HoldUA) {
                saved = raw[Limit];
                ownerPath = path;
            } else ++retries;
            setResult = -5; // submitted, no matching response yet
            ++writes;
            pending = valid = 0;
        }
        return false;
    }
};
#endif
