// SPDX-License-Identifier: BSD-2-Clause-Patent
// AV1 Main at 30 fps. See the R176l record for fixture and CRC generation.
// Build the probe, player and inspection utility with build-baldur-av1.sh.
#include "baldur-av1-deps.h"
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

// Use AVPlayer's normal clock, seeking and cancellation. Check actual
// video output timestamps. This does not measure display scan-out.
static void pump(void)
{
    @autoreleasepool {
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.002]];
    }
}

static double now(void)
{
    return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1e9;
}

static bool verifyOne(const Clip *clip, OSType format, CVPixelBufferRef buf, CMTime pts, int index)
{
    if (!buf || index < 0 || index >= clip->count) return false;
    Results r = {.clip = clip, .format = format, .first = index};
    gotImage(&r, (void *)(uintptr_t)1, noErr, 0, buf, pts, CMTimeMake(1, 30));
    return r.decoded == 1 && !r.errors && !r.badPTS && !r.badY && !r.badUV;
}

// 'locate' plays forward from a keyframe. 'direct' and 'all' request the
// exact non-sync sample while paused. A completion alone never counts.
static bool locate(AVPlayer *player, AVPlayerItem *item, AVPlayerItemVideoOutput *output,
                   const Clip *clip, OSType format, const char *action)
{
    const int targets[] = {17, 259, 61, 359, 123, 59, 197, 1, 311, 119, 241, 178};
    const bool direct = strcmp(action, "locate") != 0;
    const bool all = !strcmp(action, "all");
    const int total = all ? Frames - Frames / GOP : (int)(sizeof(targets) / sizeof(*targets));
    int good = 0, cancelled = 0;
    // Allow both player and output to start before the first discontinuity.
    [player playImmediatelyAtRate:1];
    double wait = now();
    while (now() - wait < 0.3) {
        pump();
        CMTime t = player.currentTime;
        if ([output hasNewPixelBufferForItemTime:t]) {
            CVPixelBufferRef b = [output copyPixelBufferForItemTime:t itemTimeForDisplay:NULL];
            if (b) CFRelease(b);
        }
    }
    [player pause];
    for (int n = 0; n < total; ++n) @autoreleasepool {
        // 137 is coprime to 354. Skip the six keyframes.
        const int slot = (16 + n * 137) % total;
        int target = all ? slot + 1 + slot / (GOP - 1) : targets[n];
        CFArrayRef a = CMSampleBufferGetSampleAttachmentsArray(clip->samples[target], false);
        if (!a || !CFArrayGetCount(a) ||
            CFDictionaryGetValue(CFArrayGetValueAtIndex(a, 0), kCMSampleAttachmentKey_NotSync) != kCFBooleanTrue)
            return false;
        __block int previous = 0, complete = -1;
        CMTime time = CMTimeMake(target, 30);
        double begin = now();
        if (n >= total / 2) {
            previous = -1;
            [player seekToTime:CMTimeMake((target + 137) % Frames, 30)
             toleranceBefore:kCMTimeZero toleranceAfter:kCMTimeZero completionHandler:^(BOOL ok) {
                dispatch_async(dispatch_get_main_queue(), ^{ previous = ok; });
            }];
            [item cancelPendingSeeks];
        }
        CMTime key = direct ? time : CMTimeMake(target - target % GOP, 30);
        [player seekToTime:key toleranceBefore:kCMTimeZero toleranceAfter:kCMTimeZero
       completionHandler:^(BOOL ok) {
            dispatch_async(dispatch_get_main_queue(), ^{ complete = ok; });
        }];
        while ((complete < 0 || previous < 0) && now() - begin < 5) pump();
        if (complete != 1 || previous < 0) return false;
        if (!direct) [player playImmediatelyAtRate:1];
        CMTime actual = kCMTimeInvalid;
        CVPixelBufferRef buf = NULL;
        while (!buf && now() - begin < 5) {
            CMTime cursor = direct ? time : player.currentTime;
            if ([output hasNewPixelBufferForItemTime:cursor])
                buf = [output copyPixelBufferForItemTime:cursor itemTimeForDisplay:&actual];
            if (buf && (!CMTIME_IS_NUMERIC(actual) || CMTimeCompare(actual,time))) {
                CFRelease(buf);
                buf = NULL;
            }
            if (!buf) pump();
        }
        [player pause];
        double elapsed = now() - begin;
        if (direct) printf("request=%d ", target);
        else printf("key=%d ", target - target % GOP);
        if (n >= total / 2 && previous == 0) ++cancelled;
        bool ok = verifyOne(clip, format, buf, actual, target);
        if (buf) CFRelease(buf);
        printf("target=%d prior=%d done=%d pts=%lld/%d ok=%d seconds=%.6f\n",
               target, n < total / 2 ? -2 : previous, complete, (long long)actual.value,
               actual.timescale, ok, elapsed);
        if (!ok) break;
        ++good;
    }
    printf("test=%s verified=%d/%d cancelled=%d/%d\n", action, good, total, cancelled, total / 2);
    return good == total && cancelled == total / 2;
}

static bool play(AVPlayer *player, AVPlayerItemVideoOutput *output, const Clip *clip, OSType format)
{
    double begin = now(), first = 0, last = 0, gap = 0;
    int count = 0, prev = -1, missing = 0, invalid = 0, gapAt = -1;
    // Retain only a few frames. Read them after pausing to keep CRC work
    // off the sampling path.
    CVPixelBufferRef checks[3] = {};
    CMTime times[3] = {};
    int indexes[3] = {};
    [player playImmediatelyAtRate:1.0];
    while (now() - begin < 22 && prev < clip->count - 1) {
        pump();
        CMTime t = player.currentTime;
        if (player.currentItem.status == AVPlayerItemStatusFailed) break;
        if (![output hasNewPixelBufferForItemTime:t]) continue;
        CMTime actual = kCMTimeInvalid;
        CVPixelBufferRef buf = [output copyPixelBufferForItemTime:t itemTimeForDisplay:&actual];
        if (!buf) continue;
        double stamp = now();
        int i = CMTIME_IS_NUMERIC(actual) ?
            (int)CMTimeConvertScale(actual, 30, kCMTimeRoundingMethod_RoundHalfAwayFromZero).value : -1;
        if (i < 0 || i >= clip->count || CMTimeCompare(actual, CMTimeMake(i, 30)) || i <= prev ||
            !CVPixelBufferGetIOSurface(buf) || CVPixelBufferGetPixelFormatType(buf) != format ||
            CVPixelBufferGetWidth(buf) != (size_t)clip->width || CVPixelBufferGetHeight(buf) != (size_t)clip->height) {
            ++invalid;
            CFRelease(buf);
            continue;
        }
        if (!count) first = stamp;
        else if (stamp - last > gap) { gap = stamp - last; gapAt = i; }
        last = stamp;
        missing += i - prev - 1;
        prev = i;
        ++count;
        int slot = i * 3 / clip->count;
        if (!checks[slot]) {
            checks[slot] = buf;
            times[slot] = actual;
            indexes[slot] = i;
        } else CFRelease(buf);
    }
    [player pause];
    int checked = 0;
    for (int i = 0; i < 3; ++i) if (checks[i]) {
        if (verifyOne(clip, format, checks[i], times[i], indexes[i])) ++checked;
        CFRelease(checks[i]);
    }
    missing += clip->count - 1 - prev;
    printf("test=play observed=%d missing=%d invalid=%d checked=%d first_s=%.6f span_s=%.6f fps=%.3f max_gap_ms=%.3f gap_at=%d\n",
           count, missing, invalid, checked, count ? first - begin : -1, last - first,
           count > 1 ? (count - 1) / (last - first) : 0, gap * 1000, gapAt);
    return count == clip->count && !invalid && checked == 3;
}

static bool playerTest(const char *path, const Clip *clip, OSType format, const char *action, bool useView)
{
    const bool playback = !strcmp(action, "play");
    NSURL *url = [NSURL fileURLWithPath:@(path)];
    __attribute__((objc_precise_lifetime)) BaldurAv1Source *source = useView ? [BaldurAv1Source new] : nil;
    AVPlayerItem *item = useView ? [source itemAtPath:path] : [AVPlayerItem playerItemWithURL:url];
    if (!item) return false;
    AVPlayerItemVideoOutput *output = [[AVPlayerItemVideoOutput alloc] initWithPixelBufferAttributes:@{
        (id)kCVPixelBufferPixelFormatTypeKey: @(format),
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{}
    }];
    output.suppressesPlayerRendering = YES;
    [item addOutput:output];
    AVPlayer *player = [AVPlayer playerWithPlayerItem:item];
    player.muted = YES;
    double start = now();
    while (item.status == AVPlayerItemStatusUnknown && now() - start < 8) pump();
    if (!playback && item.status == AVPlayerItemStatusReadyToPlay) {
        __block int ready = -1;
        [player prerollAtRate:1 completionHandler:^(BOOL done) {
            dispatch_async(dispatch_get_main_queue(), ^{ ready = done; });
        }];
        while (ready < 0 && now() - start < 8) pump();
        printf("preroll=%d\n",ready);
        CVPixelBufferRef initial = [output copyPixelBufferForItemTime:kCMTimeZero itemTimeForDisplay:NULL];
        if (initial) CFRelease(initial);
    }
    bool ok = item.status == AVPlayerItemStatusReadyToPlay &&
              (playback ? play(player, output, clip, format) : locate(player, item, output, clip, format, action));
    if (!ok) fprintf(stderr, "player=%ld error=%ld\n", (long)item.status, (long)item.error.code);
    [player pause];
    [item cancelPendingSeeks];
    [item removeOutput:output];
    [player replaceCurrentItemWithPlayerItem:nil];
    return ok;
}

int main(int argc, const char *argv[])
{
    @autoreleasepool {
        const bool useView = argc == 7 && !strcmp(argv[6], "--original");
        if ((argc != 6 && !useView) || (useView && (!strcmp(argv[1], "seek") || !strcmp(argv[1], "resize"))) ||
            (strcmp(argv[1], "seek") && strcmp(argv[1], "resize") &&
                          strcmp(argv[1], "locate") && strcmp(argv[1], "play") &&
                          strcmp(argv[1], "direct") && strcmp(argv[1], "all")) ||
            (strcmp(argv[2], "8") && strcmp(argv[2], "10"))) {
            fprintf(stderr, "usage: baldur-av1-probe seek|resize|locate|play|direct|all 8|10 1080p.mp4 4k.mp4 reference.crc [--original]\n");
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
            if (!strcmp(argv[1], "seek") || !strcmp(argv[1], "resize"))
                ok = run(&small, &large, format, !strcmp(argv[1], "resize"));
            else ok = playerTest(argv[4], &large, format, argv[1], useView);
        } else fprintf(stderr, "invalid AV1 clip, timing, sync sample or reference\n");
        for (int i = 0; i < small.count; ++i) if (small.samples[i]) CFRelease(small.samples[i]);
        for (int i = 0; i < large.count; ++i) if (large.samples[i]) CFRelease(large.samples[i]);
        return ok ? 0 : 1;
    }
}
