// SPDX-License-Identifier: BSD-2-Clause-Patent
// BALDUR (TB323FU / SM8850P) macOS 27.3 FairPlay / Apple ID identity and
// built-in boot-arg defaults.
//
// 1. Defines strong PE_builtin_boot_args so Apple ID / Anisette / APNS / IDS /
//    AirPlay / Continuity daemons see kern.hv_vmm_present=0 (via XNU's
//    macos-vmm-present-proc-filter patch) and take the physical-Mac
//    FairPlayIOKit + SoftwareAES (0x899/0x89c/0x8a4) path instead of the VM
//    AVPIdentity path that fails with ADIProvisioningEnd -43004.
//    Rollback: pass `vmm-hide=none` on the boot command line.
// 2. Implements unixnu_dt_property_fallback() to answer serial-number,
//    mlb-serial-number, /chosen unique-device-id, and K114cAP product-id
//    (FairPlayIOKit-only) from SHA-256(label || /chosen unique-chip-id).
//    Rollback: `fp-identity=0` or `platform-serial=0`.
// 3. Publishes serial-number & mlb-serial-number onto IODeviceTree:/ during
//    native_baldur_services_start() and formats kern.unixnu_fairplay_diag.
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <libkern/OSAtomic.h>
#include <libkern/OSKextLibPrivate.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/crypto/sha2.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>

#include "BaldurFairPlayIdentity.h"

extern "C" boolean_t preemption_enabled(void);

extern "C" {
/* Strong board-builtin boot-arg defaults (command line always wins). */
char PE_builtin_boot_args[] =
#if defined(BALDUR_GPU_TRIAL)
    // Isolate the one-shot diagnostic from fence delivery, DCVS and the
    // watchdog reader. Keep the PERF vote until explicitly requested.
    "baldur-a840-perf=1 baldur-a840-bw=1 baldur-a840-irq=0 baldur-a840-watch=0 baldur-gpu-ifpc=1 "
#endif
#if defined(BALDUR_SLEEP_TRIAL)
    // Explicit requests only. The board checks OSI and the wake deadline
    // before SS3, falling back to WFI on a refusal or a short return.
    "platform-sleep=1 platform-sleep-psci=0x0200c354 platform-sleep-wake-after=12 "
    "noidle=1 darkwake=4097 baldur-a840-memnoc=1 baldur-a840-sleep-bw0=1 "
    "baldur-a840-gmu-init=1 "
#endif
    "vmm-hide=adid,fairplayd,fairplaydeviceidentityd,akd,corebrightnessd,apsd,"
    "identityservicesd,imagent,AirPlayXPCHelper,AirPlayUIAgent,sharingd,"
    "rapportd,ControlCenter,wifip2pd,Weather,WeatherWidget,mediaanalysisd,photoanalysisd,Photos "
    "aks-refkey=1";

extern volatile uint32_t native_aes_registered __attribute__((weak_import));
extern volatile uint32_t native_aes_fairplay_key_uses __attribute__((weak_import));
extern volatile uint32_t native_aes_fairplay_89c_uses __attribute__((weak_import));
extern volatile uint32_t native_aes_nonce_key_uses __attribute__((weak_import));
extern volatile uint32_t native_aes_unsupported_key __attribute__((weak_import));
extern volatile uint32_t native_aes_last_unsupported_selector __attribute__((weak_import));
extern volatile uint32_t native_aes_last_unsupported_bits __attribute__((weak_import));
extern volatile uint32_t native_aes_key_queries __attribute__((weak_import));
extern volatile uint32_t native_aes_refused_queries __attribute__((weak_import));
extern volatile uint32_t native_aes_last_refused_query __attribute__((weak_import));
extern volatile uint32_t native_aes_bad_requests __attribute__((weak_import));
extern volatile uint32_t native_vmm_hide_hits __attribute__((weak_import));
extern uint32_t native_aks_lock_state(void) __attribute__((weak_import));
extern int native_aks_ref_key_enabled(void) __attribute__((weak_import));
}

namespace {

OSData *volatile gAnswer[5];
volatile uint32_t gDtFallbackHits = 0;

bool fpEnabled()
{
    static int cached = -1;
    if (cached < 0) {
        unsigned value = 1;
        if (!PE_parse_boot_argn("fp-identity", &value, sizeof(value))) {
            value = 1;
        }
        cached = value ? 1 : 0;
    }
    return cached > 0;
}

bool platformSerialEnabled()
{
    static int cached = -1;
    if (cached < 0) {
        unsigned value = 1;
        if (!PE_parse_boot_argn("platform-serial", &value, sizeof(value))) {
            value = 1;
        }
        cached = value ? 1 : 0;
    }
    return cached > 0;
}

bool readChipId(uint64_t *chip)
{
    DTEntry chosen = nullptr;
    void const *value = nullptr;
    unsigned int size = 0;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) != kSuccess ||
        SecureDTGetProperty(chosen, "unique-chip-id", &value, &size) != kSuccess ||
        !value || size < sizeof(*chip)) {
        return false;
    }
    memcpy(chip, value, sizeof(*chip));
    return *chip != 0;
}

OSData *fpAnswer(enum baldur_fp_answer kind)
{
    if (OSData *ready = gAnswer[kind]) {
        return ready;
    }
    if (kind == BALDUR_FP_PRODUCT_ID) {
        OSData *made = OSData::withBytes(baldur_fp_product_id, sizeof(baldur_fp_product_id));
        if (made && !OSCompareAndSwapPtr(nullptr, made, (void *volatile *)&gAnswer[kind])) {
            made->release();
        }
        return gAnswer[kind];
    }
    uint64_t chip = 0;
    if (!readChipId(&chip)) {
        return nullptr;
    }
    const char *label = baldur_fp_device_id_label;
    size_t labelBytes = sizeof(baldur_fp_device_id_label) - 1;
    if (kind == BALDUR_FP_SERIAL) {
        label = baldur_fp_serial_label;
        labelBytes = sizeof(baldur_fp_serial_label) - 1;
    } else if (kind == BALDUR_FP_MLB) {
        label = baldur_fp_mlb_label;
        labelBytes = sizeof(baldur_fp_mlb_label) - 1;
    }

    uint8_t digest[SHA256_DIGEST_LENGTH];
    SHA256_CTX context;
    SHA256_Init(&context);
    SHA256_Update(&context, label, labelBytes);
    SHA256_Update(&context, &chip, sizeof(chip));
    SHA256_Final(digest, &context);

    uint8_t value[BALDUR_FP_SERIAL_BYTES];
    unsigned length = BALDUR_FP_DEVICE_ID_BYTES;
    if (kind == BALDUR_FP_SERIAL) {
        baldur_fp_serial_from_digest(digest, value);
        length = BALDUR_FP_SERIAL_BYTES;
    } else if (kind == BALDUR_FP_MLB) {
        baldur_fp_mlb_from_digest(digest, value);
        length = BALDUR_FP_MLB_BYTES;
    } else {
        baldur_fp_device_id_from_digest(digest, value);
    }
    memset(digest, 0, sizeof(digest));
    OSData *made = OSData::withBytes(value, length);
    memset(value, 0, sizeof(value));
    if (!made) {
        return nullptr;
    }
    if (!OSCompareAndSwapPtr(nullptr, made, (void *volatile *)&gAnswer[kind])) {
        made->release();
    }
    return gAnswer[kind];
}

} // namespace

extern "C" void baldur_fp_publish_platform_properties(void)
{
    if (!fpEnabled() || !platformSerialEnabled()) {
        return;
    }
    IOPlatformExpert *root = IOService::getPlatform();
    if (!root) {
        return;
    }
    bool publishedSerial = false;
    bool publishedMlb = false;
    if (const OSSymbol *serialSym = OSSymbol::withCString("serial-number")) {
        if (!root->getProperty(serialSym)) {
            if (OSData *serial = fpAnswer(BALDUR_FP_SERIAL)) {
                root->setProperty(serialSym, serial);
                publishedSerial = true;
            }
        }
        serialSym->release();
    }
    if (const OSSymbol *mlbSym = OSSymbol::withCString("mlb-serial-number")) {
        if (!root->getProperty(mlbSym)) {
            if (OSData *mlb = fpAnswer(BALDUR_FP_MLB)) {
                root->setProperty(mlbSym, mlb);
                publishedMlb = true;
            }
        }
        mlbSym->release();
    }
    printf("BALDUR FairPlay: platform identity published serial=%d mlb=%d\n",
           publishedSerial ? 1 : 0, publishedMlb ? 1 : 0);
}

extern "C" OSObject *unixnu_dt_property_fallback(const IORegistryEntry *entry,
                                                 const char *key,
                                                 const void *caller)
{
    if (!entry || !caller || !baldur_fp_key_wanted(key) || !fpEnabled()) {
        return nullptr;
    }
    const int isRoot = OSDynamicCast(IOPlatformExpertDevice, entry) != nullptr;
    if (baldur_fp_public_serial(key, isRoot, platformSerialEnabled() ? 1 : 0)) {
        OSData *ans = fpAnswer(BALDUR_FP_SERIAL);
        if (ans) {
            __atomic_fetch_add(&gDtFallbackHits, 1u, __ATOMIC_RELAXED);
        }
        return ans;
    }
    if (baldur_fp_public_mlb(key, isRoot, platformSerialEnabled() ? 1 : 0)) {
        OSData *ans = fpAnswer(BALDUR_FP_MLB);
        if (ans) {
            __atomic_fetch_add(&gDtFallbackHits, 1u, __ATOMIC_RELAXED);
        }
        return ans;
    }
    if (!preemption_enabled()) {
        return nullptr;
    }
    OSKextLoadedKextSummary summary;
    if (OSKextGetLoadedKextSummaryForAddress(caller, &summary) != KERN_SUCCESS) {
        return nullptr;
    }
    const enum baldur_fp_answer kind =
        baldur_fp_answer_for(key, isRoot, summary.name, sizeof(summary.name));
    if (kind == BALDUR_FP_NONE) {
        return nullptr;
    }
    OSData *ans = fpAnswer(kind);
    if (ans) {
        __atomic_fetch_add(&gDtFallbackHits, 1u, __ATOMIC_RELAXED);
    }
    return ans;
}

#define BALDUR_FP_LOAD(sym) (&(sym) ? __atomic_load_n(&(sym), __ATOMIC_RELAXED) : 0u)

extern "C" size_t baldur_fairplay_format_diag(char *out, size_t capacity)
{
    char hide[256];
    if (!PE_parse_boot_arg_str("vmm-hide", hide, sizeof(hide))) {
        hide[0] = '\0';
    }
    hide[sizeof(hide) - 1] = '\0';

    struct baldur_fairplay_diag diag;
    diag.aes_registered = BALDUR_FP_LOAD(native_aes_registered);
    diag.vmm_hide_hits = BALDUR_FP_LOAD(native_vmm_hide_hits);
    diag.fairplay_uses = BALDUR_FP_LOAD(native_aes_fairplay_key_uses);
    diag.fairplay_89c_uses = BALDUR_FP_LOAD(native_aes_fairplay_89c_uses);
    diag.nonce_uses = BALDUR_FP_LOAD(native_aes_nonce_key_uses);
    diag.unsupported_uses = BALDUR_FP_LOAD(native_aes_unsupported_key);
    diag.last_unsupported_selector = BALDUR_FP_LOAD(native_aes_last_unsupported_selector);
    diag.last_unsupported_bits = BALDUR_FP_LOAD(native_aes_last_unsupported_bits);
    diag.key_queries = BALDUR_FP_LOAD(native_aes_key_queries);
    diag.refused_queries = BALDUR_FP_LOAD(native_aes_refused_queries);
    diag.last_refused_query = BALDUR_FP_LOAD(native_aes_last_refused_query);
    diag.bad_requests = BALDUR_FP_LOAD(native_aes_bad_requests);
    diag.dt_fallback_hits = __atomic_load_n(&gDtFallbackHits, __ATOMIC_RELAXED);
    diag.aks_lock_state = &native_aks_lock_state ? native_aks_lock_state() : 0u;
    diag.aks_refkey_enabled =
        (&native_aks_ref_key_enabled && native_aks_ref_key_enabled() > 0) ? 1u : 0u;
    return baldur_fairplay_diag_text(&diag, hide, out, capacity);
}
