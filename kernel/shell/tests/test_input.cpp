// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/log.hpp"
#include "drivers/irq/gicv2.hpp"
#include "drivers/virtio/virtio_input.hpp"
#include "hal/console.hpp"
#include "hal/cpu.hpp"
#include "hal/platform.hpp"
#include "input/InputEvent.hpp"
#include "input/InputQueue.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"
#include "uapi/input.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Shell::Tests {

void cmd_test_input(bool interactive) noexcept {
    Kernel::Log::info(kTestTag, "Running VirtIO HID Input Driver & Event Queue Suite...");

    assert_test(sizeof(linux_input_event) == 24U && sizeof(linux_input_id) == 8U &&
                    sizeof(linux_input_absinfo) == 24U,
                "Linux evdev UAPI structs match AArch64 ABI sizes");
    assert_test(sizeof(Kernel::Drivers::Virtio::VirtioInputEvent) == 8U &&
                    sizeof(Kernel::Drivers::Virtio::VirtioInputAbsInfo) == 20U,
                "VirtIO HID wire structures match VirtIO v1.2 specification");

    auto& queue = Kernel::Input::InputQueue::instance();
    queue.reset();

    const Kernel::Input::InputEvent synthetic{
        .timestamp_ns = 1234567890ULL,
        .device_id = 0U,
        .device_kind = Kernel::Input::InputDeviceKind::Keyboard,
        .kind = Kernel::Input::InputEventKind::Key,
        .raw_type = Kernel::UAPI::EV_KEY,
        .code = Kernel::UAPI::KEY_ENTER,
        .value = Kernel::UAPI::KEY_VALUE_PRESS,
    };
    queue.push(synthetic);

    Kernel::Input::InputEvent popped{};
    const bool pop_ok = queue.pop(popped) && popped.is_key_press() &&
                        popped.code == Kernel::UAPI::KEY_ENTER &&
                        popped.to_linux_input_event().type == Kernel::UAPI::EV_KEY;
    assert_test(pop_ok && queue.empty(),
                "InputQueue round-trip & linux_input_event conversion succeeded");

    const size_t count = HAL::Platform::input_device_count();
    if (count == 0U) {
        Kernel::Log::info(kTestTag,
                          "No VirtIO-Input devices attached (pass -device virtio-keyboard-device / "
                          "-device virtio-tablet-device in QEMU to test live hardware events)");
        return;
    }

    bool all_devices_healthy = true;
    for (size_t idx = 0U; idx < count; ++idx) {
        auto* const dev = HAL::Platform::input_device(idx);
        if (dev == nullptr || !dev->is_initialized() || dev->event_buffer_count() == 0U ||
            !Kernel::Drivers::IRQ::GicV2::has_handler(dev->spi_irq())) {
            all_devices_healthy = false;
            break;
        }
        Kernel::Log::info(kTestTag,
                          "  input[{}] name='{}' kind={} irq={} bufs={} abs_x=[{}..{}] "
                          "abs_y=[{}..{}]",
                          idx, dev->device_name(), static_cast<unsigned int>(dev->device_kind()),
                          dev->spi_irq(), dev->event_buffer_count(), dev->abs_x_info().min,
                          dev->abs_x_info().max, dev->abs_y_info().min, dev->abs_y_info().max);
    }
    assert_test(all_devices_healthy,
                "All attached VirtIO-Input devices initialized with pre-populated eventq and GIC "
                "SPI handlers");

    // Drain any already-queued events non-blockingly
    for (size_t idx = 0U; idx < count; ++idx) {
        if (auto* const dev = HAL::Platform::input_device(idx); dev != nullptr) {
            (void)dev->poll_events();
        }
    }
    Kernel::Input::InputEvent ev{};
    while (queue.pop(ev)) {
        Kernel::Log::info(kTestTag, "  [INPUT EVENT] dev={} kind={} type={} code={} val={}",
                          ev.device_id, static_cast<unsigned int>(ev.device_kind), ev.raw_type,
                          ev.code, ev.value);
    }

    if (!interactive) {
        return;
    }

    // Interactive mode (`test input`): poll live QEMU keyboard/tablet events until 'q' on serial
    Kernel::Log::info(kTestTag,
                      "Polling for live VirtIO-Input events (press a key or move pointer in "
                      "QEMU window, or press 'q' on serial to finish)...");
    auto& cpu = HAL::get_cpu();
    auto& console = HAL::get_console();
    cpu.enable_interrupts();
    for (size_t iter = 0U; iter < 50U; ++iter) {
        for (size_t idx = 0U; idx < count; ++idx) {
            if (auto* const dev = HAL::Platform::input_device(idx); dev != nullptr) {
                (void)dev->poll_events();
            }
        }
        while (queue.pop(ev)) {
            Kernel::Log::info(kTestTag, "  [INPUT EVENT] dev={} kind={} type={} code={} val={}",
                              ev.device_id, static_cast<unsigned int>(ev.device_kind), ev.raw_type,
                              ev.code, ev.value);
        }
        if (console.has_input()) {
            const uint8_t serial_ch = console.getc();
            if (serial_ch == 'q' || serial_ch == 'Q') {
                break;
            }
        }
        cpu.halt();
    }
    cpu.disable_interrupts();
}

} // namespace Kernel::Shell::Tests