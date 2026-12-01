// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/video/framebuffer.hpp"

#include "hal/cpu.hpp"
#include "memory_config.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"

#include <cstring>

namespace Kernel::Drivers::Video {

Framebuffer::~Framebuffer() noexcept {
    destroy();
}

bool Framebuffer::init(uint32_t width, uint32_t height, PixelFormat format,
                       uint32_t custom_stride) noexcept {
    if (m_initialized) {
        destroy();
    }

    if (width == 0U || height == 0U || width > MAX_DIMENSION || height > MAX_DIMENSION) {
        return false;
    }

    const uint32_t pixel_bytes = bytes_per_pixel(format);
    if (pixel_bytes == 0U || width > (UINT32_MAX / pixel_bytes)) {
        return false;
    }

    const uint32_t min_stride = width * pixel_bytes;
    const uint32_t effective_stride = (custom_stride == 0U) ? min_stride : custom_stride;

    const FramebufferGeometry geom{
        .width = width,
        .height = height,
        .stride = effective_stride,
        .format = format,
    };
    if (!geom.is_valid()) {
        return false;
    }

    const size_t total_bytes = geom.byte_size();
    const size_t page_size = Arch::AArch64::PAGE_SIZE;
    if (total_bytes == 0U || total_bytes > (SIZE_MAX - (page_size - 1U))) {
        return false;
    }

    const size_t num_pages = (total_bytes + (page_size - 1U)) / page_size;
    const uintptr_t phys_base = Kernel::MM::alloc_frames(num_pages);
    if (phys_base == 0U) {
        return false;
    }

    const uintptr_t virt_base = Kernel::MM::phys_to_virt(phys_base);
    std::memset(reinterpret_cast<void*>(virt_base), 0, num_pages * page_size);

    m_geometry = geom;
    m_phys_base = phys_base;
    m_virt_base = virt_base;
    m_size_bytes = total_bytes;
    m_num_pages = num_pages;
    m_initialized = true;

    flush();
    return true;
}

void Framebuffer::destroy() noexcept {
    if (m_phys_base != 0U && m_num_pages > 0U) {
        Kernel::MM::free_frames(m_phys_base, m_num_pages);
    }
    m_geometry = FramebufferGeometry{};
    m_phys_base = 0U;
    m_virt_base = 0U;
    m_size_bytes = 0U;
    m_num_pages = 0U;
    m_flush_cb = nullptr;
    m_flush_ctx = nullptr;
    m_initialized = false;
}

void Framebuffer::flush() const noexcept {
    if (!m_initialized || m_virt_base == 0U || m_size_bytes == 0U) {
        return;
    }
    HAL::get_cpu().flush_dcache_range(m_virt_base, m_size_bytes);
    if (m_flush_cb != nullptr) {
        m_flush_cb(0U, 0U, m_geometry.width, m_geometry.height, m_flush_ctx);
    }
}

void Framebuffer::flush_rect(uint32_t x_pos, uint32_t y_pos, uint32_t rect_w,
                             uint32_t rect_h) const noexcept {
    if (!m_initialized || m_virt_base == 0U || m_size_bytes == 0U || x_pos >= m_geometry.width ||
        y_pos >= m_geometry.height || rect_w == 0U || rect_h == 0U) {
        return;
    }

    const uint32_t max_w = m_geometry.width - x_pos;
    const uint32_t max_h = m_geometry.height - y_pos;
    const uint32_t clamped_w = (rect_w < max_w) ? rect_w : max_w;
    const uint32_t clamped_h = (rect_h < max_h) ? rect_h : max_h;

    const size_t start_off = (static_cast<size_t>(y_pos) * static_cast<size_t>(m_geometry.stride)) +
                             (static_cast<size_t>(x_pos) * sizeof(uint32_t));
    const size_t span_bytes =
        (static_cast<size_t>(clamped_h - 1U) * static_cast<size_t>(m_geometry.stride)) +
        (static_cast<size_t>(clamped_w) * sizeof(uint32_t));
    HAL::get_cpu().flush_dcache_range(m_virt_base + start_off, span_bytes);

    if (m_flush_cb != nullptr) {
        m_flush_cb(x_pos, y_pos, clamped_w, clamped_h, m_flush_ctx);
    }
}

void Framebuffer::clear(uint32_t color) const noexcept {
    if (!m_initialized) {
        return;
    }
    fill_rect(0U, 0U, m_geometry.width, m_geometry.height, color);
}

void Framebuffer::put_pixel(uint32_t x_pos, uint32_t y_pos, uint32_t color) const noexcept {
    if (!m_initialized || x_pos >= m_geometry.width || y_pos >= m_geometry.height) {
        return;
    }
    const size_t row_offset = static_cast<size_t>(y_pos) * static_cast<size_t>(m_geometry.stride);
    const size_t col_offset = static_cast<size_t>(x_pos) * sizeof(uint32_t);
    auto* const pixel_ptr = reinterpret_cast<uint32_t*>(m_virt_base + row_offset + col_offset);
    *pixel_ptr = color;
}

void Framebuffer::fill_rect(uint32_t x_pos, uint32_t y_pos, uint32_t rect_w, uint32_t rect_h,
                            uint32_t color) const noexcept {
    if (!m_initialized || x_pos >= m_geometry.width || y_pos >= m_geometry.height || rect_w == 0U ||
        rect_h == 0U) {
        return;
    }

    const uint32_t max_w = m_geometry.width - x_pos;
    const uint32_t max_h = m_geometry.height - y_pos;
    const uint32_t clamped_w = (rect_w < max_w) ? rect_w : max_w;
    const uint32_t clamped_h = (rect_h < max_h) ? rect_h : max_h;

    for (uint32_t row = 0U; row < clamped_h; ++row) {
        const size_t row_offset =
            static_cast<size_t>(y_pos + row) * static_cast<size_t>(m_geometry.stride);
        auto* const row_pixels = reinterpret_cast<uint32_t*>(m_virt_base + row_offset);
        for (uint32_t col = 0U; col < clamped_w; ++col) {
            row_pixels[x_pos + col] = color;
        }
    }
}

} // namespace Kernel::Drivers::Video