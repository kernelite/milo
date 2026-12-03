// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "hal/console.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Log {

enum class Level : uint8_t {
    Trace = 0U,
    Debug = 1U,
    Info = 2U,
    Warn = 3U,
    Error = 4U,
    Off = 5U,
};

struct Hex {
    uint64_t value{0ULL};
    bool prefix{true};
};

struct Ptr {
    const void* value{nullptr};
};

constexpr Hex hex(uint64_t val, bool with_prefix = true) noexcept {
    return Hex{.value = val, .prefix = with_prefix};
}

constexpr Ptr ptr(const void* p) noexcept {
    return Ptr{.value = p};
}

inline Ptr ptr(uintptr_t addr) noexcept {
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    return Ptr{.value = reinterpret_cast<const void*>(addr)};
}

class SinkWriter final {
  public:
    static constexpr size_t BUFFER_SIZE = 256U;

    explicit SinkWriter(Level level, const char* tag) noexcept;
    ~SinkWriter() noexcept;

    SinkWriter(const SinkWriter&) = delete;
    SinkWriter& operator=(const SinkWriter&) = delete;
    SinkWriter(SinkWriter&&) = delete;
    SinkWriter& operator=(SinkWriter&&) = delete;

    void append_raw(const char* str) noexcept;
    void append_str(const char* str) noexcept;
    void append_bool(bool val) noexcept;
    void append_char(char chr) noexcept;
    void append_i64(int64_t val) noexcept;
    void append_u64(uint64_t val) noexcept;
    void append_hex(uint64_t val, bool with_prefix) noexcept;
    void append_ptr(const void* p) noexcept;

    void emit_formatted(const char* fmt) noexcept;

    template <typename T, typename... Rest>
    void emit_formatted(const char* fmt, const T& first, const Rest&... rest) noexcept {
        if (!m_active || fmt == nullptr) {
            return;
        }
        while (*fmt != '\0') {
            if (fmt[0] == '{' && fmt[1] == '}') {
                write_arg(first);
                emit_formatted(fmt + 2, rest...);
                return;
            }
            if (fmt[0] == '{' && fmt[1] == ':' && fmt[2] == 'x' && fmt[3] == '}') {
                write_hex_arg(first);
                emit_formatted(fmt + 4, rest...);
                return;
            }
            append_char(*fmt++);
        }
    }

  private:
    void write_prefix() noexcept;
    void write_arg(bool val) noexcept { append_bool(val); }
    void write_arg(char val) noexcept { append_char(val); }
    void write_arg(signed char val) noexcept { append_i64(val); }
    void write_arg(short val) noexcept { append_i64(val); }
    void write_arg(int val) noexcept { append_i64(val); }
    void write_arg(long val) noexcept { append_i64(val); }
    void write_arg(long long val) noexcept { append_i64(val); }
    void write_arg(unsigned char val) noexcept { append_u64(val); }
    void write_arg(unsigned short val) noexcept { append_u64(val); }
    void write_arg(unsigned int val) noexcept { append_u64(val); }
    void write_arg(unsigned long val) noexcept { append_u64(val); }
    void write_arg(unsigned long long val) noexcept { append_u64(val); }
    void write_arg(const char* val) noexcept { append_str(val); }
    void write_arg(char* val) noexcept { append_str(val); }
    void write_arg(const void* val) noexcept { append_ptr(val); }
    void write_arg(void* val) noexcept { append_ptr(val); }
    void write_arg(Hex h) noexcept { append_hex(h.value, h.prefix); }
    void write_arg(Ptr p) noexcept { append_ptr(p.value); }

    void write_hex_arg(Hex h) noexcept { append_hex(h.value, h.prefix); }

    template <typename EnumT> void write_hex_arg(const EnumT& val) noexcept {
        if constexpr (__is_enum(EnumT)) {
            append_hex(static_cast<uint64_t>(static_cast<__underlying_type(EnumT)>(val)), true);
        } else if constexpr (sizeof(EnumT) <= sizeof(uint64_t)) {
            write_arg(val);
        } else {
            append_ptr(&val);
        }
    }

    char m_buf[BUFFER_SIZE]{};
    size_t m_pos{0U};
    size_t m_msg_start{0U};
    Level m_level{Level::Info};
    const char* m_tag{nullptr};
    bool m_console_enabled{false};
    bool m_capture_enabled{false};
    bool m_active{false};
};

void set_level(Level min_level) noexcept;
[[nodiscard]] Level get_level() noexcept;

void set_capture_level(Level min_level) noexcept;
[[nodiscard]] Level get_capture_level() noexcept;

void set_console_muted(bool muted) noexcept;
[[nodiscard]] bool is_console_muted() noexcept;

class ScopedLevel final {
  public:
    explicit ScopedLevel(Level new_level) noexcept : m_prev(get_level()) { set_level(new_level); }
    ~ScopedLevel() noexcept { set_level(m_prev); }

    ScopedLevel(const ScopedLevel&) = delete;
    ScopedLevel& operator=(const ScopedLevel&) = delete;
    ScopedLevel(ScopedLevel&&) = delete;
    ScopedLevel& operator=(ScopedLevel&&) = delete;

  private:
    Level m_prev;
};

using DumpWriteFn = void (*)(const char* data, size_t len, void* ctx) noexcept;

[[nodiscard]] size_t ring_count() noexcept;
[[nodiscard]] uint64_t ring_total_recorded() noexcept;
void clear_ring() noexcept;
size_t dump_jsonl(DumpWriteFn write_fn, void* ctx, Level min_level = Level::Trace,
                  size_t tail_count = 0U) noexcept;
size_t dump_text(DumpWriteFn write_fn, void* ctx, Level min_level = Level::Trace,
                 size_t tail_count = 0U) noexcept;

template <typename... Args>
inline void log(Level level, const char* tag, const char* fmt, const Args&... args) noexcept {
    SinkWriter writer(level, tag);
    writer.emit_formatted(fmt, args...);
}

template <typename... Args>
inline void trace(const char* tag, const char* fmt, const Args&... args) noexcept {
    log(Level::Trace, tag, fmt, args...);
}

template <typename... Args>
inline void debug(const char* tag, const char* fmt, const Args&... args) noexcept {
    log(Level::Debug, tag, fmt, args...);
}

template <typename... Args>
inline void info(const char* tag, const char* fmt, const Args&... args) noexcept {
    log(Level::Info, tag, fmt, args...);
}

template <typename... Args>
inline void warn(const char* tag, const char* fmt, const Args&... args) noexcept {
    log(Level::Warn, tag, fmt, args...);
}

template <typename... Args>
inline void error(const char* tag, const char* fmt, const Args&... args) noexcept {
    log(Level::Error, tag, fmt, args...);
}

} // namespace Kernel::Log
