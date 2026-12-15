/* SPDX-License-Identifier: Apache-2.0 */
#include <rtthread.h>
#include <errno.h>
#include <stdbool.h>
#include <rtdevice.h>
#include <dfs_fs.h>
#include <dfs_file.h>
#include "titan_storage.h"
#include <rthw.h>
#include "ffconf.h"
#include <fcntl.h>
#include <drivers/mmcsd_core.h>
#include "titan_sdhi.h"
#include "titan_msc.h"

/* Use FatFs' configured fallback date when the board has no wall clock. */
uint32_t __wrap_get_fattime(void)
{
#ifdef RT_USING_RTC
    extern uint32_t __real_get_fattime(void);
    return __real_get_fattime();
#else
    return ((uint32_t)(FF_NORTC_YEAR - 1980) << 25) |
           ((uint32_t)FF_NORTC_MON << 21) | ((uint32_t)FF_NORTC_MDAY << 16);
#endif
}

const char titan_storage_backend_name[] = "sd";
#define STORAGE_DEVICE "sd"
static int storage_backend_ready(void) { return titan_sdhi_is_ready(); }
static int storage_backend_writable(void) { return !titan_sdhi_write_protected(); }
static int storage_backend_sync(void) { return titan_sdhi_sync(); }
static int storage_backend_init(rt_int32_t timeout_ms)
{
    if (storage_backend_ready()) { return RT_EOK; }
    int result = titan_sdhi_probe();
    if (result != RT_EOK) { return result; }
    /* A timeout leaves the original enumeration in flight. A second change
     * event could detach its live card/device objects instead of retrying. */
    result = mmcsd_wait_cd_changed(timeout_ms > 0 ? rt_tick_from_millisecond(timeout_ms) : 0);
    if (result == MMCSD_HOST_PLUGED)
    {
        titan_sdhi_probe_complete(1);
        return storage_backend_ready() ? RT_EOK : -ENODEV;
    }
    if (result == MMCSD_HOST_UNPLUGED)
    {
        titan_sdhi_probe_complete(0);
        return -ENODEV;
    }
    return -EAGAIN;
}

/* 电脑独占块设备与板端访问 FAT 不能重叠。USB 任务仅查询介质状态；
 * 文件系统、SDHI 及传输线程在 dfs_lock 下切换。安全弹出与任务暂停
 * 是两种独立状态，推理结束不会重新发布用户已弹出的盘。 */
static rt_device_t volatile usb_device;
static struct rt_device_blk_geometry usb_geometry;
static volatile rt_bool_t usb_media_enabled;
static rt_bool_t storage_initialized;
static rt_bool_t sd_mounted;
static rt_bool_t paused;
static rt_bool_t modified;
static int media_error;
static unsigned local_users;
static rt_thread_t file_worker;
static uint8_t sector_scratch[512] __attribute__((aligned(32)));

static int storage_init(void)
{
    storage_initialized = RT_TRUE;
    return RT_EOK;
}
INIT_COMPONENT_EXPORT(storage_init);

/* Use the shared DFS port's implementation entry points. Keep mount changes,
 * open counts and all FAT path operations under the same recursive DFS lock. */
int titan_dfs_file_open_impl(struct dfs_file *, const char *, int);
int titan_dfs_file_close_impl(struct dfs_file *);
int titan_dfs_file_stat_impl(const char *, struct stat *);
int titan_dfs_file_unlink_impl(const char *);
int titan_dfs_file_rename_impl(const char *, const char *);
int titan_dfs_statfs_impl(const char *, struct statfs *);
int titan_dfs_mount_impl(const char *, const char *, const char *, unsigned long, const void *);
int titan_dfs_unmount_impl(const char *);
int titan_dfs_mkfs_impl(const char *, const char *);
int titan_chdir_impl(const char *);

static int storage_device_name(const char *name)
{
    /* The whole card and its partition aliases share the same medium. */
    if (!name || rt_strncmp(name, STORAGE_DEVICE, sizeof(STORAGE_DEVICE) - 1)) return 0;
    name += sizeof(STORAGE_DEVICE) - 1;
    while (*name >= '0' && *name <= '9') ++name;
    return !*name;
}

static int storage_file(const struct dfs_file *file)
{
    return file && file->vnode && file->vnode->fs && file->vnode->fs->dev_id &&
           storage_device_name(file->vnode->fs->dev_id->parent.name);
}

static int unmount_sd(void)
{
    if (!sd_mounted) { return RT_EOK; }
    int result = titan_dfs_unmount_impl("/");
    if (result == RT_EOK) { sd_mounted = RT_FALSE; }
    return result;
}

static int mount_sd(rt_int32_t timeout_ms)
{
    int result = storage_backend_init(timeout_ms);
    if (result == RT_EOK && !sd_mounted)
    {
        result = titan_dfs_mount_impl(STORAGE_DEVICE, "/", "elm", 0, RT_NULL);
        if (result == RT_EOK) { sd_mounted = RT_TRUE; }
    }
    return result;
}

/* Only the outermost operation changes the USB state. In particular, a
 * directory walk can nest file opens and stat calls under a file session.
 * Callers hold the recursive DFS lock. Never wait here for a queued USB I/O. */
static int local_begin(rt_int32_t timeout_ms, int fresh_mount)
{
    if (media_error) { return media_error; }
    if (file_worker && file_worker != rt_thread_self()) { return -EBUSY; }
    if (!local_users)
    {
        if (usb_media_enabled)
        {
            int result = titan_msc_pause();
            if (result != RT_EOK) { return result; }
            paused = RT_TRUE;
        }
        int result = RT_EOK;
        if (fresh_mount && paused && sd_mounted) { result = unmount_sd(); }
        if (result == RT_EOK) { result = mount_sd(timeout_ms); }
        if (result != RT_EOK)
        {
            if (paused)
            {
                /* An unmount failure leaves a live FAT view. Do not publish it. */
                if (sd_mounted) { media_error = result; }
                else { titan_msc_resume(0); paused = RT_FALSE; }
            }
            return result;
        }
        modified = RT_FALSE;
    }
    local_users++;
    return RT_EOK;
}

static int local_end(void)
{
    if (!local_users) { return -EINVAL; }
    if (--local_users) { return RT_EOK; }
    if ((modified || file_worker) && !media_error)
    {
        /* All file handles are closed. Do not expose partly synced results. */
        if (paused) { media_error = unmount_sd(); }
        if (!media_error) { media_error = storage_backend_sync(); }
    }
    if (paused && !media_error)
    {
        titan_msc_resume(modified && usb_media_enabled);
        paused = RT_FALSE;
    }
    return media_error;
}

/* /dev and separately mounted volumes must stay usable during file inference.
 * Direct SD device handles would bypass the FAT transaction and stay open
 * after the card is returned to Windows. */
static int local_path(const char *path)
{
    if (!rt_strncmp(path, "/dev/", 5))
        return storage_device_name(path + 5) ? -EBUSY : 0;
    if (!rt_strcmp(path, "/dev")) { return 0; }
    struct dfs_filesystem *fs = dfs_filesystem_lookup(path);
    return !fs || (fs->dev_id && storage_device_name(fs->dev_id->parent.name));
}

int dfs_file_open(struct dfs_file *file, const char *path, int flags)
{
    if (!storage_initialized) { return titan_dfs_file_open_impl(file, path, flags); }
    if (!file || !path) { return -EINVAL; }
    dfs_lock();
    char *absolute = dfs_normalize_path(RT_NULL, path);
    int result = -ENOMEM;
    if (absolute)
    {
        int sd = local_path(absolute);
        result = sd > 0 ? local_begin(0, 0) : sd;
        if (result == RT_EOK)
        {
            if (sd && (flags & (O_WRONLY | O_RDWR | O_CREAT | O_APPEND | O_TRUNC)))
                modified = RT_TRUE;
            result = titan_dfs_file_open_impl(file, absolute, flags);
            if (sd && (result != RT_EOK || !storage_file(file))) { local_end(); }
        }
        rt_free(absolute);
    }
    dfs_unlock();
    return result;
}

int dfs_file_close(struct dfs_file *file)
{
    if (!storage_initialized) { return titan_dfs_file_close_impl(file); }
    dfs_lock();
    /* dup() shares the descriptor: FatFs closes only the final reference. */
    int final_close = storage_file(file) && file->ref_count == 1;
    int result = titan_dfs_file_close_impl(file);
    if (final_close && local_users)
    {
        if (result != RT_EOK && modified) { media_error = result; }
        int released = local_end();
        if (result == RT_EOK) { result = released; }
    }
    dfs_unlock();
    return result;
}

static int path_begin(const char *path, int writing)
{
    if (!path) { return -EINVAL; }
    char *absolute = dfs_normalize_path(RT_NULL, path);
    if (!absolute) { return -ENOMEM; }
    int sd = local_path(absolute);
    rt_free(absolute);
    if (sd <= 0) { return sd; }
    int result = local_begin(0, 0);
    if (result != RT_EOK) { return result; }
    if (writing) { modified = RT_TRUE; }
    return 1;
}

#define STORAGE_PATH_WRAPPER(name, arguments, call, path, writing) \
    int name arguments { \
        if (!storage_initialized) { return titan_##name##_impl call; } \
        dfs_lock(); \
        int sd = path_begin(path, writing); \
        int result = sd < 0 ? sd : titan_##name##_impl call; \
        if (sd > 0) { \
            int released = local_end(); \
            if (result == RT_EOK) { result = released; } \
        } \
        dfs_unlock(); \
        return result; \
    }
STORAGE_PATH_WRAPPER(dfs_file_stat, (const char *path, struct stat *buf), (path, buf), path, 0)
STORAGE_PATH_WRAPPER(dfs_file_unlink, (const char *path), (path), path, 1)
STORAGE_PATH_WRAPPER(dfs_file_rename, (const char *oldpath, const char *newpath), (oldpath, newpath), oldpath, 1)
STORAGE_PATH_WRAPPER(dfs_statfs, (const char *path, struct statfs *buf), (path, buf), path, 0)
#undef STORAGE_PATH_WRAPPER

int chdir(const char *path)
{
    if (!storage_initialized) { return titan_chdir_impl(path); }
    dfs_lock();
    int sd = path_begin(path, 0);
    int result;
    if (sd < 0) { rt_set_errno(sd); result = -1; }
    else { result = titan_chdir_impl(path); }
    if (sd > 0) { local_end(); }
    dfs_unlock();
    return result;
}

int dfs_mount(const char *device, const char *path, const char *type,
              unsigned long flags, const void *data)
{
    if (!storage_initialized) { return titan_dfs_mount_impl(device, path, type, flags, data); }
    dfs_lock();
    int sd = storage_device_name(device);
    if (sd && (usb_media_enabled || sd_mounted || rt_strcmp(device, STORAGE_DEVICE) ||
               !path || rt_strcmp(path, "/")))
    {
        dfs_unlock();
        return -EBUSY;
    }
    int result = titan_dfs_mount_impl(device, path, type, flags, data);
    if (result == RT_EOK && sd)
    {
        sd_mounted = RT_TRUE;
    }
    dfs_unlock();
    return result;
}

int dfs_unmount(const char *path)
{
    if (!storage_initialized) { return titan_dfs_unmount_impl(path); }
    dfs_lock();
    struct dfs_filesystem *fs = dfs_filesystem_lookup(path);
    int sd = fs && fs->dev_id && storage_device_name(fs->dev_id->parent.name);
    int result = sd && (local_users || usb_media_enabled) ? -EBUSY : titan_dfs_unmount_impl(path);
    if (sd && result == RT_EOK) { sd_mounted = RT_FALSE; }
    dfs_unlock();
    return result;
}

int dfs_mkfs(const char *type, const char *device)
{
    if (!storage_initialized) { return titan_dfs_mkfs_impl(type, device); }
    dfs_lock();
    int busy = usb_media_enabled || local_users || sd_mounted;
    int result = storage_device_name(device) && busy ? -EBUSY : titan_dfs_mkfs_impl(type, device);
    dfs_unlock();
    return result;
}

int titan_storage_mount(rt_int32_t timeout_ms)
{
    dfs_lock();
    int result = local_begin(timeout_ms, 0);
    if (result == RT_EOK) { result = local_end(); }
    dfs_unlock();
    return result;
}

static int storage_mount(int argc, char **argv)
{
    (void)argc; (void)argv;
    return titan_storage_mount(0);
}
MSH_CMD_EXPORT(storage_mount, Initialize or mount the selected FAT medium);
MSH_CMD_EXPORT_ALIAS(storage_mount, sd_mount, Initialize or mount the SD FAT volume);

int titan_storage_file_begin(void)
{
    /* Windows may update FAT metadata as it refreshes the previous result.
     * Wait for a quiet interval without holding the lock needed by USB I/O. */
    rt_tick_t start = rt_tick_get();
    for (;;)
    {
        dfs_lock();
        int result = local_users ? -EBUSY : local_begin(2000, 1);
        if (result == RT_EOK) { file_worker = rt_thread_self(); }
        int retry = result == -EBUSY && !local_users && !media_error;
        dfs_unlock();
        if (!retry || (rt_tick_t)(rt_tick_get() - start) >= 4 * RT_TICK_PER_SECOND)
            return result;
        rt_thread_mdelay(50);
    }
}

int titan_storage_file_end(void)
{
    dfs_lock();
    if (!file_worker || file_worker != rt_thread_self()) { dfs_unlock(); return -EINVAL; }
    if (local_users != 1) { media_error = -EBUSY; }
    int result = local_end();
    file_worker = RT_NULL;
    if (result == RT_EOK) { result = media_error; }
    dfs_unlock();
    return result;
}

int titan_storage_usb_enabled(void)
{
    uint32_t blocks;
    uint16_t size;
    return titan_storage_usb_snapshot(&blocks, &size) == RT_EOK;
}

int titan_storage_usb_writable(void)
{
    return titan_storage_usb_enabled() && storage_backend_writable();
}

int titan_storage_usb_snapshot(uint32_t *blocks, uint16_t *block_size)
{
    /* Immutable geometry and a metadata/pad ready check: no media commands or
     * DFS locks are taken by the USB task's capacity/status callbacks. */
    rt_base_t level = rt_hw_interrupt_disable();
    int ready = usb_device && usb_media_enabled;
    *blocks = ready ? usb_geometry.sector_count : 0;
    *block_size = 512;
    rt_hw_interrupt_enable(level);
    if (!ready || !storage_backend_ready()) { *blocks = 0; return -ENODEV; }
    return RT_EOK;
}

int titan_storage_usb_media_set(int enabled)
{
    /* The host can eject but a later START, bus reset or media poll cannot
     * reclaim an SD card which FatFs may be modifying. */
    if (enabled) { return titan_storage_usb_enabled() ? RT_EOK : -ENODEV; }
    usb_media_enabled = RT_FALSE;
    return RT_EOK;
}

/* Publish immutable geometry only after confirming the SD card is usable. */
static int storage_usb_prepare(void)
{
    if (usb_device) { return storage_backend_ready() ? RT_EOK : -ENODEV; }
    int result = storage_backend_init(1500);
    if (result != RT_EOK) { return result; }
    rt_device_t raw = rt_device_find(STORAGE_DEVICE);
    if (!raw) { return -ENODEV; }
    result = rt_device_control(raw, RT_DEVICE_CTRL_BLK_GETGEOME, &usb_geometry);
    if (result != RT_EOK) { return result; }
    if (usb_geometry.bytes_per_sector != 512 || !usb_geometry.sector_count ||
        usb_geometry.sector_count > INT32_MAX)
        return -EINVAL;
    result = rt_device_open(raw, RT_DEVICE_OFLAG_RDWR);
    if (result == RT_EOK) { usb_device = raw; }
    return result;
}

int titan_storage_usb_export(void)
{
    dfs_lock();
    int result = RT_EOK;
    if (local_users) { result = -EBUSY; goto done; }
    if (usb_media_enabled && !media_error) { goto done; }
    result = storage_usb_prepare();
    if (result == RT_EOK) { result = unmount_sd(); }
    if (result == RT_EOK) { result = storage_backend_sync(); }
    if (result == RT_EOK)
    {
        media_error = RT_EOK;
        usb_media_enabled = RT_TRUE;
        if (paused)
        {
            titan_msc_resume(1);
            paused = RT_FALSE;
        }
    }
done:
    dfs_unlock();
    return result;
}

int titan_storage_usb_start(void)
{
    /* Never re-export a manually ejected device on retry or USB reset. */
    return usb_device ? RT_EOK : titan_storage_usb_export();
}

int titan_storage_usb_release(void)
{
    if (usb_media_enabled) { return -EBUSY; }
    return titan_storage_mount(1500);
}

int titan_storage_usb_capacity(uint32_t *blocks, uint16_t *block_size)
{
    return titan_storage_usb_snapshot(blocks, block_size);
}

int titan_storage_usb_sync(void)
{
    dfs_lock();
    int result = usb_media_enabled && !local_users && storage_backend_ready() ?
                 storage_backend_sync() : -ENODEV;
    dfs_unlock();
    return result;
}

static int storage_usb_transfer(uint32_t lba, uint32_t offset, void *buffer,
                                uint32_t size, int writing)
{
    if (!usb_device) { return -ENODEV; }
    int result = -ENODEV;
    int host_write = 0;
    dfs_lock();
    if (!usb_media_enabled || !usb_device || !storage_backend_ready()) { goto done; }
    if (local_users || paused || media_error) { result = -EBUSY; goto done; }
    if (writing && !storage_backend_writable()) { result = -EROFS; goto done; }
    uint64_t address = (uint64_t)lba * 512 + offset;
    uint64_t capacity = (uint64_t)usb_geometry.sector_count * 512;
    if (!buffer || address > capacity || size > capacity - address || size > INT32_MAX)
    {
        result = -EINVAL;
        goto done;
    }
    /* Before the first host write drop the cached FAT view. The next local
     * access mounts it afresh, including after a partially failed WRITE10. */
    host_write = writing && size;
    if (host_write && sd_mounted)
    {
        result = unmount_sd();
        if (result != RT_EOK) { goto done; }
    }
    uint8_t *bytes = buffer;
    uint32_t remaining = size;
    while (remaining)
    {
        uint32_t sector = address / 512, within = address % 512;
        uint32_t count = remaining < 512 - within ? remaining : 512 - within;
        if (within || count < 512)
        {
            if (rt_device_read(usb_device, sector, sector_scratch, 1) != 1) { result = -EIO; goto done; }
            if (writing)
            {
                rt_memcpy(sector_scratch + within, bytes, count);
                if (rt_device_write(usb_device, sector, sector_scratch, 1) != 1) { result = -EIO; goto done; }
            }
            else { rt_memcpy(bytes, sector_scratch + within, count); }
        }
        else
        {
            uint32_t sectors = remaining / 512;
            rt_ssize_t transferred = writing ? rt_device_write(usb_device, sector, bytes, sectors) :
                                               rt_device_read(usb_device, sector, bytes, sectors);
            if (transferred != sectors) { result = -EIO; goto done; }
            count = sectors * 512;
        }
        remaining -= count;
        address += count;
        bytes += count;
    }
    /* Do not acknowledge WRITE10 until the medium has finished programming. */
    result = host_write ? storage_backend_sync() : RT_EOK;
    if (result == RT_EOK) { result = size; }
done:
    /* A failed SD write may have reached only part of a FAT sector chain.
     * Keep the volume offline until the user has checked the card. */
    if (host_write && result < RT_EOK)
    {
        media_error = result;
        usb_media_enabled = RT_FALSE;
    }
    dfs_unlock();
    return result;
}

int titan_storage_usb_read(uint32_t lba, uint32_t offset, void *buffer, uint32_t size)
{
    return storage_usb_transfer(lba, offset, buffer, size, 0);
}

int titan_storage_usb_write(uint32_t lba, uint32_t offset, const void *buffer, uint32_t size)
{
    return storage_usb_transfer(lba, offset, (void *)buffer, size, 1);
}

static void usb_msc(int argc, char **argv)
{
    int result = RT_EOK;
    if (argc == 2 && !rt_strcmp(argv[1], "on")) { result = titan_storage_usb_export(); }
    else if (argc == 2 && !rt_strcmp(argv[1], "off")) { result = titan_storage_usb_release(); }
    else if (argc > 2 || (argc == 2 && rt_strcmp(argv[1], "status")))
    {
        rt_kprintf("usb_msc on|off|status\n");
        return;
    }
    dfs_lock();
    int ready = storage_backend_ready();
    const char *state = !ready ? "unavailable" : media_error ? "error" :
                        !usb_media_enabled ? "ejected" : titan_msc_paused() ? "local" : "available";
    int error = result != RT_EOK ? result : media_error;
    dfs_unlock();
    rt_kprintf("MSC medium=%s backend=sd ready=%d result=%d mode=auto\n", state, ready, error);
}
MSH_CMD_EXPORT(usb_msc, Check SD status or re-export a manually ejected card);
