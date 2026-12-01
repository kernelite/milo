// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define MILO_FBIOGET_VSCREENINFO 0x4600UL
#define MILO_FBIOPUT_VSCREENINFO 0x4601UL
#define MILO_FBIOGET_FSCREENINFO 0x4602UL
#define MILO_FBIO_FLUSH 0x4620UL

struct milo_fb_bitfield {
    uint32_t offset;
    uint32_t length;
    uint32_t msb_right;
};

struct milo_fb_var_screeninfo {
    uint32_t xres;
    uint32_t yres;
    uint32_t xres_virtual;
    uint32_t yres_virtual;
    uint32_t xoffset;
    uint32_t yoffset;
    uint32_t bits_per_pixel;
    uint32_t grayscale;
    struct milo_fb_bitfield red;
    struct milo_fb_bitfield green;
    struct milo_fb_bitfield blue;
    struct milo_fb_bitfield transp;
    uint32_t nonstd;
    uint32_t activate;
    uint32_t height;
    uint32_t width;
    uint32_t accel_flags;
    uint32_t pixclock;
    uint32_t left_margin;
    uint32_t right_margin;
    uint32_t upper_margin;
    uint32_t lower_margin;
    uint32_t hsync_len;
    uint32_t vsync_len;
    uint32_t sync;
    uint32_t vmode;
    uint32_t rotate;
    uint32_t colorspace;
    uint32_t reserved[4];
};

struct milo_fb_fix_screeninfo {
    char id[16];
    uint64_t smem_start;
    uint32_t smem_len;
    uint32_t type;
    uint32_t type_aux;
    uint32_t visual;
    uint16_t xpanstep;
    uint16_t ypanstep;
    uint16_t ywrapstep;
    uint16_t pad0;
    uint32_t line_length;
    uint32_t pad1;
    uint64_t mmio_start;
    uint32_t mmio_len;
    uint32_t accel;
    uint16_t capabilities;
    uint16_t reserved[2];
    uint16_t pad2;
};

int main(void) {
    int fd = open("/dev/fb0", O_RDWR);
    if (fd < 0) {
        perror("open /dev/fb0");
        return 1;
    }

    struct milo_fb_var_screeninfo vinfo;
    struct milo_fb_fix_screeninfo finfo;
    memset(&vinfo, 0, sizeof(vinfo));
    memset(&finfo, 0, sizeof(finfo));

    if (ioctl(fd, MILO_FBIOGET_VSCREENINFO, &vinfo) != 0 ||
        ioctl(fd, MILO_FBIOGET_FSCREENINFO, &finfo) != 0) {
        perror("ioctl fb info");
        close(fd);
        return 1;
    }

    if (vinfo.xres == 0U || vinfo.yres == 0U || vinfo.bits_per_pixel != 32U ||
        finfo.smem_len == 0U || finfo.line_length == 0U) {
        close(fd);
        return 1;
    }

    void* mapped = mmap(NULL, finfo.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapped == MAP_FAILED) {
        perror("mmap /dev/fb0");
        close(fd);
        return 1;
    }

    static const uint32_t smpte_bars[8] = {
        0x00C0C0C0U, // Silver / White
        0x00C0C000U, // Yellow
        0x0000C0C0U, // Cyan
        0x0000C000U, // Green
        0x00C000C0U, // Magenta
        0x00C00000U, // Red
        0x000000C0U, // Blue
        0x00101010U, // Black
    };

    uint8_t* const base = (uint8_t*)mapped;
    const uint32_t stride_pixels = finfo.line_length / sizeof(uint32_t);
    for (uint32_t y = 0U; y < vinfo.yres; ++y) {
        uint32_t* const row = (uint32_t*)(base + ((size_t)y * (size_t)finfo.line_length));
        for (uint32_t x = 0U; x < vinfo.xres; ++x) {
            uint32_t bar_idx = (x * 8U) / vinfo.xres;
            if (bar_idx >= 8U) {
                bar_idx = 7U;
            }
            row[x] = smpte_bars[bar_idx];
        }
        if (stride_pixels > vinfo.xres) {
            memset(&row[vinfo.xres], 0, (stride_pixels - vinfo.xres) * sizeof(uint32_t));
        }
    }

    if (ioctl(fd, MILO_FBIO_FLUSH, 0) != 0) {
        perror("ioctl FBIO_FLUSH");
        munmap(mapped, finfo.smem_len);
        close(fd);
        return 1;
    }

    if (munmap(mapped, finfo.smem_len) != 0) {
        perror("munmap /dev/fb0");
        close(fd);
        return 1;
    }

    close(fd);
    printf("  [EL0 /bin/fb_test] Rendered SMPTE bars (%ux%u) via /dev/fb0 MAP_SHARED.\n",
           vinfo.xres, vinfo.yres);
    return 0;
}