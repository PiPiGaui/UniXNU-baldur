/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A freestanding EL0 program. It runs only inside the Gunyah VM. */
#include <stdint.h>

__attribute__((section(".text.entry")))
uint32_t start(const uint8_t *input, uint32_t length, uint8_t *output, uint32_t capacity)
{
	static const char prefix[] = "Hello from Y700 guest: ";
	const uint32_t n = sizeof(prefix) - 1;
	if (length > capacity - n) return capacity + 1;
	for (uint32_t i = 0; i < n; ++i) output[i] = prefix[i];
	for (uint32_t i = 0; i < length; ++i) output[n + i] = input[i];
	return length + n;
}
