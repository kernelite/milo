// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

#ifdef HOST_TEST
#undef FBIOGET_VSCREENINFO
#undef FBIOPUT_VSCREENINFO
#undef FBIOGET_FSCREENINFO
#undef FBIOPAN_DISPLAY
#undef FBIO_FLUSH
#undef FBIO_WAITFORVSYNC
#undef FB_TYPE_PACKED_PIXELS
#undef FB_VISUAL_TRUECOLOR
#undef FB_ACCEL_NONE
#endif

namespace Kernel::UAPI {

// Linux framebuffer ioctl command codes
inline constexpr uint64_t FBIOGET_VSCREENINFO = 0x4600ULL;
inline constexpr uint64_t FBIOPUT_VSCREENINFO = 0x4601ULL;
inline constexpr uint64_t FBIOGET_FSCREENINFO = 0x4602ULL;
inline constexpr uint64_t FBIOPAN_DISPLAY = 0x4606ULL;
inline constexpr uint64_t FBIO_FLUSH = 0x4620ULL;
inline constexpr uint64_t FBIO_WAITFORVSYNC = 0x4620ULL;

// Linux framebuffer type, visual, and accelerator constants
inline constexpr uint32_t FB_TYPE_PACKED_PIXELS = 0U;
inline constexpr uint32_t FB_VISUAL_TRUECOLOR = 2U;
inline constexpr uint32_t FB_ACCEL_NONE = 0U;

// /dev/fb0 major/minor device encoding (29:0)
inline constexpr uint64_t FB0_RDEV = 0x1D00ULL;

} // namespace Kernel::UAPI

extern "C" struct linux_fb_bitfield {
    uint32_t offset;
    uint32_t length;
    uint32_t msb_right;
};
static_assert(std::is_standard_layout_v<linux_fb_bitfield>,
              "linux_fb_bitfield must be standard layout");
static_assert(std::is_trivial_v<linux_fb_bitfield>, "linux_fb_bitfield must be trivial");
static_assert(sizeof(linux_fb_bitfield) == 12U, "linux_fb_bitfield must be 12 bytes");
static_assert(offsetof(linux_fb_bitfield, offset) == 0U);
static_assert(offsetof(linux_fb_bitfield, length) == 4U);
static_assert(offsetof(linux_fb_bitfield, msb_right) == 8U);

extern "C" struct linux_fb_var_screeninfo {
    uint32_t xres;
    uint32_t yres;
    uint32_t xres_virtual;
    uint32_t yres_virtual;
    uint32_t xoffset;
    uint32_t yoffset;
    uint32_t bits_per_pixel;
    uint32_t grayscale;
    linux_fb_bitfield red;
    linux_fb_bitfield green;
    linux_fb_bitfield blue;
    linux_fb_bitfield transp;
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
static_assert(std::is_standard_layout_v<linux_fb_var_screeninfo>,
              "linux_fb_var_screeninfo must be standard layout");
static_assert(std::is_trivial_v<linux_fb_var_screeninfo>,
              "linux_fb_var_screeninfo must be trivial");
static_assert(sizeof(linux_fb_var_screeninfo) == 160U,
              "linux_fb_var_screeninfo must match Linux AArch64 LP64 ABI (160 bytes)");
static_assert(offsetof(linux_fb_var_screeninfo, xres) == 0U);
static_assert(offsetof(linux_fb_var_screeninfo, yres) == 4U);
static_assert(offsetof(linux_fb_var_screeninfo, xres_virtual) == 8U);
static_assert(offsetof(linux_fb_var_screeninfo, yres_virtual) == 12U);
static_assert(offsetof(linux_fb_var_screeninfo, bits_per_pixel) == 24U);
static_assert(offsetof(linux_fb_var_screeninfo, red) == 32U);
static_assert(offsetof(linux_fb_var_screeninfo, green) == 44U);
static_assert(offsetof(linux_fb_var_screeninfo, blue) == 56U);
static_assert(offsetof(linux_fb_var_screeninfo, transp) == 68U);

// Linux AArch64 LP64 struct fb_fix_screeninfo (80 bytes)
extern "C" struct linux_fb_fix_screeninfo {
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
static_assert(std::is_standard_layout_v<linux_fb_fix_screeninfo>,
              "linux_fb_fix_screeninfo must be standard layout");
static_assert(std::is_trivial_v<linux_fb_fix_screeninfo>,
              "linux_fb_fix_screeninfo must be trivial");
static_assert(sizeof(linux_fb_fix_screeninfo) == 80U,
              "linux_fb_fix_screeninfo must match Linux AArch64 LP64 ABI (80 bytes)");
static_assert(offsetof(linux_fb_fix_screeninfo, id) == 0U);
static_assert(offsetof(linux_fb_fix_screeninfo, smem_start) == 16U);
static_assert(offsetof(linux_fb_fix_screeninfo, smem_len) == 24U);
static_assert(offsetof(linux_fb_fix_screeninfo, type) == 28U);
static_assert(offsetof(linux_fb_fix_screeninfo, visual) == 36U);
static_assert(offsetof(linux_fb_fix_screeninfo, line_length) == 48U);
static_assert(offsetof(linux_fb_fix_screeninfo, mmio_start) == 56U);
static_assert(offsetof(linux_fb_fix_screeninfo, accel) == 68U);