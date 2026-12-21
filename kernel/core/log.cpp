// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/log.hpp"

#include "hal/console.hpp"
#include "hal/platform.hpp"
#include "sync/SpinLock.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Kernel::Log {

namespace {

constexpr size_t RING_CAPACITY = 512U;
constexpr size_t MAX_TAG_LEN = 24U;
constexpr size_t MAX_MSG_LEN = 192U;
constexpr size_t LINE_BUF_SIZE = 512U;

struct LogRecord {
    uint64_t seq{0ULL};
    uint64_t ts_ns{0ULL};
    Level level{Level::Info};
    char tag[MAX_TAG_LEN]{};
    char msg[MAX_MSG_LEN]{};
    uint16_t msg_len{0U};
};

Level g_min_log_level = Level::Trace;
Level g_min_capture_level = Level::Trace;
bool g_console_muted = false;

LogRecord g_ring[RING_CAPACITY]{};
size_t g_ring_count = 0U;
size_t g_ring_head = 0U;
uint64_t g_next_seq = 1ULL;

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

uint64_t monotonic_ns() noexcept {
    const uint64_t freq = HAL::Platform::timer_frequency_hz();
    if (freq == 0ULL) {
        return 0ULL;
    }
    const uint64_t ticks = HAL::Platform::timer_counter_ticks();
    const uint64_t secs = ticks / freq;
    const uint64_t rem = ticks % freq;
    return (secs * 1000000000ULL) + ((rem * 1000000000ULL) / freq);
}

void copy_cstr(char* dst, size_t dst_cap, const char* src) noexcept {
    if (dst == nullptr || dst_cap == 0U) {
        return;
    }
    if (src == nullptr) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0U;
    while (src[i] != '\0' && i + 1U < dst_cap) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

constinit Kernel::Sync::IrqSpinLock g_log_lock{};

void record_entry(Level level, const char* tag, const char* msg, size_t msg_len) noexcept {
    const Kernel::Sync::IrqSpinLockGuard guard(g_log_lock);
    LogRecord& slot = g_ring[g_ring_head];
    slot.seq = g_next_seq++;
    slot.ts_ns = monotonic_ns();
    slot.level = level;
    copy_cstr(slot.tag, MAX_TAG_LEN, tag);

    const size_t clamped = (msg_len < MAX_MSG_LEN) ? msg_len : (MAX_MSG_LEN - 1U);
    if (clamped > 0U && msg != nullptr) {
        std::memcpy(slot.msg, msg, clamped);
    }
    slot.msg[clamped] = '\0';
    slot.msg_len = static_cast<uint16_t>(clamped);

    g_ring_head = (g_ring_head + 1U) % RING_CAPACITY;
    if (g_ring_count < RING_CAPACITY) {
        g_ring_count++;
    }
}

struct LineBuilder {
    char buf[LINE_BUF_SIZE]{};
    size_t pos{0U};

    void push_char(char ch) noexcept {
        if (pos + 1U < LINE_BUF_SIZE) {
            buf[pos++] = ch;
        }
    }

    void push_str(const char* str) noexcept {
        if (str == nullptr) {
            return;
        }
        while (*str != '\0' && pos + 1U < LINE_BUF_SIZE) {
            buf[pos++] = *str++;
        }
    }

    void push_u64(uint64_t val) noexcept {
        if (val == 0ULL) {
            push_char('0');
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
            push_char(tmp[--idx]);
        }
    }

    void push_json_escaped(const char* str) noexcept {
        static constexpr char kHex[] = "0123456789abcdef";
        if (str == nullptr) {
            return;
        }
        for (size_t i = 0U; str[i] != '\0'; i++) {
            const auto ch = static_cast<unsigned char>(str[i]);
            switch (ch) {
            case '"':
                push_str("\\\"");
                break;
            case '\\':
                push_str("\\\\");
                break;
            case '\b':
                push_str("\\b");
                break;
            case '\f':
                push_str("\\f");
                break;
            case '\n':
                push_str("\\n");
                break;
            case '\r':
                push_str("\\r");
                break;
            case '\t':
                push_str("\\t");
                break;
            default:
                if (ch < 0x20U) {
                    const auto byte_val = static_cast<unsigned int>(ch);
                    push_str("\\u00");
                    push_char(kHex[(byte_val >> 4U) & 0xFU]);
                    push_char(kHex[byte_val & 0xFU]);
                } else {
                    push_char(static_cast<char>(ch));
                }
                break;
            }
        }
    }
};

void format_record(const LogRecord& rec, bool jsonl, LineBuilder& out) noexcept {
    out.pos = 0U;
    if (jsonl) {
        out.push_str("{\"seq\":");
        out.push_u64(rec.seq);
        out.push_str(",\"ts_ns\":");
        out.push_u64(rec.ts_ns);
        out.push_str(",\"level\":\"");
        out.push_str(level_label(rec.level));
        out.push_str("\",\"tag\":\"");
        out.push_json_escaped(rec.tag);
        out.push_str("\",\"msg\":\"");
        out.push_json_escaped(rec.msg);
        out.push_str("\"}\n");
        return;
    }

    out.push_char('[');
    out.push_u64(rec.ts_ns / 1000000ULL);
    out.push_str("ms][");
    out.push_str(level_label(rec.level));
    out.push_char(']');
    if (rec.tag[0] != '\0') {
        out.push_char('[');
        out.push_str(rec.tag);
        out.push_char(']');
    }
    out.push_char(' ');
    out.push_str(rec.msg);
    out.push_str("\r\n");
}

bool copy_record_by_seq(uint64_t target_seq, LogRecord& out) noexcept {
    const Kernel::Sync::IrqSpinLockGuard guard(g_log_lock);
    if (g_ring_count == 0ULL) {
        return false;
    }
    const size_t oldest_idx = (g_ring_head + RING_CAPACITY - g_ring_count) % RING_CAPACITY;
    for (size_t i = 0U; i < g_ring_count; i++) {
        const size_t idx = (oldest_idx + i) % RING_CAPACITY;
        if (g_ring[idx].seq == target_seq) {
            out = g_ring[idx];
            return true;
        }
    }
    return false;
}

size_t dump_impl(DumpWriteFn write_fn, void* ctx, Level min_level, size_t tail_count,
                 bool jsonl) noexcept {
    if (write_fn == nullptr || min_level == Level::Off) {
        return 0U;
    }

    uint64_t first_seq = 0ULL;
    uint64_t last_seq = 0ULL;
    {
        const Kernel::Sync::IrqSpinLockGuard guard(g_log_lock);
        if (g_ring_count == 0U) {
            return 0U;
        }
        const size_t oldest_idx = (g_ring_head + RING_CAPACITY - g_ring_count) % RING_CAPACITY;
        first_seq = g_ring[oldest_idx].seq;
        last_seq = g_next_seq - 1ULL;
    }

    size_t matched_total = 0U;
    if (tail_count > 0U) {
        for (uint64_t s = first_seq; s <= last_seq; s++) {
            LogRecord rec{};
            if (copy_record_by_seq(s, rec) &&
                static_cast<uint8_t>(rec.level) >= static_cast<uint8_t>(min_level)) {
                matched_total++;
            }
        }
    }

    const size_t skip_count =
        (tail_count > 0U && matched_total > tail_count) ? (matched_total - tail_count) : 0U;
    size_t seen = 0U;
    size_t emitted = 0U;
    LineBuilder line{};

    for (uint64_t s = first_seq; s <= last_seq; s++) {
        LogRecord rec{};
        if (!copy_record_by_seq(s, rec)) {
            continue;
        }
        if (static_cast<uint8_t>(rec.level) < static_cast<uint8_t>(min_level)) {
            continue;
        }
        if (seen < skip_count) {
            seen++;
            continue;
        }
        format_record(rec, jsonl, line);
        write_fn(line.buf, line.pos, ctx);
        emitted++;
    }
    return emitted;
}

} // namespace

void set_level(Level min_level) noexcept {
    g_min_log_level = min_level;
}

Level get_level() noexcept {
    return g_min_log_level;
}

void set_capture_level(Level min_level) noexcept {
    g_min_capture_level = min_level;
}

Level get_capture_level() noexcept {
    return g_min_capture_level;
}

void set_console_muted(bool muted) noexcept {
    g_console_muted = muted;
}

bool is_console_muted() noexcept {
    return g_console_muted;
}

size_t ring_count() noexcept {
    const Kernel::Sync::IrqSpinLockGuard guard(g_log_lock);
    return g_ring_count;
}

uint64_t ring_total_recorded() noexcept {
    const Kernel::Sync::IrqSpinLockGuard guard(g_log_lock);
    return g_next_seq - 1ULL;
}

void clear_ring() noexcept {
    const Kernel::Sync::IrqSpinLockGuard guard(g_log_lock);
    g_ring_count = 0U;
    g_ring_head = 0U;
}

size_t dump_jsonl(DumpWriteFn write_fn, void* ctx, Level min_level, size_t tail_count) noexcept {
    return dump_impl(write_fn, ctx, min_level, tail_count, true);
}

size_t dump_text(DumpWriteFn write_fn, void* ctx, Level min_level, size_t tail_count) noexcept {
    return dump_impl(write_fn, ctx, min_level, tail_count, false);
}

SinkWriter::SinkWriter(Level level, const char* tag) noexcept
    : m_level(level), m_tag(tag),
      m_console_enabled((static_cast<uint8_t>(level) >= static_cast<uint8_t>(g_min_log_level)) &&
                        (level != Level::Off)),
      m_capture_enabled(
          (static_cast<uint8_t>(level) >= static_cast<uint8_t>(g_min_capture_level)) &&
          (level != Level::Off)),
      m_active(m_console_enabled || m_capture_enabled) {
    if (!m_active) {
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
    m_msg_start = m_pos;
}

SinkWriter::~SinkWriter() noexcept {
    if (!m_active || m_pos == 0U) {
        return;
    }
    if (m_capture_enabled) {
        const size_t msg_len = (m_pos >= m_msg_start) ? (m_pos - m_msg_start) : 0U;
        record_entry(m_level, m_tag, &m_buf[m_msg_start], msg_len);
    }
    if (m_console_enabled) {
        append_raw("\r\n");
        HAL::get_console().write(m_buf, m_pos);
    }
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
    if (!m_active || fmt == nullptr) {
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