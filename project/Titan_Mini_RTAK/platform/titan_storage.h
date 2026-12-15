/* SPDX-License-Identifier: Apache-2.0 */
#ifndef TITAN_RTAK_STORAGE_H
#define TITAN_RTAK_STORAGE_H

#include <rtthread.h>
#include <stdint.h>

/* Studio uses these flags to select the SD card workflow for this BSP. */
#define TITAN_STORAGE_FILE_SESSION 1
#define TITAN_STORAGE_AUTO_MSC 1

extern const char titan_storage_backend_name[];
int titan_storage_mount(rt_int32_t timeout_ms);
int titan_storage_file_begin(void);
int titan_storage_file_end(void);
int titan_storage_usb_export(void);
int titan_storage_usb_start(void);
int titan_storage_usb_release(void);
int titan_storage_usb_capacity(uint32_t *blocks, uint16_t *block_size);
int titan_storage_usb_sync(void);

/* Interface to the shared TinyUSB MSC callbacks. */
int titan_storage_usb_enabled(void);
int titan_storage_usb_writable(void);
int titan_storage_usb_snapshot(uint32_t *blocks, uint16_t *block_size);
int titan_storage_usb_media_set(int enabled);
int titan_storage_usb_read(uint32_t lba, uint32_t offset, void *buffer, uint32_t size);
int titan_storage_usb_write(uint32_t lba, uint32_t offset, const void *buffer, uint32_t size);

#endif
