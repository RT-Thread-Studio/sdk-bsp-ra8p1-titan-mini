/* SPDX-License-Identifier: Apache-2.0 */
#include <rtthread.h>
#include "hal_data.h"
#include "titan_lcd.h"

/* The shared FSP display configuration also references these callbacks. */
bool titan_lcd_is_open(void)
{
    return g_display0_ctrl.state == DISPLAY_STATE_DISPLAYING;
}

void DisplayVsyncCallback(display_callback_args_t *args)
{
    (void)args;
}

void hal_entry(void)
{
    rt_kprintf("[rtak] Titan Mini SDK template, no model installed.\n");
    rt_kprintf("[rtak] Generate a model project with RT-AK Studio.\n");
}
