/* SPDX-License-Identifier: Apache-2.0 */
#include <rtthread.h>
#include <rtdevice.h>
#include <string.h>
#include "hal_data.h"
#include "titan_camera.h"
#include "titan_lcd.h"
#include "titan_memory.h"
#include "rt_ai_yolo.h"
#include "rtak_app.h"
#include "yolov8_app.h"
#include "model.h"
#include "titan_frame_blit.h"
#include "titan_input_orientation.h"


#define CAM_W 640u
#define CAM_H 480u
#define CAM_ROW (2u * CAM_W)
#define CAM_SIZE (CAM_ROW * CAM_H)
#define LCD_W DISPLAY_HSIZE_INPUT0
#define LCD_STRIDE DISPLAY_BUFFER_STRIDE_BYTES_INPUT0
#define LEFT ((LCD_W - CAM_W) / 2u)
#define DTCM __attribute__((section(".dtcm"), aligned(32)))

_Static_assert(DISPLAY_BITS_PER_PIXEL_INPUT0 == 16 && LCD_W >= CAM_W && DISPLAY_VSIZE_INPUT0 == CAM_H,
               "Review Titan LCD geometry");
_Static_assert(RTAK_MODEL_INPUT0_CHANNELS == 3 && RTAK_MODEL_OUTPUT0_RANK == 3 &&
               RTAK_MODEL_OUTPUT0_DIM0 == 1 && RTAK_MODEL_OUTPUT0_DIM1 == 84,
               "This camera example requires a COCO80 YOLO head [1,84,N]");


_Static_assert(CAM_W == 640 && CAM_H == 480 && LCD_W == 800 && LEFT == 80,
               "Review the Titan G2D blit rectangle");
_Static_assert(RTAK_MODEL_INPUT0_WIDTH == 192 && RTAK_MODEL_INPUT0_HEIGHT == 192 &&
               RTAK_MODEL_INPUT0_LAYOUT == RT_AI_TENSOR_NHWC && RTAK_MODEL_INPUT0_BYTES == 192u*192u*3u,
               "Review the input orientation kernel for a different camera/model geometry");

static int8_t input[RTAK_MODEL_INPUT0_BYTES] DTCM;
static rt_ai_detection_t candidates[RTAK_MODEL_OUTPUT0_DIM2] DTCM;
static rt_ai_yolo_t yolo;

/* 3 buffers armed in VIN, one pending and one held by our thread. */
_Static_assert(CAM_SIZE % 128u == 0, "Each VIN buffer must own whole aligned cache lines");
static uint8_t frames[5][CAM_SIZE] __attribute__((section(".sdram_noinit"), aligned(128)));
static uint8_t *free_frames[5];
static unsigned nfree;
static uint8_t *ready;
static uint32_t ready_seq;
static unsigned back = 1;
static volatile unsigned shown, last_seq, last_boxes, fps10;
static volatile unsigned lcd_scans, lcd_underflow_frames;
static volatile int enabled;
static const char *volatile state = "paused";
static struct rt_semaphore camera_done;
static int worker_pending, cleanup_error, blit_quarantined;

static int camera_sync_init(void)
{
    return rt_sem_init(&camera_done, "rtakcam", 0, RT_IPC_FLAG_PRIO);
}
INIT_ENV_EXPORT(camera_sync_init);

bool titan_lcd_is_open(void)
{
    return g_display0_ctrl.state == DISPLAY_STATE_DISPLAYING;
}

/* This example owns the LCD scanout. BufferChange's hardware latch is polled below. */
void DisplayVsyncCallback(display_callback_args_t *args)
{
    if (args && args->event == DISPLAY_EVENT_LINE_DETECTION) {
        ++lcd_scans;
        if (R_GLCDC->SYSCNT.STMON & 2u) {
            ++lcd_underflow_frames;
            R_GLCDC->SYSCNT.STCLR = 2u;
        }
    }
}

/* The camera port calls these with IRQs masked or before starting VIN. */
static uint8_t *take_for_vin(void *unused)
{
    (void)unused;
    if (ready) {
        uint8_t *unused_ready = ready;
        ready = RT_NULL;
        return unused_ready;
    }
    return nfree ? free_frames[--nfree] : RT_NULL;
}

static void completed(void *unused, uint8_t *data, uint32_t sequence)
{
    (void)unused;
    ready = data;
    ready_seq = sequence;
}

static int camera_open(void)
{
    const titan_camera_config_t config = {.width=CAM_W, .height=CAM_H, .rgb565=true};
    const titan_camera_sink_t sink = {.take_buffer=take_for_vin, .complete_buffer=completed};
    nfree = 0;
    ready = RT_NULL;
    /* Initialize DMA ownership before programming any hardware mailbox. */
    titan_cache_clean_invalidate(frames, sizeof(frames));
    for (unsigned i = 0; i < 5; ++i)
        free_frames[nfree++] = frames[i];
    if (titan_camera_clock_start(25000000u)) return -RT_ERROR;
    rt_pin_mode(TITAN_CAMERA_POWER_PIN, PIN_MODE_OUTPUT);
    rt_pin_mode(TITAN_CAMERA_RESET_PIN, PIN_MODE_OUTPUT);
    rt_pin_write(TITAN_CAMERA_POWER_PIN, PIN_HIGH);
    rt_pin_write(TITAN_CAMERA_RESET_PIN, PIN_LOW);
    rt_thread_mdelay(10);
    rt_pin_write(TITAN_CAMERA_POWER_PIN, PIN_LOW);
    rt_thread_mdelay(10);
    rt_pin_write(TITAN_CAMERA_RESET_PIN, PIN_HIGH);
    rt_thread_mdelay(20);
    if (titan_camera_sensor_reset() || titan_camera_sensor_size(CAM_W, CAM_H) ||
        titan_camera_open(&config, &sink, CAM_SIZE) || titan_camera_start()) return -RT_ERROR;
    return 0;
}

static int next_frame(uint8_t **detached, uint32_t *seq)
{
    rt_tick_t start = rt_tick_get();
    uint8_t *frame;
    do {
        if (!enabled) return -RT_EINTR;
        rt_base_t level = rt_hw_interrupt_disable();
        frame = ready;
        if (frame) {
            ready = RT_NULL;
            *seq = ready_seq;
        }
        rt_hw_interrupt_enable(level);
        if (frame) break;
        if (titan_camera_error() || rt_tick_get() - start >= 2 * RT_TICK_PER_SECOND)
            return -RT_ETIMEOUT;
        titan_camera_wait(20);
    } while (1);

    *detached = frame;
    return 0;
}

static void release_frame(uint8_t *detached)
{
    rt_base_t level = rt_hw_interrupt_disable();
    free_frames[nfree++] = detached;
    rt_hw_interrupt_enable(level);
}

static int prepare_frame(rt_ai_image_t *view, uint32_t *sequence)
{
    uint8_t *raw;
    int err = next_frame(&raw, sequence);
    if (err) return err;
    uint8_t *dst = fb_background[back] + 2u * LEFT;
    *view = (rt_ai_image_t){.data=dst, .width=CAM_W, .height=CAM_H, .stride=LCD_STRIDE,
            .bytes=sizeof(fb_background[0]) - 2u * LEFT, .format=RT_AI_PIXEL_RGB565};
    err = titan_frame_blit_submit(raw, back);
    /* A delayed D/AVE error can be reported after starting DMA. Quarantine
     * this static frame on any submission failure, even if a flush was tried. */
    if (!err) err = titan_frame_blit_finish();
    if (err) {
        blit_quarantined = 1;
        return err;
    }

    /* VIN has detached raw. Discard stale read-only lines before any CPU
     * pixel access; G2D is an independent reader of these same SDRAM bytes. */
    titan_cache_invalidate(raw, CAM_SIZE);
    /* G2D has finished reading this detached VIN frame. Prepare the same
     * pixels through the CPU cache, without competing with the GPU for SDRAM. */
    rt_ai_image_t sensor = {.data=raw, .bytes=CAM_SIZE, .width=CAM_W, .height=CAM_H,
                            .stride=CAM_ROW, .format=RT_AI_PIXEL_RGB565};
    rt_ai_status_t result = rt_ai_yolo_prepare(&yolo, &sensor);
    if (result == RT_AI_OK) titan_orient_input(input);
    /* CPU and G2D only read raw, so it has no dirty payload to clean.
     * On its next detach we invalidate any lines left from this capture. */
    release_frame(raw);
    return result == RT_AI_OK ? 0 : -RT_ERROR;
}

static int present(void)
{
    rt_tick_t start = rt_tick_get();
    __DSB();
    fsp_err_t err;
    do {
        err = R_GLCDC_BufferChange(&g_display0_ctrl, fb_background[back], DISPLAY_FRAME_LAYER_1);
        if (err == FSP_SUCCESS) break;
        if (err != FSP_ERR_INVALID_UPDATE_TIMING || rt_tick_get() - start > RT_TICK_PER_SECOND)
            return -RT_ERROR;
        rt_thread_mdelay(1);
    } while (1);
    while (R_GLCDC->GR[0].VEN_b.PVEN) {
        if (rt_tick_get() - start > RT_TICK_PER_SECOND) return -RT_ETIMEOUT;
        rt_thread_mdelay(1);
    }
    back ^= 1u;
    return 0;
}

static void stream(void *parameter)
{
    (void)parameter;
    rt_tick_t window = rt_tick_get();
    unsigned window_frames = 0;
    int error = 0;
    while (enabled) {
        rt_ai_image_t view;
        uint32_t sequence;
        size_t count;
        const rt_ai_detection_t *boxes;
        if ((error = prepare_frame(&view, &sequence))) break;
        rt_ai_status_t rc = rt_ai_yolo_infer(&yolo, &boxes, &count);
        if (rc == RT_AI_OK)
            rc = rt_ai_draw_detections(&view, boxes, count, yolov8_labels, YOLOV8_LABEL_COUNT);
        if (rc != RT_AI_OK) {
            rt_kprintf("[rtak] inference/overlay failed (%d)\n", rc);
            error = -RT_ERROR;
            break;
        }
        char caption[32];
        rt_snprintf(caption, sizeof(caption), "FPS %u.%u", fps10 / 10, fps10 % 10);
        rt_ai_draw_text(&view, 5, 5, caption, 2, 0, 0, 0);
        rt_ai_draw_text(&view, 4, 4, caption, 2, 255, 255, 255);
        if ((error = present())) break;
        shown++;
        last_seq = sequence;
        last_boxes = (unsigned)count;
        ++window_frames;
        rt_tick_t elapsed = rt_tick_get() - window;
        if (elapsed >= RT_TICK_PER_SECOND) {
            fps10 = 10u * RT_TICK_PER_SECOND * window_frames / elapsed;
            window_frames = 0;
            window += elapsed;
        }
    }
    if (error == -RT_EINTR && !enabled) error = 0;
    enabled = 0;
    if (rt_ai_yolo_close(&yolo) != RT_AI_OK) cleanup_error = -RT_ERROR;
    if (titan_camera_close() != 0) cleanup_error = -RT_ERROR;
    state = error || cleanup_error ? "error" : "paused";
    if (error || cleanup_error)
        rt_kprintf("[rtak] camera stopped error=%d cleanup=%d vin=0x%08x\n",
                   error, cleanup_error, titan_camera_error());
    rt_sem_release(&camera_done);
}

/* The shared command lock serializes requests. Join the previous worker before
 * reusing its buffers or letting the file runner allocate the model arena. */
int rtak_board_camera_stop(void)
{
    if (worker_pending) {
        enabled = 0;
        int result = rt_sem_take(&camera_done, rt_tick_from_millisecond(15000));
        if (result != RT_EOK) return result;
        worker_pending = 0;
    }
    return cleanup_error;
}

int rtak_board_camera_start(void)
{
    if (worker_pending && enabled) return RT_EOK;
    if (rtak_board_camera_stop() != RT_EOK || blit_quarantined) return -RT_ERROR;
    if (rtak_board_model_ready() != RT_EOK) return -RT_ERROR;
    if (!titan_lcd_is_open()) {
        rt_kprintf("[rtak] camera display unavailable\n");
        return -RT_ERROR;
    }
    state = "starting-camera";
    if (camera_open()) goto failed;
    rt_ai_status_t rc = rt_ai_yolo_open_static(&yolo, &RTAK_MODEL, &yolov8_params, input,
                                               sizeof(input), candidates, RTAK_MODEL_OUTPUT0_DIM2);
    if (rc != RT_AI_OK) {
        rt_kprintf("[rtak] YOLO open failed (%d)\n", rc);
        goto failed;
    }
    /* Clear the inactive buffer; the SDK initialized scanout buffer zero. */
    memset(fb_background[back], 0, sizeof(fb_background[back]));
    rt_thread_t worker = rt_thread_create("rtak_cam", stream, RT_NULL,
                                          RT_MAIN_THREAD_STACK_SIZE, RT_MAIN_THREAD_PRIORITY, 10);
    if (!worker) goto failed;
    worker_pending = enabled = 1;
    state = "streaming";
    if (rt_thread_startup(worker) == RT_EOK) return RT_EOK;
    worker_pending = enabled = 0;
    rt_thread_delete(worker);
failed:
    rt_kprintf("[rtak] %s failed, VIN/CSI status=0x%08x\n", state, titan_camera_error());
    if (rt_ai_yolo_close(&yolo) != RT_AI_OK) cleanup_error = -RT_ERROR;
    if (titan_camera_close() != 0) cleanup_error = -RT_ERROR;
    state = "error";
    return -RT_ERROR;
}

void rtak_board_camera_status(void)
{
    rt_kprintf("rtak_camera %s shown=%u vin_seq=%u boxes=%u fps=%u.%u vin_error=0x%08x lcd_scans=%u lcd_underflow_frames=%u\n",
               state, shown, last_seq, last_boxes, fps10 / 10, fps10 % 10, titan_camera_error(), lcd_scans, lcd_underflow_frames);
}

void titan_rtak_preload(void)
{
    (void)rtak_board_model_ready();
}

void hal_entry(void)
{
    char *args[] = {"rtak", "camera", "start"};
    if (rtak_command(3, args) != RT_EOK)
        rt_kprintf("[rtak] live camera unavailable; file detection remains accessible from MSH\n");
}
