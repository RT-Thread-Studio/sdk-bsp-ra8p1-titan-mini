/* SPDX-License-Identifier: Apache-2.0 */
#ifndef TITAN_FRAME_BLIT_H
#define TITAN_FRAME_BLIT_H
#include <stdint.h>

/* One display-owner thread. The caller holds vin_frame and the inactive LCD
 * buffer until finish returns. Submit reports queued work, not completion. */
int titan_frame_blit_submit(const uint8_t *vin_frame, unsigned back);
int titan_frame_blit_finish(void);
#endif
