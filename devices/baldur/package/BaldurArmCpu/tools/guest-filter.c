/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Horizontal three-tap smoothing of a row-major 8-bit grayscale image. */
#include <stdint.h>

__attribute__((section(".text.entry")))
uint32_t start(const uint8_t *input, uint32_t length, uint8_t *output, uint32_t capacity)
{
	const uint32_t width = 128;
	if (length % width || length > capacity) return capacity + 1;
	for (uint32_t row = 0; row < length; row += width) {
		output[row] = input[row];
		for (uint32_t x = 1; x < width - 1; ++x) {
			const uint32_t i = row + x;
			output[i] = (input[i - 1] + 2U * input[i] + input[i + 1] + 2U) >> 2;
		}
		output[row + width - 1] = input[row + width - 1];
	}
	return length;
}
