// SPDX-License-Identifier: BSD-2-Clause-Patent
// AGXAccelerator: deferred IOAccelerator subclass bound dynamically to the live
// IOGraphicsFamily IOAccelerator OSMetaClass, advertising NativeAdrenoMetal and
// routing user-client opens (type 0x4147) to baldur_a840_new_client / AGXDeviceUserClient.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "BaldurA840.h"

extern "C" void proc_selfname(char *, int);

static volatile uint32_t gBaldurA840PropReads = 0;

extern "C" uint32_t baldur_a840_prop_reads(void)
{
    return __atomic_load_n(&gBaldurA840PropReads, __ATOMIC_RELAXED);
}

class AGXAccelerator : public IOService {
    OSDeclareDefaultStructors(AGXAccelerator)
private:
    uint8_t accelPad[0x180];
public:
    bool start(IOService *provider) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;
    OSObject *copyProperty(const OSSymbol *key) const override;
    OSObject *copyProperty(const OSString *key) const override;
    OSObject *copyProperty(const char *key) const override;
};

AGXAccelerator::MetaClass AGXAccelerator::gMetaClass;
const OSMetaClass * const AGXAccelerator::metaClass = &AGXAccelerator::gMetaClass;
const OSMetaClass * const AGXAccelerator::superClass = &IOService::gMetaClass;

AGXAccelerator::AGXAccelerator(const OSMetaClass *meta) : IOService(meta)
{
    memset(accelPad, 0, sizeof(accelPad));
}

AGXAccelerator::~AGXAccelerator() {}

const OSMetaClass *AGXAccelerator::getMetaClass() const
{
    return &gMetaClass;
}

AGXAccelerator::MetaClass::MetaClass()
    : OSMetaClass("AGXAccelerator", native_baldur_a840_accel_parent(), sizeof(AGXAccelerator)) {}

OSDefineBasicStructors(AGXAccelerator, IOService)
OSDefineOperatorMethods(AGXAccelerator)

extern "C" IOService *baldur_a840_accel_allocate(void)
{
    return OSTypeAlloc(AGXAccelerator);
}

extern "C" uint32_t baldur_a840_accel_instance_size(void)
{
    return (uint32_t)sizeof(AGXAccelerator);
}

// Registration can race Data mounting. The accelerator retains its startup
// reference for the lifetime of this kernel. Publish before re-reading the
// flag so either the mount hook or start() sees the other side.
static IOService *bootAccel;
static bool nativeTrial;

static void applyNativeTrial(IOService *accel)
{
    if (accel && accel->setProperty("MetalPluginName", "BaldurNativeMetal"))
        accel->setProperty("BaldurNativeTrial", true);
}

extern "C" void baldur_a840_try_native_once(void)
{
    __atomic_store_n(&nativeTrial, true, __ATOMIC_SEQ_CST);
    applyNativeTrial(__atomic_load_n(&bootAccel, __ATOMIC_SEQ_CST));
}

bool AGXAccelerator::start(IOService *provider)
{
    if (!provider || !IOService::start(provider)) {
        return false;
    }
    setProperty("IOClass", "AGXAccelerator");
    setProperty("IOProviderClass", "NativeAdrenoGpu");
    setProperty("IOMatchCategory", "AGXAccelerator");
    // Keep the two plugins installed side by side. R160 promotes NativeMetal V2
    // (full159 UBWC 6 + 4-thread dc civac) to default desktop; tb-nm=0 rolls back to m2v.
    uint32_t useNative = 1;
    PE_parse_boot_argn("tb-nm", &useNative, sizeof(useNative));
    const char *plugin = useNative != 0 ? "BaldurNativeMetal" : "NativeAdrenoMetal";
    setProperty("MetalPluginName", plugin);
    setProperty("MetalPluginClassName", "NativeAdrenoMetalDevice");
    uint32_t enableGl = 1;
    PE_parse_boot_argn("baldur-a840-gl", &enableGl, sizeof(enableGl));
    if (enableGl != 0) {
        setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
        setProperty("IOGLESBundleName", "AppleMetalGLRenderer");
    }
    setProperty("model", "Qualcomm Adreno 840");
    setProperty("gpu-core-count", 12ULL, 32);
    setProperty("CommandSubmissionEnabled", kOSBooleanTrue);
    setProperty("NativeAdrenoCoherentImports", 0ULL, 32);
    setProperty("NativeAdrenoImportClean", 1ULL, 32);
    setProperty("NativeSandboxGrantProcess",
                "WindowServer,loginwindow,Dock,Finder,WallpaperAgent,ControlCenter,"
                "MenuBarAgent,SystemUIServer,NotificationCenter,WindowManager,Spotlight,"
                "talagentd,iconservicesagent,SecurityAgent,com.apple.WebKit.GPU,TextEdit,Terminal,baldur-rotate,"
                "mediaanalysisd,photoanalysisd,Photos,siriinferenced,mlruntimed,com.apple.photos");
    __atomic_store_n(&bootAccel, static_cast<IOService *>(this), __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&nativeTrial, __ATOMIC_SEQ_CST)) {
        applyNativeTrial(this);
        plugin = "BaldurNativeMetal";
    }
    registerService();
    printf("BALDUR A840: registered AGXAccelerator on %s (MetalPluginName=%s)\n",
           provider->getName(), plugin);
    return true;
}

IOReturn AGXAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                       OSDictionary *properties, IOUserClient **handler)
{
    const IOReturn status = baldur_a840_new_client(
        this, owningTask, securityID, type, properties, handler);
    static uint32_t logged = 0;
    if (__atomic_fetch_add(&logged, 1u, __ATOMIC_RELAXED) < 96u) {
        char name[24] = {};
        proc_selfname(name, sizeof(name));
        printf("BALDUR A840: %s open AGXAccelerator type=%#x -> %#x\n",
               name, (unsigned)type, (unsigned)status);
    }
    return status;
}

static void notePropertyRead(const char *key)
{
    if (!key || (strcmp(key, "MetalPluginName") != 0 && strcmp(key, "MetalPluginClassName") != 0)) {
        return;
    }
    __atomic_fetch_add(&gBaldurA840PropReads, 1u, __ATOMIC_RELAXED);
    static uint32_t logged = 0;
    if (__atomic_fetch_add(&logged, 1u, __ATOMIC_RELAXED) < 48u) {
        char name[24] = {};
        proc_selfname(name, sizeof(name));
        printf("BALDUR A840: %s reads %s\n", name, key);
    }
}

OSObject *AGXAccelerator::copyProperty(const OSSymbol *key) const
{
    if (!key) {
        return nullptr;
    }
    notePropertyRead(key->getCStringNoCopy());
    return IORegistryEntry::copyProperty(key);
}

OSObject *AGXAccelerator::copyProperty(const OSString *key) const
{
    if (!key) {
        return nullptr;
    }
    notePropertyRead(key->getCStringNoCopy());
    return IORegistryEntry::copyProperty(key);
}

OSObject *AGXAccelerator::copyProperty(const char *key) const
{
    if (!key) {
        return nullptr;
    }
    notePropertyRead(key);
    return IORegistryEntry::copyProperty(key);
}
