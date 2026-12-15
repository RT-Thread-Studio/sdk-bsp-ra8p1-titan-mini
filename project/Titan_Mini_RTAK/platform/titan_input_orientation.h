/* SPDX-License-Identifier: Apache-2.0 */
#ifndef TITAN_INPUT_ORIENTATION_H
#define TITAN_INPUT_ORIENTATION_H
#include <stdint.h>
#if defined(__ARM_FEATURE_MVE) && (__ARM_FEATURE_MVE & 1)
#include <arm_mve.h>
#endif

/* RGB565 VGA -> NHWC int8 192x192: pad 24 rows on either side; the bilinear
 * 192x144 region is symmetric under a vertical reflection of the input.
 * Keep the letterbox metadata and both pad bands intact. */
static inline void titan_orient_input(int8_t *input)
{
    enum { ROW_BYTES = 192 * 3, PAD_ROWS = 24, IMAGE_ROWS = 144 };
    for (unsigned y = 0; y < IMAGE_ROWS / 2; ++y) {
        int8_t *top = input + (PAD_ROWS + y) * ROW_BYTES;
        int8_t *bottom = input + (PAD_ROWS + IMAGE_ROWS - 1 - y) * ROW_BYTES;
#if defined(__ARM_FEATURE_MVE) && (__ARM_FEATURE_MVE & 1)
        for (unsigned x = 0; x < ROW_BYTES; x += 16) {
            int8x16_t a = vld1q_s8(top + x);
            int8x16_t b = vld1q_s8(bottom + x);
            vst1q_s8(top + x, b);
            vst1q_s8(bottom + x, a);
        }
#else
        for (unsigned x = 0; x < ROW_BYTES; ++x) {
            int8_t a = top[x];
            top[x] = bottom[x];
            bottom[x] = a;
        }
#endif
    }
}
#endif
