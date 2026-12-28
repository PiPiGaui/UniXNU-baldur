/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef BALDUR_VM_H
#define BALDUR_VM_H

#include <stdint.h>

/* A single synchronous call runs a trusted flat AArch64 program at guest
 * EL0 using the stock Gunyah hypervisor. No host or VM pointers in the ABI. */
#define BALDUR_VM_ABI 1U
#define BALDUR_VM_PAGED 1U
#define BALDUR_VM_POLL 2U  /* host only, use the original timed RX polling */
#define BALDUR_VM_SEGMENTS 4U /* a paged image with separate writable data */
#define BALDUR_VM_NO_FLOOR 8U /* host only, no screen-off CPU vote */
#define BALDUR_VM_ENTRY 0x80010000U
#define BALDUR_VM_RX_BYTES 24576U
#define BALDUR_VM_RW_BYTES 40960U
#define BALDUR_VM_IMAGE 32768U
#define BALDUR_VM_IO 16384U
#define BALDUR_VM_CTL "hw.baldur_vm_run"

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
