/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Read GC08A8 or S5KJNS sensor bars into timestamped Core Media samples. */
#include "../BaldurCamFrame.h"
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <errno.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

struct producer { uint32_t session, count; int rear, error; };

static void *capture(void *arg)
{
	struct producer *p = arg;
	struct BaldurCamSensorStart req = {{{p->session, 0}, p->count}, BALDUR_CAM_FRAME_S5KJNS};
	const size_t n = p->rear ? sizeof(req) :
	    (p->count == BALDUR_CAM_FRAMES ? sizeof(req.start.id) : sizeof(req.start));
	if (sysctlbyname(BALDUR_CAM_FRAME_CTL, NULL, NULL, &req, n)) p->error = errno;
	return NULL;
}

static int receive(struct BaldurCamFrame *frame, struct BaldurCamRequest id)
{
	for (int i = 0; i < 400; ++i) {
		size_t n = sizeof(*frame);
		if (!sysctlbyname(BALDUR_CAM_FRAME_CTL, frame, &n, &id, sizeof(id)))
			return n == sizeof(*frame) && frame->id.session == id.session &&
			       frame->id.index == id.index ? 0 : EIO;
		if (errno != ENOENT || id.index != 1) return errno;
		usleep(2500);
	}
	return ETIMEDOUT;
}

/* Create independent buffers, so a consumer can retain each sample. */
static CMSampleBufferRef sample(const struct BaldurCamFrame *f, int64_t pts)
{
	CVPixelBufferRef pixel = NULL;
	CMVideoFormatDescriptionRef fmt = NULL;
	CMSampleBufferRef buf = NULL;
	const CMSampleTimingInfo timing = {kCMTimeInvalid, CMTimeMake(pts, 1000000000), kCMTimeInvalid};
	if (CVPixelBufferCreate(NULL, BALDUR_CAM_WIDTH, BALDUR_CAM_HEIGHT,
	      kCVPixelFormatType_422YpCbCr8_yuvs, NULL, &pixel)) return NULL;
	CVBufferSetAttachment(pixel, kCVImageBufferYCbCrMatrixKey,
	                      kCVImageBufferYCbCrMatrix_ITU_R_601_4, kCVAttachmentMode_ShouldPropagate);
	if (CVPixelBufferLockBaseAddress(pixel, 0)) goto done;
	size_t stride = CVPixelBufferGetBytesPerRow(pixel);
	uint8_t *p = CVPixelBufferGetBaseAddress(pixel);
	if (p && stride >= BALDUR_CAM_ROW)
		for (unsigned y = 0; y < BALDUR_CAM_HEIGHT; ++y)
			memcpy(p + y * stride, f->yuy2 + y * BALDUR_CAM_ROW, BALDUR_CAM_ROW);
	if (CVPixelBufferUnlockBaseAddress(pixel, 0) || !p || stride < BALDUR_CAM_ROW) goto done;
	if (CMVideoFormatDescriptionCreateForImageBuffer(NULL, pixel, &fmt)) goto done;
	if (CMSampleBufferCreateReadyWithImageBuffer(NULL, pixel, fmt, &timing, &buf)) buf = NULL;
done:
	if (fmt) CFRelease(fmt);
	CVPixelBufferRelease(pixel);
	return buf;
}

static int consume(CMSampleBufferRef buf, const struct BaldurCamFrame *f, int64_t pts, int stream, int rear)
{
	if (!buf || !CMSampleBufferDataIsReady(buf) || CMSampleBufferGetNumSamples(buf) != 1 ||
	    CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(buf), CMTimeMake(pts, 1000000000)))
		return EIO;
	CVPixelBufferRef image = CMSampleBufferGetImageBuffer(buf);
	if (!image || CVPixelBufferGetPixelFormatType(image) != kCVPixelFormatType_422YpCbCr8_yuvs ||
	    CVPixelBufferGetWidth(image) != BALDUR_CAM_WIDTH || CVPixelBufferGetHeight(image) != BALDUR_CAM_HEIGHT ||
	    CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly)) return EIO;
	const uint8_t *p = CVPixelBufferGetBaseAddress(image);
	const size_t stride = CVPixelBufferGetBytesPerRow(image);
	int err = (!p || stride < BALDUR_CAM_ROW) ? EIO : 0;
	for (unsigned y = 0; !err && y < BALDUR_CAM_HEIGHT; ++y) {
		const uint8_t *row = p + y * stride;
		if (memcmp(row, f->yuy2 + y * BALDUR_CAM_ROW, BALDUR_CAM_ROW)) err = EIO;
		else if (stream && fwrite(row, BALDUR_CAM_ROW, 1, stdout) != 1) err = EIO;
	}
	if (!err && f->id.index == 1) {
		fprintf(stderr, "%s sensor bars 640x480 yuvs stride=%zu centres=", rear ? "S5KJNS" : "GC08A8", stride);
		for (unsigned x = 40; x < BALDUR_CAM_WIDTH; x += 80) {
			const uint8_t *b = p + stride * (BALDUR_CAM_HEIGHT / 2) + x * 2;
			fprintf(stderr, "%s%02x%02x%02x", x == 40 ? "" : "/", b[0], b[1], b[3]);
		}
		fputc('\n', stderr);
	}
	if (CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly)) err = EIO;
	return err;
}

int main(int argc, char **argv)
{
	unsigned long count = BALDUR_CAM_FRAMES;
	int stream = 0, rear = 0;
	for (int i = 1; i < argc; ++i) {
		if (!strcmp(argv[i], "--stdout")) stream = 1;
		else if (!strcmp(argv[i], "--rear")) rear = 1;
		else if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
			char *end;
			count = strtoul(argv[++i], &end, 10);
			if (*end || count < 2 || count > BALDUR_CAM_MAX_FRAMES) { count = 0; break; }
		} else { count = 0; break; }
	}
	if (!count || (stream && isatty(STDOUT_FILENO))) {
		fprintf(stderr, "Usage: %s [--rear] [--frames 2..%u] [--stdout > bars.yuy2]\n", argv[0], BALDUR_CAM_MAX_FRAMES);
		return 2;
	}
	static struct BaldurCamFrame frame;
	struct producer producer = {arc4random() | 1U, (uint32_t)count, rear, 0};
	mach_timebase_info_data_t timebase;
	if (mach_timebase_info(&timebase) || !timebase.denom) return 1;
	pthread_t writer;
	if (pthread_create(&writer, NULL, capture, &producer)) return 1;
	uint64_t first = 0, last = 0, span = 0;
	int err = 0;
	unsigned i;
	for (i = 1; i <= producer.count; ++i) {
		err = receive(&frame, (struct BaldurCamRequest){producer.session, i});
		if (err) break;
		if (frame.doneTicks <= last) { err = EIO; break; }
		if (!first) first = frame.doneTicks;
		last = frame.doneTicks;
		span = (last - first) * timebase.numer / timebase.denom;
		CMSampleBufferRef buf = sample(&frame, span);
		err = consume(buf, &frame, span, stream, rear);
		if (buf) CFRelease(buf);
		if (err) break;
		fprintf(stderr, "frame=%u pts_ns=%llu\n", i, (unsigned long long)span);
	}
	if (pthread_join(writer, NULL)) return 1;
	if (err || producer.error || !span || (stream && fflush(stdout))) {
		fprintf(stderr, "frame=%u reader=%d producer=%d\n", i, err, producer.error);
		return 1;
	}
	fprintf(stderr, "PASS CoreMedia samples=%u bytes=%zu span_ns=%llu fps=%.3f\n",
	        i - 1, (i - 1) * sizeof(frame.yuy2), (unsigned long long)span, (i - 2) * 1e9 / span);
	return 0;
}
