// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "syscalls/SyscallRouter.hpp"
#include "uapi/errno.hpp"

#include <array>
#include <cstdint>
#include <snitch/snitch.hpp>

namespace {

struct OutOfScopeSyscall {
    uint64_t nr;
    const char* name;
};

constexpr std::array<OutOfScopeSyscall, 8> kOutOfScopeSyscalls = {{
    {97U, "unshare"},
    {104U, "kexec_load"},
    {241U, "perf_event_open"},
    {268U, "setns"},
    {280U, "bpf"},
    {425U, "io_uring_setup"},
    {426U, "io_uring_enter"},
    {427U, "io_uring_register"},
}};

} // namespace

TEST_CASE("Out-of-scope Linux syscalls are not routed and fall through to -ENOSYS without leaks",
          "[syscalls][enosys][boundary]") {
    HostTest::reset_host_hal();

    const size_t free_pages_before = Kernel::MM::pfa_free_pages_count();
    const size_t heap_active_before = Kernel::MM::heap_get_stats().active_bytes;

    for (const auto& entry : kOutOfScopeSyscalls) {
        CAPTURE(entry.name, entry.nr);
        const uint64_t args[6] = {
            0xCAFE0000ULL, 0xCAFE0001ULL, 0xCAFE0002ULL,
            0xCAFE0003ULL, 0xCAFE0004ULL, 0xCAFE0005ULL,
        };
        int64_t ret_val = Kernel::UAPI::ERR_ENOSYS;
        const bool handled =
            Kernel::Syscalls::SyscallRouter::dispatch_extended(entry.nr, args, ret_val);

        REQUIRE_FALSE(handled);
        REQUIRE(ret_val == Kernel::UAPI::ERR_ENOSYS);
    }

    REQUIRE(Kernel::MM::pfa_free_pages_count() == free_pages_before);
    REQUIRE(Kernel::MM::heap_get_stats().active_bytes == heap_active_before);
}
