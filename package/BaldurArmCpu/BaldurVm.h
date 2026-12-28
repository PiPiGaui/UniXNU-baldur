/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef BALDUR_VM_H
#define BALDUR_VM_H

#include <stdint.h>

/* Synchronous trusted AArch64 guests on the stock Gunyah hypervisor.
 * Normal tasks run at guest EL0. The optional RTOS supplies its own EL1
 * vectors, clock and scheduler. No host or VM pointers in the ABI. */
#define BALDUR_VM_ABI 1U
#define BALDUR_VM_PAGED 1U
#define BALDUR_VM_POLL 2U  /* host only, use the original timed RX polling */
#define BALDUR_VM_SEGMENTS 4U /* ELF image with separate writable data */
#define BALDUR_VM_NO_FLOOR 8U /* host only, no screen-off CPU vote */
#define BALDUR_VM_RTOS 16U /* tagged EL1 ELF, never combined with PAGED */
#define BALDUR_LINUX_SMP 32U /* two proxy vCPUs, Linux requests only */
#define BALDUR_VM_RTOS_TAG "\x02\x00\x00\x14" "BRT1" /* b .+8 followed by the ABI tag */
#define BALDUR_VM_ENTRY 0x80010000U
#define BALDUR_VM_RX_BYTES 24576U
#define BALDUR_VM_RW_BYTES 40960U
#define BALDUR_VM_IMAGE 32768U
#define BALDUR_VM_IO 16384U
#define BALDUR_VM_CTL "hw.baldur_vm_run"

/* Separate variable-length request. The flat little-endian arm64 Image
 * immediately follows the header. The reply contains the console tail. */
#define BALDUR_LINUX_CTL "hw.baldur_vm_linux"
#define BALDUR_LINUX_INPUT 1024U
#define BALDUR_LINUX_IMAGE (8U << 20)
struct BaldurLinuxRequest {
	uint32_t version, imageBytes, inputBytes, flags;
	uint8_t input[BALDUR_LINUX_INPUT];
};

enum {
	BALDUR_VM_RETURNED = 0, BALDUR_VM_TIMER = 1,
	BALDUR_VM_EXCEPTION = 2, BALDUR_VM_OVERFLOW = 3
};

struct BaldurVmRequest {
	uint32_t version, imageBytes, inputBytes, flags;
	uint8_t image[BALDUR_VM_IMAGE];
	uint8_t input[BALDUR_VM_IO];
};

struct BaldurVmReply {
	uint32_t version, reason, outputBytes, detail;
	uint32_t hz, ticks, currentEL, origin;
	uint8_t output[BALDUR_VM_IO];
};

#endif
