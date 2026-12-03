// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/log.hpp"
#include "fs/Vfs.hpp"
#include "fs/devfs/devfs.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "hal/mmu.hpp"
#include "hal/platform.hpp"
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
