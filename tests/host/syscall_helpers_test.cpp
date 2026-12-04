// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/Vfs.hpp"
#include "fs/devfs/devfs.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "fs/tmpfs/tmpfs.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/Process.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/fs.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>

namespace {

using namespace Kernel::FS;
using namespace Kernel::Syscalls;
using namespace Kernel::UAPI;

constexpr uintptr_t kUserPageBase = 0x00400000ULL;

void init_helpers_env() noexcept {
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

    vfs_reset();
    rootfs_reset();
    devfs_reset();
    tmpfs_reset();
    REQUIRE(rootfs_mount_cpio(nullptr, 0U) == kOk);
    REQUIRE(devfs_init_and_mount() == kOk);
    REQUIRE(tmpfs_init_and_mount() == kOk);
}

struct ScopedHelperProcess final {
    Kernel::Process::Process* proc{nullptr};
    Kernel::Process::Process* prev{nullptr};
    uintptr_t page_paddr{0U};

    ScopedHelperProcess() noexcept
        : proc(Kernel::Process::Process::create(0U)), prev(Kernel::Process::Process::current()) {
        REQUIRE(proc != nullptr);
        auto as_res = Kernel::MM::AddressSpace::create();
        REQUIRE(as_res.is_ok());
        proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
        page_paddr = Kernel::MM::alloc_frame();
        REQUIRE(page_paddr != 0U);
        REQUIRE(proc->address_space().map_user_page(kUserPageBase, page_paddr,
                                                    HAL::PageFlags::User | HAL::PageFlags::Read |
                                                        HAL::PageFlags::Write));
        Kernel::Process::Process::set_current(proc);
    }

    ~ScopedHelperProcess() noexcept {
        Kernel::Process::Process::set_current(prev);
        if (proc != nullptr) {
            proc->address_space().unmap_user_page(kUserPageBase);
            proc->address_space().destroy();
            Kernel::Process::Process::destroy(*proc);
        }
        if (page_paddr != 0U) {
            Kernel::MM::free_frame(page_paddr);
        }
    }

    ScopedHelperProcess(const ScopedHelperProcess&) = delete;
    ScopedHelperProcess& operator=(const ScopedHelperProcess&) = delete;
    ScopedHelperProcess(ScopedHelperProcess&&) = delete;
    ScopedHelperProcess& operator=(ScopedHelperProcess&&) = delete;
};

} // namespace

TEST_CASE("SyscallHelpers string, path normalization, and monotonic time utilities",
          "[syscalls][helpers]") {
    init_helpers_env();

    CHECK(cstr_len("hello") == 5U);
    CHECK(cstr_eq("abc", "abc"));
    CHECK_FALSE(cstr_eq("abc", "abd"));

    char buf[8]{};
    cstr_copy(nullptr, "ignored", 4U);
    cstr_copy(buf, nullptr, sizeof(buf));
    CHECK(buf[0] == '\0');
    cstr_copy(buf, "truncated_text", sizeof(buf));
    CHECK(cstr_eq(buf, "truncat"));

    char path[64]{};
    CHECK_FALSE(normalize_vfs_path("/", nullptr, path, sizeof(path)));
    CHECK_FALSE(normalize_vfs_path("/", "/a", nullptr, 4U));
    CHECK_FALSE(normalize_vfs_path("/", "/a", path, 1U));
    CHECK(normalize_vfs_path("/tmp/sub", "file.txt", path, sizeof(path)));
    CHECK(cstr_eq(path, "/tmp/sub/file.txt"));
    CHECK(normalize_vfs_path("/tmp/sub", ".././other/../../etc", path, sizeof(path)));
    CHECK(cstr_eq(path, "/etc"));
    CHECK(normalize_vfs_path("/tmp", "/", path, sizeof(path)));
    CHECK(cstr_eq(path, "/"));

    CHECK(monotonic_now_ns() == monotonic_now().nanoseconds());
}

TEST_CASE("SyscallHelpers user range validation, cstring copy, and string array staging",
          "[syscalls][helpers]") {
    init_helpers_env();
    ScopedHelperProcess ctx;
    const uintptr_t root = ctx.proc->address_space().root_paddr();

    // Range validation edge cases
    CHECK(validate_user_read_range(root, kUserPageBase, 0U));
    CHECK_FALSE(validate_user_read_range(root, Kernel::MM::user_addr_space_limit(), 1U));
    CHECK_FALSE(validate_user_read_range(0U, kUserPageBase, 16U));
    CHECK_FALSE(validate_user_read_range(root, Kernel::MM::user_addr_space_limit() - 4U, 8U));
    CHECK(validate_user_read_range(root, kUserPageBase, 64U));
    CHECK(validate_user_write_range(root, kUserPageBase, 64U));
    CHECK_FALSE(validate_user_read_range(root, kUserPageBase + 4096U, 8U));

    // Demand-zero and CoW page validation
    const uintptr_t dz_va = kUserPageBase + 0x2000U;
    REQUIRE(ctx.proc->address_space().map_demand_zero(dz_va,
                                                      HAL::PageFlags::User | HAL::PageFlags::Read));
    CHECK(validate_user_read_range(root, dz_va, 16U));
    CHECK_FALSE(validate_user_write_range(root, dz_va, 16U));
    ctx.proc->address_space().unmap_user_page(dz_va);

    const uintptr_t cow_va = kUserPageBase + 0x4000U;
    const uintptr_t cow_pa = Kernel::MM::alloc_frame();
    REQUIRE(cow_pa != 0U);
    REQUIRE(HAL::AddressSpaceBackend::map_cow_user_page(
        root, cow_va, cow_pa, HAL::PageFlags::User | HAL::PageFlags::Read));
    CHECK(validate_user_write_range(root, cow_va, 16U));
    ctx.proc->address_space().unmap_user_page(cow_va);
    Kernel::MM::free_frame(cow_pa);

    // copy_user_cstring
    char dst[16]{};
    size_t len = 0U;
    CHECK(copy_user_cstring(root, 0U, dst, sizeof(dst), len) == ERR_EFAULT);
    CHECK(copy_user_cstring(root, kUserPageBase + 4096U, dst, sizeof(dst), len) == ERR_EFAULT);

    const char msg[] = "milo-helper";
    REQUIRE(Kernel::MM::copy_to_user(root, kUserPageBase, msg, sizeof(msg)) == 0);
    CHECK(copy_user_cstring(root, kUserPageBase, dst, 4U, len) == ERR_E2BIG);
    CHECK(copy_user_cstring(root, kUserPageBase, dst, sizeof(dst), len) == 0);
    CHECK(len == sizeof(msg) - 1U);
    CHECK(cstr_eq(dst, "milo-helper"));

    // stage_user_string_array
    const char* ptrs[4]{};
    char pool[64]{};
    size_t pool_off = 0U;
    int count = -1;
    CHECK(stage_user_string_array(root, 0U, ptrs, 3U, pool, sizeof(pool), pool_off, count) == 0);
    CHECK(count == 0);

    const uintptr_t str1_va = kUserPageBase + 0x100U;
    const uintptr_t str2_va = kUserPageBase + 0x120U;
    REQUIRE(Kernel::MM::copy_to_user(root, str1_va, "arg0", 5U) == 0);
    REQUIRE(Kernel::MM::copy_to_user(root, str2_va, "arg1", 5U) == 0);

    const uint64_t arr[3] = {str1_va, str2_va, 0ULL};
    const uintptr_t arr_va = kUserPageBase + 0x200U;
    REQUIRE(Kernel::MM::copy_to_user(root, arr_va, arr, sizeof(arr)) == 0);

    pool_off = 0U;
    CHECK(stage_user_string_array(root, arr_va, ptrs, 3U, pool, sizeof(pool), pool_off, count) ==
          0);
    CHECK(count == 2);
    CHECK(cstr_eq(ptrs[0], "arg0"));
    CHECK(cstr_eq(ptrs[1], "arg1"));

    pool_off = 0U;
    CHECK(stage_user_string_array(root, arr_va, ptrs, 1U, pool, sizeof(pool), pool_off, count) ==
          ERR_E2BIG);
    CHECK(stage_user_string_array(root, kUserPageBase + 4096U, ptrs, 3U, pool, sizeof(pool),
                                  pool_off, count) == ERR_EFAULT);
}

TEST_CASE("SyscallHelpers dirfd resolution and dentry path construction", "[syscalls][helpers]") {
    init_helpers_env();
    ScopedHelperProcess ctx;

    Dentry* base = nullptr;
    REQUIRE(resolve_dirfd_dentry(*ctx.proc, AT_FDCWD, base) == 0);
    REQUIRE(base != nullptr);
    char out_path[64]{};
    build_dentry_path(base, out_path, sizeof(out_path));
    CHECK(cstr_eq(out_path, "/"));
    base->release();

    CHECK(resolve_dirfd_dentry(*ctx.proc, 99, base) == ERR_EBADF);

    // Regular file FD -> ERR_ENOTDIR
    REQUIRE(Kernel::MM::copy_to_user(ctx.proc->address_space().root_paddr(), kUserPageBase,
                                     "/tmp/notadir", 13U) == 0);
    const int64_t file_fd = sys_openat(AT_FDCWD, kUserPageBase, O_CREAT | O_RDWR, 0644U);
    REQUIRE(file_fd >= 0);
    CHECK(resolve_dirfd_dentry(*ctx.proc, static_cast<int32_t>(file_fd), base) == ERR_ENOTDIR);
    CHECK(sys_close(static_cast<uint64_t>(file_fd)) == 0);

    // Directory FD -> succeeds and build_dentry_path returns "/tmp/sub"
    REQUIRE(vfs_mkdir("/tmp/sub", 0755U) == kOk);
    REQUIRE(Kernel::MM::copy_to_user(ctx.proc->address_space().root_paddr(), kUserPageBase,
                                     "/tmp/sub", 9U) == 0);
    const int64_t dir_fd = sys_openat(AT_FDCWD, kUserPageBase, O_RDONLY | O_DIRECTORY, 0U);
    REQUIRE(dir_fd >= 0);
    REQUIRE(resolve_dirfd_dentry(*ctx.proc, static_cast<int32_t>(dir_fd), base) == 0);
    REQUIRE(base != nullptr);
    // build_dentry_path walks the mount's dentry parent chain ("/sub" inside tmpfs)
    build_dentry_path(base, out_path, sizeof(out_path));
    CHECK(cstr_eq(out_path, "/sub"));
    base->release();
    CHECK(sys_close(static_cast<uint64_t>(dir_fd)) == 0);
}
