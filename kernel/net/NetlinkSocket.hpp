// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "fs/File.hpp"
#include "process/wait_queue.hpp"
#include "uapi/socket.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace Kernel::Net {

inline constexpr size_t kMaxNetlinkSockets = 32U;
inline constexpr size_t kNlMaxQueuedMsgs = 16U;
inline constexpr size_t kNlMaxMsgBytes = 1024U;

struct NetlinkMessage {
    uint32_t src_pid{0U};
    uint32_t src_groups{0U};
    size_t len{0U};
    uint8_t data[kNlMaxMsgBytes]{};
};

class NetlinkSocket final {
  public:
    NetlinkSocket(int32_t type, int32_t protocol) noexcept;
    ~NetlinkSocket() noexcept;

    NetlinkSocket(const NetlinkSocket&) = delete;
    NetlinkSocket& operator=(const NetlinkSocket&) = delete;
    NetlinkSocket(NetlinkSocket&&) = delete;
    NetlinkSocket& operator=(NetlinkSocket&&) = delete;

    void retain() noexcept;
    void release() noexcept;
    [[nodiscard]] uint32_t ref_count() const noexcept {
        return m_refs.load(std::memory_order_acquire);
    }

    [[nodiscard]] int32_t sock_type() const noexcept { return m_type; }
    [[nodiscard]] int32_t protocol() const noexcept { return m_protocol; }
    [[nodiscard]] uint32_t port_id() const noexcept { return m_port_id; }
    [[nodiscard]] uint32_t groups() const noexcept { return m_groups; }

    [[nodiscard]] int32_t bind(const linux_sockaddr_nl& addr) noexcept;
    [[nodiscard]] int32_t getsockname(linux_sockaddr_nl& out_addr) const noexcept;
    [[nodiscard]] int32_t shutdown_rw(int32_t how) noexcept;
    void close_endpoint() noexcept;

    [[nodiscard]] int64_t send_msg(const void* data, size_t len, const linux_sockaddr_nl* dest,
                                   bool has_dest, bool nonblock) noexcept;
    [[nodiscard]] int64_t recv_msg(void* dst, size_t max_len, linux_sockaddr_nl* out_src,
                                   bool nonblock) noexcept;
    [[nodiscard]] int16_t poll(int16_t events) const noexcept;

    static void broadcast_uevent(uint32_t group_mask, const void* data, size_t len) noexcept;
    static void broadcast_device_uevent(const char* devpath, const char* subsystem,
                                        const char* devname = nullptr) noexcept;
    static void reset_registry() noexcept;

    [[nodiscard]] static int32_t create_file(NetlinkSocket* sock, uint32_t open_flags,
                                             Kernel::FS::File** out_file) noexcept;

  private:
    struct RxQueue {
        size_t head{0U};
        size_t tail{0U};
        size_t count{0U};
        NetlinkMessage msgs[kNlMaxQueuedMsgs]{};
    };

    void enqueue_msg(uint32_t src_pid, uint32_t src_groups, const void* data, size_t len) noexcept;
    [[nodiscard]] int64_t handle_route_request(const uint8_t* data, size_t len) noexcept;
    void enqueue_nlmsg_done(uint32_t seq) noexcept;
    void enqueue_nlmsg_error(const linux_nlmsghdr& req, int32_t err) noexcept;
    void enqueue_link_dump(uint32_t seq, bool multi) noexcept;
    void enqueue_addr_dump(uint32_t seq, bool multi) noexcept;

    static void register_socket(NetlinkSocket* sock) noexcept;
    static void unregister_socket(const NetlinkSocket* sock) noexcept;

    std::atomic<uint32_t> m_refs{1U};
    int32_t m_type{0};
    int32_t m_protocol{0};
    uint32_t m_port_id{0U};
    uint32_t m_groups{0U};
    bool m_bound{false};
    bool m_read_shutdown{false};
    bool m_write_shutdown{false};

    RxQueue* m_rx_queue{nullptr};
    Kernel::Process::WaitQueue m_read_wq;
};

[[nodiscard]] const Kernel::FS::FileOperations& netlink_socket_file_ops() noexcept;

} // namespace Kernel::Net
