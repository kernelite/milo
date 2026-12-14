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
#include "net/af_unix.hpp"
#include "process/Process.hpp"
#include "process/Signal.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/fs.hpp"
#include "uapi/socket.hpp"
#include "uapi/sys.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>
#include <string_view>

namespace {

using namespace Kernel::FS;
using namespace Kernel::Net;
using namespace Kernel::Syscalls;
using namespace Kernel::UAPI;

constexpr uint32_t kSockNonblockFlag = 0x800U;
constexpr uint32_t kSockCloexecFlag = 0x80000U;
constexpr int32_t kSolSocket = 1;
constexpr int32_t kSoType = 3;
constexpr int32_t kSoError = 4;
constexpr int32_t kSoSndBuf = 7;
constexpr int32_t kSoRcvBuf = 8;

void init_socket_syscall_env() noexcept {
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
    UnixSocket::reset_registry();

    REQUIRE(rootfs_mount_cpio(nullptr, 0U) == kOk);
    REQUIRE(devfs_init_and_mount() == kOk);
    REQUIRE(tmpfs_init_and_mount() == kOk);
}

linux_sockaddr_un make_sun(std::string_view path) noexcept {
    linux_sockaddr_un sun{};
    sun.sun_family = static_cast<linux_sa_family_t>(AF_UNIX);
    const size_t copy_len =
        (path.size() < sizeof(sun.sun_path) - 1U) ? path.size() : (sizeof(sun.sun_path) - 1U);
    std::memcpy(sun.sun_path, path.data(), copy_len);
    sun.sun_path[copy_len] = '\0';
    return sun;
}

} // namespace

TEST_CASE("Socket syscalls validate FDs, families, truncated sockaddr_un, and non-socket FDs",
          "[syscalls][af_unix][validation]") {
    init_socket_syscall_env();
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();
    const size_t baseline_slabs = Kernel::MM::heap_get_stats().slab_pages;

    auto* const proc = Kernel::Process::Process::create(0U);
    REQUIRE(proc != nullptr);
    auto as_res = Kernel::MM::AddressSpace::create();
    REQUIRE(as_res.is_ok());
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    auto* const prev_proc = Kernel::Process::Process::current();
    Kernel::Process::Process::set_current(proc);

    constexpr uintptr_t USER_PAGE = 0x26000000ULL;
    const uintptr_t user_paddr = Kernel::MM::alloc_frame();
    REQUIRE(user_paddr != 0U);
    REQUIRE(proc->address_space().map_user_page(USER_PAGE, user_paddr,
                                                HAL::PageFlags::User | HAL::PageFlags::Read |
                                                    HAL::PageFlags::Write));

    // Unsupported family and invalid flags
    CHECK(sys_socket(AF_INET6, SOCK_STREAM, 0) == ERR_EAFNOSUPPORT);
    CHECK(sys_socket(AF_UNIX, 99, 0) == ERR_EPROTONOSUPPORT);
    CHECK(sys_socket(AF_UNIX, static_cast<int32_t>(static_cast<uint32_t>(SOCK_STREAM) | 0x400000U),
                     0) == ERR_EINVAL);

    // Closed FD -> -EBADF; non-socket FD (/dev/null) -> -ENOTSOCK
    CHECK(sys_listen(99ULL, 4) == ERR_EBADF);
    CHECK(sys_bind(99ULL, USER_PAGE, sizeof(linux_sockaddr_un)) == ERR_EBADF);

    File* null_file = nullptr;
    REQUIRE(vfs_open("/dev/null", kOpenReadWrite, 0U, &null_file) == kOk);
    REQUIRE(proc->fds().install(3U, null_file, 0U));
    CHECK(sys_listen(3ULL, 4) == ERR_ENOTSOCK);
    CHECK(sys_bind(3ULL, USER_PAGE, sizeof(linux_sockaddr_un)) == ERR_ENOTSOCK);
    CHECK(sys_getsockname(3ULL, USER_PAGE, USER_PAGE + 0x100U) == ERR_ENOTSOCK);

    // Create socket with SOCK_NONBLOCK | SOCK_CLOEXEC
    const auto stream_nb_cloexec = static_cast<int32_t>(static_cast<uint32_t>(SOCK_STREAM) |
                                                        kSockNonblockFlag | kSockCloexecFlag);
    const int64_t srv_fd = sys_socket(AF_UNIX, stream_nb_cloexec, 0);
    REQUIRE(srv_fd >= 4);
    const auto* const srv_desc = proc->fds().at(static_cast<size_t>(srv_fd));
    REQUIRE(srv_desc != nullptr);
    CHECK(srv_desc->has_cloexec());
    CHECK((srv_desc->handle()->open_flags() & kOpenNonBlock) != 0U);

    // Unmapped / null pointers & truncated addrlen checks
    CHECK(sys_bind(static_cast<uint64_t>(srv_fd), 0U, sizeof(linux_sockaddr_un)) == ERR_EFAULT);
    CHECK(sys_bind(static_cast<uint64_t>(srv_fd), 0x1000ULL, sizeof(linux_sockaddr_un)) ==
          ERR_EFAULT);
    CHECK(sys_bind(static_cast<uint64_t>(srv_fd), USER_PAGE, 1ULL) == ERR_EINVAL);

    // Truncated addrlen with non-NUL-terminated sun_path up to addrlen
    linux_sockaddr_un non_nul_sun{};
    non_nul_sun.sun_family = static_cast<linux_sa_family_t>(AF_UNIX);
    static constexpr char kShortPath[] = "/tmp/trc";
    std::memcpy(non_nul_sun.sun_path, kShortPath, sizeof(kShortPath) - 1U);
    const size_t trunc_len = offsetof(linux_sockaddr_un, sun_path) + (sizeof(kShortPath) - 1U);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE, &non_nul_sun, trunc_len) ==
            0);
    REQUIRE(sys_bind(static_cast<uint64_t>(srv_fd), USER_PAGE, trunc_len) == 0);

    // getsockname returns bound path; getpeername on unconnected socket returns -ENOTCONN
    const linux_socklen_t cap = sizeof(linux_sockaddr_un);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE + 0x200U, &cap,
                                     sizeof(cap)) == 0);
    REQUIRE(sys_getsockname(static_cast<uint64_t>(srv_fd), USER_PAGE + 0x100U,
                            USER_PAGE + 0x200U) == 0);
    linux_sockaddr_un out_sun{};
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space(), &out_sun, USER_PAGE + 0x100U,
                                       sizeof(out_sun)) == 0);
    CHECK(std::string_view(out_sun.sun_path) == kShortPath);
    CHECK(sys_getpeername(static_cast<uint64_t>(srv_fd), USER_PAGE + 0x100U, USER_PAGE + 0x200U) ==
          ERR_ENOTCONN);

    (void)sys_close(static_cast<uint64_t>(srv_fd));
    (void)sys_close(3ULL);
    (void)vfs_unlink("/tmp/trc");

    (void)proc->address_space().unmap_user_page(USER_PAGE);
    if (Kernel::MM::page_ref_count(user_paddr) > 1U) {
        Kernel::MM::page_put(user_paddr);
    }
    Kernel::MM::free_frame(user_paddr);
    Kernel::Process::Process::set_current(prev_proc);
    Kernel::Process::Process::destroy(*proc);
    vfs_reset();

    const size_t final_free = Kernel::MM::pfa_free_pages_count();
    const size_t final_slabs = Kernel::MM::heap_get_stats().slab_pages;
    CHECK((final_free + final_slabs) == (baseline_free + baseline_slabs));
}

TEST_CASE("Socket syscalls support stream/dgram transfer, sendmsg/recvmsg, sockopt, and SIGPIPE",
          "[syscalls][af_unix][stream][dgram]") {
    init_socket_syscall_env();
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();
    const size_t baseline_slabs = Kernel::MM::heap_get_stats().slab_pages;

    auto* const proc = Kernel::Process::Process::create(0U);
    REQUIRE(proc != nullptr);
    auto as_res = Kernel::MM::AddressSpace::create();
    REQUIRE(as_res.is_ok());
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    auto* const prev_proc = Kernel::Process::Process::current();
    Kernel::Process::Process::set_current(proc);

    constexpr uintptr_t USER_PAGE = 0x27000000ULL;
    const uintptr_t user_paddr = Kernel::MM::alloc_frame();
    REQUIRE(user_paddr != 0U);
    REQUIRE(proc->address_space().map_user_page(USER_PAGE, user_paddr,
                                                HAL::PageFlags::User | HAL::PageFlags::Read |
                                                    HAL::PageFlags::Write));

    const auto nb_stream =
        static_cast<int32_t>(static_cast<uint32_t>(SOCK_STREAM) | kSockNonblockFlag);
    const int64_t srv_fd = sys_socket(AF_UNIX, nb_stream, 0);
    const int64_t cli_fd = sys_socket(AF_UNIX, nb_stream, 0);
    REQUIRE(srv_fd >= 0);
    REQUIRE(cli_fd >= 0);

    const linux_sockaddr_un sun = make_sun("/tmp/sc_stream.sock");
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE, &sun, sizeof(sun)) == 0);
    REQUIRE(sys_bind(static_cast<uint64_t>(srv_fd), USER_PAGE, sizeof(sun)) == 0);
    REQUIRE(sys_listen(static_cast<uint64_t>(srv_fd), 4) == 0);
    REQUIRE(sys_connect(static_cast<uint64_t>(cli_fd), USER_PAGE, sizeof(sun)) == 0);

    const linux_socklen_t peer_cap = sizeof(linux_sockaddr_un);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE + 0x180U, &peer_cap,
                                     sizeof(peer_cap)) == 0);
    const int64_t acc_fd = sys_accept4(static_cast<uint64_t>(srv_fd), USER_PAGE + 0x100U,
                                       USER_PAGE + 0x180U, static_cast<int32_t>(kSockCloexecFlag));
    REQUIRE(acc_fd >= 0);
    CHECK(proc->fds().at(static_cast<size_t>(acc_fd))->has_cloexec());

    // sendto / recvfrom over SOCK_STREAM
    static constexpr char kMsg[] = "stream-hello";
    constexpr size_t kMsgLen = sizeof(kMsg) - 1U;
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE + 0x200U, kMsg, kMsgLen) ==
            0);
    CHECK(sys_sendto(static_cast<uint64_t>(cli_fd), USER_PAGE + 0x200U, kMsgLen, 0, 0U, 0ULL) ==
          static_cast<int64_t>(kMsgLen));
    CHECK(sys_recvfrom(static_cast<uint64_t>(acc_fd), USER_PAGE + 0x240U, 32ULL, 0, 0U, 0U) ==
          static_cast<int64_t>(kMsgLen));
    char rx[32]{};
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space(), rx, USER_PAGE + 0x240U, kMsgLen) ==
            0);
    CHECK(std::string_view(rx, kMsgLen) == kMsg);

    // getsockopt / setsockopt
    int32_t opt_val = 0;
    linux_socklen_t opt_len = sizeof(opt_val);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE + 0x320U, &opt_len,
                                     sizeof(opt_len)) == 0);
    REQUIRE(sys_getsockopt(static_cast<uint64_t>(cli_fd), kSolSocket, kSoType, USER_PAGE + 0x300U,
                           USER_PAGE + 0x320U) == 0);
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space(), &opt_val, USER_PAGE + 0x300U,
                                       sizeof(opt_val)) == 0);
    CHECK(opt_val == SOCK_STREAM);
    CHECK(sys_getsockopt(static_cast<uint64_t>(cli_fd), kSolSocket, kSoError, USER_PAGE + 0x300U,
                         USER_PAGE + 0x320U) == 0);
    opt_val = 4096;
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE + 0x300U, &opt_val,
                                     sizeof(opt_val)) == 0);
    CHECK(sys_setsockopt(static_cast<uint64_t>(cli_fd), kSolSocket, kSoRcvBuf, USER_PAGE + 0x300U,
                         sizeof(opt_val)) == 0);
    CHECK(sys_setsockopt(static_cast<uint64_t>(cli_fd), kSolSocket, kSoSndBuf, USER_PAGE + 0x300U,
                         sizeof(opt_val)) == 0);

    // sendmsg / recvmsg over socketpair(SOCK_DGRAM | SOCK_NONBLOCK)
    const auto nb_dgram =
        static_cast<int32_t>(static_cast<uint32_t>(SOCK_DGRAM) | kSockNonblockFlag);
    REQUIRE(sys_socketpair(AF_UNIX, nb_dgram, 0, USER_PAGE + 0x400U) == 0);
    int32_t sv[2]{};
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space(), sv, USER_PAGE + 0x400U, sizeof(sv)) ==
            0);

    static constexpr char kPartA[] = "abc";
    static constexpr char kPartB[] = "defg";
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE + 0x500U, kPartA, 3U) == 0);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE + 0x510U, kPartB, 4U) == 0);

    // Note: UnixSocket::dgram_sendto treats each sendmsg iovec segment cleanly on stream/dgram;
    // verify single-iovec sendmsg + recvmsg round-trip on DGRAM socketpair.
    const linux_iovec tx_iov{
        .iov_base = USER_PAGE + 0x510U,
        .iov_len = 4U,
    };
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE + 0x520U, &tx_iov,
                                     sizeof(tx_iov)) == 0);
    const linux_msghdr tx_msg{
        .msg_name = nullptr,
        .msg_namelen = 0U,
        ._pad0 = 0U,
        .msg_iov = reinterpret_cast<void*>(USER_PAGE + 0x520U),
        .msg_iovlen = 1U,
        .msg_control = nullptr,
        .msg_controllen = 0U,
        .msg_flags = 0,
        ._pad1 = 0U,
    };
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE + 0x540U, &tx_msg,
                                     sizeof(tx_msg)) == 0);
    CHECK(sys_sendmsg(static_cast<uint64_t>(sv[0]), USER_PAGE + 0x540U, 0) == 4);

    const linux_iovec rx_iov{
        .iov_base = USER_PAGE + 0x600U,
        .iov_len = 16U,
    };
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE + 0x620U, &rx_iov,
                                     sizeof(rx_iov)) == 0);
    const linux_msghdr rx_msg{
        .msg_name = nullptr,
        .msg_namelen = 0U,
        ._pad0 = 0U,
        .msg_iov = reinterpret_cast<void*>(USER_PAGE + 0x620U),
        .msg_iovlen = 1U,
        .msg_control = nullptr,
        .msg_controllen = 0U,
        .msg_flags = 0,
        ._pad1 = 0U,
    };
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE + 0x640U, &rx_msg,
                                     sizeof(rx_msg)) == 0);
    CHECK(sys_recvmsg(static_cast<uint64_t>(sv[1]), USER_PAGE + 0x640U, 0) == 4);
    char dg_rx[8]{};
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space(), dg_rx, USER_PAGE + 0x600U, 4U) == 0);
    CHECK(std::string_view(dg_rx, 4U) == kPartB);

    // Closing accepted peer raises SIGPIPE on sendto without MSG_NOSIGNAL, suppressed with it
    (void)sys_close(static_cast<uint64_t>(acc_fd));
    uint32_t sig = 0U;
    while (proc->signals().dequeue_next(sig)) {
    }
    CHECK(sys_sendto(static_cast<uint64_t>(cli_fd), USER_PAGE + 0x200U, 1ULL, MSG_NOSIGNAL, 0U,
                     0ULL) == ERR_EPIPE);
    CHECK(!proc->signals().has_unblocked_pending());

    CHECK(sys_sendto(static_cast<uint64_t>(cli_fd), USER_PAGE + 0x200U, 1ULL, 0, 0U, 0ULL) ==
          ERR_EPIPE);
    CHECK(proc->signals().has_unblocked_pending());
    sig = 0U;
    REQUIRE(proc->signals().dequeue_next(sig));
    CHECK(sig == Kernel::Process::SIG_PIPE);

    CHECK(sys_shutdown(static_cast<uint64_t>(cli_fd), SHUT_RDWR) == 0);
    (void)sys_close(static_cast<uint64_t>(sv[0]));
    (void)sys_close(static_cast<uint64_t>(sv[1]));
    (void)sys_close(static_cast<uint64_t>(cli_fd));
    (void)sys_close(static_cast<uint64_t>(srv_fd));
    (void)vfs_unlink("/tmp/sc_stream.sock");

    (void)proc->address_space().unmap_user_page(USER_PAGE);
    if (Kernel::MM::page_ref_count(user_paddr) > 1U) {
        Kernel::MM::page_put(user_paddr);
    }
    Kernel::MM::free_frame(user_paddr);
    Kernel::Process::Process::set_current(prev_proc);
    Kernel::Process::Process::destroy(*proc);
    vfs_reset();

    const size_t final_free = Kernel::MM::pfa_free_pages_count();
    const size_t final_slabs = Kernel::MM::heap_get_stats().slab_pages;
    CHECK((final_free + final_slabs) == (baseline_free + baseline_slabs));
}

TEST_CASE("Socket syscalls cover accept, dgram addr, sockopt, shutdown, and iovec error paths",
          "[syscalls][af_unix][errors]") {
    init_socket_syscall_env();
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();
    const size_t baseline_slabs = Kernel::MM::heap_get_stats().slab_pages;

    auto* const proc = Kernel::Process::Process::create(0U);
    REQUIRE(proc != nullptr);
    auto as_res = Kernel::MM::AddressSpace::create();
    REQUIRE(as_res.is_ok());
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    auto* const prev_proc = Kernel::Process::Process::current();
    Kernel::Process::Process::set_current(proc);

    constexpr uintptr_t USER_PAGE = 0x28000000ULL;
    const uintptr_t user_paddr = Kernel::MM::alloc_frame();
    REQUIRE(user_paddr != 0U);
    REQUIRE(proc->address_space().map_user_page(USER_PAGE, user_paddr,
                                                HAL::PageFlags::User | HAL::PageFlags::Read |
                                                    HAL::PageFlags::Write));

    // socketpair error paths
    CHECK(sys_socketpair(AF_UNIX, SOCK_STREAM, 0, USER_PAGE + 0x4000U) == ERR_EFAULT);
    CHECK(sys_socketpair(999, SOCK_STREAM, 0, USER_PAGE) == ERR_EAFNOSUPPORT);

    // Non-blocking stream + accept / accept4 / getsockname / getpeername / shutdown
    const auto nb_stream =
        static_cast<int32_t>(static_cast<uint32_t>(SOCK_STREAM) | kSockNonblockFlag);
    const int64_t srv = sys_socket(AF_UNIX, nb_stream, 0);
    const int64_t cli = sys_socket(AF_UNIX, nb_stream, 0);
    REQUIRE(srv >= 0);
    REQUIRE(cli >= 0);

    const linux_sockaddr_un sun = make_sun("/tmp/sc_err.sock");
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE, &sun, sizeof(sun)) == 0);
    REQUIRE(sys_bind(static_cast<uint64_t>(srv), USER_PAGE, sizeof(sun)) == 0);
    REQUIRE(sys_listen(static_cast<uint64_t>(srv), 2) == 0);

    // accept4 with invalid flags and EAGAIN on non-blocking
    CHECK(sys_accept4(static_cast<uint64_t>(srv), 0U, 0U, 0x1234) == ERR_EINVAL);
    const int64_t nb_srv = sys_socket(
        AF_UNIX, static_cast<int32_t>(static_cast<uint32_t>(SOCK_STREAM) | kSockNonblockFlag), 0);
    REQUIRE(nb_srv >= 0);
    const linux_sockaddr_un nb_sun = make_sun("/tmp/sc_nb_err.sock");
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE + 0x80U, &nb_sun,
                                     sizeof(nb_sun)) == 0);
    REQUIRE(sys_bind(static_cast<uint64_t>(nb_srv), USER_PAGE + 0x80U, sizeof(nb_sun)) == 0);
    REQUIRE(sys_listen(static_cast<uint64_t>(nb_srv), 2) == 0);
    CHECK(sys_accept4(static_cast<uint64_t>(nb_srv), 0U, 0U, 0) == ERR_EAGAIN);

    // Connect + accept(3-arg) with null addr
    REQUIRE(sys_connect(static_cast<uint64_t>(cli), USER_PAGE, sizeof(sun)) == 0);
    const int64_t acc = sys_accept(static_cast<uint64_t>(srv), 0U, 0U);
    REQUIRE(acc >= 0);

    // getsockname & getpeername (valid + bad pointers)
    const linux_socklen_t cap = sizeof(linux_sockaddr_un);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE + 0x180U, &cap,
                                     sizeof(cap)) == 0);
    CHECK(sys_getsockname(static_cast<uint64_t>(srv), USER_PAGE + 0x100U, USER_PAGE + 0x180U) == 0);
    CHECK(sys_getpeername(static_cast<uint64_t>(cli), USER_PAGE + 0x100U, USER_PAGE + 0x180U) == 0);
    CHECK(sys_getsockname(static_cast<uint64_t>(srv), USER_PAGE + 0x4000U, USER_PAGE + 0x180U) ==
          ERR_EFAULT);
    CHECK(sys_getpeername(static_cast<uint64_t>(srv), USER_PAGE + 0x100U, USER_PAGE + 0x180U) ==
          ERR_ENOTCONN);

    // getsockopt kSoRcvBuf & error paths
    int32_t opt_out = 0;
    linux_socklen_t opt_len = sizeof(opt_out);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE + 0x240U, &opt_len,
                                     sizeof(opt_len)) == 0);
    CHECK(sys_getsockopt(static_cast<uint64_t>(cli), kSolSocket, kSoRcvBuf, USER_PAGE + 0x200U,
                         USER_PAGE + 0x240U) == 0);
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space(), &opt_out, USER_PAGE + 0x200U,
                                       sizeof(opt_out)) == 0);
    CHECK(opt_out > 0);

    CHECK(sys_getsockopt(static_cast<uint64_t>(cli), 999, kSoType, USER_PAGE + 0x200U,
                         USER_PAGE + 0x240U) == ERR_ENOPROTOOPT);
    CHECK(sys_getsockopt(static_cast<uint64_t>(cli), kSolSocket, 999, USER_PAGE + 0x200U,
                         USER_PAGE + 0x240U) == ERR_ENOPROTOOPT);
    CHECK(sys_setsockopt(static_cast<uint64_t>(cli), 999, kSoRcvBuf, USER_PAGE + 0x200U,
                         sizeof(int32_t)) == ERR_ENOPROTOOPT);
    CHECK(sys_setsockopt(static_cast<uint64_t>(cli), kSolSocket, 999, USER_PAGE + 0x200U,
                         sizeof(int32_t)) == ERR_ENOPROTOOPT);
    CHECK(sys_setsockopt(static_cast<uint64_t>(cli), kSolSocket, kSoRcvBuf, USER_PAGE + 0x200U,
                         1U) == ERR_EINVAL);

    // shutdown edge cases
    CHECK(sys_shutdown(999U, SHUT_RD) == ERR_EBADF);
    CHECK(sys_shutdown(0U, SHUT_RD) == ERR_ENOTSOCK);
    CHECK(sys_shutdown(static_cast<uint64_t>(cli), 99) == ERR_EINVAL);
    CHECK(sys_shutdown(static_cast<uint64_t>(cli), SHUT_WR) == 0);
    CHECK(sys_recvfrom(static_cast<uint64_t>(acc), USER_PAGE + 0x300U, 16ULL, MSG_DONTWAIT, 0U,
                       0U) == 0); // EOF after peer SHUT_WR

    // Unconnected SOCK_DGRAM sendto/recvfrom with dest_addr/src_addr & MSG_DONTWAIT
    const auto nb_dgram =
        static_cast<int32_t>(static_cast<uint32_t>(SOCK_DGRAM) | kSockNonblockFlag);
    const int64_t dg_srv = sys_socket(AF_UNIX, nb_dgram, 0);
    const int64_t dg_cli = sys_socket(AF_UNIX, nb_dgram, 0);
    REQUIRE(dg_srv >= 0);
    REQUIRE(dg_cli >= 0);
    const linux_sockaddr_un dg_sun = make_sun("/tmp/sc_dg_err.sock");
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE + 0x300U, &dg_sun,
                                     sizeof(dg_sun)) == 0);
    REQUIRE(sys_bind(static_cast<uint64_t>(dg_srv), USER_PAGE + 0x300U, sizeof(dg_sun)) == 0);

    // Empty recvfrom with MSG_DONTWAIT -> EAGAIN
    CHECK(sys_recvfrom(static_cast<uint64_t>(dg_srv), USER_PAGE + 0x380U, 16ULL, MSG_DONTWAIT, 0U,
                       0U) == ERR_EAGAIN);

    // sendto with dest_addr + recvfrom with src_addr
    static constexpr char kDgPayload[] = "dg";
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE + 0x360U, kDgPayload, 2U) ==
            0);
    CHECK(sys_sendto(static_cast<uint64_t>(dg_cli), USER_PAGE + 0x360U, 2ULL, 0, USER_PAGE + 0x300U,
                     sizeof(dg_sun)) == 2);
    CHECK(sys_recvfrom(static_cast<uint64_t>(dg_srv), USER_PAGE + 0x380U, 16ULL, MSG_DONTWAIT,
                       USER_PAGE + 0x100U, USER_PAGE + 0x180U) == 2);

    // sendto / recvfrom error paths: bad buf, len == 0
    CHECK(sys_sendto(static_cast<uint64_t>(dg_cli), USER_PAGE + 0x4000U, 4ULL, 0, 0U, 0ULL) ==
          ERR_EFAULT);
    CHECK(sys_recvfrom(static_cast<uint64_t>(dg_srv), USER_PAGE + 0x4000U, 4ULL, MSG_DONTWAIT, 0U,
                       0U) == ERR_EFAULT);
    CHECK(sys_sendto(static_cast<uint64_t>(dg_cli), USER_PAGE + 0x360U, 0ULL, 0, USER_PAGE + 0x300U,
                     sizeof(dg_sun)) == 0);
    CHECK(sys_recvfrom(static_cast<uint64_t>(dg_srv), USER_PAGE + 0x380U, 16ULL, MSG_DONTWAIT, 0U,
                       0U) == 0);

    // sendmsg / recvmsg error paths: bad msg ptr, iovlen == 0, multi-iovec with msg_name
    CHECK(sys_sendmsg(static_cast<uint64_t>(dg_cli), USER_PAGE + 0x4000U, 0) == ERR_EFAULT);
    CHECK(sys_recvmsg(static_cast<uint64_t>(dg_srv), USER_PAGE + 0x4000U, MSG_DONTWAIT) ==
          ERR_EFAULT);

    const linux_iovec multi_iov[2]{
        {.iov_base = USER_PAGE + 0x360U, .iov_len = 1U},
        {.iov_base = USER_PAGE + 0x361U, .iov_len = 1U},
    };
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE + 0x500U, multi_iov,
                                     sizeof(multi_iov)) == 0);
    const linux_msghdr dg_tx_msg{
        .msg_name = reinterpret_cast<void*>(USER_PAGE + 0x300U),
        .msg_namelen = sizeof(dg_sun),
        ._pad0 = 0U,
        .msg_iov = reinterpret_cast<void*>(USER_PAGE + 0x500U),
        .msg_iovlen = 2U,
        .msg_control = nullptr,
        .msg_controllen = 0U,
        .msg_flags = 0,
        ._pad1 = 0U,
    };
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE + 0x540U, &dg_tx_msg,
                                     sizeof(dg_tx_msg)) == 0);
    CHECK(sys_sendmsg(static_cast<uint64_t>(dg_cli), USER_PAGE + 0x540U, 0) == 2);

    const linux_msghdr dg_rx_msg{
        .msg_name = reinterpret_cast<void*>(USER_PAGE + 0x100U),
        .msg_namelen = sizeof(linux_sockaddr_un),
        ._pad0 = 0U,
        .msg_iov = reinterpret_cast<void*>(USER_PAGE + 0x500U),
        .msg_iovlen = 2U,
        .msg_control = nullptr,
        .msg_controllen = 0U,
        .msg_flags = 0,
        ._pad1 = 0U,
    };
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE + 0x580U, &dg_rx_msg,
                                     sizeof(dg_rx_msg)) == 0);
    CHECK(sys_recvmsg(static_cast<uint64_t>(dg_srv), USER_PAGE + 0x580U, MSG_DONTWAIT) == 1);
    CHECK(sys_recvmsg(static_cast<uint64_t>(dg_srv), USER_PAGE + 0x580U, MSG_DONTWAIT) == 1);
    CHECK(sys_recvmsg(static_cast<uint64_t>(dg_srv), USER_PAGE + 0x580U, MSG_DONTWAIT) ==
          ERR_EAGAIN);

    (void)sys_close(static_cast<uint64_t>(dg_cli));
    (void)sys_close(static_cast<uint64_t>(dg_srv));
    (void)sys_close(static_cast<uint64_t>(acc));
    (void)sys_close(static_cast<uint64_t>(cli));
    (void)sys_close(static_cast<uint64_t>(srv));
    (void)sys_close(static_cast<uint64_t>(nb_srv));
    (void)vfs_unlink("/tmp/sc_err.sock");
    (void)vfs_unlink("/tmp/sc_nb_err.sock");
    (void)vfs_unlink("/tmp/sc_dg_err.sock");

    (void)proc->address_space().unmap_user_page(USER_PAGE);
    if (Kernel::MM::page_ref_count(user_paddr) > 1U) {
        Kernel::MM::page_put(user_paddr);
    }
    Kernel::MM::free_frame(user_paddr);
    Kernel::Process::Process::set_current(prev_proc);
    Kernel::Process::Process::destroy(*proc);
    vfs_reset();

    const size_t final_free = Kernel::MM::pfa_free_pages_count();
    const size_t final_slabs = Kernel::MM::heap_get_stats().slab_pages;
    CHECK((final_free + final_slabs) == (baseline_free + baseline_slabs));
}

TEST_CASE("SocketSyscalls null-current guards, sockopts, shutdown, sendmsg/recvmsg, and ENOTSOCK",
          "[socket][syscalls][edge]") {
    init_socket_syscall_env();

    // Null current process guards
    Kernel::Process::Process::set_current(nullptr);
    CHECK(sys_socket(AF_UNIX, SOCK_STREAM, 0) == ERR_EINVAL);
    CHECK(sys_socketpair(AF_UNIX, SOCK_STREAM, 0, 0U) == ERR_EINVAL);
    CHECK(sys_bind(3U, 0U, 0U) == ERR_EINVAL);
    CHECK(sys_listen(3U, 1) == ERR_EINVAL);
    CHECK(sys_accept4(3U, 0U, 0U, 0U) == ERR_EINVAL);
    CHECK(sys_accept(3U, 0U, 0U) == ERR_EINVAL);
    CHECK(sys_connect(3U, 0U, 0U) == ERR_EINVAL);
    CHECK(sys_getsockname(3U, 0U, 0U) == ERR_EINVAL);
    CHECK(sys_getpeername(3U, 0U, 0U) == ERR_EINVAL);
    CHECK(sys_sendto(3U, 0U, 0U, 0, 0U, 0U) == ERR_EINVAL);
    CHECK(sys_recvfrom(3U, 0U, 0U, 0, 0U, 0U) == ERR_EINVAL);
    CHECK(sys_setsockopt(3U, 1, 2, 0U, 4U) == ERR_EINVAL);
    CHECK(sys_getsockopt(3U, 1, 2, 0U, 0U) == ERR_EINVAL);
    CHECK(sys_shutdown(3U, SHUT_RDWR) == ERR_EINVAL);
    CHECK(sys_sendmsg(3U, 0U, 0) == ERR_EINVAL);
    CHECK(sys_recvmsg(3U, 0U, 0) == ERR_EINVAL);

    auto* const prev_proc = Kernel::Process::Process::current();
    auto* const proc = Kernel::Process::Process::create(0U);
    REQUIRE(proc != nullptr);
    auto as_res = Kernel::MM::AddressSpace::create();
    REQUIRE(as_res.is_ok());
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
    Kernel::Process::Process::set_current(proc);

    constexpr uintptr_t USER_PAGE = 0x20000000ULL;
    const uintptr_t user_paddr = Kernel::MM::alloc_frame();
    REQUIRE(user_paddr != 0U);
    REQUIRE(proc->address_space().map_user_page(USER_PAGE, user_paddr,
                                                HAL::PageFlags::User | HAL::PageFlags::Read |
                                                    HAL::PageFlags::Write));

    // Invalid domain/type/protocol
    CHECK(sys_socket(999, SOCK_STREAM, 0) == ERR_EAFNOSUPPORT);
    CHECK(sys_socket(AF_UNIX, 999, 0) == ERR_EINVAL);
    CHECK(sys_socketpair(AF_INET, SOCK_STREAM, 0, USER_PAGE) == ERR_EAFNOSUPPORT);
    CHECK(sys_socketpair(AF_UNIX, SOCK_STREAM, 0, 0x1000U) == ERR_EFAULT);

    // ENOTSOCK on regular file FD
    const char tmp_path[] = "/tmp/not_a_sock.txt";
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE, tmp_path,
                                     sizeof(tmp_path)) == 0);
    const int64_t reg_fd = sys_openat(AT_FDCWD, USER_PAGE, O_CREAT | O_RDWR, 0644U);
    REQUIRE(reg_fd >= 0);
    CHECK(sys_bind(static_cast<uint64_t>(reg_fd), USER_PAGE, 16U) == ERR_ENOTSOCK);
    CHECK(sys_listen(static_cast<uint64_t>(reg_fd), 1) == ERR_ENOTSOCK);
    CHECK(sys_shutdown(static_cast<uint64_t>(reg_fd), SHUT_RDWR) == ERR_ENOTSOCK);
    CHECK(sys_setsockopt(static_cast<uint64_t>(reg_fd), kSolSocket, kSoSndBuf, USER_PAGE, 4U) ==
          ERR_ENOTSOCK);
    CHECK(sys_getsockopt(static_cast<uint64_t>(reg_fd), kSolSocket, kSoType, USER_PAGE,
                         USER_PAGE + 4U) == ERR_ENOTSOCK);
    CHECK(sys_close(static_cast<uint64_t>(reg_fd)) == 0);

    // socketpair AF_UNIX SOCK_STREAM + setsockopt/getsockopt + sendmsg/recvmsg + shutdown
    REQUIRE(sys_socketpair(AF_UNIX, SOCK_STREAM, 0, USER_PAGE) == 0);
    int32_t sv[2]{};
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space(), sv, USER_PAGE, sizeof(sv)) == 0);

    int32_t opt = 1;
    uint32_t optlen = sizeof(opt);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE + 16U, &opt, sizeof(opt)) ==
            0);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), USER_PAGE + 20U, &optlen,
                                     sizeof(optlen)) == 0);
    CHECK(sys_getsockopt(static_cast<uint64_t>(sv[0]), kSolSocket, kSoType, USER_PAGE + 16U,
                         USER_PAGE + 20U) == 0);
    CHECK(sys_getsockopt(static_cast<uint64_t>(sv[0]), kSolSocket, kSoError, USER_PAGE + 16U,
                         USER_PAGE + 20U) == 0);
    CHECK(sys_getsockopt(static_cast<uint64_t>(sv[0]), kSolSocket, kSoSndBuf, USER_PAGE + 16U,
                         USER_PAGE + 20U) == 0);
    CHECK(sys_getsockopt(static_cast<uint64_t>(sv[0]), kSolSocket, kSoRcvBuf, USER_PAGE + 16U,
                         USER_PAGE + 20U) == 0);
    CHECK(sys_setsockopt(static_cast<uint64_t>(sv[0]), kSolSocket, kSoSndBuf, USER_PAGE + 16U,
                         sizeof(opt)) == 0);
    CHECK(sys_setsockopt(static_cast<uint64_t>(sv[0]), kSolSocket, 9999, USER_PAGE + 16U,
                         sizeof(opt)) == ERR_ENOPROTOOPT);

    // sendmsg / recvmsg with scatter-gather iovec
    const char payload[] = "msg-iov";
    const uintptr_t u_data = USER_PAGE + 64U;
    const uintptr_t u_rx = USER_PAGE + 96U;
    const uintptr_t u_iov_tx = USER_PAGE + 128U;
    const uintptr_t u_iov_rx = USER_PAGE + 160U;
    const uintptr_t u_msg_tx = USER_PAGE + 192U;
    const uintptr_t u_msg_rx = USER_PAGE + 256U;

    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), u_data, payload, sizeof(payload)) == 0);
    linux_iovec tx_iov{.iov_base = u_data, .iov_len = sizeof(payload)};
    linux_iovec rx_iov{.iov_base = u_rx, .iov_len = sizeof(payload)};
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), u_iov_tx, &tx_iov, sizeof(tx_iov)) ==
            0);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), u_iov_rx, &rx_iov, sizeof(rx_iov)) ==
            0);

    linux_msghdr tx_hdr{};
    tx_hdr.msg_iov = reinterpret_cast<void*>(u_iov_tx);
    tx_hdr.msg_iovlen = 1U;
    linux_msghdr rx_hdr{};
    rx_hdr.msg_iov = reinterpret_cast<void*>(u_iov_rx);
    rx_hdr.msg_iovlen = 1U;
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), u_msg_tx, &tx_hdr, sizeof(tx_hdr)) ==
            0);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), u_msg_rx, &rx_hdr, sizeof(rx_hdr)) ==
            0);

    CHECK(sys_sendmsg(static_cast<uint64_t>(sv[0]), u_msg_tx, 0) ==
          static_cast<int64_t>(sizeof(payload)));
    CHECK(sys_recvmsg(static_cast<uint64_t>(sv[1]), u_msg_rx, 0) ==
          static_cast<int64_t>(sizeof(payload)));

    char got[sizeof(payload)]{};
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space(), got, u_rx, sizeof(got)) == 0);
    CHECK(std::memcmp(got, payload, sizeof(payload)) == 0);

    // shutdown validation and EFAULT on sendmsg/recvmsg
    CHECK(sys_sendmsg(static_cast<uint64_t>(sv[0]), 0x1000U, 0) == ERR_EFAULT);
    CHECK(sys_recvmsg(static_cast<uint64_t>(sv[1]), 0x1000U, 0) == ERR_EFAULT);
    CHECK(sys_shutdown(static_cast<uint64_t>(sv[0]), 99) == ERR_EINVAL);
    CHECK(sys_shutdown(static_cast<uint64_t>(sv[0]), SHUT_WR) == 0);

    CHECK(sys_close(static_cast<uint64_t>(sv[0])) == 0);
    CHECK(sys_close(static_cast<uint64_t>(sv[1])) == 0);

    (void)proc->address_space().unmap_user_page(USER_PAGE);
    if (Kernel::MM::page_ref_count(user_paddr) > 1U) {
        Kernel::MM::page_put(user_paddr);
    }
    Kernel::MM::free_frame(user_paddr);
    Kernel::Process::Process::set_current(prev_proc);
    Kernel::Process::Process::destroy(*proc);
    vfs_reset();
}
