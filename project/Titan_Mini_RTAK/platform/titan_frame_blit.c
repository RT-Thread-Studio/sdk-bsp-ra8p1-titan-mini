/* SPDX-License-Identifier: Apache-2.0 */
#include <rtthread.h>
#include "hal_data.h"
#include "titan_frame_blit.h"

extern d2_device *d2_handle_obj_get(void);
extern d2_renderbuffer *d2_renderbuffer_get(void);

int titan_frame_blit_submit(const uint8_t *vin_frame, unsigned back)
{
    d2_device *device = d2_handle_obj_get();
    d2_renderbuffer *buffer = d2_renderbuffer_get();
    if (!device || !buffer || !vin_frame || back >= 2) return -RT_ERROR;
    d2_s32 err = d2_selectrenderbuffer(device, buffer);
    if (err == D2_OK)
        err = d2_framebuffer(device, fb_background[back], DISPLAY_BUFFER_STRIDE_PIXELS_INPUT0,
                             DISPLAY_HSIZE_INPUT0, DISPLAY_VSIZE_INPUT0, d2_mode_rgb565);
    if (err == D2_OK)
        err = d2_cliprect(device, 80, 0, 719, 479);
    if (err == D2_OK)
        err = d2_setblendmode(device, d2_bm_one, d2_bm_zero);
    if (err == D2_OK)
        err = d2_setblitsrc(device, (void *)vin_frame, 640, 640, 480, d2_mode_rgb565);
    if (err == D2_OK)
        err = d2_blitcopy(device, 640, 480, 0, 0, 640 << 4, 480 << 4, 80 << 4, 0, d2_bf_mirrorv);
    if (err == D2_OK) {
        err = d2_executerenderbuffer(device, buffer, 0);
        /* d2_executerenderbuffer may report a deferred error after starting HW. */
        if (err != D2_OK) (void)d2_flushframe(device);
    }
    if (err != D2_OK) {
        rt_kprintf("[rtak] G2D submission failed %d\n", (int)err);
        return -RT_ERROR;
    }
    return 0;
}

int titan_frame_blit_finish(void)
{
    d2_s32 err = d2_flushframe(d2_handle_obj_get());
    __DSB();
    return err == D2_OK ? 0 : -RT_ERROR;
}
