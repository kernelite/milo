// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/File.hpp"
#include "fs/Vfs.hpp"
#include "fs/devfs/devfs.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "fs/tmpfs/tmpfs.hpp"
#include "hal/cpu.hpp"
#include "hal/platform.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/fs.hpp"
#include "uapi/socket.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>

namespace {

using namespace Kernel::FS;
using namespace Kernel::Process;
using namespace Kernel::Syscalls;
using namespace Kernel::UAPI;

constexpr uintptr_t kUserPage0 = 0x00400000ULL;
constexpr uintptr_t kUserPage1 = 0x00401000ULL;

void init_vectored_io_env() noexcept {
    HostTest::reset_host_hal();
    HAL::get_mmu().activate();
    HAL::get_cpu().enable_interrupts();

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

    Kernel::Scheduler::init();
}

struct ScopedIoProc final {
    Process* proc{nullptr};
    explicit ScopedIoProc(uint32_t ppid = 0U) noexcept : proc(Process::create(ppid)) {
        if (proc != nullptr) {
            auto as_res = Kernel::MM::AddressSpace::create();
            if (as_res.is_ok()) {
                proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
            }
        }
    }
    ~ScopedIoProc() noexcept {
        Process::set_current(nullptr);
        if (proc != nullptr) {
            Process::destroy(*proc);
            proc = nullptr;
        }
    }
    ScopedIoProc(const ScopedIoProc&) = delete;
    ScopedIoProc& operator=(const ScopedIoProc&) = delete;
    ScopedIoProc(ScopedIoProc&&) = delete;
    ScopedIoProc& operator=(ScopedIoProc&&) = delete;
};

uintptr_t map_rw_user_page(Process& proc, uintptr_t vaddr) noexcept {
    const uintptr_t frame = Kernel::MM::alloc_frame();
    REQUIRE(frame != 0U);
    REQUIRE(proc.address_space().map_user_page(
        vaddr, frame, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));
    return vaddr;
}

void run_io_cycle() noexcept {
    ScopedIoProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const uintptr_t frame = Kernel::MM::alloc_frame();
    REQUIRE(frame != 0U);
    REQUIRE(sp.proc->address_space().map_user_page(
        kUserPage0, frame, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));
    const uintptr_t p0 = kUserPage0;
    const char path[] = "/tmp/leak_io.bin";
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), p0, path, sizeof(path)) == 0);

    const int64_t fd = sys_openat(AT_FDCWD, p0, O_CREAT | O_RDWR, 0644U);
    REQUIRE(fd >= 0);

    const uintptr_t buf_uaddr = p0 + 64U;
    const uintptr_t iov_uaddr = p0 + 128U;
    const char data[] = "hello";
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), buf_uaddr, data, 5U) == 0);

    linux_iovec iov{};
    iov.iov_base = buf_uaddr;
    iov.iov_len = 5U;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), iov_uaddr, &iov, sizeof(iov)) == 0);

    CHECK(sys_pwritev2(static_cast<uint64_t>(fd), iov_uaddr, 1, 0, 0U) == 5);
    CHECK(sys_preadv2(static_cast<uint64_t>(fd), iov_uaddr, 1, 0, RWF_NOWAIT) == 5);
    CHECK(sys_close(static_cast<uint64_t>(fd)) == 0);

    const uintptr_t pipe_uaddr = p0 + 256U;
    REQUIRE(sys_pipe2(pipe_uaddr, 0U) == 0);
    std::array<int32_t, 2> pfds{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), pfds.data(), pipe_uaddr,
                                       sizeof(pfds)) == 0);
    CHECK(sys_writev(static_cast<uint64_t>(pfds[1]), iov_uaddr, 1) == 5);
    CHECK(sys_readv(static_cast<uint64_t>(pfds[0]), iov_uaddr, 1) == 5);
    CHECK(sys_close(static_cast<uint64_t>(pfds[0])) == 0);
    CHECK(sys_close(static_cast<uint64_t>(pfds[1])) == 0);

    (void)sp.proc->address_space().unmap_user_page(kUserPage0);
    Kernel::MM::free_frame(frame);
}

} // namespace

TEST_CASE("pread64 pwrite64 preadv pwritev preserve file offset on regular files",
          "[fs][syscalls][positional][vectored]") {
    init_vectored_io_env();
    ScopedIoProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const uintptr_t p0 = map_rw_user_page(*sp.proc, kUserPage0);
    const uintptr_t p1 = map_rw_user_page(*sp.proc, kUserPage1);

    const char path[] = "/tmp/pos_io.bin";
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), p0, path, sizeof(path)) == 0);

    const int64_t fd = sys_openat(AT_FDCWD, p0, O_CREAT | O_RDWR, 0644U);
    REQUIRE(fd >= 0);
    const auto ufd = static_cast<uint64_t>(fd);

    const uintptr_t write_uaddr = p0 + 64U;
    const uintptr_t read_uaddr = p0 + 128U;
    const char init_data[] = "0123456789";
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), write_uaddr, init_data, 10U) == 0);
    REQUIRE(sys_write(ufd, write_uaddr, 10U) == 10);
    CHECK(sys_lseek(ufd, 0, SEEK_CUR) == 10);

    // pread64 / pwrite64 must not change m_offset
    const char patch[] = "ABCD";
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), write_uaddr, patch, 4U) == 0);
    CHECK(sys_pwrite64(ufd, write_uaddr, 4U, 2) == 4);
    CHECK(sys_lseek(ufd, 0, SEEK_CUR) == 10);

    CHECK(sys_pread64(ufd, read_uaddr, 6U, 1) == 6);
    CHECK(sys_lseek(ufd, 0, SEEK_CUR) == 10);
    std::array<char, 16> out{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), out.data(), read_uaddr, 6U) == 0);
    CHECK(std::memcmp(out.data(), "1ABCD6", 6U) == 0);

    // Partial read past EOF and read at/past EOF
    CHECK(sys_pread64(ufd, read_uaddr, 10U, 7) == 3);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), out.data(), read_uaddr, 3U) == 0);
    CHECK(std::memcmp(out.data(), "789", 3U) == 0);
    CHECK(sys_pread64(ufd, read_uaddr, 10U, 50) == 0);

    // pwritev at offset 4 with two iovecs: "XY" + "Z!" -> "01ABXYZ!89"
    const uintptr_t wseg0 = p1;
    const uintptr_t wseg1 = p1 + 32U;
    const uintptr_t wiov_uaddr = p1 + 64U;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), wseg0, "XY", 2U) == 0);
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), wseg1, "Z!", 2U) == 0);
    std::array<linux_iovec, 2> wiov{{
        {.iov_base = wseg0, .iov_len = 2U},
        {.iov_base = wseg1, .iov_len = 2U},
    }};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), wiov_uaddr, wiov.data(),
                                     sizeof(wiov)) == 0);
    CHECK(sys_pwritev(ufd, wiov_uaddr, 2, 4) == 4);
    CHECK(sys_lseek(ufd, 0, SEEK_CUR) == 10);

    // preadv at offset 2 across three iovecs (2, 3, 2 bytes) -> "AB", "XYZ", "!8"
    const uintptr_t rseg0 = p1 + 128U;
    const uintptr_t rseg1 = p1 + 160U;
    const uintptr_t rseg2 = p1 + 192U;
    const uintptr_t riov_uaddr = p1 + 256U;
    std::array<linux_iovec, 3> riov{{
        {.iov_base = rseg0, .iov_len = 2U},
        {.iov_base = rseg1, .iov_len = 3U},
        {.iov_base = rseg2, .iov_len = 2U},
    }};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), riov_uaddr, riov.data(),
                                     sizeof(riov)) == 0);
    CHECK(sys_preadv(ufd, riov_uaddr, 3, 2) == 7);
    CHECK(sys_lseek(ufd, 0, SEEK_CUR) == 10);

    std::array<char, 4> b0{};
    std::array<char, 4> b1{};
    std::array<char, 4> b2{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), b0.data(), rseg0, 2U) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), b1.data(), rseg1, 3U) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), b2.data(), rseg2, 2U) == 0);
    CHECK(std::memcmp(b0.data(), "AB", 2U) == 0);
    CHECK(std::memcmp(b1.data(), "XYZ", 3U) == 0);
    CHECK(std::memcmp(b2.data(), "!8", 2U) == 0);

    // Direct VFS check: vfs_pread / vfs_pwrite do not mutate File::get_offset()
    auto* const desc = sp.proc->fds().at(static_cast<size_t>(fd));
    REQUIRE(desc != nullptr);
    auto* const file = File::from_handle(desc->handle());
    REQUIRE(file != nullptr);
    CHECK(file->get_offset() == 10U);
    std::array<char, 4> vbuf{};
    CHECK(vfs_pread(file, vbuf.data(), 4U, 0U) == 4);
    CHECK(std::memcmp(vbuf.data(), "01AB", 4U) == 0);
    CHECK(file->get_offset() == 10U);

    CHECK(sys_close(ufd) == 0);
}

TEST_CASE("preadv2 and pwritev2 handle offset -1 and RWF flags",
          "[fs][syscalls][preadv2][pwritev2]") {
    init_vectored_io_env();
    ScopedIoProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const uintptr_t p0 = map_rw_user_page(*sp.proc, kUserPage0);
    const char path[] = "/tmp/pos_v2.bin";
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), p0, path, sizeof(path)) == 0);

    const int64_t fd = sys_openat(AT_FDCWD, p0, O_CREAT | O_RDWR, 0644U);
    REQUIRE(fd >= 0);
    const auto ufd = static_cast<uint64_t>(fd);

    const uintptr_t buf_uaddr = p0 + 64U;
    const uintptr_t iov_uaddr = p0 + 128U;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), buf_uaddr, "01234567", 8U) == 0);
    REQUIRE(sys_write(ufd, buf_uaddr, 8U) == 8);
    CHECK(sys_lseek(ufd, 2, SEEK_SET) == 2);

    // offset == -1 uses and advances the current file offset
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), buf_uaddr, "QQ", 2U) == 0);
    linux_iovec iov{.iov_base = buf_uaddr, .iov_len = 2U};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), iov_uaddr, &iov, sizeof(iov)) == 0);

    CHECK(sys_pwritev2(ufd, iov_uaddr, 1, -1, 0U) == 2);
    CHECK(sys_lseek(ufd, 0, SEEK_CUR) == 4);

    CHECK(sys_preadv2(ufd, iov_uaddr, 1, -1, RWF_NOWAIT) == 2);
    CHECK(sys_lseek(ufd, 0, SEEK_CUR) == 6);
    std::array<char, 4> got{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), got.data(), buf_uaddr, 2U) == 0);
    CHECK(std::memcmp(got.data(), "45", 2U) == 0);

    // Supported flags succeed
    CHECK(sys_pwritev2(ufd, iov_uaddr, 1, 0, RWF_DSYNC | RWF_SYNC | RWF_NOWAIT | RWF_APPEND) == 2);
    CHECK(sys_preadv2(ufd, iov_uaddr, 1, 0, RWF_DSYNC | RWF_SYNC | RWF_NOWAIT) == 2);

    // Unsupported flags -> -EOPNOTSUPP
    CHECK(sys_preadv2(ufd, iov_uaddr, 1, 0, 0x1000U) == ERR_EOPNOTSUPP);
    CHECK(sys_pwritev2(ufd, iov_uaddr, 1, 0, RWF_HIPRI) == ERR_EOPNOTSUPP);

    // Negative offset other than -1 -> -EINVAL
    CHECK(sys_preadv2(ufd, iov_uaddr, 1, -2, 0U) == ERR_EINVAL);
    CHECK(sys_pwritev2(ufd, iov_uaddr, 1, -2, 0U) == ERR_EINVAL);

    CHECK(sys_close(ufd) == 0);
}

TEST_CASE("vectored and positional syscalls validate offsets iovcnt and pointers",
          "[fs][syscalls][validation]") {
    init_vectored_io_env();
    ScopedIoProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const uintptr_t p0 = map_rw_user_page(*sp.proc, kUserPage0);
    const char path[] = "/tmp/val_io.bin";
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), p0, path, sizeof(path)) == 0);

    const int64_t fd = sys_openat(AT_FDCWD, p0, O_CREAT | O_RDWR, 0644U);
    REQUIRE(fd >= 0);
    const auto ufd = static_cast<uint64_t>(fd);

    const uintptr_t buf_uaddr = p0 + 64U;
    const uintptr_t iov_uaddr = p0 + 128U;
    linux_iovec bad_iov{.iov_base = 0xDEAD0000ULL, .iov_len = 8U};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), iov_uaddr, &bad_iov,
                                     sizeof(bad_iov)) == 0);

    CHECK(sys_pread64(ufd, buf_uaddr, 4U, -1) == ERR_EINVAL);
    CHECK(sys_pwrite64(ufd, buf_uaddr, 4U, -100) == ERR_EINVAL);
    CHECK(sys_preadv(ufd, iov_uaddr, 1, -1) == ERR_EINVAL);
    CHECK(sys_pwritev(ufd, iov_uaddr, 1, -1) == ERR_EINVAL);

    CHECK(sys_readv(ufd, iov_uaddr, static_cast<uint64_t>(int64_t{-1})) == ERR_EINVAL);
    CHECK(sys_readv(ufd, iov_uaddr, static_cast<uint64_t>(UIO_MAXIOV) + 1U) == ERR_EINVAL);
    CHECK(sys_preadv(ufd, iov_uaddr, static_cast<uint64_t>(UIO_MAXIOV) + 1U, 0) == ERR_EINVAL);
    CHECK(sys_pwritev(ufd, iov_uaddr, static_cast<uint64_t>(UIO_MAXIOV) + 1U, 0) == ERR_EINVAL);

    // Zero iovcnt returns 0
    CHECK(sys_readv(ufd, 0U, 0) == 0);
    CHECK(sys_preadv(ufd, 0U, 0, 0) == 0);
    CHECK(sys_pwritev(ufd, 0U, 0, 0) == 0);

    // Invalid iov array pointer or unmapped iov_base -> -EFAULT
    CHECK(sys_readv(ufd, 0U, 1) == ERR_EFAULT);
    CHECK(sys_preadv(ufd, 0xDEAD0000ULL, 1, 0) == ERR_EFAULT);
    CHECK(sys_pwritev(ufd, 0xDEAD0000ULL, 1, 0) == ERR_EFAULT);
    CHECK(sys_pwritev(ufd, iov_uaddr, 1, 0) == ERR_EFAULT);

    CHECK(sys_close(ufd) == 0);
}

TEST_CASE("readv works on pipes and AF_UNIX sockets while positional I/O returns ESPIPE",
          "[ipc][syscalls][readv][espipe]") {
    init_vectored_io_env();
    ScopedIoProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const uintptr_t p0 = map_rw_user_page(*sp.proc, kUserPage0);
    const uintptr_t p1 = map_rw_user_page(*sp.proc, kUserPage1);

    // Pipe: writev + readv
    const uintptr_t pipe_uaddr = p0;
    REQUIRE(sys_pipe2(pipe_uaddr, 0U) == 0);
    std::array<int32_t, 2> pfds{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), pfds.data(), pipe_uaddr,
                                       sizeof(pfds)) == 0);

    const uintptr_t w0 = p0 + 64U;
    const uintptr_t w1 = p0 + 96U;
    const uintptr_t wiov_uaddr = p0 + 128U;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), w0, "hello", 5U) == 0);
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), w1, "world", 5U) == 0);
    std::array<linux_iovec, 2> wiov{{
        {.iov_base = w0, .iov_len = 5U},
        {.iov_base = w1, .iov_len = 5U},
    }};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), wiov_uaddr, wiov.data(),
                                     sizeof(wiov)) == 0);
    CHECK(sys_writev(static_cast<uint64_t>(pfds[1]), wiov_uaddr, 2) == 10);

    const uintptr_t r0 = p1;
    const uintptr_t r1 = p1 + 32U;
    const uintptr_t riov_uaddr = p1 + 64U;
    std::array<linux_iovec, 2> riov{{
        {.iov_base = r0, .iov_len = 4U},
        {.iov_base = r1, .iov_len = 6U},
    }};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), riov_uaddr, riov.data(),
                                     sizeof(riov)) == 0);
    CHECK(sys_readv(static_cast<uint64_t>(pfds[0]), riov_uaddr, 2) == 10);

    std::array<char, 8> pr0{};
    std::array<char, 8> pr1{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), pr0.data(), r0, 4U) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), pr1.data(), r1, 6U) == 0);
    CHECK(std::memcmp(pr0.data(), "hell", 4U) == 0);
    CHECK(std::memcmp(pr1.data(), "oworld", 6U) == 0);

    // AF_UNIX socketpair: write + readv
    const uintptr_t sv_uaddr = p0 + 256U;
    REQUIRE(sys_socketpair(AF_UNIX, SOCK_STREAM, 0, sv_uaddr) == 0);
    std::array<int32_t, 2> sv{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), sv.data(), sv_uaddr, sizeof(sv)) ==
            0);

    const uintptr_t sbuf = p0 + 320U;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), sbuf, "sock12", 6U) == 0);
    CHECK(sys_write(static_cast<uint64_t>(sv[0]), sbuf, 6U) == 6);

    const uintptr_t sr0 = p1 + 128U;
    const uintptr_t sr1 = p1 + 160U;
    const uintptr_t sriov_uaddr = p1 + 192U;
    std::array<linux_iovec, 2> sriov{{
        {.iov_base = sr0, .iov_len = 4U},
        {.iov_base = sr1, .iov_len = 2U},
    }};
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), sriov_uaddr, sriov.data(),
                                     sizeof(sriov)) == 0);
    CHECK(sys_readv(static_cast<uint64_t>(sv[1]), sriov_uaddr, 2) == 6);
    std::array<char, 4> sb0{};
    std::array<char, 4> sb1{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), sb0.data(), sr0, 4U) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), sb1.data(), sr1, 2U) == 0);
    CHECK(std::memcmp(sb0.data(), "sock", 4U) == 0);
    CHECK(std::memcmp(sb1.data(), "12", 2U) == 0);

    // eventfd and timerfd
    const int64_t efd = sys_eventfd2(0U, 0U);
    REQUIRE(efd >= 0);
    const int64_t tfd = sys_timerfd_create(1U, 0U);
    REQUIRE(tfd >= 0);

    const auto p_read = static_cast<uint64_t>(pfds[0]);
    const auto p_write = static_cast<uint64_t>(pfds[1]);
    CHECK(sys_pread64(p_read, r0, 4U, 0) == ERR_ESPIPE);
    CHECK(sys_preadv(p_read, riov_uaddr, 1, 0) == ERR_ESPIPE);
    CHECK(sys_preadv2(p_read, riov_uaddr, 1, 0, 0U) == ERR_ESPIPE);
    CHECK(sys_pwrite64(p_write, w0, 4U, 0) == ERR_ESPIPE);
    CHECK(sys_pwritev(p_write, wiov_uaddr, 1, 0) == ERR_ESPIPE);
    CHECK(sys_pwritev2(p_write, wiov_uaddr, 1, 0, 0U) == ERR_ESPIPE);

    const auto utfd = static_cast<uint64_t>(tfd);
    CHECK(sys_pread64(utfd, r0, 4U, 0) == ERR_ESPIPE);
    CHECK(sys_preadv(utfd, riov_uaddr, 1, 0) == ERR_ESPIPE);
    CHECK(sys_preadv2(utfd, riov_uaddr, 1, 0, 0U) == ERR_ESPIPE);

    const std::array<uint64_t, 2> non_seekable_fds{
        static_cast<uint64_t>(sv[0]),
        static_cast<uint64_t>(efd),
    };
    for (const uint64_t fd : non_seekable_fds) {
        CHECK(sys_pread64(fd, r0, 4U, 0) == ERR_ESPIPE);
        CHECK(sys_pwrite64(fd, w0, 4U, 0) == ERR_ESPIPE);
        CHECK(sys_preadv(fd, riov_uaddr, 1, 0) == ERR_ESPIPE);
        CHECK(sys_pwritev(fd, wiov_uaddr, 1, 0) == ERR_ESPIPE);
        CHECK(sys_preadv2(fd, riov_uaddr, 1, 0, 0U) == ERR_ESPIPE);
        CHECK(sys_pwritev2(fd, wiov_uaddr, 1, 0, 0U) == ERR_ESPIPE);
    }

    CHECK(sys_close(static_cast<uint64_t>(tfd)) == 0);
    CHECK(sys_close(static_cast<uint64_t>(efd)) == 0);
    CHECK(sys_close(static_cast<uint64_t>(sv[0])) == 0);
    CHECK(sys_close(static_cast<uint64_t>(sv[1])) == 0);
    CHECK(sys_close(static_cast<uint64_t>(pfds[0])) == 0);
    CHECK(sys_close(static_cast<uint64_t>(pfds[1])) == 0);
}

TEST_CASE("vectored and positional I/O teardown leaks zero physical frames",
          "[fs][syscalls][leaks]") {
    init_vectored_io_env();

    run_io_cycle();
    const uint64_t base_free = Kernel::MM::pfa_free_pages_count();

    for (size_t i = 0U; i < 3U; ++i) {
        run_io_cycle();
        CHECK(Kernel::MM::pfa_free_pages_count() == base_free);
    }
}
