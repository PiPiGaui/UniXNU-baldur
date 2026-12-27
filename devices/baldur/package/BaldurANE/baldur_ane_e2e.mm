// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur)
 * End-to-end verification of stock macOS AppleNeuralEngine.framework ->
 * _ANEVirtualClient -> AppleVirtIONeuralEngineDevice -> baldur-aned -> Hexagon HTP v81.
 */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <vector>

static uint16_t f32_to_f16(float f) {
    uint32_t u = 0; memcpy(&u, &f, 4);
    uint16_t s = (uint16_t)((u >> 16) & 0x8000U);
    int e = (int)((u >> 23) & 0xFFU) - 127;
    uint32_t m = u & 0x007FFFFFU;
    if (e > 15) return (uint16_t)(s | 0x7BFFU);
    if (e < -14) return s;
    return (uint16_t)(s | ((uint32_t)(e + 15) << 10) | ((m + 0x1000U) >> 13));
}

static float f16_to_f32(uint16_t h) {
    uint32_t s = ((uint32_t)h & 0x8000U) << 16;
    uint32_t e = (h >> 10) & 0x1FU;
    uint32_t m = h & 0x03FFU;
    uint32_t bits = (e == 0 && m == 0) ? s : (s | ((e + 112U) << 23) | (m << 13));
    float f = 0; memcpy(&f, &bits, 4); return f;
}

static IOSurfaceRef makeSurface(size_t bytes) {
    NSDictionary *props = @{
        (__bridge NSString *)kIOSurfaceWidth: @(bytes),
        (__bridge NSString *)kIOSurfaceHeight: @1,
        (__bridge NSString *)kIOSurfaceBytesPerElement: @1,
        (__bridge NSString *)kIOSurfaceBytesPerRow: @(bytes),
        (__bridge NSString *)kIOSurfaceAllocSize: @(bytes),
        (__bridge NSString *)kIOSurfacePixelFormat: @(0),
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

int main() {
    @autoreleasepool {
        if (!dlopen("/System/Library/PrivateFrameworks/AppleNeuralEngine.framework/AppleNeuralEngine", RTLD_NOW)) {
            fprintf(stderr, "dlopen AppleNeuralEngine failed: %s\n", dlerror());
            return 1;
        }
        Class cInfo = NSClassFromString(@"_ANEDeviceInfo");
        Class cVC   = NSClassFromString(@"_ANEVirtualClient");
        Class cCli  = NSClassFromString(@"_ANEClient");
        Class cDesc = NSClassFromString(@"_ANEInMemoryModelDescriptor");
        Class cMod  = NSClassFromString(@"_ANEInMemoryModel");
        Class cObj  = NSClassFromString(@"_ANEIOSurfaceObject");
        Class cReq  = NSClassFromString(@"_ANERequest");

        BOOL hasANE = ((BOOL (*)(id, SEL))objc_msgSend)(cInfo, sel_registerName("hasANE"));
        uint32_t nANE = ((uint32_t (*)(id, SEL))objc_msgSend)(cInfo, sel_registerName("numANEs"));
        uint32_t nCores = ((uint32_t (*)(id, SEL))objc_msgSend)(cInfo, sel_registerName("numANECores"));
        NSString *arch = ((NSString *(*)(id, SEL))objc_msgSend)(cInfo, sel_registerName("aneArchitectureType"));
        printf("_ANEDeviceInfo: hasANE=%d numANEs=%u cores=%u arch=%s\n",
               hasANE, nANE, nCores, arch ? arch.UTF8String : "(null)");

        id vc = ((id (*)(id, SEL))objc_msgSend)(cVC, sel_registerName("sharedConnection"));
        id cli = ((id (*)(id, SEL))objc_msgSend)(cCli, sel_registerName("sharedConnection"));
        BOOL isVirt = cli ? ((BOOL (*)(id, SEL))objc_msgSend)(cli, sel_registerName("isVirtualClient")) : NO;
        printf("_ANEVirtualClient=%p _ANEClient=%p isVirtualClient=%d\n", vc, cli, isVirt);

        if (!hasANE) {
            fprintf(stderr, "FAIL: hasANE=0\n");
            return 2;
        }

        /* Build a real 4x4 FP16 Linear MIL model (identity*2 + bias 1.0) */
        const char *milStr =
            "program(1.3)\n"
            "[buildInfo = dict<string, string>({{\"coremlc-version\", \"3505.4.1\"}})]\n"
            "{\n"
            "    func main<ios18>(tensor<fp16, [1, 4]> x) {\n"
            "        tensor<fp16, [4, 4]> W = const()[val = tensor<fp16, [4, 4]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(64)))];\n"
            "        tensor<fp16, [4]> b = const()[val = tensor<fp16, [4]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(192)))];\n"
            "        tensor<fp16, [1, 4]> y = linear(x = x, weight = W, bias = b)[name = string(\"lin0\")];\n"
            "    } -> (y);\n"
            "}\n";

        /* Build Apple weight.bin v2: 64B header + blob0 (64B meta @64 + 32B W @128, pad->192) + blob1 (64B meta @192 + 8B b @256) */
        std::vector<uint8_t> wb(264, 0);
        uint32_t hdr[2] = { 2U, 2U };
        memcpy(wb.data(), hdr, 8);
        /* Blob 0 at offset 64: sentinel 0xDEADBEEF, dtype 1 (FP16), size 32, dataOffset 128 */
        uint32_t sent = 0xDEADBEEFU, dt = 1U;
        uint64_t sz0 = 32ULL, off0 = 128ULL;
        memcpy(wb.data() + 64, &sent, 4);
        memcpy(wb.data() + 68, &dt, 4);
        memcpy(wb.data() + 72, &sz0, 8);
        memcpy(wb.data() + 80, &off0, 8);
        uint16_t W[16] = {};
        for (int i = 0; i < 4; ++i) W[i * 4 + i] = f32_to_f16(2.0f);
        memcpy(wb.data() + 128, W, 32);
        /* Blob 1 at offset 192: sentinel 0xDEADBEEF, dtype 1 (FP16), size 8, dataOffset 256 */
        uint64_t sz1 = 8ULL, off1 = 256ULL;
        memcpy(wb.data() + 192, &sent, 4);
        memcpy(wb.data() + 196, &dt, 4);
        memcpy(wb.data() + 200, &sz1, 8);
        memcpy(wb.data() + 208, &off1, 8);
        uint16_t Bv[4] = { f32_to_f16(1.0f), f32_to_f16(1.0f), f32_to_f16(1.0f), f32_to_f16(1.0f) };
        memcpy(wb.data() + 256, Bv, 8);

        NSData *milData = [NSData dataWithBytes:milStr length:strlen(milStr)];
        NSData *wData = [NSData dataWithBytes:wb.data() length:wb.size()];
        NSDictionary *weights = @{ @"@model_path/weights/weight.bin": @{ @"offset": @0, @"data": wData } };

        id desc = ((id (*)(id, SEL, id, id, id))objc_msgSend)(
            cDesc, sel_registerName("modelWithMILText:weights:optionsPlist:"), milData, weights, nil);
        id model = desc ? ((id (*)(id, SEL, id))objc_msgSend)(
            cMod, sel_registerName("inMemoryModelWithDescriptor:"), desc) : nil;
        printf("Created _ANEInMemoryModel=%p\n", model);
        if (!model) return 3;

        NSError *err = nil;
        BOOL ok = ((BOOL (*)(id, SEL, uint32_t, id, NSError **))objc_msgSend)(
            model, sel_registerName("compileWithQoS:options:error:"), 21U, @{}, &err);
        printf("compileWithQoS: ok=%d err=%s\n", ok, err ? err.description.UTF8String : "nil");
        if (!ok) return 4;

        err = nil;
        ok = ((BOOL (*)(id, SEL, uint32_t, id, NSError **))objc_msgSend)(
            model, sel_registerName("loadWithQoS:options:error:"), 21U, @{}, &err);
        printf("loadWithQoS: ok=%d err=%s\n", ok, err ? err.description.UTF8String : "nil");
        if (!ok) return 5;

        IOSurfaceRef inSurf = makeSurface(64);
        IOSurfaceRef outSurf = makeSurface(64);
        IOSurfaceLock(inSurf, 0, nullptr);
        uint16_t *xp = (uint16_t *)IOSurfaceGetBaseAddress(inSurf);
        float xval[4] = { 1.0f, 2.0f, 3.0f, 4.0f };
        for (int i = 0; i < 4; ++i) xp[i] = f32_to_f16(xval[i]);
        IOSurfaceUnlock(inSurf, 0, nullptr);

        id inObj  = ((id (*)(id, SEL, IOSurfaceRef))objc_msgSend)(cObj, sel_registerName("objectWithIOSurface:"), inSurf);
        id outObj = ((id (*)(id, SEL, IOSurfaceRef))objc_msgSend)(cObj, sel_registerName("objectWithIOSurface:"), outSurf);
        id req = ((id (*)(id, SEL, id, id, id, id, id))objc_msgSend)(
            cReq, sel_registerName("requestWithInputs:inputIndices:outputs:outputIndices:procedureIndex:"),
            @[inObj], @[@0], @[outObj], @[@0], @0);

        err = nil;
        ok = ((BOOL (*)(id, SEL, uint32_t, id, id, NSError **))objc_msgSend)(
            model, sel_registerName("evaluateWithQoS:options:request:error:"), 21U, @{}, req, &err);
        printf("evaluateWithQoS: ok=%d err=%s\n", ok, err ? err.description.UTF8String : "nil");

        if (ok) {
            IOSurfaceLock(outSurf, kIOSurfaceLockReadOnly, nullptr);
            const uint16_t *yp = (const uint16_t *)IOSurfaceGetBaseAddress(outSurf);
            printf("Output y = [%.3f, %.3f, %.3f, %.3f] (expected [3.0, 5.0, 7.0, 9.0])\n",
                   f16_to_f32(yp[0]), f16_to_f32(yp[1]), f16_to_f32(yp[2]), f16_to_f32(yp[3]));
            IOSurfaceUnlock(outSurf, kIOSurfaceLockReadOnly, nullptr);
        }

        err = nil;
        BOOL unOk = ((BOOL (*)(id, SEL, uint32_t, NSError **))objc_msgSend)(
            model, sel_registerName("unloadWithQoS:error:"), 21U, &err);
        printf("unloadWithQoS: ok=%d err=%s\n", unOk, err ? err.description.UTF8String : "nil");
        CFRelease(inSurf);
        CFRelease(outSurf);
        return ok ? 0 : 6;
    }
}
