// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_common.hpp
// ==========================================================================

#pragma once

#include "core/log.hpp"
#include "fs/VfsTypes.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Shell::Tests {

inline constexpr const char* kTestTag = "test";

struct CachedFileBacking {
    uint8_t bytes[8192]{};
};

class TestSession final {
  public:
    static constexpr size_t MAX_RECORDED_FAILURES = 64U;
    static constexpr size_t MAX_FAILURE_NAME_LEN = 96U;
    static constexpr size_t DOTS_PER_LINE = 64U;

    explicit TestSession(bool verbose = false, const char* label = nullptr) noexcept;
    ~TestSession() noexcept;

    TestSession(const TestSession&) = delete;
    TestSession& operator=(const TestSession&) = delete;
    TestSession(TestSession&&) = delete;
    TestSession& operator=(TestSession&&) = delete;

    void record(bool passed, const char* test_name) noexcept;
    void finish() noexcept;

    [[nodiscard]] bool is_verbose() const noexcept { return m_verbose; }
    [[nodiscard]] size_t passed_count() const noexcept { return m_passed; }
    [[nodiscard]] size_t failed_count() const noexcept { return m_failed; }

  private:
    const char* m_label{nullptr};
    bool m_verbose{false};
    bool m_finished{false};
    Kernel::Log::Level m_prev_console_level{Kernel::Log::Level::Trace};
    TestSession* m_prev_session{nullptr};
    size_t m_passed{0U};
    size_t m_failed{0U};
    size_t m_dot_col{0U};
    size_t m_recorded_failures{0U};
};

int64_t cached_file_read(Kernel::FS::File* file, void* buf, size_t count,
                         uint64_t* offset) noexcept;

bool str_equal(const char* str1, const char* str2) noexcept;
void assert_test(bool condition, const char* test_name) noexcept;

} // namespace Kernel::Shell::Tests