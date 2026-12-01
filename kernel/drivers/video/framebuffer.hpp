// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include <cstddef>
#include <cstdint>

namespace Kernel::Drivers::Video {

// DRM FourCC pixel format codes (little-endian 4-char tags)
enum class PixelFormat : uint32_t {
    Unknown = 0U,
    XRGB8888 = 0x34325258U, // 'XR24' (32-bit 0x00RRGGBB)
    ARGB8888 = 0x34325241U, // 'AR24' (32-bit 0xAARRGGBB)
};

[[nodiscard]] constexpr uint32_t bytes_per_pixel(PixelFormat fmt) noexcept {
    switch (fmt) {
    case PixelFormat::XRGB8888:
    case PixelFormat::ARGB8888:
        return 4U;
    default:
        return 0U;
    }
}

struct FramebufferGeometry {
    uint32_t width{0U};
    uint32_t height{0U};
    uint32_t stride{0U};
    PixelFormat format{PixelFormat::XRGB8888};

    [[nodiscard]] constexpr uint32_t bpp() const noexcept { return bytes_per_pixel(format); }

    [[nodiscard]] constexpr bool is_valid() const noexcept {
        const uint32_t pixel_bytes = bpp();
        if (width == 0U || height == 0U || pixel_bytes == 0U) {
            return false;
        }
        if (width > (UINT32_MAX / pixel_bytes)) {
            return false;
        }
        const uint32_t min_stride = width * pixel_bytes;
        if (stride < min_stride) {
            return false;
        }
        if (static_cast<uint64_t>(stride) * static_cast<uint64_t>(height) > SIZE_MAX) {
            return false;
        }
        return true;
    }

    [[nodiscard]] constexpr size_t byte_size() const noexcept {
        return is_valid() ? (static_cast<size_t>(stride) * static_cast<size_t>(height)) : 0U;
    }
};

class Framebuffer final {
  public:
    static constexpr uint32_t MAX_DIMENSION = 8192U;

    using FlushCallback = void (*)(uint32_t x_pos, uint32_t y_pos, uint32_t rect_w, uint32_t rect_h,
                                   void* ctx) noexcept;

    constexpr Framebuffer() noexcept = default;
    ~Framebuffer() noexcept;

    Framebuffer(const Framebuffer&) = delete;
    Framebuffer& operator=(const Framebuffer&) = delete;
    Framebuffer(Framebuffer&&) = delete;
    Framebuffer& operator=(Framebuffer&&) = delete;

    // Allocates contiguous physical RAM pages for the requested geometry and maps them into KVA.
    [[nodiscard]] bool init(uint32_t width, uint32_t height,
                            PixelFormat format = PixelFormat::XRGB8888,
                            uint32_t custom_stride = 0U) noexcept;

    // Releases backing physical pages and resets geometry.
    void destroy() noexcept;

    void set_flush_callback(FlushCallback cb, void* ctx = nullptr) noexcept {
        m_flush_cb = cb;
        m_flush_ctx = ctx;
    }

    [[nodiscard]] bool is_initialized() const noexcept { return m_initialized; }
    [[nodiscard]] const FramebufferGeometry& geometry() const noexcept { return m_geometry; }
    [[nodiscard]] uint32_t width() const noexcept { return m_geometry.width; }
    [[nodiscard]] uint32_t height() const noexcept { return m_geometry.height; }
    [[nodiscard]] uint32_t stride() const noexcept { return m_geometry.stride; }
    [[nodiscard]] PixelFormat format() const noexcept { return m_geometry.format; }
    [[nodiscard]] uintptr_t phys_base() const noexcept { return m_phys_base; }
    [[nodiscard]] uintptr_t virt_base() const noexcept { return m_virt_base; }
    [[nodiscard]] size_t size_bytes() const noexcept { return m_size_bytes; }
    [[nodiscard]] size_t allocated_pages() const noexcept { return m_num_pages; }

    // Flushes CPU data cache lines covering the framebuffer and notifies any scanout sink.
    void flush() const noexcept;
    void flush_rect(uint32_t x_pos, uint32_t y_pos, uint32_t rect_w,
                    uint32_t rect_h) const noexcept;

    // Drawing primitives (32-bit XRGB8888/ARGB8888 pixel values).
    void clear(uint32_t color) const noexcept;
    void put_pixel(uint32_t x_pos, uint32_t y_pos, uint32_t color) const noexcept;
    void fill_rect(uint32_t x_pos, uint32_t y_pos, uint32_t rect_w, uint32_t rect_h,
                   uint32_t color) const noexcept;

  private:
    FramebufferGeometry m_geometry{};
    uintptr_t m_phys_base{0U};
    uintptr_t m_virt_base{0U};
    size_t m_size_bytes{0U};
    size_t m_num_pages{0U};
    FlushCallback m_flush_cb{nullptr};
    void* m_flush_ctx{nullptr};
    bool m_initialized{false};
};

} // namespace Kernel::Drivers::Video