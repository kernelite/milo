// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_common.cpp
// ==========================================================================

#include "shell/tests/test_common.hpp"

#include "core/log.hpp"
#include "fs/File.hpp"
#include "fs/Inode.hpp"
#include "hal/console.hpp"

#include <cstring>

namespace Kernel::Shell::Tests {

namespace {

TestSession* g_active_session = nullptr;
char g_failures[TestSession::MAX_RECORDED_FAILURES][TestSession::MAX_FAILURE_NAME_LEN]{};

void write_console(const char* str) noexcept {
    if (str == nullptr) {
        return;
    }
    size_t len = 0U;
    while (str[len] != '\0') {
        len++;
    }
    if (len > 0U) {
        HAL::get_console().write(str, len);
    }
}

void write_u64(size_t val) noexcept {
    if (val == 0U) {
        HAL::get_console().write("0", 1U);
        return;
    }
    char tmp[24]{};
    size_t idx = 0U;
    size_t cur = val;
    while (cur > 0U && idx < sizeof(tmp)) {
        tmp[idx++] = static_cast<char>('0' + (cur % 10U));
        cur /= 10U;
    }
    while (idx > 0U) {
        HAL::get_console().write(&tmp[--idx], 1U);
    }
}

void copy_failure_name(char* dst, size_t cap, const char* src) noexcept {
    if (dst == nullptr || cap == 0U) {
        return;
    }
    if (src == nullptr) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0U;
    while (src[i] != '\0' && i + 1U < cap) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

} // namespace

TestSession::TestSession(bool verbose, const char* label) noexcept
    : m_label(label), m_verbose(verbose), m_prev_console_level(Kernel::Log::get_level()),
      m_prev_session(g_active_session) {
    g_active_session = this;
    if (!m_verbose) {
        Kernel::Log::set_level(Kernel::Log::Level::Off);
        Kernel::Log::set_console_muted(true);
        if (m_label != nullptr && m_label[0] != '\0') {
            write_console(m_label);
            write_console(": ");
        }
    }
}

TestSession::~TestSession() noexcept {
    finish();
}

void TestSession::record(bool passed, const char* test_name) noexcept {
    if (passed) {
        m_passed++;
    } else {
        m_failed++;
        if (m_recorded_failures < MAX_RECORDED_FAILURES) {
            copy_failure_name(g_failures[m_recorded_failures++], MAX_FAILURE_NAME_LEN, test_name);
        }
    }

    if (m_verbose) {
        if (passed) {
            Kernel::Log::info(kTestTag, "[PASS] {}", test_name);
        } else {
            Kernel::Log::error(kTestTag, "[FAIL] {}", test_name);
        }
        return;
    }

    // Compact mode: dot for pass, 'F' for fail, wrapping every DOTS_PER_LINE.
    HAL::get_console().write(passed ? "." : "F", 1U);
    m_dot_col++;
    if (m_dot_col >= DOTS_PER_LINE) {
        write_console("\r\n");
        m_dot_col = 0U;
    }

    // Record into forensic ring buffer without emitting to console (console level is Warn).
    Kernel::Log::info(kTestTag, "{} {}", passed ? "[PASS]" : "[FAIL]",
                      (test_name != nullptr) ? test_name : "(unnamed)");
}

void TestSession::finish() noexcept {
    if (m_finished) {
        return;
    }
    m_finished = true;

    if (!m_verbose) {
        Kernel::Log::set_console_muted(false);
        Kernel::Log::set_level(m_prev_console_level);
        if (m_dot_col > 0U) {
            write_console("\r\n");
            m_dot_col = 0U;
        }
    }

    write_console("test summary");
    if (m_label != nullptr && m_label[0] != '\0') {
        write_console(" (");
        write_console(m_label);
        write_console(")");
    }
    write_console(": passed=");
    write_u64(m_passed);
    write_console(" failed=");
    write_u64(m_failed);
    write_console("\r\n");

    if (!m_verbose && m_failed > 0U) {
        for (size_t i = 0U; i < m_recorded_failures; i++) {
            write_console("  [FAIL] ");
            write_console(g_failures[i]);
            write_console("\r\n");
        }
        if (m_failed > m_recorded_failures) {
            write_console("  ... and ");
            write_u64(m_failed - m_recorded_failures);
            write_console(" more failure(s)\r\n");
        }
        write_console("Run 'logs --tail 50' or 'test <suite> -v' for full diagnostics.\r\n");
    }

    g_active_session = m_prev_session;
}

int64_t cached_file_read(Kernel::FS::File* file, void* buf, size_t count,
                         uint64_t* offset) noexcept {
    if (file == nullptr || file->get_inode() == nullptr || offset == nullptr || buf == nullptr) {
        return Kernel::FS::kEinval;
    }
    auto* const backing = static_cast<CachedFileBacking*>(file->get_inode()->get_fs_private());
    if (backing == nullptr) {
        return Kernel::FS::kEio;
    }
    const uint64_t fsize = file->get_inode()->get_size();
    if (*offset >= fsize) {
        return 0;
    }
    const size_t avail = static_cast<size_t>(fsize - *offset);
    const size_t to_copy = (count < avail) ? count : avail;
    std::memcpy(buf, backing->bytes + static_cast<size_t>(*offset), to_copy);
    *offset += to_copy;
    return static_cast<int64_t>(to_copy);
}

bool str_equal(const char* str1, const char* str2) noexcept {
    if (str1 == nullptr || str2 == nullptr) {
        return str1 == str2;
    }
    while (*str1 != '\0' && (*str1 == *str2)) {
        str1++;
        str2++;
    }
    return *str1 == *str2;
}

void assert_test(bool condition, const char* test_name) noexcept {
    if (g_active_session != nullptr) {
        g_active_session->record(condition, test_name);
        return;
    }
    if (condition) {
        Kernel::Log::info(kTestTag, "[PASS] {}", test_name);
    } else {
        Kernel::Log::error(kTestTag, "[FAIL] {}", test_name);
    }
}

} // namespace Kernel::Shell::Tests