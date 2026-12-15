// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "fs/File.hpp"
#include "net/Ipv4Stack.hpp"
#include "process/wait_queue.hpp"
#include "uapi/socket.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace Kernel::Net {

inline constexpr size_t kInetStreamBufSize = 65535U;
inline constexpr size_t kInetMaxBacklog = 16U;
inline constexpr size_t kInetMaxDgrams = 16U;
inline constexpr size_t kInetMaxDgramPayload = 1500U;
inline constexpr size_t kMaxInetSockets = 64U;
inline constexpr size_t kInetMaxRetxSegments = 16U;
inline constexpr uint32_t kTcpInitialRtoMs = 200U;
inline constexpr uint32_t kTcpMaxRtoMs = 8000U;
inline constexpr uint8_t kTcpMaxRetries = 5U;
inline constexpr uint64_t kTcpTimeWaitNs = 2'000'000'000ULL;

enum class InetSocketState : uint8_t {
    Closed = 0U,
    Bound = 1U,
    Listen = 2U,
    SynSent = 3U,
    SynReceived = 4U,
    Established = 5U,
    FinWait1 = 6U,
    FinWait2 = 7U,
    CloseWait = 8U,
    LastAck = 9U,
    TimeWait = 10U,
};

struct InetDgramMessage {
    uint32_t src_ip{0U};
    uint16_t src_port{0U};
    size_t len{0U};
    uint8_t data[kInetMaxDgramPayload]{};
};

class InetSocket final {
  public:
    InetSocket(int32_t type, int32_t protocol, int32_t domain = Kernel::UAPI::AF_INET) noexcept;
    ~InetSocket() noexcept;

    InetSocket(const InetSocket&) = delete;
    InetSocket& operator=(const InetSocket&) = delete;
    InetSocket(InetSocket&&) = delete;
    InetSocket& operator=(InetSocket&&) = delete;

    void retain() noexcept;
    void release() noexcept;
    [[nodiscard]] uint32_t ref_count() const noexcept {
        return m_refs.load(std::memory_order_acquire);
    }

    [[nodiscard]] int32_t domain() const noexcept { return m_domain; }
    [[nodiscard]] int32_t sock_type() const noexcept { return m_type; }
    [[nodiscard]] int32_t protocol() const noexcept { return m_protocol; }
    [[nodiscard]] InetSocketState state() const noexcept { return m_state; }

    [[nodiscard]] int32_t bind(const linux_sockaddr_in& addr) noexcept;
    [[nodiscard]] int32_t bind6(const linux_sockaddr_in6& addr) noexcept;
    [[nodiscard]] int32_t listen(int32_t backlog) noexcept;
    [[nodiscard]] int32_t connect(const linux_sockaddr_in& addr, bool nonblock) noexcept;
    [[nodiscard]] int32_t connect6(const linux_sockaddr_in6& addr, bool nonblock) noexcept;
    [[nodiscard]] int32_t accept(InetSocket*& out_accepted, bool nonblock) noexcept;
    [[nodiscard]] int32_t shutdown_rw(int32_t how) noexcept;
    void close_endpoint() noexcept;

    [[nodiscard]] int32_t getsockname(linux_sockaddr_in& out_addr) const noexcept;
    [[nodiscard]] int32_t getsockname6(linux_sockaddr_in6& out_addr) const noexcept;
    [[nodiscard]] int32_t getpeername(linux_sockaddr_in& out_addr) const noexcept;
    [[nodiscard]] int32_t getpeername6(linux_sockaddr_in6& out_addr) const noexcept;
    [[nodiscard]] int32_t ioctl(uint64_t request, uint64_t arg) noexcept;
    [[nodiscard]] int32_t setsockopt(int32_t level, int32_t optname, const void* optval,
                                     size_t optlen) noexcept;
    [[nodiscard]] int32_t getsockopt(int32_t level, int32_t optname, void* optval,
                                     size_t& optlen) noexcept;

    [[nodiscard]] int64_t stream_read(void* dst, size_t count, bool nonblock,
                                      bool peek = false) noexcept;
    [[nodiscard]] int64_t stream_write(const void* src, size_t count, bool nonblock,
                                       bool nosignal) noexcept;
    [[nodiscard]] int64_t dgram_sendto(const void* src, size_t len,
                                       const linux_sockaddr_in* dest_addr, bool has_dest,
                                       bool nonblock, bool nosignal) noexcept;
    [[nodiscard]] int64_t dgram_sendto6(const void* src, size_t len,
                                        const linux_sockaddr_in6* dest_addr, bool has_dest,
                                        bool nonblock, bool nosignal) noexcept;
    [[nodiscard]] int64_t dgram_recvfrom(void* dst, size_t max_len, linux_sockaddr_in* out_src_addr,
                                         bool nonblock, bool peek = false) noexcept;
    [[nodiscard]] int64_t dgram_recvfrom6(void* dst, size_t max_len,
                                          linux_sockaddr_in6* out_src_addr, bool nonblock,
                                          bool peek = false) noexcept;
    [[nodiscard]] int16_t poll(int16_t events) noexcept;

    static void deliver_udp(uint32_t src_ip, uint16_t src_port, uint32_t dst_ip, uint16_t dst_port,
                            const uint8_t* payload, size_t len) noexcept;
    static void deliver_tcp(const TcpSegmentView& seg) noexcept;
    static void tick_timers(uint64_t now_ns) noexcept;
    static void reset_registry() noexcept;

    [[nodiscard]] static int32_t create_file(InetSocket* sock, uint32_t open_flags,
                                             Kernel::FS::File** out_file) noexcept;

  private:
    struct StreamRing {
        size_t head{0U};
        size_t tail{0U};
        size_t count{0U};
        uint8_t data[kInetStreamBufSize]{};
    };

    struct DgramQueue {
        size_t head{0U};
        size_t tail{0U};
        size_t count{0U};
        InetDgramMessage msgs[kInetMaxDgrams]{};
    };

    struct RetxEntry {
        bool active{false};
        uint8_t flags{0U};
        uint8_t retries{0U};
        uint16_t payload_len{0U};
        uint32_t seq{0U};
        uint32_t end_seq{0U};
        uint32_t rto_ms{kTcpInitialRtoMs};
        uint64_t next_retx_ns{0U};
        uint8_t payload[kTcpDefaultMss]{};
    };

    struct RetxQueue {
        RetxEntry entries[kInetMaxRetxSegments]{};
    };

    [[nodiscard]] bool ensure_ephemeral_port(uint32_t preferred_local_ip) noexcept;
    [[nodiscard]] int32_t send_tcp_segment(uint8_t flags, const uint8_t* payload = nullptr,
                                           size_t payload_len = 0U) noexcept;
    [[nodiscard]] int32_t transmit_raw_tcp_segment(uint32_t seq, uint8_t flags,
                                                   const uint8_t* payload,
                                                   size_t payload_len) noexcept;
    void enqueue_retx_segment(uint32_t seq, uint32_t end_seq, uint8_t flags, const uint8_t* payload,
                              size_t payload_len) noexcept;
    void ack_retx_segments(uint32_t ack_num) noexcept;
    void clear_retx_queue() noexcept;
    void tick_socket_timers(uint64_t now_ns) noexcept;
    void handle_tcp_segment(const TcpSegmentView& seg) noexcept;
    void handle_listen_syn(const TcpSegmentView& seg) noexcept;
    void enqueue_dgram(uint32_t src_ip, uint16_t src_port, const uint8_t* payload,
                       size_t len) noexcept;
    void wake_all_waiters() noexcept;

    static void register_socket(InetSocket* sock) noexcept;
    static void unregister_socket(const InetSocket* sock) noexcept;
    [[nodiscard]] static bool is_port_in_use(uint32_t local_ip, uint16_t port, int32_t type,
                                             const InetSocket* exclude,
                                             bool allow_time_wait = false) noexcept;
    [[nodiscard]] static uint16_t alloc_ephemeral_port(uint32_t local_ip, int32_t type) noexcept;

    std::atomic<uint32_t> m_refs{1U};
    int32_t m_domain{Kernel::UAPI::AF_INET};
    int32_t m_type{0};
    int32_t m_protocol{0};
    InetSocketState m_state{InetSocketState::Closed};
    bool m_bound{false};
    bool m_has_peer{false};
    bool m_ipv6_v6only{false};
    bool m_ip_recverr{false};

    uint32_t m_local_ip{0U};
    uint16_t m_local_port{0U};
    uint32_t m_peer_ip{0U};
    uint16_t m_peer_port{0U};

    // Socket options
    bool m_reuse_addr{false};
    bool m_tcp_nodelay{false};
    bool m_keepalive{false};
    bool m_linger_on{false};
    int32_t m_linger_sec{0};
    int32_t m_so_error{0};
    int32_t m_rcvbuf_size{static_cast<int32_t>(kInetStreamBufSize)};
    int32_t m_sndbuf_size{static_cast<int32_t>(kInetStreamBufSize)};

    // Shutdown / EOF / error flags
    bool m_read_shutdown{false};
    bool m_write_shutdown{false};
    bool m_peer_fin{false};
    bool m_peer_rst{false};

    // TCP sequence & flow-control state
    uint32_t m_snd_una{0U};
    uint32_t m_snd_nxt{0U};
    uint32_t m_rcv_nxt{0U};
    uint16_t m_peer_wnd{static_cast<uint16_t>(kInetStreamBufSize)};
    uint64_t m_time_wait_deadline_ns{0ULL};

    // Stream RX buffer, Dgram queue, or Retransmission queue (heap-allocated on demand)
    StreamRing* m_rx_ring{nullptr};
    DgramQueue* m_dgram_queue{nullptr};
    RetxQueue* m_retx_queue{nullptr};

    // Listen backlog
    InetSocket* m_parent_listener{nullptr};
    InetSocket* m_backlog[kInetMaxBacklog]{};
    size_t m_backlog_head{0U};
    size_t m_backlog_tail{0U};
    size_t m_backlog_count{0U};
    size_t m_backlog_max{kInetMaxBacklog};

    Kernel::Process::WaitQueue m_read_wq;
    Kernel::Process::WaitQueue m_write_wq;
    Kernel::Process::WaitQueue m_accept_wq;
    Kernel::Process::WaitQueue m_connect_wq;
};

[[nodiscard]] const Kernel::FS::FileOperations& inet_socket_file_ops() noexcept;

} // namespace Kernel::Net
