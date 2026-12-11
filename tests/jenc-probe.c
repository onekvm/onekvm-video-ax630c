/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "vcmd_abi.h"

enum {
    JPEG_MODULE = 3,
    CAPACITY = 2 * 1024 * 1024,
    CMD_WORDS = 578,
};

static void fail(const char *message)
{
    perror(message);
    exit(EXIT_FAILURE);
}

static void read_exact(const char *path, void *dst, size_t size)
{
    FILE *fp = fopen(path, "rb");

    if (!fp || fread(dst, size, 1, fp) != 1 || fclose(fp))
        fail(path);
}

static void *map(int fd, uintptr_t offset, size_t size)
{
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, offset);

    if (p == MAP_FAILED)
        fail("mmap");
    return p;
}

static double seconds(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec + now.tv_nsec / 1e9;
}

static void timeout_handler(int signal_num)
{
    (void)signal_num;
}

int main(int argc, char **argv)
{
    struct config_parameter cfg = { .module_type = JPEG_MODULE };
    struct cmdbuf_mem_parameter pool = { 0 };
    struct framebuf_parameter in = { 0 };
    struct framebuf_parameter out = { .size = CAPACITY };
    struct sigaction timeout = { .sa_handler = timeout_handler };
    uint32_t command[CMD_WORDS];
    uint32_t *cmd;
    uint8_t *status, *jpeg, *yuyv;
    volatile uint32_t *regs = NULL;
    size_t header, size = 0;
    double start;
    unsigned w, h, count, i, x, y;
    uint16_t state = 0;
    int fd;
    FILE *fp;

    if (argc != 9) {
        fprintf(stderr, "Usage: %s WIDTH HEIGHT COUNT COMMAND HEADER BYTES OUTPUT INPUT_PATTERN\n", argv[0]);
        return 2;
    }
    w = (unsigned)strtoul(argv[1], NULL, 10);
    h = (unsigned)strtoul(argv[2], NULL, 10);
    count = (unsigned)strtoul(argv[3], NULL, 10);
    header = strtoul(argv[6], NULL, 10);
    if (w < 16 || w > 1920 || w % 16 || h < 16 || h > 1080 ||
        h % 8 || !count || !header || header > 1024)
        return 2;
    /* Use a padded synthetic DMA buffer, including the last partial MCU. */
    in.size = (size_t)w * ((h + 15) & ~15u) * 2;
    read_exact(argv[4], command, sizeof(command));

    fd = open("/dev/es_jenc", O_RDWR | O_CLOEXEC);
    if (fd < 0)
        fail("open JENC");
    if (ioctl(fd, HANTRO_IOCH_GET_VCMD_PARAMETER, &cfg) ||
        ioctl(fd, HANTRO_IOCH_GET_CMDBUF_PARAMETER, &pool) ||
        ioctl(fd, HANTRO_IOCH_ALLOC_FRAMEBUF, &in) ||
        ioctl(fd, HANTRO_IOCH_ALLOC_FRAMEBUF, &out))
        fail("JENC pools/config");
    if (cfg.vcmd_core_num != 1 || cfg.submodule_main_addr != SUBMODULE_MAIN_ADDR ||
        cfg.vcmd_hw_version_id != 0x43421500 || pool.cmd_unit_size != 0x2000 ||
        in.bus_addr > UINT32_MAX || out.bus_addr > UINT32_MAX - CAPACITY) {
        fprintf(stderr, "JENC configuration mismatch\n");
        return 1;
    }
    cmd = map(fd, pool.cmd_phy_addr, pool.cmd_total_size);
    status = map(fd, pool.status_phy_addr, pool.status_total_size);
    yuyv = map(fd, in.bus_addr, in.size);
    jpeg = map(fd, out.bus_addr, out.size);
    read_exact(argv[5], jpeg, header);
    for (y = 0; y < ((h + 15) & ~15u); y++) {
        for (x = 0; x < w; x += 2) {
            size_t p = (y * w + x) * 2;
            yuyv[p] = yuyv[p + 2] = (uint8_t)(16 + 219 * x / w);
            yuyv[p + 1] = y < h / 2 ? 128 : 70;
            yuyv[p + 3] = y < h / 2 ? 128 : 190;
        }
    }
    if (!strcmp(argv[8], "rgb-bars")) {
        const uint16_t bars[] = {0, 0xffff, 0x8410, 0xf800, 0x07e0, 0x001f, 0x07ff, 0xf81f};
        uint16_t *rgb = (void *)yuyv;

        for (y = 0; y < ((h + 15) & ~15u); ++y)
            for (x = 0; x < w; ++x)
                rgb[y * w + x] = bars[x * 8 / w];
        command[6] = 0x1f0;
        command[42] = 0x40000000;
        command[45] = 0xb6947a88;
    } else if (!strcmp(argv[8], "noise")) {
        uint32_t random = 2;

        for (i = 0; i < in.size; ++i) {
            random = 1664525u * random + 1013904223u;
            yuyv[i] = random >> 24;
        }
    }
    /* The traced command has offsets relative to the main IP. Patch
     * only the two buffers, register readback destination and prefixes. */
    command[12] = (uint32_t)out.bus_addr + header;
    command[13] = CAPACITY - header;
    command[16] = in.bus_addr;
    command[4] += SUBMODULE_MAIN_ADDR;
    for (i = 516; i <= 558; i += 2)
        command[i] += SUBMODULE_MAIN_ADDR;
    command[562] += SUBMODULE_MAIN_ADDR;
    command[566] += SUBMODULE_MAIN_ADDR;
    command[568] += SUBMODULE_MAIN_ADDR;
    command[574] = JMP_TAIL_WORD;

    sigemptyset(&timeout.sa_mask);
    if (sigaction(SIGALRM, &timeout, NULL))
        fail("sigaction");
    start = seconds();
    for (i = 0; i < count; ++i) {
        struct exchange_parameter ex = { .module_type = JPEG_MODULE };
        uint64_t addr;
        uint16_t id;

        if (ioctl(fd, HANTRO_IOCH_RESERVE_CMDBUF, &ex))
            fail("reserve");
        ex.cmdbuf_size = sizeof(command);
        id = ex.cmdbuf_id;
        addr = pool.status_hw_addr + STATUS_SLOT_REG_OFF(id, 0);
        command[563] = (uint32_t)addr;
        command[564] = (uint32_t)(addr >> 32);
        regs = (void *)(status + STATUS_SLOT_REG_OFF(id, 0));
        memset((void *)regs, 0, 512 * sizeof(uint32_t));
        memcpy(cmd + (size_t)id * pool.cmd_unit_size / 4, command, sizeof(command));
        if (ioctl(fd, HANTRO_IOCH_LINK_RUN_CMDBUF, &ex))
            fail("link");
        state = id;
        alarm(2);
        if (ioctl(fd, HANTRO_IOCH_WAIT_CMDBUF, &state))
            fail("wait");
        alarm(0);
        if (ioctl(fd, HANTRO_IOCH_RELEASE_CMDBUF, &id))
            fail("release");
        if (state != CMDBUF_EXE_STATUS_OK || !(regs[1] & 4)) {
            fprintf(stderr, "Frame %u status %u IRQ 0x%x bytes 0x%x\n", i, state, regs[1], regs[9]);
            break;
        }
    }
    printf("frames=%u elapsed=%.6f irq=0x%x sw9=0x%x cycles=%u\n",
           i, seconds() - start, regs[1], regs[9], regs[82]);
    for (size = header; size + 1 < CAPACITY; ++size) {
        if (jpeg[size] == 0xff && jpeg[size + 1] == 0xd9) {
            size += 2;
            break;
        }
    }
    if (size >= CAPACITY - 1) {
        /* Preserve entropy and boundary evidence if the core omits EOI. */
        size = header + regs[9];
        if (size > CAPACITY)
            size = CAPACITY;
    }
    fp = fopen(argv[7], "wb");
    if (!fp || fwrite(jpeg, 1, size, fp) != size || fclose(fp))
        fail(argv[7]);
    close(fd);
    return i == count ? 0 : 1;
}
