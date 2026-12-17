// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "core/KernelHandle.hpp"
#include "fs/File.hpp"
#include "fs/Inode.hpp"
#include "fs/VfsTypes.hpp"
#include "process/wait_queue.hpp"
#include "uapi/socket.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace Kernel::Net {

inline constexpr size_t kUnixStreamBufSize = 8192U;
inline constexpr size_t kUnixMaxBacklog = 16U;
inline constexpr size_t kUnixMaxDgrams = 64U;
inline constexpr size_t kUnixMaxDgramPayload = 2048U;
inline constexpr size_t kUnixMaxBoundSockets = 64U;
inline constexpr size_t kUnixMaxRightsPerMsg = 16U;
inline constexpr size_t kUnixMaxRightsBatches = 16U;

struct UnixRightsBatch {
    Kernel::Core::KernelHandle* files[kUnixMaxRightsPerMsg]{};
    size_t count{0U};
    uint64_t byte_pos{0ULL};
};

enum class UnixSocketState : uint8_t {
    Unbound = 0U,
    Bound = 1U,
    Listening = 2U,
    Connected = 3U,
    Closed = 4U,
};

struct UnixDgramMessage {
    linux_sockaddr_un sender_addr{};
    size_t len{0U};
    uint8_t data[kUnixMaxDgramPayload]{};
    UnixRightsBatch rights{};
};

class UnixSocket final {
  public:
    UnixSocket(int32_t domain, int32_t type) noexcept;
    ~UnixSocket() noexcept = default;

    UnixSocket(const UnixSocket&) = delete;
    UnixSocket& operator=(const UnixSocket&) = delete;
    UnixSocket(UnixSocket&&) = delete;
    UnixSocket& operator=(UnixSocket&&) = delete;

    void retain() noexcept;
    void release() noexcept;
    [[nodiscard]] uint32_t ref_count() const noexcept {
        return m_refs.load(std::memory_order_acquire);
    }

    [[nodiscard]] int32_t domain() const noexcept { return m_domain; }
    [[nodiscard]] int32_t sock_type() const noexcept { return m_type; }
    [[nodiscard]] UnixSocketState state() const noexcept { return m_state; }

    [[nodiscard]] const linux_sockaddr_un& bound_addr() const noexcept { return m_bound_addr; }
    [[nodiscard]] const linux_sockaddr_un& peer_addr() const noexcept { return m_peer_addr; }
    [[nodiscard]] UnixSocket* peer_socket() const noexcept { return m_peer; }

    [[nodiscard]] int32_t bind(const linux_sockaddr_un& addr,
                               Kernel::FS::Dentry* cwd = nullptr) noexcept;
    [[nodiscard]] int32_t listen(int32_t backlog) noexcept;
    [[nodiscard]] int32_t connect(const linux_sockaddr_un& addr, bool nonblock,
                                  Kernel::FS::Dentry* cwd = nullptr) noexcept;
    [[nodiscard]] int32_t accept(UnixSocket*& out_accepted, bool nonblock) noexcept;
    [[nodiscard]] int32_t shutdown_rw(int32_t how) noexcept;
    void close_endpoint() noexcept;

    [[nodiscard]] int64_t stream_read(void* dst, size_t count, bool nonblock) noexcept;
    [[nodiscard]] int64_t stream_read_with_rights(void* dst, size_t count, bool nonblock,
                                                  UnixRightsBatch* out_rights) noexcept;
    [[nodiscard]] int64_t stream_write(const void* src, size_t count, bool nonblock,
                                       bool nosignal) noexcept;
    [[nodiscard]] int64_t stream_write_with_rights(const void* src, size_t count, bool nonblock,
                                                   bool nosignal,
                                                   UnixRightsBatch* in_rights) noexcept;

    [[nodiscard]] int64_t dgram_sendto(const void* src, size_t len,
                                       const linux_sockaddr_un* dest_addr, bool has_dest,
                                       bool nonblock, bool nosignal,
                                       Kernel::FS::Dentry* cwd = nullptr,
                                       UnixRightsBatch* in_rights = nullptr) noexcept;
    [[nodiscard]] int64_t dgram_recvfrom(void* dst, size_t max_len, linux_sockaddr_un* out_src_addr,
                                         bool nonblock,
                                         UnixRightsBatch* out_rights = nullptr) noexcept;

    [[nodiscard]] int16_t poll(int16_t events) const noexcept;
    [[nodiscard]] uint64_t event_epoch() const noexcept;

    // Registry helpers binding a VFS socket Inode to an active UnixSocket.
    static void register_bound_inode(Kernel::FS::Inode* inode, UnixSocket* sock) noexcept;
    static void unregister_bound_inode(Kernel::FS::Inode* inode, const UnixSocket* sock) noexcept;
    [[nodiscard]] static UnixSocket* lookup_bound_inode(const Kernel::FS::Inode* inode) noexcept;
    static void reset_registry() noexcept;

    // Creates a pair of connected UnixSockets (for SOCK_STREAM or SOCK_DGRAM).
    [[nodiscard]] static int32_t create_socketpair(int32_t type, UnixSocket*& out_a,
                                                   UnixSocket*& out_b) noexcept;

    // Wraps a UnixSocket in a refcounted anonymous FS::File backed by kUnixSocketFileOps.
    [[nodiscard]] static int32_t create_file(UnixSocket* sock, uint32_t open_flags,
                                             Kernel::FS::File** out_file) noexcept;

  private:
    struct StreamRing {
        size_t head{0U};
        size_t tail{0U};
        size_t count{0U};
        uint64_t total_written{0ULL};
        uint64_t total_read{0ULL};
        bool peer_closed{false};
        bool write_shutdown{false};
        bool heap_allocated{false};
        uint32_t refs{0U};
        uint8_t buf[kUnixStreamBufSize]{};
        UnixRightsBatch rights_queue[kUnixMaxRightsBatches]{};
        size_t rights_head{0U};
        size_t rights_tail{0U};
        size_t rights_count{0U};
    };

    struct DgramQueue {
        size_t head{0U};
        size_t tail{0U};
        size_t count{0U};
        bool closed{false};
        bool read_shutdown{false};
        bool write_shutdown{false};
        UnixDgramMessage slots[kUnixMaxDgrams]{};
    };

    void attach_connected_pair(UnixSocket* peer, StreamRing* inbound,
                               StreamRing* outbound) noexcept;
    void enqueue_pending_connection(UnixSocket* client) noexcept;
    void wake_all_waiters() noexcept;

    std::atomic<uint32_t> m_refs{1U};
    int32_t m_domain{Kernel::UAPI::AF_UNIX};
    int32_t m_type{Kernel::UAPI::SOCK_STREAM};
    UnixSocketState m_state{UnixSocketState::Unbound};

    Kernel::FS::Inode* m_bound_inode{nullptr};
    linux_sockaddr_un m_bound_addr{};
    linux_sockaddr_un m_peer_addr{};

    // SOCK_STREAM peer & ring state
    UnixSocket* m_peer{nullptr};
    StreamRing* m_rx_ring{nullptr};
    StreamRing* m_tx_ring{nullptr};
    StreamRing m_owned_ring_a{};
    StreamRing m_owned_ring_b{};
    bool m_owns_rings{false};

    // SOCK_STREAM listen backlog & handshake state
    UnixSocket* m_backlog[kUnixMaxBacklog]{};
    size_t m_backlog_head{0U};
    size_t m_backlog_tail{0U};
    size_t m_backlog_count{0U};
    size_t m_backlog_max{kUnixMaxBacklog};
    bool m_connect_pending{false};
    bool m_connect_accepted{false};
    int32_t m_connect_error{0};

    // SOCK_DGRAM mailbox state
    DgramQueue m_dgram{};

    Process::WaitQueue m_read_wq;
    Process::WaitQueue m_write_wq;
    Process::WaitQueue m_accept_wq;
    Process::WaitQueue m_connect_wq;
};

[[nodiscard]] const Kernel::FS::FileOperations& unix_socket_file_ops() noexcept;

} // namespace Kernel::Net