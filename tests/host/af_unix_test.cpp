// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/Vfs.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "fs/tmpfs/tmpfs.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "net/af_unix.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/fs.hpp"
#include "uapi/socket.hpp"
#include "uapi/sys.hpp"

#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>
#include <string_view>

namespace {

using namespace Kernel::FS;
using namespace Kernel::Net;

linux_sockaddr_un make_sun(std::string_view path) noexcept {
    linux_sockaddr_un sun{};
    sun.sun_family = static_cast<linux_sa_family_t>(Kernel::UAPI::AF_UNIX);
    const size_t copy_len =
        (path.size() < sizeof(sun.sun_path) - 1U) ? path.size() : (sizeof(sun.sun_path) - 1U);
    std::memcpy(sun.sun_path, path.data(), copy_len);
    sun.sun_path[copy_len] = '\0';
    return sun;
}

void init_af_unix_test_env() noexcept {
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
    tmpfs_reset();
    UnixSocket::reset_registry();

    REQUIRE(rootfs_mount_cpio(nullptr, 0U) == kOk);
    REQUIRE(tmpfs_init_and_mount() == kOk);
}

} // namespace

TEST_CASE("Socket UAPI structs match Linux AArch64 LP64 ABI sizes and offsets", "[af_unix][uapi]") {
    CHECK(sizeof(linux_sockaddr_un) == 110U);
    CHECK(offsetof(linux_sockaddr_un, sun_family) == 0U);
    CHECK(offsetof(linux_sockaddr_un, sun_path) == 2U);

    CHECK(sizeof(linux_msghdr) == 56U);
    CHECK(offsetof(linux_msghdr, msg_name) == 0U);
    CHECK(offsetof(linux_msghdr, msg_namelen) == 8U);
    CHECK(offsetof(linux_msghdr, msg_iov) == 16U);
    CHECK(offsetof(linux_msghdr, msg_iovlen) == 24U);
    CHECK(offsetof(linux_msghdr, msg_control) == 32U);
    CHECK(offsetof(linux_msghdr, msg_controllen) == 40U);
    CHECK(offsetof(linux_msghdr, msg_flags) == 48U);

    CHECK(sizeof(linux_cmsghdr) == 16U);
    CHECK(offsetof(linux_cmsghdr, cmsg_len) == 0U);
    CHECK(offsetof(linux_cmsghdr, cmsg_level) == 8U);
    CHECK(offsetof(linux_cmsghdr, cmsg_type) == 12U);
}

TEST_CASE("vfs_mknod_at creates S_IFSOCK on tmpfs, rejects rootfs/collision, and reports DT_SOCK",
          "[af_unix][vfs][tmpfs]") {
    init_af_unix_test_env();

    CHECK(vfs_mknod("/ro.sock", kModeSock | 0660U, 0ULL) == kErofs);

    REQUIRE(vfs_mknod("/tmp/wayland-0", kModeSock | 0660U, 0ULL) == kOk);
    CHECK(vfs_mknod("/tmp/wayland-0", kModeSock | 0660U, 0ULL) == kEexist);

    Dentry* dentry = nullptr;
    REQUIRE(vfs_namei("/tmp/wayland-0", nullptr, &dentry, false) == kOk);
    REQUIRE(dentry != nullptr);
    REQUIRE(dentry->get_inode() != nullptr);
    CHECK(dentry->get_inode()->is_sock());
    CHECK((dentry->get_inode()->get_mode() & kModeTypeMask) == kModeSock);

    const linux_stat st = Kernel::Syscalls::inode_to_linux_stat(*dentry->get_inode());
    CHECK((st.st_mode & kModeTypeMask) == kModeSock);
    dentry->release();

    File* tmp_dir = nullptr;
    REQUIRE(vfs_open("/tmp", kOpenReadOnly | kOpenDirectory, 0U, &tmp_dir) == kOk);
    DirEntryInfo info{};
    bool saw_sock = false;
    while (vfs_readdir(tmp_dir, &info) == kOk) {
        if (std::string_view(info.name) == "wayland-0") {
            saw_sock = true;
            CHECK(info.type == kModeSock);
        }
    }
    CHECK(saw_sock);
    REQUIRE(vfs_close(tmp_dir) == kOk);

    REQUIRE(vfs_unlink("/tmp/wayland-0") == kOk);
    CHECK(vfs_namei("/tmp/wayland-0", nullptr, &dentry, false) == kEnoent);
    vfs_reset();
}

TEST_CASE("UnixSocket SOCK_STREAM bind/listen/connect/accept, unlink survival, and listener close",
          "[af_unix][stream]") {
    init_af_unix_test_env();
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();
    const size_t baseline_slabs = Kernel::MM::heap_get_stats().slab_pages;

    const linux_sockaddr_un sock_addr = make_sun("/tmp/test.sock");

    auto* const listener = new UnixSocket(Kernel::UAPI::AF_UNIX, Kernel::UAPI::SOCK_STREAM);
    REQUIRE(listener->bind(sock_addr) == kOk);
    CHECK(listener->bind(sock_addr) == kEinval);
    REQUIRE(listener->listen(4) == kOk);

    UnixSocket* accepted = nullptr;
    CHECK(listener->accept(accepted, /*nonblock=*/true) == kEagain);

    auto* const client = new UnixSocket(Kernel::UAPI::AF_UNIX, Kernel::UAPI::SOCK_STREAM);
    REQUIRE(client->connect(sock_addr, /*nonblock=*/true) == kOk);

    REQUIRE(listener->accept(accepted, /*nonblock=*/true) == kOk);
    REQUIRE(accepted != nullptr);

    REQUIRE(vfs_unlink("/tmp/test.sock") == kOk);
    auto* const late_client = new UnixSocket(Kernel::UAPI::AF_UNIX, Kernel::UAPI::SOCK_STREAM);
    CHECK(late_client->connect(sock_addr, /*nonblock=*/true) == kEnoent);
    late_client->close_endpoint();
    late_client->release();

    const std::string_view ping = "ping-from-client";
    REQUIRE(client->stream_write(ping.data(), ping.size(), /*nonblock=*/true,
                                 /*nosignal=*/true) == static_cast<int64_t>(ping.size()));

    char rx[32]{};
    REQUIRE(accepted->stream_read(rx, sizeof(rx), /*nonblock=*/true) ==
            static_cast<int64_t>(ping.size()));
    CHECK(std::string_view(rx, ping.size()) == ping);

    const std::string_view pong = "pong-from-server";
    REQUIRE(accepted->stream_write(pong.data(), pong.size(), /*nonblock=*/true,
                                   /*nosignal=*/true) == static_cast<int64_t>(pong.size()));
    REQUIRE(client->stream_read(rx, sizeof(rx), /*nonblock=*/true) ==
            static_cast<int64_t>(pong.size()));
    CHECK(std::string_view(rx, pong.size()) == pong);

    accepted->close_endpoint();
    accepted->release();
    CHECK(client->stream_read(rx, sizeof(rx), /*nonblock=*/true) == 0);
    CHECK(client->stream_write("x", 1U, /*nonblock=*/true, /*nosignal=*/true) == kEpipe);

    client->close_endpoint();
    client->release();
    listener->close_endpoint();
    listener->release();

    const linux_sockaddr_un sock_addr2 = make_sun("/tmp/test2.sock");
    auto* const listener2 = new UnixSocket(Kernel::UAPI::AF_UNIX, Kernel::UAPI::SOCK_STREAM);
    REQUIRE(listener2->bind(sock_addr2) == kOk);
    REQUIRE(listener2->listen(4) == kOk);

    auto* const pending_client = new UnixSocket(Kernel::UAPI::AF_UNIX, Kernel::UAPI::SOCK_STREAM);
    REQUIRE(pending_client->connect(sock_addr2, /*nonblock=*/true) == kOk);
    CHECK(pending_client->connect(sock_addr2, /*nonblock=*/true) == kEagain);

    listener2->close_endpoint();
    listener2->release();
    CHECK(pending_client->connect(sock_addr2, /*nonblock=*/true) == kEconnrefused);

    pending_client->close_endpoint();
    pending_client->release();
    (void)vfs_unlink("/tmp/test2.sock");

    vfs_reset();
    const size_t final_free = Kernel::MM::pfa_free_pages_count();
    const size_t final_slabs = Kernel::MM::heap_get_stats().slab_pages;
    CHECK((final_free + final_slabs) == (baseline_free + baseline_slabs));
}

TEST_CASE("UnixSocket SOCK_DGRAM connected/unconnected transfers, O_NONBLOCK, and poll",
          "[af_unix][dgram][nonblock][poll]") {
    init_af_unix_test_env();
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();
    const size_t baseline_slabs = Kernel::MM::heap_get_stats().slab_pages;

    const linux_sockaddr_un srv_addr = make_sun("/tmp/dgram_nb.sock");
    auto* const srv = new UnixSocket(Kernel::UAPI::AF_UNIX, Kernel::UAPI::SOCK_DGRAM);
    auto* const cli = new UnixSocket(Kernel::UAPI::AF_UNIX, Kernel::UAPI::SOCK_DGRAM);

    REQUIRE(srv->bind(srv_addr) == kOk);
    CHECK((static_cast<uint16_t>(srv->poll(Kernel::UAPI::POLLOUT)) &
           static_cast<uint16_t>(Kernel::UAPI::POLLOUT)) != 0U);
    CHECK((static_cast<uint16_t>(srv->poll(Kernel::UAPI::POLLIN)) &
           static_cast<uint16_t>(Kernel::UAPI::POLLIN)) == 0U);

    char rx_buf[32]{};
    linux_sockaddr_un sender_addr{};
    CHECK(srv->dgram_recvfrom(rx_buf, sizeof(rx_buf), &sender_addr, /*nonblock=*/true) == kEagain);

    REQUIRE(cli->dgram_sendto("m1", 2U, &srv_addr, true, /*nonblock=*/true, /*nosignal=*/true) ==
            2);
    CHECK((static_cast<uint16_t>(srv->poll(Kernel::UAPI::POLLIN)) &
           static_cast<uint16_t>(Kernel::UAPI::POLLIN)) != 0U);
    CHECK(srv->dgram_recvfrom(rx_buf, 1U, &sender_addr, /*nonblock=*/true) == kEmsgsize);
    CHECK(srv->dgram_recvfrom(rx_buf, sizeof(rx_buf), &sender_addr, /*nonblock=*/true) == 2);
    CHECK(std::string_view(rx_buf, 2) == "m1");

    UnixSocket* dg_a = nullptr;
    UnixSocket* dg_b = nullptr;
    REQUIRE(UnixSocket::create_socketpair(Kernel::UAPI::SOCK_DGRAM, dg_a, dg_b) == kOk);
    File* dg_file_a = nullptr;
    File* dg_file_b = nullptr;
    REQUIRE(UnixSocket::create_file(dg_a, kOpenReadWrite | kOpenNonBlock, &dg_file_a) == kOk);
    REQUIRE(UnixSocket::create_file(dg_b, kOpenReadWrite | kOpenNonBlock, &dg_file_b) == kOk);
    dg_a->release();
    dg_b->release();

    REQUIRE(vfs_write(dg_file_a, "first", 5U) == 5);
    REQUIRE(vfs_write(dg_file_a, "second", 6U) == 6);
    CHECK((static_cast<uint16_t>(dg_file_b->poll(Kernel::UAPI::POLLIN)) &
           static_cast<uint16_t>(Kernel::UAPI::POLLIN)) != 0U);

    char too_small[3]{};
    CHECK(vfs_read(dg_file_b, too_small, sizeof(too_small)) == kEmsgsize);

    char out[16]{};
    CHECK(vfs_read(dg_file_b, out, sizeof(out)) == 5);
    CHECK(std::string_view(out, 5) == "first");
    CHECK(vfs_read(dg_file_b, out, sizeof(out)) == 6);
    CHECK(std::string_view(out, 6) == "second");
    CHECK(vfs_read(dg_file_b, out, sizeof(out)) == kEagain);

    REQUIRE(vfs_close(dg_file_a) == kOk);
    const auto dg_req = static_cast<int16_t>(static_cast<uint32_t>(Kernel::UAPI::POLLOUT) |
                                             static_cast<uint32_t>(Kernel::UAPI::POLLERR) |
                                             static_cast<uint32_t>(Kernel::UAPI::POLLHUP));
    const auto dg_revents = static_cast<uint16_t>(dg_file_b->poll(dg_req));
    CHECK((dg_revents & static_cast<uint16_t>(Kernel::UAPI::POLLHUP)) != 0U);
    CHECK((dg_revents & static_cast<uint16_t>(Kernel::UAPI::POLLERR)) != 0U);
    REQUIRE(vfs_close(dg_file_b) == kOk);

    cli->close_endpoint();
    cli->release();
    srv->close_endpoint();
    srv->release();
    (void)vfs_unlink("/tmp/dgram_nb.sock");

    vfs_reset();
    const size_t final_free = Kernel::MM::pfa_free_pages_count();
    const size_t final_slabs = Kernel::MM::heap_get_stats().slab_pages;
    CHECK((final_free + final_slabs) == (baseline_free + baseline_slabs));
}

TEST_CASE("UnixSocket abstract namespace, shutdown, and error paths", "[net][af_unix][edge]") {
    init_af_unix_test_env();

    auto* const srv = new UnixSocket(Kernel::UAPI::AF_UNIX, Kernel::UAPI::SOCK_STREAM);
    auto* const cli = new UnixSocket(Kernel::UAPI::AF_UNIX, Kernel::UAPI::SOCK_STREAM);
    REQUIRE(srv != nullptr);
    REQUIRE(cli != nullptr);

    // Abstract socket address (@milo_abs) -> EADDRNOTAVAIL; filesystem path -> OK
    linux_sockaddr_un abs_addr{};
    abs_addr.sun_family = static_cast<uint16_t>(Kernel::UAPI::AF_UNIX);
    std::memcpy(abs_addr.sun_path, "\0milo_abs", 9U);
    CHECK(srv->bind(abs_addr) == kEaddrnotavail);

    linux_sockaddr_un fs_addr{};
    fs_addr.sun_family = static_cast<uint16_t>(Kernel::UAPI::AF_UNIX);
    std::memcpy(fs_addr.sun_path, "/tmp/milo_edge.sock", 20U);
    CHECK(srv->bind(fs_addr) == kOk);
    CHECK(srv->listen(2) == kOk);

    // Duplicate bind fails with EADDRINUSE
    auto* const dup_srv = new UnixSocket(Kernel::UAPI::AF_UNIX, Kernel::UAPI::SOCK_STREAM);
    REQUIRE(dup_srv != nullptr);
    CHECK(dup_srv->bind(fs_addr) == kEaddrinuse);
    dup_srv->close_endpoint();
    dup_srv->release();

    CHECK(cli->connect(fs_addr, true) == kOk);
    UnixSocket* acc = nullptr;
    CHECK(srv->accept(acc, true) == kOk);
    REQUIRE(acc != nullptr);

    const char msg[] = "unix-ok";
    CHECK(cli->stream_write(msg, sizeof(msg) - 1U, true, false) ==
          static_cast<int64_t>(sizeof(msg) - 1U));
    char drain_buf[16]{};
    CHECK(acc->stream_read(drain_buf, sizeof(drain_buf), true) ==
          static_cast<int64_t>(sizeof(msg) - 1U));
    CHECK(std::memcmp(drain_buf, msg, sizeof(msg) - 1U) == 0);

    // shutdown_rw(SHUT_WR) -> EPIPE on further send, EOF on peer recv
    CHECK(cli->shutdown_rw(Kernel::UAPI::SHUT_WR) == kOk);
    CHECK(cli->stream_write(msg, 1U, true, false) == kEpipe);
    CHECK(acc->stream_read(drain_buf, sizeof(drain_buf), true) == 0);

    acc->close_endpoint();
    acc->release();
    cli->close_endpoint();
    cli->release();
    srv->close_endpoint();
    srv->release();
    vfs_reset();
}