/* SPDX-License-Identifier: Apache-2.0 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <rtthread.h>
#include <rtdevice.h>
#include <rthw.h>
#ifdef RT_USING_FINSH
#include <finsh.h>
#endif
#include "hal_data.h"
#include "tusb.h"
#include "device/dcd.h"
#include "ra8_usb_msc.h"
#include "titan_storage.h"

#if BOARD_DEVICE_RHPORT_NUM == 1
_Static_assert(BSP_CFG_XTAL_HZ == 24000000, "Titan Mini USBHS PHY requires its 24 MHz board crystal");
#endif

#define VCOM_DEVICE_NAME "vcom"
#define VCOM_RX_RING_BYTES PKG_TINYUSB_DEVICE_CDC_RX_BUFSIZE
#define VCOM_TX_RING_BYTES 8192U

static struct rt_device vcom_dev;
static struct rt_semaphore cdc_tx_space;
static volatile bool usb_started;
static volatile bool line_dtr;
static volatile bool tx_waiting;

static uint8_t rx_ring[VCOM_RX_RING_BYTES];
static size_t rx_head, rx_tail, rx_count;

static uint8_t tx_ring[VCOM_TX_RING_BYTES];
static size_t tx_head, tx_tail, tx_count;
static bool tx_last_was_cr;

static void rx_ring_reset(void)
{
    rt_base_t level = rt_hw_interrupt_disable();
    rx_head = rx_tail = rx_count = 0;
    rt_hw_interrupt_enable(level);
}

static void tx_wake_waiter(void)
{
    if (tx_waiting) {
        rt_sem_release(&cdc_tx_space);
    }
}

static bool can_wait_for_tx(void)
{
    return usb_started && line_dtr && tud_mounted() && !tud_suspended() &&
           rt_interrupt_get_nest() == 0 && rt_critical_level() == 0 &&
           rt_thread_self() != RT_NULL;
}

/* Called with interrupts disabled. */
static void tx_push_locked(uint8_t byte)
{
    if (tx_count == sizeof(tx_ring)) {
        /* Never block console output when USB is unplugged or no terminal drains IN. */
        tx_tail = (tx_tail + 1U) % sizeof(tx_ring);
        tx_count--;
    }
    tx_ring[tx_head] = byte;
    tx_head = (tx_head + 1U) % sizeof(tx_ring);
    tx_count++;
}

static void tx_enqueue_byte(uint8_t byte, bool stream)
{
    bool lf = stream && byte == '\n';
    rt_base_t level = rt_hw_interrupt_disable();
    size_t needed = (lf && !tx_last_was_cr) ? 2U : 1U;
    if (sizeof(tx_ring) - tx_count < needed && can_wait_for_tx()) {
        tx_waiting = true;
        rt_hw_interrupt_enable(level);
        rt_sem_take(&cdc_tx_space, rt_tick_from_millisecond(10));
        level = rt_hw_interrupt_disable();
        tx_waiting = false;
    }
    /* A writer may have run while waiting. Recheck CR and enqueue the pair atomically. */
    if (lf && !tx_last_was_cr) {
        tx_push_locked('\r');
    }
    tx_push_locked(byte);
    tx_last_was_cr = stream && byte == '\r';
    rt_hw_interrupt_enable(level);
}

static rt_err_t vcom_open(rt_device_t dev, rt_uint16_t oflag)
{
    /* Console and FinSH request STREAM, which RT_DEVICE_OFLAG_MASK excludes. */
    dev->open_flag |= oflag & (RT_DEVICE_OFLAG_MASK | RT_DEVICE_FLAG_STREAM);
    return RT_EOK;
}

static rt_err_t vcom_close(rt_device_t dev)
{
    (void)dev;
    tx_last_was_cr = false;
    return RT_EOK;
}

static rt_ssize_t vcom_read(rt_device_t dev, rt_off_t pos, void *buffer, rt_size_t size)
{
    (void)dev;
    (void)pos;
    uint8_t *dst = (uint8_t *)buffer;
    rt_size_t copied = 0;
    if (!dst || !size) {
        return 0;
    }
    rt_base_t level = rt_hw_interrupt_disable();
    while (copied < size && rx_count > 0) {
        dst[copied++] = rx_ring[rx_tail];
        rx_tail = (rx_tail + 1U) % sizeof(rx_ring);
        rx_count--;
    }
    rt_hw_interrupt_enable(level);
    return (rt_ssize_t)copied;
}

static rt_ssize_t vcom_write(rt_device_t dev, rt_off_t pos, const void *buffer, rt_size_t size)
{
    (void)pos;
    const uint8_t *src = (const uint8_t *)buffer;
    if (!src || !size) {
        return 0;
    }
    bool stream = (dev->open_flag & RT_DEVICE_FLAG_STREAM) != 0;
    for (rt_size_t i = 0; i < size; ++i) {
        tx_enqueue_byte(src[i], stream);
    }
    return (rt_ssize_t)size;
}

static rt_err_t vcom_control(rt_device_t dev, int cmd, void *args)
{
    (void)dev;
    (void)cmd;
    (void)args;
    return RT_EOK;
}

#ifdef RT_USING_DEVICE_OPS
static const struct rt_device_ops vcom_ops = {
    RT_NULL,
    vcom_open,
    vcom_close,
    vcom_read,
    vcom_write,
    vcom_control,
};
#endif

/* Drain TinyUSB CDC RX into our IRQ-safe ring exclusively from the USB task. */
static void cdc_service_rx(void)
{
    if (!usb_started || !tud_mounted()) {
        return;
    }
    uint8_t chunk[64];
    rt_size_t total_added = 0;
    rt_size_t ring_available = 0;
    while (tud_cdc_available() > 0) {
        rt_base_t level = rt_hw_interrupt_disable();
        size_t space = sizeof(rx_ring) - rx_count;
        rt_hw_interrupt_enable(level);
        if (space == 0) {
            break;
        }
        uint32_t want = space < sizeof(chunk) ? (uint32_t)space : (uint32_t)sizeof(chunk);
        uint32_t got = tud_cdc_read(chunk, want);
        if (got == 0) {
            break;
        }
        level = rt_hw_interrupt_disable();
        for (uint32_t i = 0; i < got; ++i) {
            if (rx_count < sizeof(rx_ring)) {
                rx_ring[rx_head] = chunk[i];
                rx_head = (rx_head + 1U) % sizeof(rx_ring);
                rx_count++;
                total_added++;
            }
        }
        ring_available = rx_count;
        rt_hw_interrupt_enable(level);
    }
    if (total_added > 0 && vcom_dev.rx_indicate != RT_NULL) {
        vcom_dev.rx_indicate(&vcom_dev, ring_available);
    }
}

/* Drain our IRQ-safe TX ring into TinyUSB CDC exclusively from the USB task. */
static void cdc_service_tx(void)
{
    if (!usb_started || !tud_mounted() || tud_suspended()) {
        return;
    }
    uint8_t chunk[256];
    bool wrote = false;
    for (;;) {
        uint32_t avail = tud_cdc_write_available();
        if (avail == 0) {
            break;
        }
        rt_base_t level = rt_hw_interrupt_disable();
        size_t n = tx_count;
        if (n > avail) {
            n = avail;
        }
        if (n > sizeof(chunk)) {
            n = sizeof(chunk);
        }
        for (size_t i = 0; i < n; ++i) {
            chunk[i] = tx_ring[(tx_tail + i) % sizeof(tx_ring)];
        }
        rt_hw_interrupt_enable(level);
        if (n == 0) {
            break;
        }
        uint32_t sent = tud_cdc_write(chunk, (uint32_t)n);
        if (sent == 0) {
            break;
        }
        level = rt_hw_interrupt_disable();
        if (sent <= tx_count) {
            tx_tail = (tx_tail + sent) % sizeof(tx_ring);
            tx_count -= sent;
        } else {
            tx_tail = tx_head;
            tx_count = 0;
        }
        rt_hw_interrupt_enable(level);
        wrote = true;
        tx_wake_waiter();
    }
    if (wrote && tud_mounted() && !tud_suspended()) {
        tud_cdc_write_flush();
    }
}

void tud_cdc_rx_cb(uint8_t itf)
{
    (void)itf;
    cdc_service_rx();
}

void tud_cdc_tx_complete_cb(uint8_t itf)
{
    (void)itf;
    tx_wake_waiter();
}

void tud_cdc_line_state_cb(uint8_t itf, bool dtr, bool rts)
{
    (void)itf;
    (void)rts;
    line_dtr = dtr;
    tx_wake_waiter();
}

void tud_mount_cb(void)
{
    line_dtr = false;
    rx_ring_reset();
}

void tud_umount_cb(void)
{
    line_dtr = false;
    rx_ring_reset();
    tx_wake_waiter();
}

void tud_resume_cb(void)
{
    tx_wake_waiter();
}

void tud_event_hook_cb(uint8_t rhport, uint32_t eventid, bool in_isr)
{
    (void)in_isr;
    if (rhport != BOARD_DEVICE_RHPORT_NUM) {
        return;
    }
    if (eventid == DCD_EVENT_BUS_RESET_START || eventid == DCD_EVENT_BUS_RESET_END ||
        eventid == DCD_EVENT_UNPLUGGED) {
        ra8_usb_msc_reset();
        line_dtr = false;
        rx_ring_reset();
        tx_wake_waiter();
    }
}

/* Vector entries owned by FSP's generated vector_data.c. */
static void usb_interrupt(uint8_t rhport)
{
    rt_interrupt_enter();
    R_BSP_IrqStatusClear(R_FSP_CurrentIrqGet());
    if (rhport == BOARD_DEVICE_RHPORT_NUM) {
        tud_int_handler(rhport);
    }
    rt_interrupt_leave();
}

void usbfs_interrupt_handler(void) { usb_interrupt(0); }
void usbfs_resume_handler(void) { usb_interrupt(0); }
void usbhs_interrupt_handler(void) { usb_interrupt(1); }
void usbfs_d0fifo_handler(void) { R_BSP_IrqStatusClear(R_FSP_CurrentIrqGet()); }
void usbfs_d1fifo_handler(void) { R_BSP_IrqStatusClear(R_FSP_CurrentIrqGet()); }
void usbhs_d0fifo_handler(void) { R_BSP_IrqStatusClear(R_FSP_CurrentIrqGet()); }
void usbhs_d1fifo_handler(void) { R_BSP_IrqStatusClear(R_FSP_CurrentIrqGet()); }

static void usb_thread(void *arg)
{
    (void)arg;
    for (;;) {
        tud_task_ext(tud_mounted() ? 1U : 10U, false);
        ra8_usb_msc_poll();
        cdc_service_rx();
        cdc_service_tx();
    }
}

static int titan_vcom_register(void)
{
    vcom_dev.type = RT_Device_Class_Char;
#ifdef RT_USING_DEVICE_OPS
    vcom_dev.ops = &vcom_ops;
#else
    vcom_dev.init = RT_NULL;
    vcom_dev.open = vcom_open;
    vcom_dev.close = vcom_close;
    vcom_dev.read = vcom_read;
    vcom_dev.write = vcom_write;
    vcom_dev.control = vcom_control;
#endif
    vcom_dev.rx_indicate = RT_NULL;
    vcom_dev.tx_complete = RT_NULL;
    vcom_dev.user_data = RT_NULL;

    rt_err_t rc = rt_device_register(&vcom_dev, VCOM_DEVICE_NAME,
                                     RT_DEVICE_FLAG_RDWR | RT_DEVICE_FLAG_INT_RX | RT_DEVICE_FLAG_STREAM);
    if (rc != RT_EOK) {
        return rc;
    }
#if defined(RT_USING_CONSOLE)
    rt_console_set_device(VCOM_DEVICE_NAME);
#endif
    return RT_EOK;
}
INIT_BOARD_EXPORT(titan_vcom_register);

static int titan_usb_start(void)
{
    extern int tusb_board_init(void);
    if (tusb_board_init() != RT_EOK) {
        return -RT_EIO;
    }
    if (rt_sem_init(&cdc_tx_space, "vcom_tx", 0, RT_IPC_FLAG_PRIO) != RT_EOK) {
        return -RT_ERROR;
    }
    if (ra8_usb_msc_init() != RT_EOK) {
        return -RT_ENOMEM;
    }
#if BOARD_DEVICE_RHPORT_NUM == 1
    R_BSP_IrqCfg(USBHS_USB_INT_RESUME_IRQn, 10, NULL);
#else
    R_BSP_IrqCfg(USBFS_INT_IRQn, 10, NULL);
    R_BSP_IrqCfg(USBFS_RESUME_IRQn, 10, NULL);
#endif
    const tusb_rhport_init_t init = {
        .role = TUSB_ROLE_DEVICE,
        .speed = BOARD_DEVICE_RHPORT_SPEED == OPT_MODE_HIGH_SPEED ? TUSB_SPEED_HIGH : TUSB_SPEED_FULL,
    };
    if (!tusb_init(BOARD_DEVICE_RHPORT_NUM, &init)) {
        return -RT_EIO;
    }
#if BOARD_DEVICE_RHPORT_NUM == 1
    /* RA8P1 UM Rev.1.30 section 38.2.2: reserved BUSWAIT bits must remain zero; BWAIT=7. */
    R_USB_HS0->BUSWAIT = 0x0007U;
#endif
    usb_started = true;
    rt_thread_t thread = rt_thread_create("tusb", usb_thread, RT_NULL,
                                          PKG_TINYUSB_STACK_SIZE, PKG_TINYUSB_THREAD_PRIORITY, 10);
    if (!thread) {
        return -RT_ENOMEM;
    }
    return rt_thread_startup(thread);
}
INIT_DEVICE_EXPORT(titan_usb_start);

/* The camera application can cache the model before the first PC export. */
rt_weak void titan_rtak_preload(void) {}

static int titan_usb_storage_boot(void)
{
    if (titan_storage_mount(1500) == RT_EOK) { titan_rtak_preload(); }
    int result = titan_storage_usb_export();
    if (result != RT_EOK)
        rt_kprintf("[rtak] SD export failed (%d). Check 'usb_msc status'.\n", result);
#if defined(RT_USING_FINSH) && defined(RT_USING_DEVICE) && !defined(RT_USING_POSIX_STDIO)
    rt_console_set_device(VCOM_DEVICE_NAME);
#endif
    return RT_EOK;
}
INIT_ENV_EXPORT(titan_usb_storage_boot);
