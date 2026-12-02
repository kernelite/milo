// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/log.hpp"
#include "fs/File.hpp"
#include "fs/Vfs.hpp"
#include "fs/VfsTypes.hpp"
#include "mm/pfa.hpp"
#include "net/af_unix.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"
#include "uapi/socket.hpp"
#include "uapi/sys.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Kernel::Shell::Tests {

namespace {

linux_sockaddr_un make_shell_sun(const char* path) noexcept {
    linux_sockaddr_un sun{};
    sun.sun_family = static_cast<linux_sa_family_t>(Kernel::UAPI::AF_UNIX);
    if (path != nullptr) {
        size_t idx = 0U;
        while (idx + 1U < sizeof(sun.sun_path) && path[idx] != '\0') {
            sun.sun_path[idx] = path[idx];
            ++idx;
        }
        sun.sun_path[idx] = '\0';
    }
    return sun;
}

} // namespace

void cmd_test_af_unix() noexcept {
    Kernel::Log::info(kTestTag, "Running AF_UNIX & VFS S_IFSOCK Kernel Shell Suite...");

    const size_t free_before = Kernel::MM::pfa_free_pages_count();

    // 1. vfs_mknod S_IFSOCK on /tmp vs rootfs read-only rejection
    const int32_t ro_rc =
        Kernel::FS::vfs_mknod("/shell_ro.sock", Kernel::FS::kModeSock | 0660U, 0ULL);
    const int32_t mk_rc =
        Kernel::FS::vfs_mknod("/tmp/shell_af_unix.sock", Kernel::FS::kModeSock | 0660U, 0ULL);
    const int32_t dup_rc =
        Kernel::FS::vfs_mknod("/tmp/shell_af_unix.sock", Kernel::FS::kModeSock | 0660U, 0ULL);
    assert_test(ro_rc == Kernel::FS::kErofs && mk_rc == Kernel::FS::kOk &&
                    dup_rc == Kernel::FS::kEexist,
                "vfs_mknod enforces -EROFS on rootfs, creates S_IFSOCK on /tmp, and rejects "
                "duplicates with -EEXIST");

    Kernel::FS::Dentry* sock_dentry = nullptr;
    const bool stat_ok = (Kernel::FS::vfs_namei("/tmp/shell_af_unix.sock", nullptr, &sock_dentry,
                                                false) == Kernel::FS::kOk) &&
                         sock_dentry != nullptr && sock_dentry->get_inode() != nullptr &&
                         sock_dentry->get_inode()->is_sock();
    if (sock_dentry != nullptr) {
        sock_dentry->release();
    }
    assert_test(stat_ok,
                "Bound /tmp/shell_af_unix.sock inode reports S_IFSOCK (is_sock() == true)");
    (void)Kernel::FS::vfs_unlink("/tmp/shell_af_unix.sock");

    // 2. SOCK_STREAM bind/listen/connect/accept + unlink survival
    const linux_sockaddr_un addr = make_shell_sun("/tmp/shell_stream.sock");
    auto* const listener = new (std::nothrow)
        Kernel::Net::UnixSocket(Kernel::UAPI::AF_UNIX, Kernel::UAPI::SOCK_STREAM);
    auto* const client = new (std::nothrow)
        Kernel::Net::UnixSocket(Kernel::UAPI::AF_UNIX, Kernel::UAPI::SOCK_STREAM);
    Kernel::Net::UnixSocket* accepted = nullptr;

    const bool stream_ok =
        (listener != nullptr && client != nullptr) && (listener->bind(addr) == Kernel::FS::kOk) &&
        (listener->listen(4) == Kernel::FS::kOk) &&
        (client->connect(addr, true) == Kernel::FS::kOk) &&
        (listener->accept(accepted, true) == Kernel::FS::kOk) && (accepted != nullptr);

    assert_test(stream_ok, "AF_UNIX SOCK_STREAM bind/listen/connect/accept succeeded");

    if (stream_ok) {
        const int32_t unlink_rc = Kernel::FS::vfs_unlink("/tmp/shell_stream.sock");
        auto* const after_unlink = new (std::nothrow)
            Kernel::Net::UnixSocket(Kernel::UAPI::AF_UNIX, Kernel::UAPI::SOCK_STREAM);
        const int32_t late_rc =
            (after_unlink != nullptr) ? after_unlink->connect(addr, true) : Kernel::FS::kEnomem;
        if (after_unlink != nullptr) {
            after_unlink->close_endpoint();
            after_unlink->release();
        }

        static constexpr char kMsg[] = "milo-af-unix";
        constexpr size_t kMsgLen = sizeof(kMsg) - 1U;
        char rx_buf[32]{};
        const int64_t wrote = client->stream_write(kMsg, kMsgLen, true, true);
        const int64_t read_n = accepted->stream_read(rx_buf, sizeof(rx_buf), true);
        const bool payload_ok =
            (read_n == static_cast<int64_t>(kMsgLen)) && (std::memcmp(rx_buf, kMsg, kMsgLen) == 0);
        if (unlink_rc != Kernel::FS::kOk) {
            Kernel::Log::error(kTestTag, "AF_UNIX shell test: vfs_unlink failed ({})", unlink_rc);
        }
        if (late_rc != Kernel::FS::kEnoent) {
            Kernel::Log::error(kTestTag,
                               "AF_UNIX shell test: late connect returned {} (expected {})",
                               late_rc, Kernel::FS::kEnoent);
        }
        if (wrote != static_cast<int64_t>(kMsgLen)) {
            Kernel::Log::error(kTestTag, "AF_UNIX shell test: stream_write returned {}", wrote);
        }
        if (!payload_ok) {
            Kernel::Log::error(kTestTag, "AF_UNIX shell test: stream_read payload mismatch (n={})",
                               read_n);
        }
        const bool ok = (unlink_rc == Kernel::FS::kOk) && (late_rc == Kernel::FS::kEnoent) &&
                        (wrote == static_cast<int64_t>(kMsgLen)) && payload_ok;
        assert_test(ok, "Unlinked socket path rejects new connect (-ENOENT) while connected stream "
                        "transfers payload");
    }

    if (accepted != nullptr) {
        accepted->close_endpoint();
        accepted->release();
    }
    if (client != nullptr) {
        client->close_endpoint();
        client->release();
    }
    if (listener != nullptr) {
        listener->close_endpoint();
        listener->release();
    }
    (void)Kernel::FS::vfs_unlink("/tmp/shell_stream.sock");

    // 3. SOCK_DGRAM datagram & poll check
    const linux_sockaddr_un dgram_addr = make_shell_sun("/tmp/shell_dgram.sock");
    auto* const dgram_srv =
        new (std::nothrow) Kernel::Net::UnixSocket(Kernel::UAPI::AF_UNIX, Kernel::UAPI::SOCK_DGRAM);
    auto* const dgram_cli =
        new (std::nothrow) Kernel::Net::UnixSocket(Kernel::UAPI::AF_UNIX, Kernel::UAPI::SOCK_DGRAM);
    bool dgram_ok = false;
    if (dgram_srv != nullptr && dgram_cli != nullptr &&
        dgram_srv->bind(dgram_addr) == Kernel::FS::kOk) {
        static constexpr char kDgram[] = "pkt-42";
        constexpr size_t kDgramLen = sizeof(kDgram) - 1U;
        char dgram_out[32]{};
        linux_sockaddr_un sender{};
        const int64_t sent =
            dgram_cli->dgram_sendto(kDgram, kDgramLen, &dgram_addr, true, true, true);
        const auto revents = static_cast<uint16_t>(dgram_srv->poll(Kernel::UAPI::POLLIN));
        const int64_t recvd =
            dgram_srv->dgram_recvfrom(dgram_out, sizeof(dgram_out), &sender, true);
        dgram_ok = (sent == static_cast<int64_t>(kDgramLen)) &&
                   ((revents & static_cast<uint16_t>(Kernel::UAPI::POLLIN)) != 0U) &&
                   (recvd == static_cast<int64_t>(kDgramLen)) &&
                   (std::memcmp(dgram_out, kDgram, kDgramLen) == 0);
    }
    assert_test(dgram_ok, "AF_UNIX SOCK_DGRAM sendto/poll/recvfrom preserved message boundary");

    if (dgram_cli != nullptr) {
        dgram_cli->close_endpoint();
        dgram_cli->release();
    }
    if (dgram_srv != nullptr) {
        dgram_srv->close_endpoint();
        dgram_srv->release();
    }
    (void)Kernel::FS::vfs_unlink("/tmp/shell_dgram.sock");

    assert_test(Kernel::MM::pfa_free_pages_count() == free_before,
                "AF_UNIX shell test reclaimed all physical frames");
}

} // namespace Kernel::Shell::Tests