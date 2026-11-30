// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once
#include <cstddef>
#include <cstdint>

namespace HAL {
class Console {
  public:
    constexpr Console() = default;
    virtual ~Console() = default;

    Console(const Console&) = delete;
    Console& operator=(const Console&) = delete;
    Console(Console&&) = delete;
    Console& operator=(Console&&) = delete;

    virtual void init() = 0;
    virtual void putc(char chr) = 0;
    virtual uint8_t getc() = 0;
    virtual bool has_input() const noexcept { return false; }

    // Non-virtual inline helper calling abstract putc
    void write(const char* str, size_t len) {
        for (size_t i = 0; i < len; ++i) {
            putc(str[i]);
        }
    }
};

Console& get_console() noexcept;

} // namespace HAL