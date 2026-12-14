// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/KernelHandle.hpp"
#include "core/log.hpp"
#include "fs/Vfs.hpp"
#include "fs/devfs/devfs.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "hal/mmu.hpp"
#include "hal/platform.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"

#include <cstddef>
#include <cstdint>
#include <snitch/snitch.hpp>
#include <string>

namespace {

void append_to_string(const char* data, size_t len, void* ctx) noexcept {
    auto* out = static_cast<std::string*>(ctx);
    if (out != nullptr && data != nullptr && len > 0U) {
        out->append(data, len);
    }
}

void init_kmsg_test_env() noexcept {
    HostTest::reset_host_hal();
    HAL::get_mmu().activate();

    Kernel::Boot::MemoryMap mem_map{};
    mem_map.regions[0] = Kernel::Boot::MemoryRegion{
        .base_paddr = HostTest::SIM_RAM_BASE,
        .size = HostTest::SIM_RAM_SIZE,
    };
    mem_map.count = 1U;
    mem_map.min_paddr = HostTest::SIM_RAM_BASE;
    mem_map.max_paddr = HostTest::SIM_RAM_BASE + HostTest::SIM_RAM_SIZE;
    mem_map.total_usable_bytes = HostTest::SIM_RAM_SIZE;

    Kernel::MM::pfa_init(mem_map, HostTest::SIM_RAM_BASE,
                         HostTest::SIM_RAM_BASE + HostTest::SIM_PAGE_SIZE, 0U, 0U, 0U, 0U, nullptr);
    Kernel::MM::heap_init();

    Kernel::FS::vfs_reset();
    Kernel::FS::rootfs_reset();
    Kernel::FS::devfs_reset();
    REQUIRE(Kernel::FS::rootfs_mount_cpio(nullptr, 0U) == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::devfs_init_and_mount() == Kernel::FS::kOk);
}

} // namespace

TEST_CASE("Kernel::Log captures full forensic ring buffer even when console is quiet", "[log]") {
    HostTest::reset_host_hal();
    Kernel::Log::clear_ring();
    REQUIRE(Kernel::Log::ring_count() == 0U);

    {
        Kernel::Log::ScopedLevel quiet(Kernel::Log::Level::Warn);
        Kernel::Log::trace("sched", "tick {}", 42);
        Kernel::Log::debug("proc", "quote \"hello\"\\world\nline2\t");
        Kernel::Log::info("test", "[PASS] sample check");
        Kernel::Log::warn("test", "warning check");
    }

    CHECK(Kernel::Log::ring_count() == 4U);

    std::string jsonl;
    const size_t emitted =
        Kernel::Log::dump_jsonl(append_to_string, &jsonl, Kernel::Log::Level::Trace, 0U);
    CHECK(emitted == 4U);
    CHECK(jsonl.find("\"level\":\"TRACE\",\"tag\":\"sched\",\"msg\":\"tick 42\"") !=
          std::string::npos);
    CHECK(jsonl.find("\"level\":\"DEBUG\",\"tag\":\"proc\",\"msg\":\"quote "
                     "\\\"hello\\\"\\\\world\\nline2\\t\"") != std::string::npos);
    CHECK(jsonl.find("\"level\":\"WARN\",\"tag\":\"test\",\"msg\":\"warning check\"") !=
          std::string::npos);

    std::string tail_warn;
    const size_t warn_count =
        Kernel::Log::dump_text(append_to_string, &tail_warn, Kernel::Log::Level::Warn, 1U);
    CHECK(warn_count == 1U);
    CHECK(tail_warn.find("[WARN][test] warning check") != std::string::npos);
}

TEST_CASE("devfs /dev/kmsg streams JSONL forensic logs and hits EOF", "[log][devfs]") {
    init_kmsg_test_env();

    Kernel::Log::clear_ring();
    Kernel::Log::info("kmsg", "forensic event {}", 7);

    Kernel::FS::File* file = nullptr;
    REQUIRE(Kernel::FS::vfs_open("/dev/kmsg", 0U, 0U, &file) == Kernel::FS::kOk);
    REQUIRE(file != nullptr);

    std::string collected;
    char buf[64]{};
    while (true) {
        const int64_t n = Kernel::FS::vfs_read(file, buf, sizeof(buf));
        REQUIRE(n >= 0);
        if (n == 0) {
            break;
        }
        collected.append(buf, static_cast<size_t>(n));
    }
    CHECK(Kernel::FS::vfs_close(file) == Kernel::FS::kOk);

    CHECK(collected.find("\"tag\":\"kmsg\",\"msg\":\"forensic event 7\"") != std::string::npos);
}

namespace {

class DefaultKernelHandle final : public Kernel::Core::KernelHandle {
  public:
    void retain() noexcept override {}
    void release() noexcept override {}
    [[nodiscard]] Kernel::Core::HandleKind handle_kind() const noexcept override {
        return Kernel::Core::HandleKind::Generic;
    }
};

} // namespace

TEST_CASE("KernelHandle default virtual methods return expected defaults and errnos",
          "[core][handle]") {
    DefaultKernelHandle handle;
    Kernel::Core::KernelHandle& base = handle;

    CHECK(base.handle_kind() == Kernel::Core::HandleKind::Generic);
    CHECK(base.is_active());
    CHECK(base.open_flags() == Kernel::Core::kHandleReadWrite);
    base.set_status_flags(Kernel::Core::kHandleNonBlock);
    CHECK_FALSE(base.is_tty());

    uint8_t buf[8]{};
    CHECK(base.read(buf, sizeof(buf)) == -22);
    CHECK(base.write(buf, sizeof(buf)) == -22);
    CHECK(base.pread(buf, sizeof(buf), 0ULL) == -29);
    CHECK(base.pwrite(buf, sizeof(buf), 0ULL) == -29);
    CHECK(base.seek_raw(0, 0) == -29);
    CHECK(base.ioctl(0ULL, 0ULL) == -25);
    CHECK(base.poll(0) == 0);
    CHECK(base.fsync(0) == -22);

    Kernel::MM::AddressSpace dummy_as;
    CHECK(base.mmap(dummy_as, 0x10000ULL, 4096U, HAL::PageFlags::None, 0ULL) == -19);
    CHECK(base.backing_memory_object() == nullptr);
    CHECK_FALSE(base.is_read_only_backing());
    CHECK_FALSE(base.requires_direct_mmap());
}

TEST_CASE("Kernel::Log formatting, filtering, JSON escaping, and ring helpers", "[log][edge]") {
    HostTest::reset_host_hal();
    Kernel::Log::clear_ring();

    // Empty ring and invalid dump arguments
    std::string out;
    CHECK(Kernel::Log::dump_jsonl(nullptr, &out, Kernel::Log::Level::Trace, 0U) == 0U);
    CHECK(Kernel::Log::dump_jsonl(append_to_string, &out, Kernel::Log::Level::Off, 0U) == 0U);
    CHECK(Kernel::Log::dump_jsonl(append_to_string, &out, Kernel::Log::Level::Trace, 0U) == 0U);

    // Capture level & console muting accessors
    const Kernel::Log::Level saved_cap = Kernel::Log::get_capture_level();
    const bool saved_muted = Kernel::Log::is_console_muted();
    Kernel::Log::set_capture_level(Kernel::Log::Level::Warn);
    CHECK(Kernel::Log::get_capture_level() == Kernel::Log::Level::Warn);
    Kernel::Log::set_console_muted(true);
    CHECK(Kernel::Log::is_console_muted());

    {
        Kernel::Log::ScopedLevel quiet(Kernel::Log::Level::Off);
        // Below capture level and console off -> inactive SinkWriter
        Kernel::Log::info("drop", "should not record {}", 1);
        CHECK(Kernel::Log::ring_count() == 0U);
    }

    Kernel::Log::set_capture_level(Kernel::Log::Level::Trace);
    Kernel::Log::set_console_muted(saved_muted);

    // Formatting primitives: nullptr cstr, bools, 0, negative INT64_MIN, ptrs, trailing {} / {:x}
    const char* null_str = nullptr;
    const void* null_ptr = nullptr;
    const int dummy_obj = 7;
    Kernel::Log::log(Kernel::Log::Level::Error, nullptr,
                     "s={} b={} b2={} u={} i={} p={} p2={} {} {:x}", null_str, true, false, 0ULL,
                     INT64_MIN, null_ptr, static_cast<const void*>(&dummy_obj));

    // JSON control-character escapes (\b, \f, \r, \x01)
    Kernel::Log::log(Kernel::Log::Level::Info, "esc", "ctrl:\b\f\r\x01 end");

    // Inactive SinkWriter emit_formatted early return
    {
        Kernel::Log::ScopedLevel off(Kernel::Log::Level::Off);
        Kernel::Log::set_capture_level(Kernel::Log::Level::Off);
        Kernel::Log::SinkWriter inactive(Kernel::Log::Level::Info, "off");
        inactive.emit_formatted("ignored");
    }
    Kernel::Log::set_capture_level(saved_cap);

    CHECK(Kernel::Log::ring_total_recorded() >= 2U);

    // Tail truncation (skip_count > 0) and JSONL escaping
    std::string jsonl;
    CHECK(Kernel::Log::dump_jsonl(append_to_string, &jsonl, Kernel::Log::Level::Trace, 1U) == 1U);
    CHECK(jsonl.find("\"level\":\"INFO\"") != std::string::npos);
    CHECK(jsonl.find("\\b\\f\\r\\u0001") != std::string::npos);

    std::string all_text;
    CHECK(Kernel::Log::dump_text(append_to_string, &all_text, Kernel::Log::Level::Trace, 0U) == 2U);
    CHECK(all_text.find("s=(null) b=true b2=false u=0 i=-9223372036854775808 p=0x0") !=
          std::string::npos);
    CHECK(all_text.find("{} {:x}") != std::string::npos);
}
