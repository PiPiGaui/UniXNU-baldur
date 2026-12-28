// SPDX-License-Identifier: BSD-2-Clause-Patent
// AV1 Main at 30 fps. See the R176l record for fixture and CRC generation.
// clang -fobjc-arc -O2 -Wall -Wextra -Wno-deprecated-declarations -framework Foundation \
//   -framework AVFoundation -framework CoreVideo -framework CoreMedia \
//   -framework VideoToolbox -lz baldur-av1-probe.m -o baldur-av1-probe
#import <AVFoundation/AVFoundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <stdatomic.h>
#include <zlib.h>

enum { GOP = 60, Frames = 6 * GOP };
typedef struct {
    int width, height, count;
    CMSampleBufferRef samples[Frames];
    uint32_t crc[Frames][2];
} Clip;

typedef struct {
    const Clip *clip;
    OSType format;
    int first;
    atomic_uint seen[GOP], decoded, errors, dropped, badPTS, badY, badUV;
} Results;

static bool readClip(Clip *clip, const char *path, FILE *reference)
{
    NSURL *url = [NSURL fileURLWithPath:@(path)];
    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];
    AVAssetTrack *track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
    if (!track) return false;
    AVAssetReader *reader = [[AVAssetReader alloc] initWithAsset:asset error:NULL];
    AVAssetReaderTrackOutput *output = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track outputSettings:nil];
    if (![reader canAddOutput:output]) return false;
    [reader addOutput:output];
    if (![reader startReading]) return false;
    int n = 0;
    CMSampleBufferRef sample;
    while ((sample = [output copyNextSampleBuffer])) {
        if (!CMSampleBufferGetNumSamples(sample)) { CFRelease(sample); continue; }
        if (n >= clip->count) { CFRelease(sample); return false; }
        clip->samples[n] = sample;
        CMVideoFormatDescriptionRef desc = CMSampleBufferGetFormatDescription(sample);
        if (!desc || CMFormatDescriptionGetMediaSubType(desc) != kCMVideoCodecType_AV1) return false;
        CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(desc);
        if (dims.width != clip->width || dims.height != clip->height ||
            CMSampleBufferGetNumSamples(sample) != 1 ||
            CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(sample), CMTimeMake(n, 30))) return false;
        if (n % GOP == 0) {
            CFArrayRef array = CMSampleBufferGetSampleAttachmentsArray(sample, false);
            if (array && CFArrayGetCount(array) &&
                CFDictionaryGetValue(CFArrayGetValueAtIndex(array, 0), kCMSampleAttachmentKey_NotSync) == kCFBooleanTrue)
                return false;
        }
        int w, i;
        if (fscanf(reference, "%d%d%x%x", &w, &i, &clip->crc[n][0], &clip->crc[n][1]) != 4 ||
            w != clip->width || i != n) return false;
        ++n;
    }
    return reader.status == AVAssetReaderStatusCompleted && n == clip->count;
}

static void gotImage(void *ref, void *token, OSStatus status, VTDecodeInfoFlags flags,
                     CVImageBufferRef image, CMTime pts, CMTime duration)
{
    (void)duration;
    Results *r = ref;
    if (flags & kVTDecodeInfo_FrameDropped) ++r->dropped;
    if (status || !image) {
        if (!atomic_fetch_add(&r->errors, 1))
            fprintf(stderr, "callback status=%d flags=0x%x\n", (int)status, flags);
        return;
    }
    int slot = (int)(uintptr_t)token - 1;
    if (slot < 0 || slot >= GOP || atomic_fetch_add(&r->seen[slot], 1)) {
        ++r->errors;
        return;
    }
    int index = r->first + slot;
    if (!CMTIME_IS_NUMERIC(pts) || CMTimeCompare(pts, CMTimeMake(index, 30))) {
        if (!atomic_fetch_add(&r->badPTS, 1))
            fprintf(stderr, "frame=%d pts=%lld/%d\n", index, (long long)pts.value, pts.timescale);
    }
    size_t width = r->clip->width, height = r->clip->height;
    if (CVPixelBufferGetWidth(image) != width || CVPixelBufferGetHeight(image) != height ||
        CVPixelBufferGetPixelFormatType(image) != r->format || CVPixelBufferGetPlaneCount(image) != 2 ||
        !CVPixelBufferGetIOSurface(image) || CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly)) {
        if (!atomic_fetch_add(&r->errors, 1))
            fprintf(stderr, "frame=%d size=%zux%zu format=%08x\n", index, CVPixelBufferGetWidth(image),
                    CVPixelBufferGetHeight(image), CVPixelBufferGetPixelFormatType(image));
        return;
    }
    const size_t bytes = width * (r->format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ? 2 : 1);
    for (unsigned plane = 0; plane < 2; ++plane) {
        const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, plane);
        const size_t rows = height >> plane;
        const uint8_t *p = CVPixelBufferGetBaseAddressOfPlane(image, plane);
        if (!p || stride < bytes || CVPixelBufferGetHeightOfPlane(image, plane) < rows) {
            ++r->errors;
            break;
        }
        // Exclude hardware padding. Compare every active byte with dav1d in NV12 / P010.
        uint32_t crc = 0;
        if (stride == bytes) crc = (uint32_t)crc32_z(0, p, rows * bytes);
        else for (size_t y = 0; y < rows; ++y)
            crc = (uint32_t)crc32_z(crc, p + y * stride, bytes);
        uint32_t expected = r->clip->crc[index][plane];
        if (crc != expected && !atomic_fetch_add(plane ? &r->badUV : &r->badY, 1))
            fprintf(stderr, "frame=%d plane=%u stride=%zu expected=%08x got=%08x\n",
                    index, plane, stride, expected, crc);
    }
    if (CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly)) ++r->errors;
    ++r->decoded;
}

static bool hardware(VTDecompressionSessionRef session)
{
    CFTypeRef value = NULL;
    OSStatus rc = VTSessionCopyProperty(session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
                                        NULL, &value);
    bool hw = !rc && value && CFEqual(value, kCFBooleanTrue);
    if (value) CFRelease(value);
    return hw;
}

static void closeSession(VTDecompressionSessionRef *session)
{
    if (*session) {
        VTDecompressionSessionInvalidate(*session);
        CFRelease(*session);
        *session = NULL;
    }
}

static bool run(const Clip *small, const Clip *large, OSType format, bool resize)
{
    const int offsets[] = {0, 240, 60, 300, 120, 180};
    const int groups = resize ? 4 : 6;
    VTDecompressionSessionRef session = NULL;
    Results r = {0};
    int sessions = 0, passed = 0;
    for (int i = 0; i < groups; ++i) {
        const Clip *clip = resize && !(i & 1) ? small : large;
        int start = resize ? (i == 3 ? 240 : 0) : offsets[i];
        CMVideoFormatDescriptionRef desc = CMSampleBufferGetFormatDescription(clip->samples[start]);
        if (resize && session) {
            bool accept = VTDecompressionSessionCanAcceptFormatDescription(session, desc);
            printf("transition=%d width=%d accept=%d\n", i, clip->width, accept);
            if (!accept) closeSession(&session);
        }
        r = (Results){.clip = clip, .first = start, .format = format};
        if (!session) {
            NSDictionary *spec = @{(__bridge NSString *)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: @YES};
            NSDictionary *attrs = @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(format),
                                    (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{}};
            VTDecompressionOutputCallbackRecord cb = {gotImage, &r};
            OSStatus rc = VTDecompressionSessionCreate(NULL, desc, (__bridge CFDictionaryRef)spec,
                                                      (__bridge CFDictionaryRef)attrs, &cb, &session);
            if (rc) { fprintf(stderr, "create status=%d\n", (int)rc); break; }
            ++sessions;
        }
        int submitted = 0;
        OSStatus decode = 0;
        CFAbsoluteTime then = CFAbsoluteTimeGetCurrent();
        for (; submitted < GOP; ++submitted) {
            decode = VTDecompressionSessionDecodeFrame(session, clip->samples[start + submitted],
                         kVTDecodeFrame_EnableAsynchronousDecompression, (void *)(uintptr_t)(submitted + 1), NULL);
            if (decode) break;
        }
        OSStatus finish = VTDecompressionSessionFinishDelayedFrames(session);
        OSStatus wait = VTDecompressionSessionWaitForAsynchronousFrames(session);
        bool hw = hardware(session);
        printf("width=%d first=%d session=%d hardware=%d submit=%d decoded=%u drop=%u errors=%u "
               "pts=%u y=%u uv=%u status=%d/%d/%d seconds=%.6f\n",
               clip->width, start, sessions, hw, submitted, r.decoded, r.dropped, r.errors,
               r.badPTS, r.badY, r.badUV, (int)decode, (int)finish, (int)wait, CFAbsoluteTimeGetCurrent() - then);
        if (decode || finish || wait || !hw || submitted != GOP || r.decoded != GOP ||
            r.dropped || r.errors || r.badPTS || r.badY || r.badUV) break;
        ++passed;
    }
    closeSession(&session);
    printf("test=%s groups=%d/%d sessions=%d verified=%d\n", resize ? "resize" : "seek",
           passed, groups, sessions, passed * GOP);
    return passed == groups;
}

int main(int argc, const char *argv[])
{
    @autoreleasepool {
        if (argc != 6 || (strcmp(argv[1], "seek") && strcmp(argv[1], "resize")) ||
            (strcmp(argv[2], "8") && strcmp(argv[2], "10"))) {
            fprintf(stderr, "usage: baldur-av1-probe seek|resize 8|10 1080p.mp4 4k.mp4 reference.crc\n");
            return 2;
        }
        setbuf(stdout, NULL);
        Clip small = {.width = 1920, .height = 1080, .count = GOP};
        Clip large = {.width = 3840, .height = 2160, .count = Frames};
        FILE *crc = fopen(argv[5], "r");
        if (!crc) { perror(argv[5]); return 1; }
        bool ok = readClip(&small, argv[3], crc) && readClip(&large, argv[4], crc);
        fclose(crc);
        if (ok) {
            OSType format = !strcmp(argv[2], "8") ? kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange :
                                                     kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
            ok = run(&small, &large, format, !strcmp(argv[1], "resize"));
        } else fprintf(stderr, "invalid AV1 clip, timing, sync sample or reference\n");
        for (int i = 0; i < small.count; ++i) if (small.samples[i]) CFRelease(small.samples[i]);
        for (int i = 0; i < large.count; ++i) if (large.samples[i]) CFRelease(large.samples[i]);
        return ok ? 0 : 1;
    }
}
