// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/log.hpp"

#include "hal/console.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Log {

namespace {

Level g_min_log_level = Level::Trace;

constexpr const char* level_label(Level lvl) noexcept {
    switch (lvl) {
    case Level::Trace:
        return "TRACE";
    case Level::Debug:
        return "DEBUG";
    case Level::Info:
        return "INFO";
    case Level::Warn:
        return "WARN";
    case Level::Error:
        return "ERR";
    default:
        return "LOG";
    }
}

} // namespace

void set_level(Level min_level) noexcept {
    g_min_log_level = min_level;
}

Level get_level() noexcept {
    return g_min_log_level;
}

SinkWriter::SinkWriter(Level level, const char* tag) noexcept
    : m_enabled((static_cast<uint8_t>(level) >= static_cast<uint8_t>(g_min_log_level)) &&
                (level != Level::Off)) {
    if (!m_enabled) {
        return;
    }

    append_raw("[");
    append_raw(level_label(level));
    append_raw("]");
    if (tag != nullptr && tag[0] != '\0') {
        append_raw("[");
        append_raw(tag);
        append_raw("]");
    }
    append_raw(" ");
}

SinkWriter::~SinkWriter() noexcept {
    if (!m_enabled || m_pos == 0U) {
        return;
    }
    append_raw("\r\n");
    HAL::get_console().write(m_buf, m_pos);
}

void SinkWriter::append_raw(const char* str) noexcept {
    if (str == nullptr) {
        return;
    }
    while (*str != '\0' && m_pos + 1U < BUFFER_SIZE) {
        m_buf[m_pos++] = *str++;
    }
}

void SinkWriter::append_char(char chr) noexcept {
    if (m_pos + 1U < BUFFER_SIZE) {
        m_buf[m_pos++] = chr;
    }
}

void SinkWriter::append_str(const char* str) noexcept {
    if (str == nullptr) {
        append_raw("(null)");
        return;
    }
    append_raw(str);
}

void SinkWriter::append_bool(bool val) noexcept {
    append_raw(val ? "true" : "false");
}

void SinkWriter::append_u64(uint64_t val) noexcept {
    if (val == 0ULL) {
        append_char('0');
        return;
    }
    char tmp[24]{};
    size_t idx = 0U;
    uint64_t cur = val;
    while (cur > 0ULL && idx < sizeof(tmp)) {
        tmp[idx++] = static_cast<char>('0' + (cur % 10ULL));
        cur /= 10ULL;
    }
    while (idx > 0U) {
        append_char(tmp[--idx]);
    }
}

void SinkWriter::append_i64(int64_t val) noexcept {
    if (val < 0) {
        append_char('-');
        const uint64_t mag = static_cast<uint64_t>(-(val + 1)) + 1ULL;
        append_u64(mag);
        return;
    }
    append_u64(static_cast<uint64_t>(val));
}

void SinkWriter::append_hex(uint64_t val, bool with_prefix) noexcept {
    static constexpr char kHex[] = "0123456789ABCDEF";
    if (with_prefix) {
        append_raw("0x");
    }
    if (val == 0ULL) {
        append_char('0');
        return;
    }
    char tmp[16]{};
    size_t idx = 0U;
    uint64_t cur = val;
    while (cur > 0ULL && idx < sizeof(tmp)) {
        tmp[idx++] = kHex[cur & 0xFULL];
        cur >>= 4U;
    }
    while (idx > 0U) {
        append_char(tmp[--idx]);
    }
}

void SinkWriter::append_ptr(const void* p) noexcept {
    if (p == nullptr) {
        append_raw("0x0");
        return;
    }
    append_hex(reinterpret_cast<uintptr_t>(p), true);
}

void SinkWriter::emit_formatted(const char* fmt) noexcept {
    if (!m_enabled || fmt == nullptr) {
        return;
    }
    while (*fmt != '\0') {
        if (fmt[0] == '{' && fmt[1] == '}') {
            append_raw("{}");
            fmt += 2;
            continue;
        }
        if (fmt[0] == '{' && fmt[1] == ':' && fmt[2] == 'x' && fmt[3] == '}') {
            append_raw("{:x}");
            fmt += 4;
            continue;
        }
        append_char(*fmt++);
    }
}

} // namespace Kernel::Log