/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Run a trusted AArch64 workload. stdin and stdout are binary. */
#include "../BaldurVm.h"
#include <limits.h>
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

/* Darwin does not ship <elf.h>. Only the little-endian ELF64 profile
 * produced by guest-paged.ld is supported. No section table is needed. */
struct elf_header {
	uint8_t id[16];
	uint16_t type, machine;
	uint32_t version;
	uint64_t entry, phoff, shoff;
	uint32_t flags;
	uint16_t size, entsize, count, shentsize, shnum, shstr;
};
struct elf_segment {
	uint32_t type, flags;
	uint64_t offset, va, pa, file, memory, align;
};
_Static_assert(sizeof(struct elf_header) == 64 && sizeof(struct elf_segment) == 56,
               "ELF64 layout");

static int read_image(FILE *file, struct BaldurVmRequest *req)
{
	uint8_t magic[4];
	if (fread(magic, 1, 4, file) != 4 || fseek(file, 0, SEEK_SET)) return 0;
	if (memcmp(magic, "\177ELF", 4)) {
		if ((req->flags & BALDUR_VM_RTOS) || !memcmp(magic, "\xcf\xfa\xed\xfe", 4)) return 0;
		req->imageBytes = read_all(file, req->image, sizeof(req->image));
		return req->imageBytes >= 4;
	}
	struct elf_header h;
	struct elf_segment ph[2];
	if (fread(&h, sizeof(h), 1, file) != 1 || memcmp(h.id + 4, "\2\1\1", 3) ||
	    h.type != 2 || h.machine != 183 || h.version != 1 || h.entry != BALDUR_VM_ENTRY ||
	    h.size != sizeof(h) || h.entsize != sizeof(*ph) || h.count != 2 ||
	    h.phoff < sizeof(h) || h.phoff > LONG_MAX ||
	    fseek(file, (long)h.phoff, SEEK_SET) || fread(ph, sizeof(*ph), 2, file) != 2) return 0;
	for (unsigned i = 0; i < 2; ++i) {
		const struct elf_segment *p = ph + i;
		const uint32_t off = i ? BALDUR_VM_RX_BYTES : 0;
		const uint32_t cap = i ? BALDUR_VM_RW_BYTES : BALDUR_VM_RX_BYTES;
		if (p->type != 1 || p->flags != (i ? 6U : 5U) ||
		    p->va != BALDUR_VM_ENTRY + off || p->pa != p->va ||
		    !p->memory || p->memory > cap || p->file > p->memory ||
		    (!i && p->file < 4) || p->file > BALDUR_VM_IMAGE - off ||
		    p->offset > LONG_MAX || fseek(file, (long)p->offset, SEEK_SET) ||
		    fread(req->image + off, 1, (size_t)p->file, file) != p->file) return 0;
		// The request and the guest parcel both start zeroed, including
		// the gap between segments and BSS beyond the file-backed data.
		if (p->file) req->imageBytes = off + (uint32_t)p->file;
	}
	const int rtos = (req->flags & BALDUR_VM_RTOS) != 0;
	if (rtos != (ph[0].file >= 8 && !memcmp(req->image, BALDUR_VM_RTOS_TAG, 8))) return 0;
	if (rtos && ph[0].file < 12) return 0;
	req->flags |= BALDUR_VM_SEGMENTS;
	if (!rtos) req->flags |= BALDUR_VM_PAGED;
	return 1;
}

/* The optional command init sends binary output in bounded hex records
 * followed by an exit code and byte count. Emit nothing for an incomplete
 * transcript, including a guest that exceeded the console budget. */
static int command_result(const struct BaldurVmReply *reply)
{
	char console[BALDUR_VM_IO + 1];
	uint8_t data[4096];
	size_t used = 0;
	unsigned code = 0, bytes = 0;
	int complete = 0;
	if (reply->detail != 1 || reply->outputBytes > BALDUR_VM_IO ||
	    memchr(reply->output, 0, reply->outputBytes)) goto fail;
	memcpy(console, reply->output, reply->outputBytes);
	console[reply->outputBytes] = 0;
	char *save = NULL;
	for (char *line = strtok_r(console, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		char *s = strstr(line, "] baldur-");
		if (!s) continue;
		s += strlen("] baldur-");
		if (complete) goto fail;
		if (!strncmp(s, "data ", 5)) {
			static const char hex[] = "0123456789abcdef";
			for (s += 5; *s; s += 2) {
				if (!s[1] || used == sizeof(data)) goto fail;
				const char *hi = strchr(hex, s[0]), *lo = strchr(hex, s[1]);
				if (!hi || !lo) goto fail;
				data[used++] = (uint8_t)((hi - hex) * 16 + (lo - hex));
			}
		} else if (!strncmp(s, "exit ", 5)) {
			char extra;
			if (sscanf(s, "exit %3u %4u%c", &code, &bytes, &extra) != 2 ||
			    code > 255 || bytes != used) goto fail;
			complete = 1;
		} else if (!strcmp(s, "cmd overflow")) {
			fprintf(stderr, "Guest command exceeded 4096 output bytes\n");
			return 125;
		} else goto fail;
	}
	if (complete) {
		fprintf(stderr, "command_exit=%u command_bytes=%zu\n", code, used);
		if (fwrite(data, 1, used, stdout) != used || fflush(stdout)) return 125;
		return (int)code;
	}
fail:
	fprintf(stderr, "Incomplete guest command result. Use --linux to inspect the guest console.\n");
	return 125;
}

static int boot_linux(FILE *image, uint32_t flags, int command)
{
	struct BaldurLinuxRequest *p = calloc(1, sizeof(*p) + BALDUR_LINUX_IMAGE);
	if (!p) { fclose(image); perror("allocate request"); return 2; }
	p->version = BALDUR_VM_ABI;
	p->flags = flags;
	uint8_t *data = (uint8_t *)(p + 1);
	p->imageBytes = read_all(image, data, BALDUR_LINUX_IMAGE);
	fclose(image);
	if (p->imageBytes < 64 || memcmp(data + 56, "ARM\x64", 4)) {
		fprintf(stderr, "Expected an uncompressed arm64 Linux Image with built-in initramfs\n");
		free(p);
		return 2;
	}
	p->inputBytes = read_all(stdin, p->input, sizeof(p->input));
	if (command && (!p->inputBytes || memchr(p->input, 0, p->inputBytes))) {
		fprintf(stderr, "Expected a nonempty Linux shell command without NUL bytes\n");
		free(p);
		return 2;
	}
	static struct BaldurVmReply reply;
	size_t length = sizeof(reply);
	uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
	if (sysctlbyname(BALDUR_LINUX_CTL, &reply, &length, p, sizeof(*p) + p->imageBytes)) {
		perror(BALDUR_LINUX_CTL);
		free(p);
		return 1;
	}
	uint64_t elapsed = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - start;
	free(p);
	if (length != sizeof(reply) || reply.version != BALDUR_VM_ABI ||
	    !reply.outputBytes || reply.outputBytes > BALDUR_VM_IO ||
	    reply.currentEL != 4 || !reply.hz) return 1;
	fprintf(stderr, "guest_el=1 linux=1 exit_type=%u console=%u hz=%u host_us=%llu\n",
	        reply.detail, reply.outputBytes, reply.hz, (unsigned long long)(elapsed / 1000U));
	if (command) return command_result(&reply);
	if (fwrite(reply.output, 1, reply.outputBytes, stdout) != reply.outputBytes ||
	    fflush(stdout)) return 1;
	return reply.detail == 1 ? 0 : 3;
}

int main(int argc, char **argv)
{
	uint32_t flags = 0;
	int arg = 1, linux_boot = 0;
	for (; arg < argc; ++arg) {
		if (!strcmp(argv[arg], "--paged")) flags |= BALDUR_VM_PAGED;
		else if (!strcmp(argv[arg], "--linux") && !linux_boot) linux_boot = 1;
		else if (!strcmp(argv[arg], "--linux-cmd") && !linux_boot) linux_boot = 2;
		else if (!strcmp(argv[arg], "--rtos")) flags |= BALDUR_VM_RTOS;
		else if (!strcmp(argv[arg], "--smp")) flags |= BALDUR_LINUX_SMP;
		else if (!strcmp(argv[arg], "--poll")) flags |= BALDUR_VM_POLL;
		else if (!strcmp(argv[arg], "--no-floor")) flags |= BALDUR_VM_NO_FLOOR;
		else break;
	}
	if (arg + 1 != argc || (!linux_boot && (flags & BALDUR_LINUX_SMP)) ||
	    (linux_boot && (flags & (BALDUR_VM_RTOS | BALDUR_VM_PAGED))) ||
	    ((flags & BALDUR_VM_RTOS) && (flags & BALDUR_VM_PAGED))) {
		fprintf(stderr, "Usage: %s [--paged|--rtos|--linux|--linux-cmd] [--smp] [--poll] [--no-floor] guest.bin|guest.elf|Image <input >output\n", argv[0]);
		return 2;
	}
	static struct BaldurVmRequest request;
	static struct BaldurVmReply reply;
	const char *path = argv[arg];
	FILE *image = fopen(path, "rb");
	if (!image) { perror(path); return 2; }
	if (linux_boot) return boot_linux(image, flags, linux_boot == 2);
	request.version = BALDUR_VM_ABI;
	request.flags = flags;
	const int valid = read_image(image, &request);
	fclose(image);
	if (!valid) {
		fprintf(stderr, "Expected a flat AArch64 image or a static ELF linked with guest-paged.ld (use --rtos for BRT1)\n");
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
	const int os = (flags & BALDUR_VM_RTOS) != 0;
	if (length != sizeof(reply) || reply.version != BALDUR_VM_ABI ||
	    reply.outputBytes > BALDUR_VM_IO || reply.currentEL != 4 || !reply.hz ||
	    (os ? !(reply.origin == 4 || (reply.reason == BALDUR_VM_EXCEPTION && reply.origin == 5)) :
	          reply.origin != 0)) {
		fprintf(stderr, "Invalid guest reply\n");
		return 1;
	}
	fprintf(stderr, "guest_el=1 task_el=%u reason=%u detail=%08x input=%u output=%u hz=%u ticks=%u host_us=%llu\n",
	    reply.origin >> 2, reply.reason, reply.detail, request.inputBytes, reply.outputBytes, reply.hz, reply.ticks,
	    (unsigned long long)((end - start) / 1000U));
	if (reply.reason) return 3;
	if (os) fprintf(stderr, "rtos irqs=%u wakes=%u blocks=%u\n",
	                reply.detail >> 16, reply.detail >> 8 & 255U, reply.detail & 255U);
	if (fwrite(reply.output, 1, reply.outputBytes, stdout) != reply.outputBytes || fflush(stdout)) {
		perror("stdout");
		return 1;
	}
	return 0;
}
