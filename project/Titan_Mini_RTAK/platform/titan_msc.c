/* SPDX-License-Identifier: Apache-2.0 */
#include <rtthread.h>
#include <rthw.h>
#include <errno.h>
#include "titan_msc.h"
#include "titan_storage.h"

/* Reuse the pinned SDK transport. Gate the entire BOT command, including
 * the interval between accepting WRITE10 and receiving its first OUT packet.
 * The block driver alone cannot see this interval. */
#define mscd_xfer_cb rtak_bot_xfer
#define mscd_reset rtak_bot_reset
#include "msc_ra8.c"
#undef mscd_reset
#undef mscd_xfer_cb

static volatile bool paused;
enum media_state { HOST_READY, HOST_REFRESH, HOST_CHANGED };
static volatile enum media_state media_state;
static volatile bool prevent;
static volatile bool write_seen;
static volatile bool accepting;
static volatile rt_tick_t last_write;

int titan_msc_paused(void)
{
    return paused;
}

/* Never wait with the DFS lock held. The guard interval rejects a board
 * request in a burst of PC copies. It cannot flush the host's cache. */
int titan_msc_pause(void)
{
    rt_base_t level = rt_hw_interrupt_disable();
    bool recent = write_seen && (rt_tick_t)(rt_tick_get() - last_write) < 2 * RT_TICK_PER_SECOND;
    bool host = titan_storage_usb_enabled();
    bool io = paused || accepting || _mscd_itf.pending_io || ra8_usb_msc_needs_service() ||
              (host && _mscd_itf.stage != MSC_STAGE_CMD);
    bool busy = io || (host && (recent || prevent));
    if (!busy) paused = true;
    rt_hw_interrupt_enable(level);
    return busy ? -EBUSY : 0;
}

void titan_msc_resume(int modified)
{
    rt_base_t level = rt_hw_interrupt_disable();
    if (modified && titan_storage_usb_enabled()) media_state = HOST_REFRESH;
    paused = false;
    rt_hw_interrupt_enable(level);
}

void mscd_reset(uint8_t rhport)
{
    rtak_bot_reset(rhport);
    prevent = false;
    /* A bus reset must not release an active local transaction. */
}

static bool media_command(uint8_t op)
{
    return op == SCSI_CMD_TEST_UNIT_READY || op == SCSI_CMD_READ_CAPACITY_10 ||
           op == SCSI_CMD_READ_FORMAT_CAPACITY || op == SCSI_CMD_READ_10 ||
           op == SCSI_CMD_WRITE_10 || op == 0x35; /* SYNCHRONIZE CACHE */
}

bool mscd_xfer_cb(uint8_t rhport, uint8_t ep, xfer_result_t event, uint32_t count)
{
    mscd_interface_t *msc = &_mscd_itf;
    if (msc->stage == MSC_STAGE_STATUS_SENT && msc->cbw.command[0] == SCSI_CMD_WRITE_10 &&
        msc->csw.status == MSC_CSW_STATUS_PASSED) {
        last_write = rt_tick_get();
        write_seen = true;
    }
    if (msc->stage != MSC_STAGE_CMD || ep != msc->ep_out || count != sizeof(msc_cbw_t) ||
        tu_le32toh(tu_unaligned_read32(_mscd_epbuf.buf)) != MSC_CBW_SIGNATURE)
        return rtak_bot_xfer(rhport, ep, event, count);

    const msc_cbw_t *cbw = (const msc_cbw_t *)_mscd_epbuf.buf;
    const uint8_t op = cbw->command[0];
    rt_base_t level = rt_hw_interrupt_disable();
    accepting = true;
    bool local = paused;
    enum media_state notice = media_state;
    bool reject = (local || notice != HOST_READY) && media_command(op) && cbw->lun == 0;
    /* Do not let a delayed WRITE or cache flush consume the notification. */
    if (!local && reject && op != SCSI_CMD_WRITE_10 && op != 0x35)
        media_state = notice == HOST_REFRESH ? HOST_CHANGED : HOST_READY;
    rt_hw_interrupt_enable(level);

    bool ok;
    if (reject) {
        /* Windows caches directory entries across a lone UNIT ATTENTION.
         * Report the removable medium change on two separate host probes.
         * The composite device and its CDC console never disconnect. */
        memcpy(&msc->cbw, cbw, sizeof(*cbw));
        msc->csw.signature = MSC_CSW_SIGNATURE;
        msc->csw.tag = cbw->tag;
        msc->xferred_len = 0;
        msc->total_len = cbw->total_bytes;
        if (local) tud_msc_set_sense(0, SCSI_SENSE_NOT_READY, 0x04, 0x01);
        else if (notice == HOST_REFRESH) tud_msc_set_sense(0, SCSI_SENSE_NOT_READY, 0x3a, 0x00);
        else tud_msc_set_sense(0, SCSI_SENSE_UNIT_ATTENTION, 0x28, 0x00);
        fail_scsi_op(msc, MSC_CSW_STATUS_FAILED);
        ok = proc_stage_status(msc);
    } else {
        ok = rtak_bot_xfer(rhport, ep, event, count);
        if (ok && msc->csw.status == MSC_CSW_STATUS_PASSED) {
            if (op == SCSI_CMD_PREVENT_ALLOW_MEDIUM_REMOVAL)
                prevent = (msc->cbw.command[4] & 3) != 0;
            else if (op == SCSI_CMD_START_STOP_UNIT && (msc->cbw.command[4] & 3) == 2)
                write_seen = prevent = false;
        }
    }
    accepting = false;
    return ok;
}
