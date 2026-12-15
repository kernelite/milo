// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "net/InetSocket.hpp"

#include "fs/Vfs.hpp"
#include "hal/platform.hpp"
#include "mm/AddressSpace.hpp"
#include "process/Process.hpp"
#include "process/Signal.hpp"
#include "sync/IrqGuard.hpp"
#include "time/Duration.hpp"
#include "uapi/termios.hpp"

#include <algorithm>
#include <cstring>
#include <new>

namespace Kernel::Net {

namespace {

constexpr uint32_t kPollIn = 0x0001U;
constexpr uint32_t kPollOut = 0x0004U;
constexpr uint32_t kPollErr = 0x0008U;
constexpr uint32_t kPollHup = 0x0010U;
constexpr int16_t kPollNval = 0x0020;
constexpr uint32_t kPollRdNorm = 0x0040U;
constexpr uint32_t kPollWrNorm = 0x0100U;

constexpr uint16_t kEphemeralPortMin = 49152U;
constexpr uint16_t kEphemeralPortMax = 65535U;
constexpr size_t kRemotePollLimit = 64U;

InetSocket* g_inet_registry[kMaxInetSockets]{};
uint16_t g_next_ephemeral_port = kEphemeralPortMin;
uint32_t g_next_tcp_isn = 0x10203040U;

bool has_signal_interrupt() noexcept {
    const auto* const cur = Kernel::Process::Process::current();
    return cur != nullptr && Kernel::Process::has_unblocked_pending_signal(*cur);
}

void emit_sigpipe_if_needed(bool nosignal) noexcept {
    if (nosignal) {
        return;
    }
    if (auto* const cur = Kernel::Process::Process::current(); cur != nullptr) {
        Kernel::Process::send_signal(*cur, Kernel::Process::SIG_PIPE);
    }
}

uint32_t alloc_tcp_isn() noexcept {
    g_next_tcp_isn += 0x00010001U;
    return g_next_tcp_isn;
}

uint64_t current_monotonic_ns() noexcept {
    const uint64_t freq = HAL::Platform::timer_frequency_hz();
    if (freq == 0ULL) {
        return 0ULL;
    }
    return Time::Duration::from_ticks(HAL::Platform::timer_counter_ticks(), freq).nanoseconds();
}

bool seq_le(uint32_t lhs, uint32_t rhs) noexcept {
    return static_cast<int32_t>(lhs - rhs) <= 0;
}

bool seq_gt(uint32_t lhs, uint32_t rhs) noexcept {
    return static_cast<int32_t>(lhs - rhs) > 0;
}

bool is_ipv6_unspecified(const linux_in6_addr& addr) noexcept {
    return std::ranges::all_of(addr.s6_addr, [](uint8_t byte) { return byte == 0U; });
}

bool is_ipv6_loopback(const linux_in6_addr& addr) noexcept {
    for (size_t idx = 0U; idx < 15U; ++idx) {
        if (addr.s6_addr[idx] != 0U) {
            return false;
        }
    }
    return addr.s6_addr[15] == 1U;
}

bool is_ipv4_mapped_ipv6(const linux_in6_addr& addr, uint32_t& out_ip_host) noexcept {
    for (size_t idx = 0U; idx < 10U; ++idx) {
        if (addr.s6_addr[idx] != 0U) {
            return false;
        }
    }
    if (addr.s6_addr[10] != 0xFFU || addr.s6_addr[11] != 0xFFU) {
        return false;
    }
    out_ip_host = (static_cast<uint32_t>(addr.s6_addr[12]) << 24U) |
                  (static_cast<uint32_t>(addr.s6_addr[13]) << 16U) |
                  (static_cast<uint32_t>(addr.s6_addr[14]) << 8U) |
                  static_cast<uint32_t>(addr.s6_addr[15]);
    return true;
}

int32_t sockaddr_in6_to_in(const linux_sockaddr_in6& addr6, bool v6only,
                           linux_sockaddr_in& out_addr4) noexcept {
    if (addr6.sin6_family != static_cast<linux_sa_family_t>(Kernel::UAPI::AF_INET6)) {
        return Kernel::FS::kEinval;
    }
    std::memset(&out_addr4, 0, sizeof(out_addr4));
    out_addr4.sin_family = static_cast<linux_sa_family_t>(Kernel::UAPI::AF_INET);
    out_addr4.sin_port = addr6.sin6_port;
    uint32_t mapped_ip = 0U;
    if (is_ipv6_unspecified(addr6.sin6_addr)) {
        out_addr4.sin_addr.s_addr = htonl(Kernel::UAPI::INADDR_ANY);
        return Kernel::FS::kOk;
    }
    if (is_ipv6_loopback(addr6.sin6_addr)) {
        out_addr4.sin_addr.s_addr = htonl(kLoopbackIp);
        return Kernel::FS::kOk;
    }
    if (!v6only && is_ipv4_mapped_ipv6(addr6.sin6_addr, mapped_ip)) {
        out_addr4.sin_addr.s_addr = htonl(mapped_ip);
        return Kernel::FS::kOk;
    }
    return Kernel::FS::kEaddrnotavail;
}

void in_to_sockaddr_in6(uint32_t ip_host, uint16_t port_host,
                        linux_sockaddr_in6& out_addr6) noexcept {
    std::memset(&out_addr6, 0, sizeof(out_addr6));
    out_addr6.sin6_family = static_cast<linux_sa_family_t>(Kernel::UAPI::AF_INET6);
    out_addr6.sin6_port = htons(port_host);
    if (ip_host == Kernel::UAPI::INADDR_ANY) {
        return;
    }
    if (ip_host == kLoopbackIp) {
        out_addr6.sin6_addr.s6_addr[15] = 1U;
        return;
    }
    out_addr6.sin6_addr.s6_addr[10] = 0xFFU;
    out_addr6.sin6_addr.s6_addr[11] = 0xFFU;
    out_addr6.sin6_addr.s6_addr[12] = static_cast<uint8_t>((ip_host >> 24U) & 0xFFU);
    out_addr6.sin6_addr.s6_addr[13] = static_cast<uint8_t>((ip_host >> 16U) & 0xFFU);
    out_addr6.sin6_addr.s6_addr[14] = static_cast<uint8_t>((ip_host >> 8U) & 0xFFU);
    out_addr6.sin6_addr.s6_addr[15] = static_cast<uint8_t>(ip_host & 0xFFU);
}

int64_t inet_file_read(Kernel::FS::File* file, void* buf, size_t count,
                       uint64_t* /*offset*/) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::FS::kEbadf;
    }
    auto* const sock = static_cast<InetSocket*>(file->get_private_data());
    const bool nonblock = (file->get_flags() & Kernel::FS::kOpenNonBlock) != 0U;
    if (sock->sock_type() == Kernel::UAPI::SOCK_DGRAM) {
        return sock->dgram_recvfrom(buf, count, nullptr, nonblock);
    }
    return sock->stream_read(buf, count, nonblock);
}

int64_t inet_file_write(Kernel::FS::File* file, const void* buf, size_t count,
                        uint64_t* /*offset*/) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::FS::kEbadf;
    }
    auto* const sock = static_cast<InetSocket*>(file->get_private_data());
    const bool nonblock = (file->get_flags() & Kernel::FS::kOpenNonBlock) != 0U;
    if (sock->sock_type() == Kernel::UAPI::SOCK_DGRAM) {
        return sock->dgram_sendto(buf, count, nullptr, false, nonblock, false);
    }
    return sock->stream_write(buf, count, nonblock, false);
}

int32_t inet_file_release(Kernel::FS::Inode* /*inode*/, Kernel::FS::File* file) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::FS::kOk;
    }
    auto* const sock = static_cast<InetSocket*>(file->get_private_data());
    file->set_private_data(nullptr);
    sock->close_endpoint();
    sock->release();
    return Kernel::FS::kOk;
}

int64_t inet_file_lseek(Kernel::FS::File* /*file*/, int64_t /*offset*/,
                        Kernel::FS::SeekWhence /*whence*/) noexcept {
    return Kernel::FS::kEspipe;
}

int16_t inet_file_poll(Kernel::FS::File* file, int16_t events) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return kPollNval;
    }
    auto* const sock = static_cast<InetSocket*>(file->get_private_data());
    return sock->poll(events);
}

int32_t inet_file_ioctl(Kernel::FS::File* file, uint64_t request, uint64_t arg) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::FS::kEbadf;
    }
    auto* const sock = static_cast<InetSocket*>(file->get_private_data());
    return sock->ioctl(request, arg);
}

const Kernel::FS::FileOperations kInetSocketFileOps{
    .read = inet_file_read,
    .write = inet_file_write,
    .open = nullptr,
    .release = inet_file_release,
    .lseek = inet_file_lseek,
    .ioctl = inet_file_ioctl,
    .fsync = nullptr,
    .readdir = nullptr,
    .poll = inet_file_poll,
    .mmap = nullptr,
};

} // namespace

const Kernel::FS::FileOperations& inet_socket_file_ops() noexcept {
    return kInetSocketFileOps;
}

InetSocket::InetSocket(int32_t type, int32_t protocol, int32_t domain) noexcept
    : m_domain(domain), m_type(type), m_protocol(protocol) {
    if (m_type == Kernel::UAPI::SOCK_DGRAM) {
        m_dgram_queue = new (std::nothrow) DgramQueue{};
    } else if (m_type == Kernel::UAPI::SOCK_STREAM) {
        m_rx_ring = new (std::nothrow) StreamRing{};
    }
    register_socket(this);
}

InetSocket::~InetSocket() noexcept {
    unregister_socket(this);
    delete m_rx_ring;
    m_rx_ring = nullptr;
    delete m_dgram_queue;
    m_dgram_queue = nullptr;
    delete m_retx_queue;
    m_retx_queue = nullptr;
}

void InetSocket::retain() noexcept {
    m_refs.fetch_add(1U, std::memory_order_relaxed);
}

void InetSocket::release() noexcept {
    if (m_refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
        delete this;
    }
}

void InetSocket::reset_registry() noexcept {
    const Sync::IrqGuard irq_guard;
    for (auto& slot : g_inet_registry) {
        slot = nullptr;
    }
    g_next_ephemeral_port = kEphemeralPortMin;
}

void InetSocket::register_socket(InetSocket* sock) noexcept {
    if (sock == nullptr) {
        return;
    }
    const Sync::IrqGuard irq_guard;
    for (auto& slot : g_inet_registry) {
        if (slot == sock) {
            return;
        }
    }
    for (auto& slot : g_inet_registry) {
        if (slot == nullptr) {
            slot = sock;
            return;
        }
    }
}

void InetSocket::unregister_socket(const InetSocket* sock) noexcept {
    const Sync::IrqGuard irq_guard;
    for (auto& slot : g_inet_registry) {
        if (slot == sock) {
            slot = nullptr;
        }
    }
}

bool InetSocket::is_port_in_use(uint32_t local_ip, uint16_t port, int32_t type,
                                const InetSocket* exclude, bool allow_time_wait) noexcept {
    if (port == 0U) {
        return false;
    }
    return std::ranges::any_of(
        g_inet_registry, [local_ip, port, type, exclude, allow_time_wait](const InetSocket* entry) {
            if (entry == nullptr || entry == exclude || !entry->m_bound || entry->m_type != type) {
                return false;
            }
            if (allow_time_wait && entry->m_state == InetSocketState::TimeWait) {
                return false;
            }
            if (entry->m_local_port != port) {
                return false;
            }
            return entry->m_local_ip == Kernel::UAPI::INADDR_ANY ||
                   local_ip == Kernel::UAPI::INADDR_ANY || entry->m_local_ip == local_ip;
        });
}

uint16_t InetSocket::alloc_ephemeral_port(uint32_t local_ip, int32_t type) noexcept {
    const uint16_t span = static_cast<uint16_t>(kEphemeralPortMax - kEphemeralPortMin + 1U);
    for (uint16_t attempt = 0U; attempt < span; ++attempt) {
        const uint16_t candidate = g_next_ephemeral_port;
        g_next_ephemeral_port = (candidate >= kEphemeralPortMax)
                                    ? kEphemeralPortMin
                                    : static_cast<uint16_t>(candidate + 1U);
        if (!is_port_in_use(local_ip, candidate, type, nullptr)) {
            return candidate;
        }
    }
    return 0U;
}

bool InetSocket::ensure_ephemeral_port(uint32_t preferred_local_ip) noexcept {
    if (m_bound && m_local_port != 0U) {
        if (m_local_ip == Kernel::UAPI::INADDR_ANY && preferred_local_ip != 0U) {
            m_local_ip = preferred_local_ip;
        }
        return true;
    }
    const uint32_t ip = (preferred_local_ip != 0U)
                            ? preferred_local_ip
                            : Ipv4Stack::instance().select_source_ip(m_peer_ip);
    const uint16_t port = alloc_ephemeral_port(ip, m_type);
    if (port == 0U) {
        return false;
    }
    m_local_ip = ip;
    m_local_port = port;
    m_bound = true;
    if (m_state == InetSocketState::Closed) {
        m_state = InetSocketState::Bound;
    }
    return true;
}

void InetSocket::wake_all_waiters() noexcept {
    m_read_wq.wake_all();
    m_write_wq.wake_all();
    m_accept_wq.wake_all();
    m_connect_wq.wake_all();
}

int32_t InetSocket::bind(const linux_sockaddr_in& addr) noexcept {
    const Sync::IrqGuard irq_guard;
    if (addr.sin_family != static_cast<linux_sa_family_t>(Kernel::UAPI::AF_INET)) {
        return Kernel::FS::kEinval;
    }
    if (m_bound) {
        return Kernel::FS::kEinval;
    }

    const uint32_t req_ip = ntohl(addr.sin_addr.s_addr);
    if (req_ip != Kernel::UAPI::INADDR_ANY && !Ipv4Stack::instance().is_local_ip(req_ip)) {
        return Kernel::FS::kEaddrnotavail;
    }

    uint16_t req_port = ntohs(addr.sin_port);
    if (req_port == 0U) {
        req_port = alloc_ephemeral_port(req_ip, m_type);
        if (req_port == 0U) {
            return Kernel::FS::kEaddrinuse;
        }
    } else if (is_port_in_use(req_ip, req_port, m_type, this, m_reuse_addr)) {
        return Kernel::FS::kEaddrinuse;
    }

    m_local_ip = req_ip;
    m_local_port = req_port;
    m_bound = true;
    m_state = InetSocketState::Bound;
    return Kernel::FS::kOk;
}

int32_t InetSocket::listen(int32_t backlog) noexcept {
    const Sync::IrqGuard irq_guard;
    if (m_type != Kernel::UAPI::SOCK_STREAM) {
        return Kernel::FS::kEopnotsupp;
    }
    if (m_state != InetSocketState::Bound && m_state != InetSocketState::Listen) {
        if (!m_bound) {
            if (!ensure_ephemeral_port(Kernel::UAPI::INADDR_ANY)) {
                return Kernel::FS::kEaddrinuse;
            }
        } else {
            return Kernel::FS::kEinval;
        }
    }
    if (backlog <= 0) {
        m_backlog_max = 1U;
    } else if (static_cast<size_t>(backlog) > kInetMaxBacklog) {
        m_backlog_max = kInetMaxBacklog;
    } else {
        m_backlog_max = static_cast<size_t>(backlog);
    }
    m_state = InetSocketState::Listen;
    return Kernel::FS::kOk;
}

int32_t InetSocket::connect(const linux_sockaddr_in& addr, bool nonblock) noexcept {
    if (addr.sin_family != static_cast<linux_sa_family_t>(Kernel::UAPI::AF_INET)) {
        return Kernel::FS::kEinval;
    }
    const uint32_t dst_ip = ntohl(addr.sin_addr.s_addr);
    const uint16_t dst_port = ntohs(addr.sin_port);

    if (m_type == Kernel::UAPI::SOCK_DGRAM) {
        const Sync::IrqGuard irq_guard;
        if (dst_ip == 0U) {
            m_has_peer = false;
            m_peer_ip = 0U;
            m_peer_port = 0U;
            return Kernel::FS::kOk;
        }
        const uint32_t src_ip = Ipv4Stack::instance().select_source_ip(dst_ip);
        if (!ensure_ephemeral_port(src_ip)) {
            return Kernel::FS::kEaddrinuse;
        }
        m_peer_ip = dst_ip;
        m_peer_port = dst_port;
        m_has_peer = true;
        return Kernel::FS::kOk;
    }

    if (dst_port == 0U || dst_ip == 0U) {
        return Kernel::FS::kEconnrefused;
    }

    {
        const Sync::IrqGuard irq_guard;
        if (m_state == InetSocketState::Established) {
            return Kernel::FS::kEisconn;
        }
        if (m_state == InetSocketState::SynSent) {
            return nonblock ? Kernel::FS::kEalready : Kernel::FS::kEinval;
        }
        if (m_state == InetSocketState::Listen) {
            return Kernel::FS::kEinval;
        }

        const uint32_t src_ip = Ipv4Stack::instance().select_source_ip(dst_ip);
        m_peer_ip = dst_ip;
        m_peer_port = dst_port;
        if (!ensure_ephemeral_port(src_ip)) {
            return Kernel::FS::kEaddrinuse;
        }
        if (m_local_ip == Kernel::UAPI::INADDR_ANY) {
            m_local_ip = src_ip;
        }
        m_has_peer = true;
        m_so_error = 0;
        m_peer_fin = false;
        m_peer_rst = false;
        m_snd_una = alloc_tcp_isn();
        m_snd_nxt = m_snd_una + 1U;
        m_rcv_nxt = 0U;
        m_state = InetSocketState::SynSent;
    }

    // SYN consumes 1 sequence number (m_snd_una) while m_snd_nxt is already m_snd_una + 1.
    const uint32_t syn_seq = m_snd_una;
    const int32_t tx_rc = transmit_raw_tcp_segment(syn_seq, TCP_SYN, nullptr, 0U);
    if (tx_rc < 0) {
        const Sync::IrqGuard irq_guard;
        m_state = InetSocketState::Bound;
        m_so_error = tx_rc;
        return tx_rc;
    }

    if (m_state == InetSocketState::Established) {
        return Kernel::FS::kOk;
    }
    if (m_peer_rst || m_so_error != 0) {
        return (m_so_error != 0) ? m_so_error : Kernel::FS::kEconnrefused;
    }
    if (m_state == InetSocketState::SynSent) {
        const Sync::IrqGuard irq_guard;
        enqueue_retx_segment(syn_seq, syn_seq + 1U, TCP_SYN, nullptr, 0U);
    }
    if (nonblock) {
        return Kernel::FS::kEinprogress;
    }

    // Remote NIC handshake: poll NIC until Established or error
    for (size_t poll_iter = 0U; poll_iter < kRemotePollLimit; ++poll_iter) {
        (void)Ipv4Stack::instance().poll_nic();
        if (m_state == InetSocketState::Established) {
            return Kernel::FS::kOk;
        }
        if (m_peer_rst || m_so_error != 0) {
            return (m_so_error != 0) ? m_so_error : Kernel::FS::kEconnrefused;
        }
        if (has_signal_interrupt()) {
            return Kernel::FS::kEintr;
        }
    }
    return Kernel::FS::kEtimedout;
}

int32_t InetSocket::accept(InetSocket*& out_accepted, bool nonblock) noexcept {
    out_accepted = nullptr;
    for (;;) {
        {
            const Sync::IrqGuard irq_guard;
            if (m_type != Kernel::UAPI::SOCK_STREAM || m_state != InetSocketState::Listen) {
                return Kernel::FS::kEinval;
            }
            if (m_backlog_count > 0U) {
                out_accepted = m_backlog[m_backlog_head];
                m_backlog[m_backlog_head] = nullptr;
                m_backlog_head = (m_backlog_head + 1U) % kInetMaxBacklog;
                --m_backlog_count;
                if (out_accepted != nullptr) {
                    out_accepted->m_parent_listener = nullptr;
                }
                return Kernel::FS::kOk;
            }
        }
        (void)Ipv4Stack::instance().poll_nic();
        {
            const Sync::IrqGuard irq_guard;
            if (m_backlog_count > 0U) {
                continue;
            }
            if (nonblock) {
                return Kernel::FS::kEagain;
            }
            if (has_signal_interrupt()) {
                return Kernel::FS::kEintr;
            }
        }
        m_accept_wq.sleep();
    }
}

int32_t InetSocket::shutdown_rw(int32_t how) noexcept {
    if (how != Kernel::UAPI::SHUT_RD && how != Kernel::UAPI::SHUT_WR &&
        how != Kernel::UAPI::SHUT_RDWR) {
        return Kernel::FS::kEinval;
    }
    bool send_fin = false;
    {
        const Sync::IrqGuard irq_guard;
        if (!m_has_peer && m_state != InetSocketState::Established &&
            m_state != InetSocketState::CloseWait) {
            return Kernel::FS::kEnotconn;
        }
        if (how == Kernel::UAPI::SHUT_RD || how == Kernel::UAPI::SHUT_RDWR) {
            m_read_shutdown = true;
        }
        if (how == Kernel::UAPI::SHUT_WR || how == Kernel::UAPI::SHUT_RDWR) {
            if (!m_write_shutdown && m_type == Kernel::UAPI::SOCK_STREAM &&
                (m_state == InetSocketState::Established ||
                 m_state == InetSocketState::CloseWait)) {
                m_write_shutdown = true;
                m_state = (m_state == InetSocketState::CloseWait) ? InetSocketState::LastAck
                                                                  : InetSocketState::FinWait1;
                send_fin = true;
            } else {
                m_write_shutdown = true;
            }
        }
        wake_all_waiters();
    }
    if (send_fin) {
        (void)send_tcp_segment(
            static_cast<uint8_t>(static_cast<uint32_t>(TCP_FIN) | static_cast<uint32_t>(TCP_ACK)));
    }
    return Kernel::FS::kOk;
}

void InetSocket::close_endpoint() noexcept {
    InetSocket* backlog_to_release[kInetMaxBacklog]{};
    size_t backlog_release_count = 0U;
    bool send_fin = false;

    {
        const Sync::IrqGuard irq_guard;
        if (m_state == InetSocketState::Closed && !m_bound && m_backlog_count == 0U) {
            unregister_socket(this);
            return;
        }
        if (m_type == Kernel::UAPI::SOCK_STREAM &&
            (m_state == InetSocketState::Established || m_state == InetSocketState::CloseWait)) {
            send_fin = true;
        }

        while (m_backlog_count > 0U) {
            InetSocket* const child = m_backlog[m_backlog_head];
            m_backlog[m_backlog_head] = nullptr;
            m_backlog_head = (m_backlog_head + 1U) % kInetMaxBacklog;
            --m_backlog_count;
            if (child != nullptr) {
                child->m_parent_listener = nullptr;
                backlog_to_release[backlog_release_count++] = child;
            }
        }
    }

    if (send_fin) {
        (void)send_tcp_segment(
            static_cast<uint8_t>(static_cast<uint32_t>(TCP_FIN) | static_cast<uint32_t>(TCP_ACK)));
    }

    {
        const Sync::IrqGuard irq_guard;
        m_state = InetSocketState::Closed;
        m_bound = false;
        m_read_shutdown = true;
        m_write_shutdown = true;
        wake_all_waiters();
        unregister_socket(this);
    }

    for (size_t idx = 0U; idx < backlog_release_count; ++idx) {
        if (backlog_to_release[idx] != nullptr) {
            backlog_to_release[idx]->close_endpoint();
            backlog_to_release[idx]->release();
        }
    }
}

int32_t InetSocket::getsockname(linux_sockaddr_in& out_addr) const noexcept {
    const Sync::IrqGuard irq_guard;
    std::memset(&out_addr, 0, sizeof(out_addr));
    out_addr.sin_family = static_cast<linux_sa_family_t>(Kernel::UAPI::AF_INET);
    out_addr.sin_port = htons(m_local_port);
    out_addr.sin_addr.s_addr = htonl(m_local_ip);
    return Kernel::FS::kOk;
}

int32_t InetSocket::bind6(const linux_sockaddr_in6& addr) noexcept {
    linux_sockaddr_in addr4{};
    const int32_t rc = sockaddr_in6_to_in(addr, m_ipv6_v6only, addr4);
    if (rc < 0) {
        return rc;
    }
    return bind(addr4);
}

int32_t InetSocket::connect6(const linux_sockaddr_in6& addr, bool nonblock) noexcept {
    linux_sockaddr_in addr4{};
    const int32_t rc = sockaddr_in6_to_in(addr, m_ipv6_v6only, addr4);
    if (rc < 0) {
        return rc;
    }
    return connect(addr4, nonblock);
}

int32_t InetSocket::getsockname6(linux_sockaddr_in6& out_addr) const noexcept {
    const Sync::IrqGuard irq_guard;
    in_to_sockaddr_in6(m_local_ip, m_local_port, out_addr);
    return Kernel::FS::kOk;
}

int32_t InetSocket::getpeername6(linux_sockaddr_in6& out_addr) const noexcept {
    const Sync::IrqGuard irq_guard;
    if (!m_has_peer) {
        return Kernel::FS::kEnotconn;
    }
    in_to_sockaddr_in6(m_peer_ip, m_peer_port, out_addr);
    return Kernel::FS::kOk;
}

int32_t InetSocket::getpeername(linux_sockaddr_in& out_addr) const noexcept {
    const Sync::IrqGuard irq_guard;
    if (!m_has_peer) {
        return Kernel::FS::kEnotconn;
    }
    std::memset(&out_addr, 0, sizeof(out_addr));
    out_addr.sin_family = static_cast<linux_sa_family_t>(Kernel::UAPI::AF_INET);
    out_addr.sin_port = htons(m_peer_port);
    out_addr.sin_addr.s_addr = htonl(m_peer_ip);
    return Kernel::FS::kOk;
}

int32_t InetSocket::setsockopt(int32_t level, int32_t optname, const void* optval,
                               size_t optlen) noexcept {
    if (optval == nullptr) {
        return Kernel::FS::kEinval;
    }
    if (level == Kernel::UAPI::SOL_SOCKET && optname == Kernel::UAPI::SO_LINGER) {
        if (optlen < sizeof(linux_linger)) {
            return Kernel::FS::kEinval;
        }
        linux_linger linger{};
        std::memcpy(&linger, optval, sizeof(linger));
        const Sync::IrqGuard irq_guard;
        m_linger_on = (linger.l_onoff != 0);
        m_linger_sec = (linger.l_linger > 0) ? linger.l_linger : 0;
        return Kernel::FS::kOk;
    }
    if (optlen < sizeof(int32_t)) {
        return Kernel::FS::kEinval;
    }
    int32_t val = 0;
    std::memcpy(&val, optval, sizeof(val));

    const Sync::IrqGuard irq_guard;
    if (level == Kernel::UAPI::SOL_SOCKET) {
        switch (optname) {
        case Kernel::UAPI::SO_REUSEADDR:
            m_reuse_addr = (val != 0);
            return Kernel::FS::kOk;
        case Kernel::UAPI::SO_KEEPALIVE:
            m_keepalive = (val != 0);
            return Kernel::FS::kOk;
        case Kernel::UAPI::SO_RCVBUF:
            m_rcvbuf_size = (val > 0) ? val : static_cast<int32_t>(kInetStreamBufSize);
            return Kernel::FS::kOk;
        case Kernel::UAPI::SO_SNDBUF:
            m_sndbuf_size = (val > 0) ? val : static_cast<int32_t>(kInetStreamBufSize);
            return Kernel::FS::kOk;
        default:
            return Kernel::FS::kEinval;
        }
    }
    if (level == Kernel::UAPI::SOL_TCP && optname == Kernel::UAPI::TCP_NODELAY) {
        m_tcp_nodelay = (val != 0);
        return Kernel::FS::kOk;
    }
    if (level == Kernel::UAPI::IPPROTO_IP && optname == Kernel::UAPI::IP_RECVERR) {
        m_ip_recverr = (val != 0);
        return Kernel::FS::kOk;
    }
    if (level == Kernel::UAPI::IPPROTO_IPV6 && optname == Kernel::UAPI::IPV6_V6ONLY) {
        m_ipv6_v6only = (val != 0);
        return Kernel::FS::kOk;
    }
    if (level == Kernel::UAPI::IPPROTO_IPV6 && optname == Kernel::UAPI::IPV6_RECVERR) {
        m_ip_recverr = (val != 0);
        return Kernel::FS::kOk;
    }
    return Kernel::FS::kEinval;
}

int32_t InetSocket::getsockopt(int32_t level, int32_t optname, void* optval,
                               size_t& optlen) noexcept {
    if (optval == nullptr) {
        return Kernel::FS::kEinval;
    }
    if (level == Kernel::UAPI::SOL_SOCKET && optname == Kernel::UAPI::SO_LINGER) {
        if (optlen < sizeof(linux_linger)) {
            return Kernel::FS::kEinval;
        }
        linux_linger linger{};
        {
            const Sync::IrqGuard irq_guard;
            linger.l_onoff = m_linger_on ? 1 : 0;
            linger.l_linger = m_linger_sec;
        }
        std::memcpy(optval, &linger, sizeof(linger));
        optlen = sizeof(linger);
        return Kernel::FS::kOk;
    }
    if (optlen < sizeof(int32_t)) {
        return Kernel::FS::kEinval;
    }
    int32_t val = 0;
    {
        const Sync::IrqGuard irq_guard;
        if (level == Kernel::UAPI::SOL_SOCKET) {
            switch (optname) {
            case Kernel::UAPI::SO_REUSEADDR:
                val = m_reuse_addr ? 1 : 0;
                break;
            case Kernel::UAPI::SO_TYPE:
                val = m_type;
                break;
            case Kernel::UAPI::SO_ERROR:
                val = (m_so_error < 0) ? -m_so_error : m_so_error;
                m_so_error = 0;
                break;
            case Kernel::UAPI::SO_SNDBUF:
                val = m_sndbuf_size;
                break;
            case Kernel::UAPI::SO_RCVBUF:
                val = m_rcvbuf_size;
                break;
            case Kernel::UAPI::SO_KEEPALIVE:
                val = m_keepalive ? 1 : 0;
                break;
            default:
                return Kernel::FS::kEinval;
            }
        } else if (level == Kernel::UAPI::SOL_TCP && optname == Kernel::UAPI::TCP_NODELAY) {
            val = m_tcp_nodelay ? 1 : 0;
        } else if (level == Kernel::UAPI::IPPROTO_IP && optname == Kernel::UAPI::IP_RECVERR) {
            val = m_ip_recverr ? 1 : 0;
        } else if (level == Kernel::UAPI::IPPROTO_IPV6 && optname == Kernel::UAPI::IPV6_V6ONLY) {
            val = m_ipv6_v6only ? 1 : 0;
        } else if (level == Kernel::UAPI::IPPROTO_IPV6 && optname == Kernel::UAPI::IPV6_RECVERR) {
            val = m_ip_recverr ? 1 : 0;
        } else {
            return Kernel::FS::kEinval;
        }
    }
    std::memcpy(optval, &val, sizeof(val));
    optlen = sizeof(val);
    return Kernel::FS::kOk;
}

int32_t InetSocket::transmit_raw_tcp_segment(uint32_t seq, uint8_t flags, const uint8_t* payload,
                                             size_t payload_len) noexcept {
    if (payload_len > kTcpDefaultMss) {
        return Kernel::FS::kEmsgsize;
    }
    uint8_t seg_buf[kTcpHeaderMinLen + kTcpDefaultMss]{};
    const uint32_t ack = ((flags & TCP_ACK) != 0U) ? m_rcv_nxt : 0U;

    write_be16(seg_buf + 0, m_local_port);
    write_be16(seg_buf + 2, m_peer_port);
    write_be32(seg_buf + 4, seq);
    write_be32(seg_buf + 8, ack);
    seg_buf[12] = 0x50U;
    seg_buf[13] = flags;
    const size_t avail_win =
        (m_rx_ring != nullptr) ? (kInetStreamBufSize - m_rx_ring->count) : kInetStreamBufSize;
    const uint16_t clamped_win =
        (avail_win > 0xFFFFU) ? static_cast<uint16_t>(0xFFFFU) : static_cast<uint16_t>(avail_win);
    write_be16(seg_buf + 14, clamped_win);
    write_be16(seg_buf + 16, 0U);
    write_be16(seg_buf + 18, 0U);

    if (payload != nullptr && payload_len > 0U) {
        std::memcpy(seg_buf + kTcpHeaderMinLen, payload, payload_len);
    }

    const size_t total_len = kTcpHeaderMinLen + payload_len;
    write_be16(seg_buf + 16, pseudo_header_checksum(m_local_ip, m_peer_ip, IP_PROTO_TCP,
                                                    static_cast<uint16_t>(total_len), seg_buf));

    return Ipv4Stack::instance().send_ipv4_packet(m_local_ip, m_peer_ip, IP_PROTO_TCP, seg_buf,
                                                  total_len);
}

void InetSocket::enqueue_retx_segment(uint32_t seq, uint32_t end_seq, uint8_t flags,
                                      const uint8_t* payload, size_t payload_len) noexcept {
    if (payload_len > kTcpDefaultMss) {
        return;
    }
    if (m_retx_queue == nullptr) {
        m_retx_queue = new (std::nothrow) RetxQueue{};
        if (m_retx_queue == nullptr) {
            return;
        }
        for (RetxEntry& entry : m_retx_queue->entries) {
            entry.active = false;
        }
    }
    for (RetxEntry& entry : m_retx_queue->entries) {
        if (entry.active) {
            continue;
        }
        entry.active = true;
        entry.flags = flags;
        entry.retries = 0U;
        entry.payload_len = static_cast<uint16_t>(payload_len);
        entry.seq = seq;
        entry.end_seq = end_seq;
        entry.rto_ms = kTcpInitialRtoMs;
        entry.next_retx_ns =
            current_monotonic_ns() + (static_cast<uint64_t>(kTcpInitialRtoMs) * 1'000'000ULL);
        if (payload != nullptr && payload_len > 0U) {
            std::memcpy(entry.payload, payload, payload_len);
        }
        return;
    }
}

void InetSocket::ack_retx_segments(uint32_t ack_num) noexcept {
    if (m_retx_queue == nullptr) {
        return;
    }
    for (RetxEntry& entry : m_retx_queue->entries) {
        if (entry.active && seq_le(entry.end_seq, ack_num)) {
            entry.active = false;
        }
    }
}

void InetSocket::clear_retx_queue() noexcept {
    if (m_retx_queue == nullptr) {
        return;
    }
    for (RetxEntry& entry : m_retx_queue->entries) {
        entry.active = false;
    }
}

void InetSocket::tick_socket_timers(uint64_t now_ns) noexcept {
    if (m_type != Kernel::UAPI::SOCK_STREAM) {
        return;
    }
    if (m_state == InetSocketState::TimeWait) {
        if (now_ns >= m_time_wait_deadline_ns) {
            m_state = InetSocketState::Closed;
            m_bound = false;
            clear_retx_queue();
            wake_all_waiters();
            unregister_socket(this);
        }
        return;
    }
    if (m_retx_queue == nullptr || m_state == InetSocketState::Closed ||
        m_state == InetSocketState::Listen) {
        return;
    }
    for (RetxEntry& entry : m_retx_queue->entries) {
        if (!entry.active || now_ns < entry.next_retx_ns) {
            continue;
        }
        if (entry.retries >= kTcpMaxRetries) {
            m_so_error = Kernel::FS::kEtimedout;
            m_peer_rst = true;
            m_state = InetSocketState::Closed;
            clear_retx_queue();
            wake_all_waiters();
            return;
        }
        ++entry.retries;
        const uint32_t doubled = entry.rto_ms * 2U;
        entry.rto_ms = (doubled > kTcpMaxRtoMs) ? kTcpMaxRtoMs : doubled;
        entry.next_retx_ns = now_ns + (static_cast<uint64_t>(entry.rto_ms) * 1'000'000ULL);
        (void)transmit_raw_tcp_segment(entry.seq, entry.flags,
                                       (entry.payload_len > 0U) ? entry.payload : nullptr,
                                       entry.payload_len);
    }
}

void InetSocket::tick_timers(uint64_t now_ns) noexcept {
    InetSocket* snapshot[kMaxInetSockets]{};
    size_t count = 0U;
    {
        const Sync::IrqGuard irq_guard;
        for (InetSocket* const sock : g_inet_registry) {
            if (sock != nullptr) {
                sock->retain();
                snapshot[count++] = sock;
            }
        }
    }
    for (size_t idx = 0U; idx < count; ++idx) {
        {
            const Sync::IrqGuard irq_guard;
            snapshot[idx]->tick_socket_timers(now_ns);
        }
        snapshot[idx]->release();
    }
}

int32_t InetSocket::send_tcp_segment(uint8_t flags, const uint8_t* payload,
                                     size_t payload_len) noexcept {
    if (payload_len > kTcpDefaultMss) {
        return Kernel::FS::kEmsgsize;
    }
    const uint32_t seq = m_snd_nxt;
    const uint32_t syn_fin_mask = static_cast<uint32_t>(TCP_SYN) | static_cast<uint32_t>(TCP_FIN);
    const uint32_t seq_advance = static_cast<uint32_t>(payload_len) +
                                 (((static_cast<uint32_t>(flags) & syn_fin_mask) != 0U) ? 1U : 0U);
    m_snd_nxt += seq_advance;

    const int32_t rc = transmit_raw_tcp_segment(seq, flags, payload, payload_len);
    if (rc >= 0 && seq_advance > 0U && m_state != InetSocketState::Closed &&
        seq_gt(m_snd_nxt, m_snd_una)) {
        enqueue_retx_segment(seq, m_snd_nxt, flags, payload, payload_len);
    }
    return rc;
}

int64_t InetSocket::stream_read(void* dst, size_t count, bool nonblock, bool peek) noexcept {
    if (m_type != Kernel::UAPI::SOCK_STREAM) {
        return Kernel::FS::kEopnotsupp;
    }
    if (count == 0U) {
        return 0;
    }
    if (dst == nullptr) {
        return Kernel::FS::kEfault;
    }

    for (;;) {
        bool send_win_update = false;
        size_t bytes_read = 0U;
        {
            const Sync::IrqGuard irq_guard;
            if (m_rx_ring != nullptr && m_rx_ring->count > 0U) {
                const size_t space_before = kInetStreamBufSize - m_rx_ring->count;
                const size_t to_read = (count < m_rx_ring->count) ? count : m_rx_ring->count;
                auto* const out = static_cast<uint8_t*>(dst);
                size_t cursor = m_rx_ring->head;
                for (size_t idx = 0U; idx < to_read; ++idx) {
                    out[idx] = m_rx_ring->data[cursor];
                    cursor = (cursor + 1U) % kInetStreamBufSize;
                }
                if (!peek) {
                    m_rx_ring->head = cursor;
                    m_rx_ring->count -= to_read;
                    m_write_wq.wake_all();
                    const size_t space_after = kInetStreamBufSize - m_rx_ring->count;
                    if (space_before < 4096U && space_after >= 4096U &&
                        (m_state == InetSocketState::Established ||
                         m_state == InetSocketState::CloseWait)) {
                        send_win_update = true;
                    }
                }
                bytes_read = to_read;
            } else if (m_peer_rst) {
                return (m_so_error == Kernel::FS::kEtimedout) ? Kernel::FS::kEtimedout
                                                              : Kernel::FS::kEconnreset;
            } else if (m_read_shutdown || m_peer_fin || m_state == InetSocketState::Closed ||
                       m_state == InetSocketState::CloseWait ||
                       m_state == InetSocketState::LastAck ||
                       m_state == InetSocketState::TimeWait) {
                return 0;
            } else if (m_state != InetSocketState::Established &&
                       m_state != InetSocketState::FinWait1 &&
                       m_state != InetSocketState::FinWait2) {
                return Kernel::FS::kEnotconn;
            }
        }
        if (bytes_read > 0U) {
            if (send_win_update) {
                (void)send_tcp_segment(TCP_ACK);
            }
            return static_cast<int64_t>(bytes_read);
        }

        (void)Ipv4Stack::instance().poll_nic();
        {
            const Sync::IrqGuard irq_guard;
            if (m_rx_ring != nullptr && m_rx_ring->count > 0U) {
                continue;
            }
            if (m_peer_fin || m_peer_rst || m_read_shutdown) {
                continue;
            }
            if (nonblock) {
                return Kernel::FS::kEagain;
            }
            if (has_signal_interrupt()) {
                return Kernel::FS::kEintr;
            }
        }
        m_read_wq.sleep();
    }
}

int64_t InetSocket::stream_write(const void* src, size_t count, bool nonblock,
                                 bool nosignal) noexcept {
    if (m_type != Kernel::UAPI::SOCK_STREAM) {
        return Kernel::FS::kEopnotsupp;
    }
    if (count == 0U) {
        return 0;
    }
    if (src == nullptr) {
        return Kernel::FS::kEfault;
    }

    (void)nonblock;

    {
        const Sync::IrqGuard irq_guard;
        if (m_write_shutdown || m_peer_rst || m_state == InetSocketState::Closed) {
            emit_sigpipe_if_needed(nosignal);
            return Kernel::FS::kEpipe;
        }
        if (m_state != InetSocketState::Established && m_state != InetSocketState::CloseWait) {
            return Kernel::FS::kEnotconn;
        }
    }

    const auto* const bytes = static_cast<const uint8_t*>(src);
    size_t sent = 0U;
    while (sent < count) {
        size_t chunk = 0U;
        {
            const Sync::IrqGuard irq_guard;
            if (m_write_shutdown || m_peer_rst || m_state == InetSocketState::Closed) {
                if (sent > 0U) {
                    return static_cast<int64_t>(sent);
                }
                emit_sigpipe_if_needed(nosignal);
                return Kernel::FS::kEpipe;
            }
            const uint32_t in_flight = m_snd_nxt - m_snd_una;
            const size_t peer_avail =
                (m_peer_wnd > in_flight) ? static_cast<size_t>(m_peer_wnd - in_flight) : 0U;
            if (peer_avail == 0U) {
                if (nonblock) {
                    return (sent > 0U) ? static_cast<int64_t>(sent) : Kernel::FS::kEagain;
                }
                if (has_signal_interrupt()) {
                    return (sent > 0U) ? static_cast<int64_t>(sent) : Kernel::FS::kEintr;
                }
            } else {
                const size_t remain = count - sent;
                chunk = (remain > kTcpDefaultMss) ? kTcpDefaultMss : remain;
                if (chunk > peer_avail) {
                    chunk = peer_avail;
                }
            }
        }
        if (chunk == 0U) {
            (void)Ipv4Stack::instance().poll_nic();
            m_write_wq.sleep();
            continue;
        }
        const int32_t rc = send_tcp_segment(TCP_PSH | TCP_ACK, bytes + sent, chunk);
        if (rc < 0) {
            if (sent > 0U) {
                return static_cast<int64_t>(sent);
            }
            return rc;
        }
        sent += chunk;
    }
    return static_cast<int64_t>(sent);
}

int64_t InetSocket::dgram_sendto(const void* src, size_t len, const linux_sockaddr_in* dest_addr,
                                 bool has_dest, bool nonblock, bool nosignal) noexcept {
    if (m_type != Kernel::UAPI::SOCK_DGRAM) {
        return Kernel::FS::kEopnotsupp;
    }
    if (len > kInetMaxDgramPayload || kIpv4HeaderMinLen + kUdpHeaderLen + len > ETH_DEFAULT_MTU) {
        return Kernel::FS::kEmsgsize;
    }
    if (len > 0U && src == nullptr) {
        return Kernel::FS::kEfault;
    }
    (void)nonblock;

    uint32_t dst_ip = 0U;
    uint16_t dst_port = 0U;
    uint32_t src_ip = 0U;
    uint16_t src_port = 0U;

    {
        const Sync::IrqGuard irq_guard;
        if (m_write_shutdown) {
            emit_sigpipe_if_needed(nosignal);
            return Kernel::FS::kEpipe;
        }
        if (has_dest && dest_addr != nullptr) {
            if (dest_addr->sin_family != static_cast<linux_sa_family_t>(Kernel::UAPI::AF_INET)) {
                return Kernel::FS::kEinval;
            }
            dst_ip = ntohl(dest_addr->sin_addr.s_addr);
            dst_port = ntohs(dest_addr->sin_port);
        } else if (m_has_peer) {
            dst_ip = m_peer_ip;
            dst_port = m_peer_port;
        } else {
            return Kernel::FS::kEnotconn;
        }

        if (dst_ip == 0U || dst_port == 0U) {
            return Kernel::FS::kEinval;
        }
        const uint32_t preferred_src = Ipv4Stack::instance().select_source_ip(dst_ip);
        if (!ensure_ephemeral_port(preferred_src)) {
            return Kernel::FS::kEaddrinuse;
        }
        src_ip = (m_local_ip != Kernel::UAPI::INADDR_ANY) ? m_local_ip : preferred_src;
        src_port = m_local_port;
    }

    uint8_t udp_pkt[kUdpHeaderLen + kInetMaxDgramPayload]{};
    const uint16_t udp_len = static_cast<uint16_t>(kUdpHeaderLen + len);
    write_be16(udp_pkt + 0, src_port);
    write_be16(udp_pkt + 2, dst_port);
    write_be16(udp_pkt + 4, udp_len);
    write_be16(udp_pkt + 6, 0U);
    if (len > 0U) {
        std::memcpy(udp_pkt + kUdpHeaderLen, src, len);
    }
    write_be16(udp_pkt + 6, pseudo_header_checksum(src_ip, dst_ip, IP_PROTO_UDP, udp_len, udp_pkt));

    const int32_t rc =
        Ipv4Stack::instance().send_ipv4_packet(src_ip, dst_ip, IP_PROTO_UDP, udp_pkt, udp_len);
    if (rc < 0) {
        return rc;
    }
    return static_cast<int64_t>(len);
}

int64_t InetSocket::dgram_recvfrom(void* dst, size_t max_len, linux_sockaddr_in* out_src_addr,
                                   bool nonblock, bool peek) noexcept {
    if (m_type != Kernel::UAPI::SOCK_DGRAM) {
        return Kernel::FS::kEopnotsupp;
    }
    if (max_len > 0U && dst == nullptr) {
        return Kernel::FS::kEfault;
    }

    for (;;) {
        {
            const Sync::IrqGuard irq_guard;
            if (m_dgram_queue != nullptr && m_dgram_queue->count > 0U) {
                const InetDgramMessage& msg = m_dgram_queue->msgs[m_dgram_queue->head];
                const size_t copy_len = (msg.len < max_len) ? msg.len : max_len;
                if (copy_len > 0U) {
                    std::memcpy(dst, msg.data, copy_len);
                }
                if (out_src_addr != nullptr) {
                    std::memset(out_src_addr, 0, sizeof(*out_src_addr));
                    out_src_addr->sin_family =
                        static_cast<linux_sa_family_t>(Kernel::UAPI::AF_INET);
                    out_src_addr->sin_port = htons(msg.src_port);
                    out_src_addr->sin_addr.s_addr = htonl(msg.src_ip);
                }
                if (!peek) {
                    m_dgram_queue->head = (m_dgram_queue->head + 1U) % kInetMaxDgrams;
                    --m_dgram_queue->count;
                }
                return static_cast<int64_t>(copy_len);
            }
            if (m_read_shutdown) {
                return 0;
            }
        }

        (void)Ipv4Stack::instance().poll_nic();
        {
            const Sync::IrqGuard irq_guard;
            if (m_dgram_queue != nullptr && m_dgram_queue->count > 0U) {
                continue;
            }
            if (nonblock) {
                return Kernel::FS::kEagain;
            }
            if (has_signal_interrupt()) {
                return Kernel::FS::kEintr;
            }
        }
        m_read_wq.sleep();
    }
}

int64_t InetSocket::dgram_sendto6(const void* src, size_t len, const linux_sockaddr_in6* dest_addr,
                                  bool has_dest, bool nonblock, bool nosignal) noexcept {
    if (!has_dest || dest_addr == nullptr) {
        return dgram_sendto(src, len, nullptr, false, nonblock, nosignal);
    }
    linux_sockaddr_in addr4{};
    const int32_t rc = sockaddr_in6_to_in(*dest_addr, m_ipv6_v6only, addr4);
    if (rc < 0) {
        return rc;
    }
    return dgram_sendto(src, len, &addr4, true, nonblock, nosignal);
}

int64_t InetSocket::dgram_recvfrom6(void* dst, size_t max_len, linux_sockaddr_in6* out_src_addr,
                                    bool nonblock, bool peek) noexcept {
    linux_sockaddr_in addr4{};
    const int64_t rc =
        dgram_recvfrom(dst, max_len, (out_src_addr != nullptr) ? &addr4 : nullptr, nonblock, peek);
    if (rc >= 0 && out_src_addr != nullptr) {
        in_to_sockaddr_in6(ntohl(addr4.sin_addr.s_addr), ntohs(addr4.sin_port), *out_src_addr);
    }
    return rc;
}

int32_t InetSocket::ioctl(uint64_t request, uint64_t arg) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return Kernel::FS::kEinval;
    }
    const uintptr_t root_paddr = proc->address_space().root_paddr();
    const auto user_arg = static_cast<uintptr_t>(arg);
    if (user_arg == 0U) {
        return Kernel::FS::kEfault;
    }

    if (request == Kernel::UAPI::FIONREAD) {
        int32_t avail = 0;
        {
            const Sync::IrqGuard irq_guard;
            if (m_type == Kernel::UAPI::SOCK_STREAM && m_rx_ring != nullptr) {
                avail = static_cast<int32_t>(m_rx_ring->count);
            } else if (m_type == Kernel::UAPI::SOCK_DGRAM && m_dgram_queue != nullptr &&
                       m_dgram_queue->count > 0U) {
                avail = static_cast<int32_t>(m_dgram_queue->msgs[m_dgram_queue->head].len);
            }
        }
        return (Kernel::MM::copy_to_user(root_paddr, user_arg, &avail, sizeof(avail)) < 0)
                   ? Kernel::FS::kEfault
                   : Kernel::FS::kOk;
    }

    const bool has_nic = (Ipv4Stack::instance().nic() != nullptr);
    const uint32_t eth0_ip = Ipv4Stack::instance().nic_ip();
    const uint32_t eth0_mask = Ipv4Stack::instance().nic_mask();

    if (request == Kernel::UAPI::SIOCGIFCONF) {
        linux_ifconf ifc{};
        if (Kernel::MM::copy_from_user(root_paddr, &ifc, user_arg, sizeof(ifc)) < 0) {
            return Kernel::FS::kEfault;
        }
        if (ifc.ifc_len < 0 || ifc.ifc_ifcu.ifc_req == nullptr) {
            return Kernel::FS::kEinval;
        }
        const size_t max_entries = static_cast<size_t>(ifc.ifc_len) / sizeof(linux_ifreq);
        const size_t total_ifaces = has_nic ? 2U : 1U;
        const size_t to_write = (max_entries < total_ifaces) ? max_entries : total_ifaces;

        linux_ifreq entries[2]{};
        std::memcpy(entries[0].ifr_name, "lo", 3U);
        entries[0].ifr_ifru.ifr_addr.sin_family =
            static_cast<linux_sa_family_t>(Kernel::UAPI::AF_INET);
        entries[0].ifr_ifru.ifr_addr.sin_addr.s_addr = htonl(kLoopbackIp);

        if (has_nic) {
            std::memcpy(entries[1].ifr_name, "eth0", 5U);
            entries[1].ifr_ifru.ifr_addr.sin_family =
                static_cast<linux_sa_family_t>(Kernel::UAPI::AF_INET);
            entries[1].ifr_ifru.ifr_addr.sin_addr.s_addr = htonl(eth0_ip);
        }

        const size_t bytes = to_write * sizeof(linux_ifreq);
        if (bytes > 0U &&
            Kernel::MM::copy_to_user(root_paddr, reinterpret_cast<uintptr_t>(ifc.ifc_ifcu.ifc_req),
                                     entries, bytes) < 0) {
            return Kernel::FS::kEfault;
        }
        ifc.ifc_len = static_cast<int32_t>(bytes);
        return (Kernel::MM::copy_to_user(root_paddr, user_arg, &ifc, sizeof(ifc)) < 0)
                   ? Kernel::FS::kEfault
                   : Kernel::FS::kOk;
    }

    if (request == Kernel::UAPI::SIOCGIFFLAGS || request == Kernel::UAPI::SIOCGIFADDR ||
        request == Kernel::UAPI::SIOCGIFNETMASK || request == Kernel::UAPI::SIOCGIFMTU ||
        request == Kernel::UAPI::SIOCGIFINDEX) {
        linux_ifreq ifr{};
        if (Kernel::MM::copy_from_user(root_paddr, &ifr, user_arg, sizeof(ifr)) < 0) {
            return Kernel::FS::kEfault;
        }
        ifr.ifr_name[Kernel::UAPI::IFNAMSIZ - 1U] = '\0';
        const bool is_lo = (std::memcmp(ifr.ifr_name, "lo", 3U) == 0);
        const bool is_eth0 = has_nic && (std::memcmp(ifr.ifr_name, "eth0", 5U) == 0);
        if (!is_lo && !is_eth0) {
            return -19; // ENODEV
        }

        if (request == Kernel::UAPI::SIOCGIFFLAGS) {
            ifr.ifr_ifru.ifr_flags =
                static_cast<int32_t>(is_lo ? (Kernel::UAPI::IFF_UP | Kernel::UAPI::IFF_LOOPBACK |
                                              Kernel::UAPI::IFF_RUNNING)
                                           : (Kernel::UAPI::IFF_UP | Kernel::UAPI::IFF_RUNNING));
        } else if (request == Kernel::UAPI::SIOCGIFADDR) {
            std::memset(&ifr.ifr_ifru.ifr_addr, 0, sizeof(ifr.ifr_ifru.ifr_addr));
            ifr.ifr_ifru.ifr_addr.sin_family =
                static_cast<linux_sa_family_t>(Kernel::UAPI::AF_INET);
            ifr.ifr_ifru.ifr_addr.sin_addr.s_addr = htonl(is_lo ? kLoopbackIp : eth0_ip);
        } else if (request == Kernel::UAPI::SIOCGIFNETMASK) {
            std::memset(&ifr.ifr_ifru.ifr_addr, 0, sizeof(ifr.ifr_ifru.ifr_addr));
            ifr.ifr_ifru.ifr_addr.sin_family =
                static_cast<linux_sa_family_t>(Kernel::UAPI::AF_INET);
            ifr.ifr_ifru.ifr_addr.sin_addr.s_addr = htonl(is_lo ? 0xFF000000U : eth0_mask);
        } else if (request == Kernel::UAPI::SIOCGIFMTU) {
            ifr.ifr_ifru.ifr_mtu = is_lo ? 65536 : static_cast<int32_t>(ETH_DEFAULT_MTU);
        } else {
            ifr.ifr_ifru.ifr_ifindex = is_lo ? 1 : 2;
        }

        return (Kernel::MM::copy_to_user(root_paddr, user_arg, &ifr, sizeof(ifr)) < 0)
                   ? Kernel::FS::kEfault
                   : Kernel::FS::kOk;
    }

    return -25; // ENOTTY
}

int16_t InetSocket::poll(int16_t events) noexcept {
    (void)Ipv4Stack::instance().poll_nic();

    const Sync::IrqGuard irq_guard;
    const uint32_t req = static_cast<uint16_t>(events);
    uint32_t revents = 0U;

    if (m_type == Kernel::UAPI::SOCK_DGRAM) {
        if ((m_dgram_queue != nullptr && m_dgram_queue->count > 0U) || m_read_shutdown) {
            revents |= req & (kPollIn | kPollRdNorm);
        }
        if (!m_write_shutdown) {
            revents |= req & (kPollOut | kPollWrNorm);
        }
        return static_cast<int16_t>(revents);
    }

    if (m_state == InetSocketState::Listen) {
        if (m_backlog_count > 0U) {
            revents |= req & (kPollIn | kPollRdNorm);
        }
        return static_cast<int16_t>(revents);
    }

    if (m_peer_rst) {
        revents |= kPollErr | kPollHup;
    }
    if ((m_rx_ring != nullptr && m_rx_ring->count > 0U) || m_peer_fin || m_read_shutdown) {
        revents |= req & (kPollIn | kPollRdNorm);
    }
    if (m_peer_fin) {
        revents |= kPollHup;
    }
    if (!m_write_shutdown &&
        (m_state == InetSocketState::Established || m_state == InetSocketState::CloseWait)) {
        revents |= req & (kPollOut | kPollWrNorm);
    }
    return static_cast<int16_t>(revents);
}

void InetSocket::enqueue_dgram(uint32_t src_ip, uint16_t src_port, const uint8_t* payload,
                               size_t len) noexcept {
    if (m_dgram_queue == nullptr || m_dgram_queue->count >= kInetMaxDgrams ||
        len > kInetMaxDgramPayload) {
        return;
    }
    InetDgramMessage& slot = m_dgram_queue->msgs[m_dgram_queue->tail];
    slot.src_ip = src_ip;
    slot.src_port = src_port;
    slot.len = len;
    if (payload != nullptr && len > 0U) {
        std::memcpy(slot.data, payload, len);
    }
    m_dgram_queue->tail = (m_dgram_queue->tail + 1U) % kInetMaxDgrams;
    ++m_dgram_queue->count;
    m_read_wq.wake_all();
}

void InetSocket::deliver_udp(uint32_t src_ip, uint16_t src_port, uint32_t dst_ip, uint16_t dst_port,
                             const uint8_t* payload, size_t len) noexcept {
    if (dst_port == 0U) {
        return;
    }
    InetSocket* target = nullptr;
    {
        const Sync::IrqGuard irq_guard;
        for (auto* const sock : g_inet_registry) {
            if (sock == nullptr || sock->m_type != Kernel::UAPI::SOCK_DGRAM || !sock->m_bound ||
                sock->m_local_port != dst_port) {
                continue;
            }
            if (sock->m_local_ip != Kernel::UAPI::INADDR_ANY && sock->m_local_ip != dst_ip) {
                continue;
            }
            if (sock->m_has_peer && (sock->m_peer_ip != src_ip || sock->m_peer_port != src_port)) {
                continue;
            }
            target = sock;
            target->retain();
            break;
        }
    }
    if (target != nullptr) {
        {
            const Sync::IrqGuard irq_guard;
            target->enqueue_dgram(src_ip, src_port, payload, len);
        }
        target->release();
    }
}

void InetSocket::handle_listen_syn(const TcpSegmentView& seg) noexcept {
    if (m_backlog_count >= m_backlog_max || m_backlog_count >= kInetMaxBacklog) {
        return;
    }
    auto* const child = new (std::nothrow) InetSocket(Kernel::UAPI::SOCK_STREAM, m_protocol);
    if (child == nullptr) {
        return;
    }
    child->m_domain = m_domain;
    child->m_bound = true;
    child->m_has_peer = true;
    child->m_local_ip = seg.dst_ip;
    child->m_local_port = m_local_port;
    child->m_peer_ip = seg.src_ip;
    child->m_peer_port = seg.src_port;
    child->m_rcv_nxt = seg.seq + 1U;
    child->m_snd_una = alloc_tcp_isn();
    child->m_snd_nxt = child->m_snd_una;
    child->m_peer_wnd = seg.window;
    child->m_state = InetSocketState::SynReceived;
    child->m_parent_listener = this;

    // Enqueue child on backlog once SynReceived -> Established, OR enqueue on SynReceived so
    // loopback ACK completes immediately.
    m_backlog[m_backlog_tail] = child;
    m_backlog_tail = (m_backlog_tail + 1U) % kInetMaxBacklog;
    ++m_backlog_count;

    (void)child->send_tcp_segment(
        static_cast<uint8_t>(static_cast<uint32_t>(TCP_SYN) | static_cast<uint32_t>(TCP_ACK)));
    if (child->m_state == InetSocketState::Established) {
        m_accept_wq.wake_one();
    }
}

void InetSocket::handle_tcp_segment(const TcpSegmentView& seg) noexcept {
    if ((seg.flags & TCP_RST) != 0U) {
        m_peer_rst = true;
        m_so_error = Kernel::FS::kEconnreset;
        m_state = InetSocketState::Closed;
        clear_retx_queue();
        wake_all_waiters();
        return;
    }

    m_peer_wnd = seg.window;

    if (m_state == InetSocketState::SynSent) {
        const uint32_t syn_ack = static_cast<uint32_t>(TCP_SYN) | static_cast<uint32_t>(TCP_ACK);
        if ((static_cast<uint32_t>(seg.flags) & syn_ack) == syn_ack && seg.ack == m_snd_nxt) {
            m_snd_una = seg.ack;
            ack_retx_segments(seg.ack);
            m_rcv_nxt = seg.seq + 1U;
            m_state = InetSocketState::Established;
            wake_all_waiters();
            (void)send_tcp_segment(TCP_ACK);
        }
        return;
    }

    if (m_state == InetSocketState::SynReceived) {
        if ((seg.flags & TCP_ACK) != 0U && seg.ack == m_snd_nxt) {
            m_snd_una = seg.ack;
            ack_retx_segments(seg.ack);
            m_state = InetSocketState::Established;
            if (m_parent_listener != nullptr) {
                m_parent_listener->m_accept_wq.wake_one();
            }
            wake_all_waiters();
        }
        return;
    }

    bool need_ack = false;
    if ((seg.flags & TCP_ACK) != 0U) {
        if (seq_gt(seg.ack, m_snd_una) && seq_le(seg.ack, m_snd_nxt)) {
            m_snd_una = seg.ack;
            ack_retx_segments(seg.ack);
            m_write_wq.wake_all();
        }
        if (m_state == InetSocketState::FinWait1 && m_snd_una == m_snd_nxt) {
            m_state = InetSocketState::FinWait2;
        } else if (m_state == InetSocketState::LastAck && m_snd_una == m_snd_nxt) {
            m_state = InetSocketState::Closed;
            clear_retx_queue();
        }
    }

    if (seg.payload != nullptr && seg.payload_len > 0U && m_rx_ring != nullptr) {
        if (seg.seq == m_rcv_nxt) {
            const size_t space = kInetStreamBufSize - m_rx_ring->count;
            const size_t copy_len = (seg.payload_len < space) ? seg.payload_len : space;
            for (size_t idx = 0U; idx < copy_len; ++idx) {
                m_rx_ring->data[m_rx_ring->tail] = seg.payload[idx];
                m_rx_ring->tail = (m_rx_ring->tail + 1U) % kInetStreamBufSize;
            }
            m_rx_ring->count += copy_len;
            m_rcv_nxt += static_cast<uint32_t>(copy_len);
            need_ack = true;
            m_read_wq.wake_all();
        }
    }

    if ((seg.flags & TCP_FIN) != 0U) {
        m_peer_fin = true;
        if (seg.seq + static_cast<uint32_t>(seg.payload_len) == m_rcv_nxt) {
            ++m_rcv_nxt;
        }
        if (m_state == InetSocketState::Established) {
            m_state = InetSocketState::CloseWait;
        } else if (m_state == InetSocketState::FinWait1 || m_state == InetSocketState::FinWait2) {
            m_state = InetSocketState::TimeWait;
            m_time_wait_deadline_ns = current_monotonic_ns() + kTcpTimeWaitNs;
        }
        need_ack = true;
        wake_all_waiters();
    }

    if (need_ack) {
        (void)send_tcp_segment(TCP_ACK);
    }
}

void InetSocket::deliver_tcp(const TcpSegmentView& seg) noexcept {
    InetSocket* connected_match = nullptr;
    InetSocket* listener_match = nullptr;

    {
        const Sync::IrqGuard irq_guard;
        for (auto* const sock : g_inet_registry) {
            if (sock == nullptr || sock->m_type != Kernel::UAPI::SOCK_STREAM || !sock->m_bound ||
                sock->m_local_port != seg.dst_port) {
                continue;
            }
            if (sock->m_local_ip != Kernel::UAPI::INADDR_ANY && sock->m_local_ip != seg.dst_ip) {
                continue;
            }
            if (sock->m_has_peer && sock->m_peer_ip == seg.src_ip &&
                sock->m_peer_port == seg.src_port) {
                connected_match = sock;
                connected_match->retain();
                break;
            }
            if (sock->m_state == InetSocketState::Listen && listener_match == nullptr) {
                listener_match = sock;
            }
        }
        if (connected_match == nullptr && listener_match != nullptr) {
            listener_match->retain();
        } else {
            listener_match = nullptr;
        }
    }

    if (connected_match != nullptr) {
        connected_match->handle_tcp_segment(seg);
        connected_match->release();
        return;
    }

    if (listener_match != nullptr) {
        if ((seg.flags & TCP_SYN) != 0U && (seg.flags & TCP_ACK) == 0U) {
            listener_match->handle_listen_syn(seg);
        }
        listener_match->release();
    }
}

int32_t InetSocket::create_file(InetSocket* sock, uint32_t open_flags,
                                Kernel::FS::File** out_file) noexcept {
    if (sock == nullptr || out_file == nullptr) {
        return Kernel::FS::kEinval;
    }
    *out_file = nullptr;

    auto inode = Kernel::FS::RefPtr<Kernel::FS::Inode>::adopt(Kernel::FS::vfs_alloc_inode(nullptr));
    if (!inode) {
        return Kernel::FS::kEnomem;
    }
    inode->set_ino(5ULL);
    inode->set_mode(Kernel::FS::kModeSock | 0660U);
    inode->set_f_ops(&kInetSocketFileOps);

    auto file = Kernel::FS::RefPtr<Kernel::FS::File>::adopt(Kernel::FS::vfs_alloc_file());
    if (!file) {
        return Kernel::FS::kEnfile;
    }

    sock->retain();
    inode->retain();
    file->set_inode(inode.get());
    file->set_flags(open_flags & ~Kernel::FS::kOpenCloexec);
    file->set_f_ops(&kInetSocketFileOps);
    file->set_private_data(sock);

    *out_file = file.detach();
    return Kernel::FS::kOk;
}

} // namespace Kernel::Net
