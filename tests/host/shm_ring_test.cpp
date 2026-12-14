// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/Vfs.hpp"
#include "hal/mmu.hpp"
#include "ipc/Pipe.hpp"
#include "ipc/ShmRegion.hpp"
#include "ipc/ShmRing.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/Process.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/shm.hpp"
#include "uapi/sys.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>

namespace {

using Kernel::IPC::ShmRegion;
using Kernel::IPC::ShmRingView;
using namespace Kernel::UAPI;

class ScopedStdioOverride final {
  public:
    explicit ScopedStdioOverride(Kernel::Process::StdioInitFn fn) noexcept
        : m_prev(Kernel::Process::default_stdio_initializer()) {
        Kernel::Process::set_default_stdio_initializer(fn);
    }
    ~ScopedStdioOverride() noexcept { Kernel::Process::set_default_stdio_initializer(m_prev); }

    ScopedStdioOverride(const ScopedStdioOverride&) = delete;
    ScopedStdioOverride& operator=(const ScopedStdioOverride&) = delete;
    ScopedStdioOverride(ScopedStdioOverride&&) = delete;
    ScopedStdioOverride& operator=(ScopedStdioOverride&&) = delete;

  private:
    Kernel::Process::StdioInitFn m_prev{nullptr};
};

void init_shm_host_env() noexcept {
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
    ShmRegion::reset_registry();
    Kernel::Process::Process::set_current(nullptr);
}

Kernel::Process::Process* create_as_proc() noexcept {
    auto* const proc = Kernel::Process::Process::create(0U);
    if (proc == nullptr) {
        return nullptr;
    }
    auto as_res = Kernel::MM::AddressSpace::create();
    if (!as_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        return nullptr;
    }
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
    const auto platform = HAL::get_platform_info();
    proc->set_mmap_next_vaddr(platform.user_stack_top - Kernel::Process::DEFAULT_USER_STACK_SIZE);
    return proc;
}

} // namespace

TEST_CASE("ShmRegion allocates zero-filled pages, bounds size, and reclaims frames cleanly",
          "[ipc][shm]") {
    init_shm_host_env();

    // Reject zero and oversized regions
    CHECK(ShmRegion::create(0U, 0U) == nullptr);
    CHECK(ShmRegion::create((SHM_MAX_PAGES + 1U) * 4096U, 0U) == nullptr);

    // Warm up heap slabs once before checking exact PFA frame reclamation
    ShmRegion* const warm = ShmRegion::create(4096U, 0U);
    REQUIRE(warm != nullptr);
    warm->release();
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();

    ShmRegion* const reg = ShmRegion::create((size_t{4096U} * 3U) + 128U, 10U);
    REQUIRE(reg != nullptr);
    CHECK(ShmRegion::active_region_count() == 1U);
    CHECK(reg->num_pages() == 4U);
    CHECK(reg->size_bytes() == size_t{4096U} * 4U);
    CHECK(reg->owner_pid() == 10U);
    CHECK(reg->id() != 0ULL);

    // Backing pages are distinct, zero-filled, and bounds-checked
    for (size_t idx = 0U; idx < reg->num_pages(); ++idx) {
        const uintptr_t pa = reg->page_paddr(idx);
        REQUIRE(pa != 0U);
        const auto* const bytes = static_cast<const uint8_t*>(reg->kernel_page_vaddr(idx));
        REQUIRE(bytes != nullptr);
        CHECK(bytes[0] == 0U);
        CHECK(bytes[4095] == 0U);
    }
    CHECK(reg->page_paddr(4U) == 0U);
    CHECK(reg->kernel_page_vaddr(4U) == nullptr);

    // lookup by id returns retained reference
    ShmRegion* const found = ShmRegion::find_by_id(reg->id());
    REQUIRE(found == reg);
    found->release();

    // Releasing final ref frees all 4 physical frames cleanly
    reg->release();
    CHECK(ShmRegion::active_region_count() == 0U);
    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
}

TEST_CASE("SHM grant/attach maps identical physical pages across distinct AddressSpaces",
          "[ipc][shm][mm]") {
    init_shm_host_env();
    const ScopedStdioOverride no_stdio(nullptr);

    auto* const client = create_as_proc();
    auto* const server = create_as_proc();
    auto* const reader = create_as_proc();
    REQUIRE(client != nullptr);
    REQUIRE(server != nullptr);
    REQUIRE(reader != nullptr);

    // Client creates an 8 KiB shared-memory region and maps it into client's AddressSpace
    Kernel::Process::Process::set_current(client);
    const int64_t cli_fd_i64 = Kernel::Syscalls::sys_milo_shm_create(8192ULL, SHM_FLAG_CLOEXEC);
    REQUIRE(cli_fd_i64 >= 0);
    const auto cli_fd = static_cast<int32_t>(cli_fd_i64);

    const int64_t cli_va_i64 =
        Kernel::Syscalls::sys_milo_shm_map(cli_fd, 0U, PROT_READ | PROT_WRITE, 0ULL, 8192ULL);
    REQUIRE(cli_va_i64 > 0);
    const auto cli_va = static_cast<uintptr_t>(cli_va_i64);

    // Verify sys_milo_shm_stat reports accurate metadata
    shm_region_info info{};
    REQUIRE(Kernel::Syscalls::sys_milo_shm_stat(cli_fd, cli_va) == 0);
    REQUIRE(Kernel::MM::copy_from_user(client->address_space(), &info, cli_va, sizeof(info)) == 0);
    CHECK(info.shm_id != 0ULL);
    CHECK(info.size_bytes == 8192ULL);
    CHECK(info.owner_pid == client->tgid());
    CHECK(info.flags == 0U);

    // Unauthorized server cannot attach before being granted
    Kernel::Process::Process::set_current(server);
    CHECK(Kernel::Syscalls::sys_milo_shm_attach(info.shm_id, 0U) == ERR_EACCES);

    // Client grants RW access to server and RO access to reader
    Kernel::Process::Process::set_current(client);
    const int64_t granted_id = Kernel::Syscalls::sys_milo_shm_grant(cli_fd, server->tgid(), 0U);
    REQUIRE(granted_id == static_cast<int64_t>(info.shm_id));
    REQUIRE(Kernel::Syscalls::sys_milo_shm_grant(cli_fd, reader->tgid(), SHM_FLAG_READONLY) ==
            granted_id);

    // Server attaches and maps into server's separate AddressSpace
    Kernel::Process::Process::set_current(server);
    const int64_t srv_fd_i64 = Kernel::Syscalls::sys_milo_shm_attach(info.shm_id, 0U);
    REQUIRE(srv_fd_i64 >= 0);
    const auto srv_fd = static_cast<int32_t>(srv_fd_i64);

    // Non-owner server cannot re-grant the region to others
    CHECK(Kernel::Syscalls::sys_milo_shm_grant(srv_fd, reader->tgid(), 0U) == ERR_EPERM);

    const int64_t srv_va_i64 =
        Kernel::Syscalls::sys_milo_shm_map(srv_fd, 0U, PROT_READ | PROT_WRITE, 0ULL, 0ULL);
    REQUIRE(srv_va_i64 > 0);
    const auto srv_va = static_cast<uintptr_t>(srv_va_i64);

    // Both AddressSpaces map the exact same backing physical frames for both pages
    for (size_t page = 0U; page < 2U; ++page) {
        uintptr_t cli_pa = 0U;
        uintptr_t srv_pa = 0U;
        HAL::PageFlags cli_fl = HAL::PageFlags::None;
        HAL::PageFlags srv_fl = HAL::PageFlags::None;
        REQUIRE(client->address_space().query_user_page(cli_va + (page * 4096U), cli_pa, cli_fl));
        REQUIRE(server->address_space().query_user_page(srv_va + (page * 4096U), srv_pa, srv_fl));
        CHECK(cli_pa == srv_pa);
        CHECK(HAL::has_flag(cli_fl, HAL::PageFlags::Shared));
        CHECK(HAL::has_flag(srv_fl, HAL::PageFlags::Shared));
    }

    // Zero-copy cross-AS coherence: client writes on page 1 -> server reads identical payload
    const char kPayload[] = "microkernel-zero-copy-shm-payload";
    REQUIRE(Kernel::MM::copy_to_user(client->address_space(), cli_va + 4096U, kPayload,
                                     sizeof(kPayload)) == 0);
    char observed[sizeof(kPayload)]{};
    REQUIRE(Kernel::MM::copy_from_user(server->address_space(), observed, srv_va + 4096U,
                                       sizeof(observed)) == 0);
    CHECK(std::memcmp(observed, kPayload, sizeof(kPayload)) == 0);

    // Read-only peer cannot map PROT_WRITE, but PROT_READ sees client's writes
    Kernel::Process::Process::set_current(reader);
    const int64_t rd_fd_i64 = Kernel::Syscalls::sys_milo_shm_attach(info.shm_id, 0U);
    REQUIRE(rd_fd_i64 >= 0);
    const auto rd_fd = static_cast<int32_t>(rd_fd_i64);
    CHECK(Kernel::Syscalls::sys_milo_shm_map(rd_fd, 0U, PROT_READ | PROT_WRITE, 0ULL, 8192ULL) ==
          ERR_EACCES);
    const int64_t rd_va_i64 =
        Kernel::Syscalls::sys_milo_shm_map(rd_fd, 0U, PROT_READ, 4096ULL, 4096ULL);
    REQUIRE(rd_va_i64 > 0);
    char rd_observed[sizeof(kPayload)]{};
    REQUIRE(Kernel::MM::copy_from_user(reader->address_space(), rd_observed,
                                       static_cast<uintptr_t>(rd_va_i64),
                                       sizeof(rd_observed)) == 0);
    CHECK(std::memcmp(rd_observed, kPayload, sizeof(kPayload)) == 0);

    // Close client FD & unmap client before server finishes: server mapping stays valid!
    Kernel::Process::Process::set_current(client);
    client->fds().close(static_cast<size_t>(cli_fd));
    CHECK(client->fds().get_handle(static_cast<size_t>(cli_fd)) == nullptr);
    CHECK(Kernel::Syscalls::sys_milo_shm_unmap(cli_va, 8192ULL) == 0);

    std::memset(observed, 0, sizeof(observed));
    REQUIRE(Kernel::MM::copy_from_user(server->address_space(), observed, srv_va + 4096U,
                                       sizeof(observed)) == 0);
    CHECK(std::memcmp(observed, kPayload, sizeof(kPayload)) == 0);

    // Destroy all three processes and confirm zero leaked ShmRegions
    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*client);
    Kernel::Process::Process::destroy(*server);
    Kernel::Process::Process::destroy(*reader);
    CHECK(ShmRegion::active_region_count() == 0U);
}

TEST_CASE("ShmRingView streams framed records across wrap-around and rejects corrupt headers",
          "[ipc][shm][ring]") {
    init_shm_host_env();

    ShmRegion* const reg = ShmRegion::create(4096U, 0U);
    REQUIRE(reg != nullptr);
    void* const buf = reg->kernel_page_vaddr(0U);
    REQUIRE(buf != nullptr);

    // Reject too-small or unaligned buffers
    ShmRingView bad_view{};
    CHECK(!ShmRingView::init(nullptr, 4096U, bad_view));
    CHECK(!ShmRingView::init(static_cast<uint8_t*>(buf) + 8U, 4000U, bad_view));
    CHECK(!ShmRingView::init(buf, sizeof(shm_ring_header) + 32U, bad_view));
    CHECK(!ShmRingView::attach(buf, 4096U, bad_view)); // Uninitialized magic

    ShmRingView prod{};
    ShmRingView cons{};
    REQUIRE(ShmRingView::init(buf, 4096U, prod));
    REQUIRE(ShmRingView::attach(buf, 4096U, cons));
    CHECK(prod.capacity() == 2048U);
    CHECK(cons.capacity() == 2048U);
    CHECK(prod.writable_bytes() == 2048);
    CHECK(cons.readable_bytes() == 0);

    // Empty pop returns ERR_EAGAIN; oversized push returns ERR_EMSGSIZE
    uint32_t out_type = 0U;
    uint32_t out_len = 0U;
    uint8_t rx_buf[256]{};
    CHECK(cons.pop_record(out_type, rx_buf, sizeof(rx_buf), out_len) == ERR_EAGAIN);
    CHECK(prod.push_record(1U, rx_buf, 2048U) == ERR_EMSGSIZE);

    // Stream 64 framed records of 113 bytes each (> 3.5x capacity -> multiple circular wraps)
    uint8_t tx_buf[113]{};
    for (uint32_t seq = 0U; seq < 64U; ++seq) {
        std::memset(tx_buf, static_cast<int>((seq * 7U + 3U) & 0xFFU), sizeof(tx_buf));
        std::memcpy(tx_buf, &seq, sizeof(seq));
        REQUIRE(prod.push_record(1000U + seq, tx_buf, sizeof(tx_buf)) ==
                static_cast<int64_t>(sizeof(tx_buf)));

        // Verify too-small output buffer reports ERR_EMSGSIZE without consuming the record
        uint8_t tiny[16]{};
        CHECK(cons.pop_record(out_type, tiny, sizeof(tiny), out_len) == ERR_EMSGSIZE);
        CHECK(out_type == 1000U + seq);
        CHECK(out_len == sizeof(tx_buf));

        // Retry with full buffer succeeds with exact payload match
        REQUIRE(cons.pop_record(out_type, rx_buf, sizeof(rx_buf), out_len) ==
                static_cast<int64_t>(sizeof(tx_buf)));
        CHECK(out_type == 1000U + seq);
        CHECK(out_len == sizeof(tx_buf));
        CHECK(std::memcmp(rx_buf, tx_buf, sizeof(tx_buf)) == 0);
    }
    CHECK(cons.readable_bytes() == 0);
    CHECK(prod.writable_bytes() == 2048);

    // Fill ring until full -> next push returns ERR_EAGAIN cleanly
    int pushed = 0;
    while (prod.push_record(5U, tx_buf, sizeof(tx_buf)) >= 0) {
        ++pushed;
    }
    CHECK(pushed > 0);
    CHECK(prod.push_record(5U, tx_buf, sizeof(tx_buf)) == ERR_EAGAIN);

    // Corrupt head beyond capacity -> readable_bytes / pop_record reject with ERR_EIO
    auto* const raw_hdr = static_cast<shm_ring_header*>(buf);
    raw_hdr->head = raw_hdr->tail + raw_hdr->capacity + 16U;
    CHECK(cons.readable_bytes() == ERR_EIO);
    CHECK(cons.pop_record(out_type, rx_buf, sizeof(rx_buf), out_len) == ERR_EIO);

    // Corrupt capacity -> attach rejects
    raw_hdr->capacity = 8192U;
    raw_hdr->mask = 8191U;
    CHECK(!ShmRingView::attach(buf, 4096U, bad_view));

    reg->release();
    CHECK(ShmRegion::active_region_count() == 0U);
}

TEST_CASE("SHM syscalls enforce W^X, bounds, and invalid handle errors", "[ipc][shm][syscalls]") {
    init_shm_host_env();
    const ScopedStdioOverride no_stdio(nullptr);

    CHECK(Kernel::Syscalls::sys_milo_shm_create(4096ULL, 0U) == ERR_EINVAL);

    auto* const proc = create_as_proc();
    REQUIRE(proc != nullptr);
    Kernel::Process::Process::set_current(proc);

    CHECK(Kernel::Syscalls::sys_milo_shm_create(0ULL, 0U) == ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_milo_shm_create(4096ULL, 0x80U) == ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_milo_shm_create((SHM_MAX_PAGES + 1U) * 4096ULL, 0U) == ERR_EINVAL);

    const int64_t fd_i64 = Kernel::Syscalls::sys_milo_shm_create(4096ULL, 0U);
    REQUIRE(fd_i64 >= 0);
    const auto fd = static_cast<int32_t>(fd_i64);

    // Invalid FDs & non-SHM pipe FD
    CHECK(Kernel::Syscalls::sys_milo_shm_map(-1, 0U, PROT_READ, 0ULL, 4096ULL) == ERR_EBADF);
    CHECK(Kernel::Syscalls::sys_milo_shm_map(99, 0U, PROT_READ, 0ULL, 4096ULL) == ERR_EBADF);
    CHECK(Kernel::Syscalls::sys_milo_shm_grant(99, 2U, 0U) == ERR_EBADF);
    CHECK(Kernel::Syscalls::sys_milo_shm_attach(0ULL, 0U) == ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_milo_shm_attach(0x9999ULL, 0U) == ERR_ENOENT);
    CHECK(Kernel::Syscalls::sys_milo_shm_stat(fd, 0U) == ERR_EFAULT);

    Kernel::Core::KernelHandle* pipe_r = nullptr;
    Kernel::Core::KernelHandle* pipe_w = nullptr;
    REQUIRE(Kernel::IPC::create_pipe_handles(&pipe_r, &pipe_w) == 0);
    const int pipe_fd = proc->fds().allocate(proc->rlim_nofile().rlim_cur);
    REQUIRE(pipe_fd >= 0);
    REQUIRE(proc->fds().install(static_cast<size_t>(pipe_fd), pipe_r, 0U));
    pipe_w->release();
    CHECK(Kernel::Syscalls::sys_milo_shm_map(pipe_fd, 0U, PROT_READ, 0ULL, 4096ULL) == ERR_EINVAL);

    // W^X: PROT_EXEC rejected, PROT_NONE rejected, unaligned offset and OOB length rejected
    CHECK(Kernel::Syscalls::sys_milo_shm_map(fd, 0U, PROT_READ | PROT_EXEC, 0ULL, 4096ULL) ==
          ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_milo_shm_map(fd, 0U, 0ULL, 0ULL, 4096ULL) == ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_milo_shm_map(fd, 0U, PROT_READ, 128ULL, 4096ULL) == ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_milo_shm_map(fd, 0U, PROT_READ, 0ULL, 8192ULL) == ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_milo_shm_grant(fd, 0U, 0U) == ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_milo_shm_grant(fd, 2U, 0x80U) == ERR_EINVAL);

    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*proc);
    CHECK(ShmRegion::active_region_count() == 0U);
}

TEST_CASE("ShmRegion direct API guards, out-of-bounds page lookups, and grant errors",
          "[ipc][shm][edge]") {
    init_shm_host_env();

    CHECK(ShmRegion::from_handle(nullptr) == nullptr);
    CHECK(ShmRegion::create(0U, 0U) == nullptr);

    ShmRegion* const reg = ShmRegion::create(4096U, 0U);
    REQUIRE(reg != nullptr);
    CHECK(reg->kernel_page_vaddr(0U) != nullptr);
    CHECK(reg->kernel_page_vaddr(1U) == nullptr);
    CHECK(reg->kernel_page_vaddr(999U) == nullptr);

    reg->release();
    CHECK(ShmRegion::active_region_count() == 0U);
}
