// File: kernel/uapi/input.hpp
// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

#ifdef HOST_TEST
#undef EV_SYN
#undef EV_KEY
#undef EV_REL
#undef EV_ABS
#undef EV_MSC
#undef EV_LED
#undef EV_REP
#undef EV_MAX
#undef SYN_REPORT
#undef SYN_CONFIG
#undef SYN_DROPPED
#undef REL_X
#undef REL_Y
#undef REL_Z
#undef REL_WHEEL
#undef REL_HWHEEL
#undef ABS_X
#undef ABS_Y
#undef ABS_Z
#undef ABS_PRESSURE
#undef ABS_MT_SLOT
#undef ABS_MT_POSITION_X
#undef ABS_MT_POSITION_Y
#undef BTN_MISC
#undef BTN_MOUSE
#undef BTN_LEFT
#undef BTN_RIGHT
#undef BTN_MIDDLE
#undef BTN_SIDE
#undef BTN_EXTRA
#undef BTN_TOUCH
#undef KEY_RESERVED
#undef KEY_ESC
#undef KEY_1
#undef KEY_ENTER
#undef KEY_LEFTCTRL
#undef KEY_A
#undef KEY_LEFTSHIFT
#undef KEY_SPACE
#undef KEY_CAPSLOCK
#undef KEY_F1
#undef KEY_UP
#undef KEY_LEFT
#undef KEY_RIGHT
#undef KEY_DOWN
#undef KEY_MAX
#undef EVIOCGVERSION
#undef EVIOCGID
#undef EVIOCGNAME
#undef EVIOCGBIT
#undef EVIOCGABS
#endif

namespace Kernel::UAPI {

// Linux input event types (linux/input-event-codes.h)
inline constexpr uint16_t EV_SYN = 0x00U;
inline constexpr uint16_t EV_KEY = 0x01U;
inline constexpr uint16_t EV_REL = 0x02U;
inline constexpr uint16_t EV_ABS = 0x03U;
inline constexpr uint16_t EV_MSC = 0x04U;
inline constexpr uint16_t EV_LED = 0x11U;
inline constexpr uint16_t EV_REP = 0x14U;
inline constexpr uint16_t EV_MAX = 0x1FU;

// Synchronization event codes
inline constexpr uint16_t SYN_REPORT = 0U;
inline constexpr uint16_t SYN_CONFIG = 1U;
inline constexpr uint16_t SYN_DROPPED = 3U;

// Relative axis codes
inline constexpr uint16_t REL_X = 0x00U;
inline constexpr uint16_t REL_Y = 0x01U;
inline constexpr uint16_t REL_Z = 0x02U;
inline constexpr uint16_t REL_HWHEEL = 0x06U;
inline constexpr uint16_t REL_WHEEL = 0x08U;

// Absolute axis codes
inline constexpr uint16_t ABS_X = 0x00U;
inline constexpr uint16_t ABS_Y = 0x01U;
inline constexpr uint16_t ABS_Z = 0x02U;
inline constexpr uint16_t ABS_PRESSURE = 0x18U;
inline constexpr uint16_t ABS_MT_SLOT = 0x2FU;
inline constexpr uint16_t ABS_MT_POSITION_X = 0x35U;
inline constexpr uint16_t ABS_MT_POSITION_Y = 0x36U;

// Common keyboard keycodes & pointer button codes
inline constexpr uint16_t KEY_RESERVED = 0U;
inline constexpr uint16_t KEY_ESC = 1U;
inline constexpr uint16_t KEY_1 = 2U;
inline constexpr uint16_t KEY_ENTER = 28U;
inline constexpr uint16_t KEY_LEFTCTRL = 29U;
inline constexpr uint16_t KEY_A = 30U;
inline constexpr uint16_t KEY_LEFTSHIFT = 42U;
inline constexpr uint16_t KEY_SPACE = 57U;
inline constexpr uint16_t KEY_CAPSLOCK = 58U;
inline constexpr uint16_t KEY_F1 = 59U;
inline constexpr uint16_t KEY_UP = 103U;
inline constexpr uint16_t KEY_LEFT = 105U;
inline constexpr uint16_t KEY_RIGHT = 106U;
inline constexpr uint16_t KEY_DOWN = 108U;

inline constexpr uint16_t BTN_MISC = 0x100U;
inline constexpr uint16_t BTN_MOUSE = 0x110U;
inline constexpr uint16_t BTN_LEFT = 0x110U;
inline constexpr uint16_t BTN_RIGHT = 0x111U;
inline constexpr uint16_t BTN_MIDDLE = 0x112U;
inline constexpr uint16_t BTN_SIDE = 0x113U;
inline constexpr uint16_t BTN_EXTRA = 0x114U;
inline constexpr uint16_t BTN_TOUCH = 0x14AU;

inline constexpr uint16_t KEY_MAX = 0x2FFU;

// Key state values
inline constexpr int32_t KEY_VALUE_RELEASE = 0;
inline constexpr int32_t KEY_VALUE_PRESS = 1;
inline constexpr int32_t KEY_VALUE_REPEAT = 2;

// Linux AArch64 (asm-generic/ioctl.h) evdev ioctl encoding:
//   bits [7:0]   = nr (8 bits)
//   bits [15:8]  = type ('E' = 0x45, 8 bits)
//   bits [28:16] = size (13 bits on AArch64 Linux/musl)
//   bits [31:30] = dir  (2 = _IOC_READ, 2 bits)
inline constexpr int32_t EV_VERSION = 0x010001;
inline constexpr uint64_t EVDEV_IOC_TYPE = 0x45ULL;
inline constexpr uint64_t EVDEV_IOC_DIR_READ = 2ULL;
inline constexpr uint64_t EVDEV_IOC_DIR_SHIFT = 30U;
inline constexpr uint64_t EVDEV_IOC_SIZE_SHIFT = 16U;
inline constexpr uint64_t EVDEV_IOC_SIZE_MASK = 0x1FFFULL;
inline constexpr uint64_t EVDEV_IOC_NR_MASK = 0xFFULL;

[[nodiscard]] constexpr uint64_t evdev_make_ioc_read(uint64_t nr, size_t payload_size) noexcept {
    return (EVDEV_IOC_DIR_READ << EVDEV_IOC_DIR_SHIFT) |
           ((static_cast<uint64_t>(payload_size) & EVDEV_IOC_SIZE_MASK) << EVDEV_IOC_SIZE_SHIFT) |
           (EVDEV_IOC_TYPE << 8U) | (nr & EVDEV_IOC_NR_MASK);
}

inline constexpr uint64_t EVIOCGVERSION = evdev_make_ioc_read(0x01ULL, sizeof(int32_t));
inline constexpr uint64_t EVIOCGID = evdev_make_ioc_read(0x02ULL, 8U);

[[nodiscard]] constexpr uint64_t EVIOCGNAME(size_t max_len) noexcept {
    return evdev_make_ioc_read(0x06ULL, max_len);
}

[[nodiscard]] constexpr uint64_t EVIOCGBIT(uint32_t ev_type, size_t max_len) noexcept {
    return evdev_make_ioc_read(0x20ULL + static_cast<uint64_t>(ev_type), max_len);
}

[[nodiscard]] constexpr uint64_t EVIOCGABS(uint32_t abs_axis) noexcept {
    return evdev_make_ioc_read(0x40ULL + static_cast<uint64_t>(abs_axis), 24U);
}

[[nodiscard]] constexpr bool evdev_is_gname(uint64_t request, size_t& out_len) noexcept {
    const uint64_t nr = request & EVDEV_IOC_NR_MASK;
    const uint64_t dir = (request >> EVDEV_IOC_DIR_SHIFT) & 0x3ULL;
    const uint64_t type = (request >> 8U) & 0xFFULL;
    if (nr != 0x06ULL || dir != EVDEV_IOC_DIR_READ || type != EVDEV_IOC_TYPE) {
        return false;
    }
    out_len = static_cast<size_t>((request >> EVDEV_IOC_SIZE_SHIFT) & EVDEV_IOC_SIZE_MASK);
    return true;
}

[[nodiscard]] constexpr bool evdev_is_gbit(uint64_t request, uint32_t& out_ev_type,
                                           size_t& out_len) noexcept {
    const uint64_t nr = request & EVDEV_IOC_NR_MASK;
    const uint64_t dir = (request >> EVDEV_IOC_DIR_SHIFT) & 0x3ULL;
    const uint64_t type = (request >> 8U) & 0xFFULL;
    if (dir != EVDEV_IOC_DIR_READ || type != EVDEV_IOC_TYPE || nr < 0x20ULL || nr > 0x3FULL) {
        return false;
    }
    out_ev_type = static_cast<uint32_t>(nr - 0x20ULL);
    out_len = static_cast<size_t>((request >> EVDEV_IOC_SIZE_SHIFT) & EVDEV_IOC_SIZE_MASK);
    return true;
}

[[nodiscard]] constexpr bool evdev_is_gabs(uint64_t request, uint32_t& out_abs_axis) noexcept {
    const uint64_t nr = request & EVDEV_IOC_NR_MASK;
    const uint64_t dir = (request >> EVDEV_IOC_DIR_SHIFT) & 0x3ULL;
    const uint64_t type = (request >> 8U) & 0xFFULL;
    if (dir != EVDEV_IOC_DIR_READ || type != EVDEV_IOC_TYPE || nr < 0x40ULL || nr > 0x7FULL) {
        return false;
    }
    out_abs_axis = static_cast<uint32_t>(nr - 0x40ULL);
    return true;
}

} // namespace Kernel::UAPI

// Linux AArch64 struct input_event (24 bytes)
extern "C" struct linux_input_event {
    int64_t tv_sec;
    int64_t tv_usec;
    uint16_t type;
    uint16_t code;
    int32_t value;
};
static_assert(std::is_standard_layout_v<linux_input_event>,
              "linux_input_event must be standard layout");
static_assert(std::is_trivial_v<linux_input_event>, "linux_input_event must be trivial");
static_assert(sizeof(linux_input_event) == 24U,
              "linux_input_event must match Linux AArch64 ABI (24 bytes)");
static_assert(offsetof(linux_input_event, tv_sec) == 0U);
static_assert(offsetof(linux_input_event, tv_usec) == 8U);
static_assert(offsetof(linux_input_event, type) == 16U);
static_assert(offsetof(linux_input_event, code) == 18U);
static_assert(offsetof(linux_input_event, value) == 20U);

// Linux struct input_id (8 bytes)
extern "C" struct linux_input_id {
    uint16_t bustype;
    uint16_t vendor;
    uint16_t product;
    uint16_t version;
};
static_assert(std::is_standard_layout_v<linux_input_id>, "linux_input_id must be standard layout");
static_assert(std::is_trivial_v<linux_input_id>, "linux_input_id must be trivial");
static_assert(sizeof(linux_input_id) == 8U, "linux_input_id must be 8 bytes");
static_assert(offsetof(linux_input_id, bustype) == 0U);
static_assert(offsetof(linux_input_id, vendor) == 2U);
static_assert(offsetof(linux_input_id, product) == 4U);
static_assert(offsetof(linux_input_id, version) == 6U);

// Linux struct input_absinfo (24 bytes)
extern "C" struct linux_input_absinfo {
    int32_t value;
    int32_t minimum;
    int32_t maximum;
    int32_t fuzz;
    int32_t flat;
    int32_t resolution;
};
static_assert(std::is_standard_layout_v<linux_input_absinfo>,
              "linux_input_absinfo must be standard layout");
static_assert(std::is_trivial_v<linux_input_absinfo>, "linux_input_absinfo must be trivial");
static_assert(sizeof(linux_input_absinfo) == 24U, "linux_input_absinfo must be 24 bytes");
static_assert(offsetof(linux_input_absinfo, value) == 0U);
static_assert(offsetof(linux_input_absinfo, minimum) == 4U);
static_assert(offsetof(linux_input_absinfo, maximum) == 8U);
static_assert(offsetof(linux_input_absinfo, fuzz) == 12U);
static_assert(offsetof(linux_input_absinfo, flat) == 16U);
static_assert(offsetof(linux_input_absinfo, resolution) == 20U);