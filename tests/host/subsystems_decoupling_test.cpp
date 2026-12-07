// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/subsystems.hpp"
#include "fs/Vfs.hpp"
#include "hal/mmu.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/Process.hpp"
#include "syscalls/SyscallInternal.hpp"

#include <cstddef>
#include <cstdint>
#include <snitch/snitch.hpp>

namespace {

using Kernel::Core::BootContext;
using Kernel::Core::BootHookRegistrar;
using Kernel::Core::BootStage;
using Kernel::Core::SubsystemRegistry;

size_t g_hook_log_count = 0U;
int g_hook_log[8]{};
uintptr_t g_last_dtb_paddr = 0U;
uintptr_t g_last_initrd_start = 0U;

void record_hook_1(const BootContext& ctx) noexcept {
    if (g_hook_log_count < 8U) {
        g_hook_log[g_hook_log_count++] = 1;
    }
    g_last_dtb_paddr = ctx.dtb_paddr;
    g_last_initrd_start = (ctx.initrd != nullptr) ? ctx.initrd->start_paddr : 0U;
}

void record_hook_2(const BootContext& /*ctx*/) noexcept {
    if (g_hook_log_count < 8U) {
        g_hook_log[g_hook_log_count++] = 2;
    }
}

void record_hook_3(const BootContext& /*ctx*/) noexcept {
    if (g_hook_log_count < 8U) {
        g_hook_log[g_hook_log_count++] = 3;
    }
}

template <size_t N> void unique_noop_hook(const BootContext& /*ctx*/) noexcept {}

constexpr Kernel::Core::BootHookFn kUniqueHooks[Kernel::Core::kMaxBootHooks + 1U] = {
    unique_noop_hook<0U>,  unique_noop_hook<1U>,  unique_noop_hook<2U>,  unique_noop_hook<3U>,
    unique_noop_hook<4U>,  unique_noop_hook<5U>,  unique_noop_hook<6U>,  unique_noop_hook<7U>,
    unique_noop_hook<8U>,  unique_noop_hook<9U>,  unique_noop_hook<10U>, unique_noop_hook<11U>,
    unique_noop_hook<12U>, unique_noop_hook<13U>, unique_noop_hook<14U>, unique_noop_hook<15U>,
    unique_noop_hook<16U>,
};

bool failing_stdio_init(Kernel::Process::FdTable& /*fds*/) noexcept {
    return false;
}

uintptr_t g_custom_resolver_frame = 0U;
size_t g_custom_resolver_calls = 0U;

int32_t custom_file_page_resolver(Kernel::FS::Inode* /*inode*/, uint64_t /*page_off*/,
                                  size_t /*page_size*/, uintptr_t& out_paddr) noexcept {
    ++g_custom_resolver_calls;
    if (g_custom_resolver_frame == 0U) {
        return Kernel::FS::kEio;
    }
    Kernel::MM::page_get(g_custom_resolver_frame);
    out_paddr = g_custom_resolver_frame;
    return Kernel::FS::kOk;
}

class ScopedStdioInitializer final {
  public:
    explicit ScopedStdioInitializer(Kernel::Process::StdioInitFn fn) noexcept
        : m_prev(Kernel::Process::default_stdio_initializer()) {
        Kernel::Process::set_default_stdio_initializer(fn);
    }

    ~ScopedStdioInitializer() noexcept { Kernel::Process::set_default_stdio_initializer(m_prev); }

    ScopedStdioInitializer(const ScopedStdioInitializer&) = delete;
    ScopedStdioInitializer& operator=(const ScopedStdioInitializer&) = delete;
    ScopedStdioInitializer(ScopedStdioInitializer&&) = delete;
    ScopedStdioInitializer& operator=(ScopedStdioInitializer&&) = delete;

  private:
    Kernel::Process::StdioInitFn m_prev{nullptr};
};

class ScopedFilePageResolver final {
  public:
    explicit ScopedFilePageResolver(Kernel::MM::AddressSpace::FilePageResolverFn fn) noexcept
        : m_prev(Kernel::MM::AddressSpace::default_file_page_resolver()) {
        Kernel::MM::AddressSpace::set_default_file_page_resolver(fn);
    }

    ~ScopedFilePageResolver() noexcept {
        Kernel::MM::AddressSpace::set_default_file_page_resolver(m_prev);
    }

    ScopedFilePageResolver(const ScopedFilePageResolver&) = delete;
    ScopedFilePageResolver& operator=(const ScopedFilePageResolver&) = delete;
    ScopedFilePageResolver(ScopedFilePageResolver&&) = delete;
    ScopedFilePageResolver& operator=(ScopedFilePageResolver&&) = delete;

  private:
    Kernel::MM::AddressSpace::FilePageResolverFn m_prev{nullptr};
};

class ScopedSocketSyscallHandler final {
  public:
    explicit ScopedSocketSyscallHandler(Kernel::Syscalls::SyscallDomainHandler fn) noexcept
        : m_prev(Kernel::Syscalls::socket_syscall_handler()) {
        Kernel::Syscalls::register_socket_syscall_handler(fn);
    }

    ~ScopedSocketSyscallHandler() noexcept {
        Kernel::Syscalls::register_socket_syscall_handler(m_prev);
    }

    ScopedSocketSyscallHandler(const ScopedSocketSyscallHandler&) = delete;
    ScopedSocketSyscallHandler& operator=(const ScopedSocketSyscallHandler&) = delete;
    ScopedSocketSyscallHandler(ScopedSocketSyscallHandler&&) = delete;
    ScopedSocketSyscallHandler& operator=(ScopedSocketSyscallHandler&&) = delete;

  private:
    Kernel::Syscalls::SyscallDomainHandler m_prev{nullptr};
};

void init_mm_test_env() noexcept {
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
}

} // namespace

TEST_CASE("SubsystemRegistry orders boot hooks by stage, prevents duplicates, and bounds capacity",
          "[core][subsystems]") {
    SubsystemRegistry::reset();
    g_hook_log_count = 0U;
    g_last_dtb_paddr = 0U;
    g_last_initrd_start = 0U;

    REQUIRE(SubsystemRegistry::hook_count() == 0U);
    REQUIRE(!SubsystemRegistry::has_hooks(BootStage::EarlyVfs));
    REQUIRE(!SubsystemRegistry::register_boot_hook(BootStage::EarlyVfs, "null", nullptr));

    REQUIRE(SubsystemRegistry::register_boot_hook(BootStage::EarlyVfs, "early-1", record_hook_1));
    // Re-registering the same (stage, fn) pair is idempotent and does not add a duplicate entry
    REQUIRE(
        SubsystemRegistry::register_boot_hook(BootStage::EarlyVfs, "early-1-dup", record_hook_1));
    CHECK(SubsystemRegistry::hook_count() == 1U);
    REQUIRE(SubsystemRegistry::register_boot_hook(BootStage::EarlyVfs, "early-2", record_hook_2));
    {
        const BootHookRegistrar registrar(BootStage::PlatformDevices, "plat-3", record_hook_3);
        (void)registrar;
    }

    CHECK(SubsystemRegistry::hook_count() == 3U);
    CHECK(SubsystemRegistry::has_hooks(BootStage::EarlyVfs));
    CHECK(SubsystemRegistry::has_hooks(BootStage::PlatformDevices));
    CHECK(!SubsystemRegistry::has_hooks(BootStage::InteractiveShell));

    Kernel::Boot::InitrdLocation initrd{};
    initrd.valid = true;
    initrd.start_paddr = 0x48000000ULL;
    initrd.end_paddr = 0x48010000ULL;
    const BootContext ctx{.dtb_paddr = 0x40000000ULL, .initrd = &initrd};

    SubsystemRegistry::run_stage(BootStage::EarlyVfs, ctx);
    REQUIRE(g_hook_log_count == 2U);
    CHECK(g_hook_log[0] == 1);
    CHECK(g_hook_log[1] == 2);
    CHECK(g_last_dtb_paddr == 0x40000000ULL);
    CHECK(g_last_initrd_start == 0x48000000ULL);

    SubsystemRegistry::run_stage(BootStage::PlatformDevices, ctx);
    REQUIRE(g_hook_log_count == 3U);
    CHECK(g_hook_log[2] == 3);

    // Verify capacity limit enforcement (kMaxBootHooks + 1st unique hook fails cleanly)
    SubsystemRegistry::reset();
    for (size_t i = 0U; i < Kernel::Core::kMaxBootHooks; ++i) {
        const auto stage = static_cast<BootStage>(i % 4U);
        CHECK(SubsystemRegistry::register_boot_hook(stage, "cap", kUniqueHooks[i]));
    }
    CHECK(SubsystemRegistry::hook_count() == Kernel::Core::kMaxBootHooks);
    CHECK(!SubsystemRegistry::register_boot_hook(BootStage::EarlyVfs, "overflow",
                                                 kUniqueHooks[Kernel::Core::kMaxBootHooks]));
    CHECK(SubsystemRegistry::hook_count() == Kernel::Core::kMaxBootHooks);
    SubsystemRegistry::reset();
    CHECK(SubsystemRegistry::hook_count() == 0U);
}

TEST_CASE("Process foreground PGID and stdio initializer work without devfs coupling",
          "[process][subsystems]") {
    init_mm_test_env();

    // Foreground PGID lives in Ring-0 Process state and ignores 0
    Kernel::Process::set_foreground_pgid(42U);
    CHECK(Kernel::Process::get_foreground_pgid() == 42U);
    Kernel::Process::set_foreground_pgid(0U);
    CHECK(Kernel::Process::get_foreground_pgid() == 42U);
    Kernel::Process::set_foreground_pgid(1U);

    // Creating a process with no stdio initializer succeeds with an empty FdTable
    {
        const ScopedStdioInitializer guard(nullptr);
        Kernel::Process::Process* const proc = Kernel::Process::Process::create(0U);
        REQUIRE(proc != nullptr);
        CHECK(proc->fds().get_file(0U) == nullptr);
        CHECK(proc->fds().get_file(1U) == nullptr);
        CHECK(proc->fds().get_file(2U) == nullptr);
        Kernel::Process::Process::destroy(*proc);
    }

    // Measure after initial slab cache warm-up so retained empty slabs are accounted for
    const size_t warmed_free = Kernel::MM::pfa_free_pages_count();

    // A failing stdio initializer aborts Process::create cleanly without leaking pages
    {
        const ScopedStdioInitializer guard(failing_stdio_init);
        Kernel::Process::Process* const proc = Kernel::Process::Process::create(0U);
        CHECK(proc == nullptr);
    }

    CHECK(Kernel::MM::pfa_free_pages_count() == warmed_free);
}

TEST_CASE("AddressSpace resolves file-backed faults through pluggable resolver without PageCache",
          "[mm][subsystems]") {
    init_mm_test_env();
    Kernel::FS::vfs_reset();

    // PageCache self-registered its resolver on startup
    CHECK(Kernel::MM::AddressSpace::default_file_page_resolver() != nullptr);

    Kernel::FS::Superblock* const sb = Kernel::FS::vfs_alloc_superblock();
    REQUIRE(sb != nullptr);
    Kernel::FS::Inode* const inode = Kernel::FS::vfs_alloc_inode(sb);
    REQUIRE(inode != nullptr);
    inode->set_mode(Kernel::FS::kModeReg | 0644U);
    inode->set_size(4096ULL);

    const ScopedStdioInitializer no_stdio(nullptr);
    Kernel::Process::Process* const proc = Kernel::Process::Process::create(0U);
    REQUIRE(proc != nullptr);
    auto as_res = Kernel::MM::AddressSpace::create();
    REQUIRE(as_res.is_ok());
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
    Kernel::Process::Process::set_current(proc);

    constexpr uintptr_t kMapVaddr = 0x20000000ULL;
    const HAL::PageFlags flags = HAL::PageFlags::User | HAL::PageFlags::Read;
    REQUIRE(proc->address_space().add_vma(kMapVaddr, kMapVaddr + 4096U, flags,
                                          Kernel::UAPI::PROT_READ, Kernel::UAPI::MAP_SHARED, inode,
                                          0ULL));

    // With no default file-page resolver and no Inode::get_page, fault fails cleanly
    {
        const ScopedFilePageResolver null_guard(nullptr);
        uintptr_t resolved_pa = 0U;
        CHECK(!Kernel::MM::AddressSpace::resolve_file_backed_page(
            proc->address_space().root_paddr(), kMapVaddr, false, false, resolved_pa));
    }

    // With a custom pluggable resolver, fault maps the resolved frame
    g_custom_resolver_calls = 0U;
    g_custom_resolver_frame = Kernel::MM::alloc_frame();
    REQUIRE(g_custom_resolver_frame != 0U);
    {
        const ScopedFilePageResolver custom_guard(custom_file_page_resolver);
        uintptr_t resolved_pa = 0U;
        CHECK(Kernel::MM::AddressSpace::resolve_file_backed_page(
            proc->address_space().root_paddr(), kMapVaddr, false, false, resolved_pa));
        CHECK(g_custom_resolver_calls == 1U);
        CHECK(resolved_pa == g_custom_resolver_frame);

        uintptr_t mapped_pa = 0U;
        HAL::PageFlags mapped_flags = HAL::PageFlags::None;
        REQUIRE(proc->address_space().query_user_page(kMapVaddr, mapped_pa, mapped_flags));
        CHECK(mapped_pa == g_custom_resolver_frame);
    }

    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*proc);
    Kernel::MM::page_put(g_custom_resolver_frame);
    g_custom_resolver_frame = 0U;
    inode->release();
    Kernel::FS::vfs_free_superblock(sb);
}

TEST_CASE("Socket syscall dispatcher plugs into Ring-0 via register_socket_syscall_handler",
          "[syscalls][subsystems]") {
    // SocketSyscalls.cpp self-registers its dispatcher via .init_array
    const auto handler = Kernel::Syscalls::socket_syscall_handler();
    REQUIRE(handler != nullptr);

    const uint64_t dummy_args[6]{0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL};
    int64_t ret = 0;

    // Non-socket syscall (SYS_GETPID = 172) is declined
    CHECK(!handler(172U, dummy_args, ret));

    // Socket syscall (SYS_SOCKET = 198) is claimed (returns negative errno with no current proc)
    Kernel::Process::Process::set_current(nullptr);
    CHECK(handler(198U, dummy_args, ret));
    CHECK(ret < 0);

    // Clearing handler restores minimal-kernel ENOSYS state cleanly
    {
        const ScopedSocketSyscallHandler null_guard(nullptr);
        CHECK(Kernel::Syscalls::socket_syscall_handler() == nullptr);
    }
    CHECK(Kernel::Syscalls::socket_syscall_handler() == handler);
}
