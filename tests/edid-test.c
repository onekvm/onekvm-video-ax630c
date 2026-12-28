/* SPDX-License-Identifier: MIT */
#include "../src/ax_edid.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static uint8_t snapshot[256], programmed[256];
static size_t offset, available = sizeof(snapshot);
static int writable = 1, missing, interrupted, write_error, short_write, writes, opens;
static const char *chip_id = "lt6911uxc\n";
static size_t chip_offset;
static int chip_missing, chip_read_error;
static int paused, pause_error, shadow_missing, expect_temporary, flash_writes, shadow_writes, close_error;
int ax_edid_capture_begin(char *error, uint32_t capacity) {
    (void)error; (void)capacity;
    assert(!paused);
    if (pause_error) return -1;
    paused = 1; return 0;
}
void ax_edid_capture_end(void) { assert(paused); paused = 0; errno = ECANCELED; }
int __wrap_access(const char *path, int mode)
{
    assert(mode == W_OK);
    if (!strcmp(path, "/proc/lt6911_info/edid_shadow"))
        return writable && !shadow_missing ? 0 : -1;
    assert(!strcmp(path, "/proc/lt6911_info/edid"));
    return writable ? 0 : -1;
}

int __wrap_open(const char *path, int flags, ...)
{
    opens++;
    if (!strcmp(path, "/proc/lt6911_info/chip_id")) {
        assert(flags == (O_RDONLY | O_CLOEXEC));
        if (chip_missing) { errno = ENOENT; return -1; }
        chip_offset = 0;
        return 700;
    }
    if (flags == (O_RDONLY | O_CLOEXEC)) {
        /* Never read the live flash interface: it resets HDMI. */
        assert(!strcmp(path, "/proc/lt6911_info/edid_snapshot"));
        if (missing) { errno = ENOENT; return -1; }
        offset = 0;
        return 701;
    }
    assert(flags == (O_WRONLY | O_CLOEXEC));
    assert(paused);
    assert(!strcmp(path, expect_temporary ?
                         "/proc/lt6911_info/edid_shadow" : "/proc/lt6911_info/edid"));
    if (expect_temporary) shadow_writes++; else flash_writes++;
    if (!writable) { errno = EACCES; return -1; }
    return 702;
}

ssize_t __wrap_read(int fd, void *data, size_t size)
{
    if (fd == 700) {
        if (chip_read_error) { errno = EIO; return -1; }
        if (interrupted) { interrupted = 0; errno = EINTR; return -1; }
        if (size > 3) size = 3;
        if (size > strlen(chip_id) - chip_offset)
            size = strlen(chip_id) - chip_offset;
        memcpy(data, chip_id + chip_offset, size);
        chip_offset += size;
        return size;
    }
    assert(fd == 701);
    if (interrupted) { interrupted = 0; errno = EINTR; return -1; }
    if (size > 17) size = 17;
    if (size > available - offset) size = available - offset;
    memcpy(data, snapshot + offset, size);
    offset += size;
    return size;
}

ssize_t __wrap_write(int fd, const void *data, size_t size)
{
    assert(paused && fd == 702 && size == sizeof(programmed));
    writes++;
    if (interrupted) { interrupted = 0; errno = EINTR; return -1; }
    if (write_error) { errno = EIO; return -1; }
    if (short_write) return size / 2;
    memcpy(programmed, data, size);
    return size;
}

int __wrap_close(int fd)
{
    assert(fd == 700 || fd == 701 || fd == 702);
    if (fd == 702 && close_error) { errno = EBADF; return -1; }
    errno = 0;
    return 0;
}

int main(void)
{
    /* Two checksummed blocks, independent of the distro's EDID directory. */
    memset(snapshot + 1, 0xff, 6);
    snapshot[126] = 1;
    snapshot[128] = 2;
    for (size_t base = 0; base < sizeof(snapshot); base += 128) {
        uint8_t sum = 0;
        for (size_t i = 0; i < 127; ++i)
            sum += snapshot[base + i];
        snapshot[base + 127] = (uint8_t)-sum;
    }
    char error[128];
    struct onekvm_video_edid_caps_v1 caps = {.struct_size = sizeof(caps)};
    struct onekvm_video_edid_blob_v1 blob = {.struct_size = sizeof(blob)};
    struct onekvm_video_edid_apply_result_v1 apply = {.struct_size = sizeof(apply)};

    assert(ax_edid_capabilities(&caps) == 0);
    assert(caps.min_bytes == 256 && caps.max_bytes == 256);
    assert(caps.flags == (ONEKVM_VIDEO_EDID_CAP_WRITABLE |
                         ONEKVM_VIDEO_EDID_CAP_PERSISTENT | ONEKVM_VIDEO_EDID_CAP_HOTPLUG
#ifdef ONEKVM_VIDEO_EDID_CAP_TEMPORARY
                         | ONEKVM_VIDEO_EDID_CAP_TEMPORARY
#endif
                         ));
    assert(caps.apply_policy == ONEKVM_VIDEO_EDID_APPLY_HOTPLUG);
    assert(!strcmp(caps.chip_id, "LT6911UXC") && !strcmp(caps.board_id, "pro"));
#ifdef ONEKVM_VIDEO_EDID_CAP_TEMPORARY
    assert(opens == 2);
#else
    assert(opens == 1);
#endif
    shadow_missing = 1;
    assert(ax_edid_capabilities(&caps) == 0 && (caps.flags & ONEKVM_VIDEO_EDID_CAP_PERSISTENT));
#ifdef ONEKVM_VIDEO_EDID_CAP_TEMPORARY
    assert(!(caps.flags & ONEKVM_VIDEO_EDID_CAP_TEMPORARY));
#endif
    shadow_missing = 0;
    chip_id = "lt6911d\n";
    interrupted = 1;
    assert(ax_edid_capabilities(&caps) == 0 && !strcmp(caps.chip_id, "LT6911D"));
    assert(caps.flags & ONEKVM_VIDEO_EDID_CAP_WRITABLE);
    chip_id = "lt6911c\n";
    assert(ax_edid_capabilities(&caps) == 0 && !strcmp(caps.chip_id, "LT6911C"));
    assert(caps.flags & ONEKVM_VIDEO_EDID_CAP_WRITABLE);
    assert(caps.apply_policy == ONEKVM_VIDEO_EDID_APPLY_HOTPLUG);
    available = 255;
    assert(ax_edid_capabilities(&caps) == 0 && caps.flags == 0);
    available = 256;
    missing = 1;
    assert(ax_edid_capabilities(&caps) == 0 && caps.flags == 0);
    missing = 0;
    snapshot[255]++;
    assert(ax_edid_capabilities(&caps) == 0 && caps.flags == 0);
    snapshot[255]--;
    uint8_t original[256];
    memcpy(original, snapshot, 256);
    memset(snapshot, 0xff, 256);
    assert(ax_edid_capabilities(&caps) == 0 && (caps.flags & ONEKVM_VIDEO_EDID_CAP_WRITABLE));
    assert(ax_edid_get(&blob, error, sizeof(error)) != 0 && blob.size == 0);
    memcpy(blob.data, original, 256); blob.size = 256;
    assert(ax_edid_set(&blob, &apply, error, sizeof(error)) == 0 && writes == 1);
    writes = 0;
    memcpy(snapshot, original, 256);
    chip_id = "unknown\n";
    assert(ax_edid_capabilities(&caps) == 0 && !strcmp(caps.chip_id, "LT6911"));
    assert(caps.flags == 0);
    chip_missing = 1;
    assert(ax_edid_capabilities(&caps) == 0 && caps.flags == 0);
    chip_missing = 0;
    chip_read_error = 1;
    assert(ax_edid_capabilities(&caps) == 0 && caps.flags == 0);
    chip_read_error = 0;
    chip_id = "lt6911uxc\n";
    writable = 0;
    assert(ax_edid_capabilities(&caps) == 0 && !(caps.flags & ONEKVM_VIDEO_EDID_CAP_WRITABLE));
    writable = 1;
    caps.struct_size--;
    assert(ax_edid_capabilities(&caps) != 0 && ax_edid_capabilities(NULL) != 0);

    interrupted = 1;
    assert(ax_edid_get(&blob, error, sizeof(error)) == 0);
    assert(blob.size == 256 && !memcmp(blob.data, snapshot, 256) && writes == 0);
    available = 255;
    assert(ax_edid_get(&blob, error, sizeof(error)) != 0 && blob.size == 0);
    available = 256;
    missing = 1;
    assert(ax_edid_get(&blob, NULL, 0) != 0);
    missing = 0;
    snapshot[255]++;
    assert(ax_edid_get(&blob, error, sizeof(error)) != 0);
    snapshot[255]--;
    assert(ax_edid_get(&blob, error, sizeof(error)) == 0);

    blob.size = 128;
    assert(ax_edid_set(&blob, &apply, error, sizeof(error)) != 0 && writes == 0);
    blob.size = 256;
    blob.data[0]++;
    assert(ax_edid_set(&blob, &apply, error, sizeof(error)) != 0 && writes == 0);
    blob.data[0]--;
    blob.data[200]++;
    assert(ax_edid_set(&blob, &apply, error, sizeof(error)) != 0 && writes == 0);
    blob.data[200]--;
    apply.struct_size--;
    assert(ax_edid_set(&blob, &apply, error, sizeof(error)) != 0 && writes == 0);
    apply.struct_size++;
    writable = 0;
    assert(ax_edid_set(&blob, &apply, error, sizeof(error)) != 0 && writes == 0);
    writable = 1;
    chip_id = "lt6911c\n";
    missing = 1;
    assert(ax_edid_set(&blob, &apply, error, sizeof(error)) != 0 && writes == 0);
    missing = 0;
    assert(ax_edid_set(&blob, &apply, error, sizeof(error)) == 0 && writes == 1);
    assert(!memcmp(programmed, snapshot, 256));
    writes = 0;
    chip_id = "unknown\n";
    assert(ax_edid_set(&blob, &apply, error, sizeof(error)) != 0 && writes == 0);
    chip_id = "lt6911d\n";
    interrupted = 1;
    assert(ax_edid_set(&blob, &apply, error, sizeof(error)) == 0 && writes == 1);
    assert(!memcmp(programmed, snapshot, 256));
    assert(apply.apply_required == ONEKVM_VIDEO_EDID_APPLY_HOTPLUG);
    write_error = 1;
    apply.apply_required = 99;
    assert(ax_edid_set(&blob, &apply, error, sizeof(error)) != 0 && apply.apply_required == 99);
    assert(strstr(error, "write or verify HDMI EDID") && strstr(error, "errno 5"));
    close_error = 1;
    assert(ax_edid_set(&blob, &apply, error, sizeof(error)) != 0);
    assert(strstr(error, "write or verify HDMI EDID") && strstr(error, "errno 5"));
    close_error = 0;
    write_error = 0;
    short_write = 1;
    int before = writes;
    assert(ax_edid_set(&blob, &apply, error, sizeof(error)) != 0 && writes == before + 1);
    assert(strstr(error, "write or verify HDMI EDID") && strstr(error, "errno 5"));
    short_write = 0;
    chip_id = "lt6911uxc\n";
    before = writes;
    pause_error = 1;
    assert(ax_edid_set(&blob, &apply, error, sizeof(error)) != 0 && writes == before && !paused);
    pause_error = 0;
    shadow_missing = 1;
    assert(ax_edid_set(&blob, &apply, error, sizeof(error)) == 0 && writes == before + 1 && !paused);
    assert(shadow_writes == 0 && flash_writes > 0);
    shadow_missing = 0;
    before = writes;
    close_error = 1;
    assert(ax_edid_set(&blob, &apply, error, sizeof(error)) != 0 && writes == before + 1 && !paused);
    assert(strstr(error, "close HDMI EDID interface") && strstr(error, "errno 9"));
    close_error = 0;
#ifdef ONEKVM_VIDEO_EDID_CAP_TEMPORARY
    caps.struct_size = sizeof(caps);
    int old_flash_writes = flash_writes;
    expect_temporary = 1;
    before = writes;
    assert(ax_edid_set_mode(&blob, ONEKVM_VIDEO_EDID_WRITE_TEMPORARY, &apply, error, sizeof(error)) == 0);
    assert(writes == before + 1 && flash_writes == old_flash_writes && shadow_writes == 1 && !paused);
    assert(apply.apply_required == ONEKVM_VIDEO_EDID_APPLY_HOTPLUG);
    for (unsigned chip = 0; chip < 2; chip++) {
        chip_id = chip ? "lt6911c\n" : "lt6911d\n";
        before = writes;
        assert(ax_edid_capabilities(&caps) == 0 && !(caps.flags & ONEKVM_VIDEO_EDID_CAP_TEMPORARY));
        assert(ax_edid_set_mode(&blob, ONEKVM_VIDEO_EDID_WRITE_TEMPORARY, &apply, error, sizeof(error)) != 0);
        assert(writes == before && flash_writes == old_flash_writes && !paused);
    }
    chip_id = "lt6911uxc\n";
    shadow_missing = 1;
    assert(ax_edid_set_mode(&blob, ONEKVM_VIDEO_EDID_WRITE_TEMPORARY, &apply, error, sizeof(error)) != 0);
    assert(writes == before && flash_writes == old_flash_writes);
    shadow_missing = 0;
    expect_temporary = 0;
    before = writes;
    assert(ax_edid_set_mode(&blob, ONEKVM_VIDEO_EDID_WRITE_PERMANENT, &apply, error, sizeof(error)) == 0);
    assert(writes == before + 1 && flash_writes == old_flash_writes + 1 && shadow_writes == 1);
    before = writes;
    assert(ax_edid_set_mode(&blob, 99, &apply, error, sizeof(error)) != 0 && writes == before);
#endif
    assert(ax_edid_get(NULL, error, sizeof(error)) != 0);
    assert(ax_edid_set(NULL, &apply, error, sizeof(error)) != 0);
    assert(ax_edid_set(&blob, NULL, error, sizeof(error)) != 0);
    puts("EDID ABI checks passed");
    return 0;
}
