// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/log.hpp"
#include "drivers/irq/gicv2.hpp"
#include "drivers/video/framebuffer.hpp"
#include "drivers/virtio/virtio_gpu.hpp"
#include "hal/platform.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstdint>

namespace Kernel::Shell::Tests {

void cmd_test_gpu() noexcept {
    Kernel::Log::info(kTestTag, "Running Display & VirtIO-GPU Scanout Verification...");

    auto* const fb = HAL::Platform::primary_framebuffer();
    assert_test(fb != nullptr && fb->is_initialized(),
                "Primary framebuffer initialized on HAL::Platform");
    if (fb == nullptr || !fb->is_initialized()) {
        return;
    }

    assert_test(fb->width() > 0U && fb->height() > 0U && fb->stride() >= fb->width() * 4U,
                "Primary framebuffer geometry is valid");

    auto* const gpu = HAL::Platform::primary_gpu_device();
    if (gpu != nullptr) {
        assert_test(gpu->is_initialized() && gpu->resource_id() != 0U,
                    "VirtIO-GPU bound with active 2D scanout resource");
        if (gpu->spi_irq() >= Kernel::Drivers::IRQ::MIN_SPI_IRQ) {
            assert_test(Kernel::Drivers::IRQ::GicV2::has_handler(gpu->spi_irq()),
                        "VirtIO-GPU SPI handler registered on GICv2");
        }

        const uint64_t flushes_before = gpu->flushes_completed();
        const uint32_t rect_w = (fb->width() < 64U) ? fb->width() : 64U;
        const uint32_t rect_h = (fb->height() < 32U) ? fb->height() : 32U;
        fb->fill_rect(8U, 8U, rect_w, rect_h, 0x00A6E3A1U);
        fb->flush_rect(8U, 8U, rect_w, rect_h);

        assert_test(gpu->flushes_completed() >= flushes_before + 1ULL,
                    "Framebuffer dirty-rect flush triggered VirtIO-GPU transfer & flush");
    } else {
        fb->fill_rect(8U, 8U, 64U, 32U, 0x00A6E3A1U);
        fb->flush_rect(8U, 8U, 64U, 32U);
        Kernel::Log::info(kTestTag,
                          "Using fallback display backend (no VirtIO-GPU bound); flushed fb={:x}",
                          Kernel::Log::hex(fb->phys_base()));
    }
}

} // namespace Kernel::Shell::Tests