/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Histogram equalization of an 8-bit grayscale buffer. Each new VM
 * gets initialized bounds and a fresh zero-filled histogram. */
#include <stdint.h>

struct bounds { uint32_t low, high; };
struct bounds range = { 255, 0 };
uint32_t histogram[256];
uint8_t lookup[256];

__attribute__((section(".text.entry")))
uint32_t start(const uint8_t *input, uint32_t length, uint8_t *output, uint32_t capacity)
{
	if (length > capacity) return capacity + 1;
	if (!length) return 0;
	for (uint32_t i = 0; i < length; ++i) {
		const uint32_t v = input[i];
		++histogram[v];
		if (v < range.low) range.low = v;
		if (v > range.high) range.high = v;
	}
	const uint32_t span = length - histogram[range.low];
	uint32_t cumulative = 0;
	lookup[range.low] = span ? 0 : (uint8_t)range.low;
	for (uint32_t v = range.low + 1; v <= range.high; ++v) {
		cumulative += histogram[v];
		lookup[v] = (uint8_t)((cumulative * 255 + span / 2) / span);
	}
	for (uint32_t i = 0; i < length; ++i) output[i] = lookup[input[i]];
	return length;
}
