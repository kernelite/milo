// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "time/Duration.hpp"
#include "uapi/input.hpp"

#include <cstdint>

namespace Kernel::Input {

enum class InputDeviceKind : uint8_t {
    Unknown = 0U,
    Keyboard = 1U,
    Mouse = 2U,
    Tablet = 3U,
};

enum class InputEventKind : uint8_t {
    Sync = 0U,
    Key = 1U,
    RelativeAxis = 2U,
    AbsoluteAxis = 3U,
    Misc = 4U,
};

struct InputEvent {
    uint64_t timestamp_ns{0ULL};
    uint32_t device_id{0U};
    InputDeviceKind device_kind{InputDeviceKind::Unknown};
    InputEventKind kind{InputEventKind::Sync};
    uint16_t raw_type{0U};
    uint16_t code{0U};
    int32_t value{0};

    [[nodiscard]] constexpr bool is_key_press() const noexcept {
        return kind == InputEventKind::Key && value == Kernel::UAPI::KEY_VALUE_PRESS;
    }

    [[nodiscard]] constexpr bool is_key_release() const noexcept {
        return kind == InputEventKind::Key && value == Kernel::UAPI::KEY_VALUE_RELEASE;
    }

    [[nodiscard]] constexpr bool is_pointer_button() const noexcept {
        return kind == InputEventKind::Key && code >= Kernel::UAPI::BTN_MISC &&
               code <= Kernel::UAPI::BTN_TOUCH;
    }

    [[nodiscard]] constexpr linux_input_event to_linux_input_event() const noexcept {
        const linux_timeval tv =
            Kernel::Time::Duration::from_nanoseconds(timestamp_ns).to_linux_timeval();
        return linux_input_event{
            .tv_sec = tv.tv_sec,
            .tv_usec = tv.tv_usec,
            .type = raw_type,
            .code = code,
            .value = value,
        };
    }
};

[[nodiscard]] constexpr InputEventKind classify_evdev_type(uint16_t ev_type) noexcept {
    switch (ev_type) {
    case Kernel::UAPI::EV_SYN:
        return InputEventKind::Sync;
    case Kernel::UAPI::EV_KEY:
        return InputEventKind::Key;
    case Kernel::UAPI::EV_REL:
        return InputEventKind::RelativeAxis;
    case Kernel::UAPI::EV_ABS:
        return InputEventKind::AbsoluteAxis;
    default:
        return InputEventKind::Misc;
    }
}

} // namespace Kernel::Input