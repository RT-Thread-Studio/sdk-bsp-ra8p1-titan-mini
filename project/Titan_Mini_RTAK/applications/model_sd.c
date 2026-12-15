/* SPDX-License-Identifier: Apache-2.0 */
#include <rtthread.h>
#include <rtdevice.h>
#include <dfs_fs.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdint.h>
#include "model.h"
#include "rtak_app.h"
#include "titan_memory.h"
#include "titan_storage.h"

extern uint8_t __rtak_model_start[], __rtak_model_end[];
static volatile int validated;

int titan_rtak_model_ready(void)
{
    return validated;
}

static uint32_t update_crc32(uint32_t crc, const uint8_t *bytes, size_t size)
{
    while (size--) {
        crc ^= *bytes++;
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return crc;
}

/* Boot and shell requests use the same RT-AK command lock. */
int titan_rtak_load_model(void)
{
    if (validated) return RT_EOK;
    const size_t size = (uintptr_t)__rtak_model_end - (uintptr_t)__rtak_model_start;
    if (size != RTAK_MODEL_BINARY_BYTES || !titan_memory_is_bus_accessible(__rtak_model_start, size))
        return -RT_ERROR;
    int result = titan_storage_mount(2000);
    if (result == -EBUSY) {
        rt_kprintf("[rtak] SD busy. Retry after the file transfer finishes.\n");
        return -RT_ERROR;
    }
    if (result != RT_EOK) {
        rt_kprintf("[rtak] FAT SD mount failed; insert a FAT SD card or run sd_mount\n");
        return -RT_ERROR;
    }
    int fd = open("/rtak-model.bin", O_RDONLY);
    if (fd < 0) {
        rt_kprintf("[rtak] /rtak-model.bin missing\n");
        return -RT_ERROR;
    }
    uint32_t crc = UINT32_MAX;
    size_t done = 0;
    while (done < size) {
        size_t chunk = size - done > 8192 ? 8192 : size - done;
        int count = read(fd, __rtak_model_start + done, chunk);
        if (count <= 0) break;
        crc = update_crc32(crc, __rtak_model_start + done, (size_t)count);
        done += (size_t)count;
    }
    uint8_t extra;
    int tail = read(fd, &extra, 1);
    close(fd);
    crc = ~crc;
    if (done != size || tail != 0 || crc != RTAK_MODEL_CRC32) {
        rt_kprintf("[rtak] wrong SD model: read=%u expected=%u crc=%08x expected=%08x\n",
                   (unsigned)done, (unsigned)size, crc, RTAK_MODEL_CRC32);
        return -RT_ERROR;
    }
    titan_cache_clean(__rtak_model_start, size);
    validated = 1;
    rt_kprintf("[rtak] SD model ready at %p bytes=%u crc32=%08x\n", __rtak_model_start, (unsigned)size, crc);
    return 0;
}

int rtak_board_model_ready(void)
{
    return titan_rtak_load_model();
}

const char *rtak_board_storage_root(void)
{
    return "/";
}

const char *rtak_board_name(void)
{
    return "titan_mini";
}
