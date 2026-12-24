// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "net/NetlinkSocket.hpp"

#include "fs/Vfs.hpp"
#include "net/Ipv4Stack.hpp"
#include "process/Process.hpp"
#include "process/Signal.hpp"
#include "sync/IrqGuard.hpp"

#include <cstring>
#include <new>

namespace Kernel::Net {

namespace {

constexpr uint32_t kPollIn = 0x0001U;
constexpr uint32_t kPollOut = 0x0004U;
constexpr uint32_t kPollNval = 0x0020U;
constexpr uint32_t kPollRdNorm = 0x0040U;
constexpr uint32_t kPollWrNorm = 0x0100U;

constexpr uint16_t kArphrdEther = 1U;
constexpr uint16_t kArphrdLoopback = 772U;
constexpr uint8_t kRtScopeUniverse = 0U;
constexpr uint8_t kRtScopeHost = 254U;

NetlinkSocket* g_nl_registry[kMaxNetlinkSockets]{};
uint32_t g_next_nl_port_id = 1000U;

bool has_signal_interrupt() noexcept {
    const auto* const cur = Kernel::Process::Process::current();
    return cur != nullptr && Kernel::Process::has_unblocked_pending_signal(*cur);
}

size_t cstr_len(const char* str) noexcept {
    size_t len = 0U;
    if (str == nullptr) {
        return 0U;
    }
    while (str[len] != '\0') {
        ++len;
    }
    return len;
}

size_t append_rtattr(uint8_t* buf, size_t offset, uint16_t type, const void* data,
                     size_t data_len) noexcept {
    const size_t raw_len = sizeof(linux_rtattr) + data_len;
    const size_t aligned_len = Kernel::UAPI::nlmsg_align(raw_len);
    linux_rtattr attr{};
    attr.rta_len = static_cast<uint16_t>(raw_len);
    attr.rta_type = type;
    std::memcpy(buf + offset, &attr, sizeof(attr));
    if (data != nullptr && data_len > 0U) {
        std::memcpy(buf + offset + sizeof(attr), data, data_len);
    }
    return offset + aligned_len;
}

int64_t nl_file_read(Kernel::FS::File* file, void* buf, size_t count,
                     uint64_t* /*offset*/) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::FS::kEbadf;
    }
    auto* const sock = static_cast<NetlinkSocket*>(file->get_private_data());
    const bool nonblock = (file->get_flags() & Kernel::FS::kOpenNonBlock) != 0U;
    return sock->recv_msg(buf, count, nullptr, nonblock);
}

int64_t nl_file_write(Kernel::FS::File* file, const void* buf, size_t count,
                      uint64_t* /*offset*/) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::FS::kEbadf;
    }
    auto* const sock = static_cast<NetlinkSocket*>(file->get_private_data());
    const bool nonblock = (file->get_flags() & Kernel::FS::kOpenNonBlock) != 0U;
    return sock->send_msg(buf, count, nullptr, false, nonblock);
}

int32_t nl_file_release(Kernel::FS::Inode* /*inode*/, Kernel::FS::File* file) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::FS::kOk;
    }
    auto* const sock = static_cast<NetlinkSocket*>(file->get_private_data());
    file->set_private_data(nullptr);
    sock->close_endpoint();
    sock->release();
    return Kernel::FS::kOk;
}

int64_t nl_file_lseek(Kernel::FS::File* /*file*/, int64_t /*offset*/,
                      Kernel::FS::SeekWhence /*whence*/) noexcept {
    return Kernel::FS::kEspipe;
}

int16_t nl_file_poll(Kernel::FS::File* file, int16_t events) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return static_cast<int16_t>(kPollNval);
    }
    const auto* const sock = static_cast<const NetlinkSocket*>(file->get_private_data());
    return sock->poll(events);
}

const Kernel::FS::FileOperations kNetlinkSocketFileOps{
    .read = nl_file_read,
    .write = nl_file_write,
    .open = nullptr,
    .release = nl_file_release,
    .lseek = nl_file_lseek,
    .ioctl = nullptr,
    .fsync = nullptr,
    .readdir = nullptr,
    .poll = nl_file_poll,
    .mmap = nullptr,
};

} // namespace

const Kernel::FS::FileOperations& netlink_socket_file_ops() noexcept {
    return kNetlinkSocketFileOps;
}

NetlinkSocket::NetlinkSocket(int32_t type, int32_t protocol) noexcept
    : m_type(type), m_protocol(protocol), m_rx_queue(new(std::nothrow) RxQueue{}) {
    register_socket(this);
}

NetlinkSocket::~NetlinkSocket() noexcept {
    unregister_socket(this);
    delete m_rx_queue;
    m_rx_queue = nullptr;
}

void NetlinkSocket::retain() noexcept {
    m_refs.fetch_add(1U, std::memory_order_relaxed);
}

void NetlinkSocket::release() noexcept {
    if (m_refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
        delete this;
    }
}

void NetlinkSocket::reset_registry() noexcept {
    const Sync::IrqGuard irq_guard;
    for (auto& slot : g_nl_registry) {
        slot = nullptr;
    }
    g_next_nl_port_id = 1000U;
}

void NetlinkSocket::register_socket(NetlinkSocket* sock) noexcept {
    if (sock == nullptr) {
        return;
    }
    const Sync::IrqGuard irq_guard;
    for (auto& slot : g_nl_registry) {
        if (slot == sock) {
            return;
        }
    }
    for (auto& slot : g_nl_registry) {
        if (slot == nullptr) {
            slot = sock;
            return;
        }
    }
}

void NetlinkSocket::unregister_socket(const NetlinkSocket* sock) noexcept {
    const Sync::IrqGuard irq_guard;
    for (auto& slot : g_nl_registry) {
        if (slot == sock) {
            slot = nullptr;
        }
    }
}

int32_t NetlinkSocket::bind(const linux_sockaddr_nl& addr) noexcept {
    if (addr.nl_family != static_cast<linux_sa_family_t>(Kernel::UAPI::AF_NETLINK)) {
        return Kernel::FS::kEinval;
    }
    const Sync::IrqGuard irq_guard;
    uint32_t pid = addr.nl_pid;
    if (pid == 0U) {
        const auto* const cur = Kernel::Process::Process::current();
        pid = (cur != nullptr && cur->pid() > 0U) ? cur->pid() : g_next_nl_port_id++;
    }
    m_port_id = pid;
    m_groups = addr.nl_groups;
    m_bound = true;
    return Kernel::FS::kOk;
}

int32_t NetlinkSocket::getsockname(linux_sockaddr_nl& out_addr) const noexcept {
    const Sync::IrqGuard irq_guard;
    std::memset(&out_addr, 0, sizeof(out_addr));
    out_addr.nl_family = static_cast<linux_sa_family_t>(Kernel::UAPI::AF_NETLINK);
    out_addr.nl_pid = m_port_id;
    out_addr.nl_groups = m_groups;
    return Kernel::FS::kOk;
}

int32_t NetlinkSocket::shutdown_rw(int32_t how) noexcept {
    if (how != Kernel::UAPI::SHUT_RD && how != Kernel::UAPI::SHUT_WR &&
        how != Kernel::UAPI::SHUT_RDWR) {
        return Kernel::FS::kEinval;
    }
    const Sync::IrqGuard irq_guard;
    if (how == Kernel::UAPI::SHUT_RD || how == Kernel::UAPI::SHUT_RDWR) {
        m_read_shutdown = true;
    }
    if (how == Kernel::UAPI::SHUT_WR || how == Kernel::UAPI::SHUT_RDWR) {
        m_write_shutdown = true;
    }
    m_read_wq.wake_all();
    return Kernel::FS::kOk;
}

void NetlinkSocket::close_endpoint() noexcept {
    const Sync::IrqGuard irq_guard;
    m_read_shutdown = true;
    m_write_shutdown = true;
    m_bound = false;
    m_read_wq.wake_all();
    unregister_socket(this);
}

void NetlinkSocket::enqueue_msg(uint32_t src_pid, uint32_t src_groups, const void* data,
                                size_t len) noexcept {
    if (m_rx_queue == nullptr || m_rx_queue->count >= kNlMaxQueuedMsgs || len > kNlMaxMsgBytes) {
        return;
    }
    NetlinkMessage& slot = m_rx_queue->msgs[m_rx_queue->tail];
    slot.src_pid = src_pid;
    slot.src_groups = src_groups;
    slot.len = len;
    if (data != nullptr && len > 0U) {
        std::memcpy(slot.data, data, len);
    }
    m_rx_queue->tail = (m_rx_queue->tail + 1U) % kNlMaxQueuedMsgs;
    ++m_rx_queue->count;
    m_read_wq.wake_all();
}

void NetlinkSocket::enqueue_nlmsg_done(uint32_t seq) noexcept {
    linux_nlmsghdr done{};
    done.nlmsg_len = static_cast<uint32_t>(sizeof(done));
    done.nlmsg_type = Kernel::UAPI::NLMSG_DONE;
    done.nlmsg_flags = Kernel::UAPI::NLM_F_MULTI;
    done.nlmsg_seq = seq;
    done.nlmsg_pid = m_port_id;
    enqueue_msg(0U, 0U, &done, sizeof(done));
}

void NetlinkSocket::enqueue_nlmsg_error(const linux_nlmsghdr& req, int32_t err) noexcept {
    linux_nlmsgerr nl_err{};
    nl_err.error = err;
    nl_err.msg = req;

    uint8_t buf[sizeof(linux_nlmsghdr) + sizeof(linux_nlmsgerr)]{};
    linux_nlmsghdr hdr{};
    hdr.nlmsg_len = static_cast<uint32_t>(sizeof(buf));
    hdr.nlmsg_type = Kernel::UAPI::NLMSG_ERROR;
    hdr.nlmsg_flags = 0U;
    hdr.nlmsg_seq = req.nlmsg_seq;
    hdr.nlmsg_pid = m_port_id;

    std::memcpy(buf, &hdr, sizeof(hdr));
    std::memcpy(buf + sizeof(hdr), &nl_err, sizeof(nl_err));
    enqueue_msg(0U, 0U, buf, sizeof(buf));
}

void NetlinkSocket::enqueue_link_dump(uint32_t seq, bool multi) noexcept {
    const uint16_t flags = multi ? Kernel::UAPI::NLM_F_MULTI : 0U;

    auto emit_iface = [&](int32_t ifindex, uint16_t iftype, uint32_t ifflags, const char* ifname,
                          uint32_t mtu_val, const MacAddress& mac) noexcept {
        uint8_t msg[256]{};
        size_t off = sizeof(linux_nlmsghdr);

        linux_ifinfomsg ifi{};
        ifi.ifi_family = 0U;
        ifi.ifi_type = iftype;
        ifi.ifi_index = ifindex;
        ifi.ifi_flags = ifflags;
        ifi.ifi_change = 0xFFFFFFFFU;
        std::memcpy(msg + off, &ifi, sizeof(ifi));
        off += sizeof(ifi);

        off = append_rtattr(msg, off, Kernel::UAPI::IFLA_IFNAME, ifname, cstr_len(ifname) + 1U);
        off = append_rtattr(msg, off, Kernel::UAPI::IFLA_MTU, &mtu_val, sizeof(mtu_val));
        off = append_rtattr(msg, off, Kernel::UAPI::IFLA_ADDRESS, mac.bytes, ETH_ALEN);

        const size_t aligned_total = Kernel::UAPI::nlmsg_align(off);
        linux_nlmsghdr hdr{};
        hdr.nlmsg_len = static_cast<uint32_t>(aligned_total);
        hdr.nlmsg_type = Kernel::UAPI::RTM_NEWLINK;
        hdr.nlmsg_flags = flags;
        hdr.nlmsg_seq = seq;
        hdr.nlmsg_pid = m_port_id;
        std::memcpy(msg, &hdr, sizeof(hdr));

        enqueue_msg(0U, 0U, msg, aligned_total);
    };

    const MacAddress zero_mac{};
    emit_iface(1, kArphrdLoopback,
               Kernel::UAPI::IFF_UP | Kernel::UAPI::IFF_LOOPBACK | Kernel::UAPI::IFF_RUNNING, "lo",
               65536U, zero_mac);

    if (const auto* const nic = Ipv4Stack::instance().nic(); nic != nullptr) {
        emit_iface(2, kArphrdEther, Kernel::UAPI::IFF_UP | Kernel::UAPI::IFF_RUNNING, "eth0",
                   static_cast<uint32_t>(nic->mtu()), nic->mac_address());
    }

    if (multi) {
        enqueue_nlmsg_done(seq);
    }
}

void NetlinkSocket::enqueue_addr_dump(uint32_t seq, bool multi) noexcept {
    const uint16_t flags = multi ? Kernel::UAPI::NLM_F_MULTI : 0U;

    auto emit_addr = [&](uint32_t ifindex, uint8_t prefixlen, uint8_t scope, uint32_t ip_host,
                         const char* label) noexcept {
        uint8_t msg[256]{};
        size_t off = sizeof(linux_nlmsghdr);

        linux_ifaddrmsg ifa{};
        ifa.ifa_family = static_cast<uint8_t>(Kernel::UAPI::AF_INET);
        ifa.ifa_prefixlen = prefixlen;
        ifa.ifa_flags = 0U;
        ifa.ifa_scope = scope;
        ifa.ifa_index = ifindex;
        std::memcpy(msg + off, &ifa, sizeof(ifa));
        off += sizeof(ifa);

        const uint32_t ip_be = htonl(ip_host);
        off = append_rtattr(msg, off, Kernel::UAPI::IFA_ADDRESS, &ip_be, sizeof(ip_be));
        off = append_rtattr(msg, off, Kernel::UAPI::IFA_LOCAL, &ip_be, sizeof(ip_be));
        off = append_rtattr(msg, off, Kernel::UAPI::IFA_LABEL, label, cstr_len(label) + 1U);

        const size_t aligned_total = Kernel::UAPI::nlmsg_align(off);
        linux_nlmsghdr hdr{};
        hdr.nlmsg_len = static_cast<uint32_t>(aligned_total);
        hdr.nlmsg_type = Kernel::UAPI::RTM_NEWADDR;
        hdr.nlmsg_flags = flags;
        hdr.nlmsg_seq = seq;
        hdr.nlmsg_pid = m_port_id;
        std::memcpy(msg, &hdr, sizeof(hdr));

        enqueue_msg(0U, 0U, msg, aligned_total);
    };

    emit_addr(1U, 8U, kRtScopeHost, kLoopbackIp, "lo");
    if (Ipv4Stack::instance().nic() != nullptr) {
        emit_addr(2U, 24U, kRtScopeUniverse, Ipv4Stack::instance().nic_ip(), "eth0");
    }

    if (multi) {
        enqueue_nlmsg_done(seq);
    }
}

int64_t NetlinkSocket::handle_route_request(const uint8_t* data, size_t len) noexcept {
    if (data == nullptr || len < sizeof(linux_nlmsghdr)) {
        return Kernel::FS::kEinval;
    }
    linux_nlmsghdr hdr{};
    std::memcpy(&hdr, data, sizeof(hdr));
    if (hdr.nlmsg_len < sizeof(linux_nlmsghdr) || hdr.nlmsg_len > len) {
        return Kernel::FS::kEinval;
    }

    const bool is_dump = (static_cast<uint32_t>(hdr.nlmsg_flags) & Kernel::UAPI::NLM_F_DUMP) ==
                         Kernel::UAPI::NLM_F_DUMP;

    const Sync::IrqGuard irq_guard;
    if (hdr.nlmsg_type == Kernel::UAPI::RTM_GETLINK) {
        enqueue_link_dump(hdr.nlmsg_seq, is_dump);
    } else if (hdr.nlmsg_type == Kernel::UAPI::RTM_GETADDR) {
        enqueue_addr_dump(hdr.nlmsg_seq, is_dump);
    } else {
        enqueue_nlmsg_error(hdr, Kernel::FS::kEopnotsupp);
    }
    return static_cast<int64_t>(len);
}

int64_t NetlinkSocket::send_msg(const void* data, size_t len, const linux_sockaddr_nl* dest,
                                bool has_dest, bool nonblock) noexcept {
    (void)nonblock;
    if (m_write_shutdown) {
        return Kernel::FS::kEpipe;
    }
    if (len > 0U && data == nullptr) {
        return Kernel::FS::kEfault;
    }
    if (has_dest && dest != nullptr &&
        dest->nl_family != static_cast<linux_sa_family_t>(Kernel::UAPI::AF_NETLINK)) {
        return Kernel::FS::kEinval;
    }

    if (m_protocol == Kernel::UAPI::NETLINK_ROUTE) {
        return handle_route_request(static_cast<const uint8_t*>(data), len);
    }

    if (m_protocol == Kernel::UAPI::NETLINK_KOBJECT_UEVENT) {
        const uint32_t grp = (has_dest && dest != nullptr) ? dest->nl_groups : 1U;
        broadcast_uevent(grp, data, len);
        return static_cast<int64_t>(len);
    }

    return Kernel::FS::kEprotonosupport;
}

int64_t NetlinkSocket::recv_msg(void* dst, size_t max_len, linux_sockaddr_nl* out_src,
                                bool nonblock) noexcept {
    if (max_len > 0U && dst == nullptr) {
        return Kernel::FS::kEfault;
    }

    for (;;) {
        {
            const Sync::IrqGuard irq_guard;
            if (m_rx_queue != nullptr && m_rx_queue->count > 0U) {
                const NetlinkMessage& msg = m_rx_queue->msgs[m_rx_queue->head];
                const size_t copy_len = (msg.len < max_len) ? msg.len : max_len;
                if (copy_len > 0U) {
                    std::memcpy(dst, msg.data, copy_len);
                }
                if (out_src != nullptr) {
                    std::memset(out_src, 0, sizeof(*out_src));
                    out_src->nl_family = static_cast<linux_sa_family_t>(Kernel::UAPI::AF_NETLINK);
                    out_src->nl_pid = msg.src_pid;
                    out_src->nl_groups = msg.src_groups;
                }
                m_rx_queue->head = (m_rx_queue->head + 1U) % kNlMaxQueuedMsgs;
                --m_rx_queue->count;
                return static_cast<int64_t>(copy_len);
            }
            if (m_read_shutdown) {
                return 0;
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

int16_t NetlinkSocket::poll(int16_t events) const noexcept {
    const Sync::IrqGuard irq_guard;
    const uint32_t req = static_cast<uint16_t>(events);
    uint32_t revents = 0U;

    if ((m_rx_queue != nullptr && m_rx_queue->count > 0U) || m_read_shutdown) {
        revents |= req & (kPollIn | kPollRdNorm);
    }
    if (!m_write_shutdown) {
        revents |= req & (kPollOut | kPollWrNorm);
    }
    return static_cast<int16_t>(revents);
}

void NetlinkSocket::broadcast_uevent(uint32_t group_mask, const void* data, size_t len) noexcept {
    if (group_mask == 0U || len > kNlMaxMsgBytes) {
        return;
    }
    const Sync::IrqGuard irq_guard;
    for (auto* const sock : g_nl_registry) {
        if (sock == nullptr || sock->m_protocol != Kernel::UAPI::NETLINK_KOBJECT_UEVENT ||
            !sock->m_bound || (sock->m_groups & group_mask) == 0U) {
            continue;
        }
        sock->enqueue_msg(0U, group_mask, data, len);
    }
}

void NetlinkSocket::broadcast_device_uevent(const char* devpath, const char* subsystem,
                                            const char* devname) noexcept {
    if (devpath == nullptr || subsystem == nullptr) {
        return;
    }
    char buf[kNlMaxMsgBytes]{};
    size_t pos = 0U;
    auto append = [&](const char* str) noexcept -> bool {
        if (str == nullptr) {
            return true;
        }
        const size_t n = cstr_len(str);
        if (pos + n > sizeof(buf)) {
            return false;
        }
        std::memcpy(buf + pos, str, n);
        pos += n;
        return true;
    };
    auto finish_field = [&]() noexcept -> bool {
        if (pos >= sizeof(buf)) {
            return false;
        }
        buf[pos++] = '\0';
        return true;
    };

    if (!append("add@") || !append(devpath) || !finish_field() || !append("ACTION=add") ||
        !finish_field() || !append("DEVPATH=") || !append(devpath) || !finish_field() ||
        !append("SUBSYSTEM=") || !append(subsystem) || !finish_field()) {
        return;
    }
    if (devname != nullptr && devname[0] != '\0') {
        if (!append("DEVNAME=") || !append(devname) || !finish_field()) {
            return;
        }
    }
    broadcast_uevent(1U, buf, pos);
}

int32_t NetlinkSocket::create_file(NetlinkSocket* sock, uint32_t open_flags,
                                   Kernel::FS::File** out_file) noexcept {
    if (sock == nullptr || out_file == nullptr) {
        return Kernel::FS::kEinval;
    }
    *out_file = nullptr;

    auto inode = Kernel::FS::RefPtr<Kernel::FS::Inode>::adopt(Kernel::FS::vfs_alloc_inode(nullptr));
    if (!inode) {
        return Kernel::FS::kEnomem;
    }
    inode->set_ino(6ULL);
    inode->set_mode(Kernel::FS::kModeSock | 0660U);
    inode->set_f_ops(&kNetlinkSocketFileOps);

    auto file = Kernel::FS::RefPtr<Kernel::FS::File>::adopt(Kernel::FS::vfs_alloc_file());
    if (!file) {
        return Kernel::FS::kEnfile;
    }

    sock->retain();
    inode->retain();
    file->set_inode(inode.get());
    file->set_flags(open_flags & ~Kernel::FS::kOpenCloexec);
    file->set_f_ops(&kNetlinkSocketFileOps);
    file->set_private_data(sock);

    *out_file = file.detach();
    return Kernel::FS::kOk;
}

} // namespace Kernel::Net
