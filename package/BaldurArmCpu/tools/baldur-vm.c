/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Run a trusted flat guest workload. stdin and stdout are binary. */
#include "../BaldurVm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>

static uint32_t read_all(FILE *file, uint8_t *p, size_t capacity)
{
	size_t n = fread(p, 1, capacity, file);
	if (fgetc(file) != EOF || ferror(file)) {
		fprintf(stderr, "Read failed or input exceeds %zu bytes\n", capacity);
		exit(2);
	}
	return (uint32_t)n;
}

int main(int argc, char **argv)
{
	uint32_t flags = 0;
	int arg = 1;
	for (; arg < argc; ++arg) {
		if (!strcmp(argv[arg], "--paged")) flags |= BALDUR_VM_PAGED;
		else if (!strcmp(argv[arg], "--poll")) flags |= BALDUR_VM_POLL;
		else break;
	}
	if (arg + 1 != argc) {
		fprintf(stderr, "Usage: %s [--paged] [--poll] guest.bin <input >output\n", argv[0]);
		return 2;
	}
	static struct BaldurVmRequest request;
	static struct BaldurVmReply reply;
	const char *path = argv[arg];
	FILE *image = fopen(path, "rb");
	if (!image) { perror(path); return 2; }
	request.version = BALDUR_VM_ABI;
	request.flags = flags;
	request.imageBytes = read_all(image, request.image, sizeof(request.image));
	fclose(image);
	if (request.imageBytes < 4 || !memcmp(request.image, "\177ELF", 4) ||
	    !memcmp(request.image, "\xcf\xfa\xed\xfe", 4)) {
		fprintf(stderr, "Expected a flat AArch64 image\n");
		return 2;
	}
	request.inputBytes = read_all(stdin, request.input, sizeof(request.input));
	size_t length = sizeof(reply);
	uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
	if (sysctlbyname(BALDUR_VM_CTL, &reply, &length, &request, sizeof(request))) {
		perror(BALDUR_VM_CTL);
		return 1;
	}
	uint64_t end = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
	if (length != sizeof(reply) || reply.version != BALDUR_VM_ABI ||
	    reply.outputBytes > BALDUR_VM_IO || reply.currentEL != 4 || reply.origin || !reply.hz) {
		fprintf(stderr, "Invalid guest reply\n");
		return 1;
	}
	fprintf(stderr, "guest_el=1 task_el=0 reason=%u detail=%08x input=%u output=%u hz=%u ticks=%u host_us=%llu\n",
	    reply.reason, reply.detail, request.inputBytes, reply.outputBytes, reply.hz, reply.ticks,
	    (unsigned long long)((end - start) / 1000U));
	if (reply.reason) return 3;
	if (fwrite(reply.output, 1, reply.outputBytes, stdout) != reply.outputBytes || fflush(stdout)) {
		perror("stdout");
		return 1;
	}
	return 0;
}
