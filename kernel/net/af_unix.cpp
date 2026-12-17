// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "net/af_unix.hpp"

#include "fs/Vfs.hpp"
#include "process/Process.hpp"
#include "process/Signal.hpp"
#include "process/scheduler.hpp"
#include "sync/IrqGuard.hpp"

#include <cstring>
#include <new>

namespace Kernel::Net {

namespace {

constexpr int16_t kPollIn = 0x0001;
constexpr int16_t kPollOut = 0x0004;
constexpr int16_t kPollErr = 0x0008;
constexpr int16_t kPollHup = 0x0010;
constexpr int16_t kPollNval = 0x0020;
constexpr int16_t kPollRdNorm = 0x0040;
constexpr int16_t kPollWrNorm = 0x0100;

struct BoundSocketEntry {
    const Kernel::FS::Inode* inode{nullptr};
    UnixSocket* sock{nullptr};
};

BoundSocketEntry g_bound_registry[kUnixMaxBoundSockets]{};

size_t bounded_sun_path_len(const linux_sockaddr_un& addr) noexcept {
    size_t len = 0U;
    while (len < sizeof(addr.sun_path) && addr.sun_path[len] != '\0') {
        ++len;
    }
    return len;
}

bool has_signal_interrupt() noexcept {
    const auto* const cur = Kernel::Process::Process::current();
    return cur != nullptr && Kernel::Process::has_unblocked_pending_signal(*cur);
}

void release_rights_batch(UnixRightsBatch& batch) noexcept {
    for (size_t idx = 0U; idx < batch.count && idx < kUnixMaxRightsPerMsg; ++idx) {
        if (batch.files[idx] != nullptr) {
            batch.files[idx]->release();
            batch.files[idx] = nullptr;
        }
    }
    batch.count = 0U;
    batch.byte_pos = 0ULL;
}

void emit_sigpipe_if_needed(bool nosignal) noexcept {
    if (nosignal) {
        return;
    }
    if (auto* const cur = Kernel::Process::Process::current(); cur != nullptr) {
        Kernel::Process::send_signal(*cur, Kernel::Process::SIG_PIPE);
    }
}

int64_t unix_file_read(Kernel::FS::File* file, void* buf, size_t count,
                       uint64_t* /*offset*/) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::FS::kEbadf;
    }
    auto* const sock = static_cast<UnixSocket*>(file->get_private_data());
    const bool nonblock = (file->get_flags() & Kernel::FS::kOpenNonBlock) != 0U;
    if (Kernel::UAPI::is_unix_dgram_like(sock->sock_type())) {
        return sock->dgram_recvfrom(buf, count, nullptr, nonblock);
    }
    return sock->stream_read(buf, count, nonblock);
}

int64_t unix_file_write(Kernel::FS::File* file, const void* buf, size_t count,
                        uint64_t* /*offset*/) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::FS::kEbadf;
    }
    auto* const sock = static_cast<UnixSocket*>(file->get_private_data());
    const bool nonblock = (file->get_flags() & Kernel::FS::kOpenNonBlock) != 0U;
    if (Kernel::UAPI::is_unix_dgram_like(sock->sock_type())) {
        return sock->dgram_sendto(buf, count, nullptr, false, nonblock, false, nullptr);
    }
    return sock->stream_write(buf, count, nonblock, false);
}

int32_t unix_file_release(Kernel::FS::Inode* /*inode*/, Kernel::FS::File* file) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::FS::kOk;
    }
    auto* const sock = static_cast<UnixSocket*>(file->get_private_data());
    file->set_private_data(nullptr);
    sock->close_endpoint();
    sock->release();
    return Kernel::FS::kOk;
}

int64_t unix_file_lseek(Kernel::FS::File* /*file*/, int64_t /*offset*/,
                        Kernel::FS::SeekWhence /*whence*/) noexcept {
    return Kernel::FS::kEspipe;
}

int16_t unix_file_poll(Kernel::FS::File* file, int16_t events) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return kPollNval;
    }
    const auto* const sock = static_cast<const UnixSocket*>(file->get_private_data());
    return sock->poll(events);
}

uint64_t unix_file_event_epoch(Kernel::FS::File* file) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return 0ULL;
    }
    const auto* const sock = static_cast<const UnixSocket*>(file->get_private_data());
    return sock->event_epoch();
}

const Kernel::FS::FileOperations kUnixSocketFileOps{
    .read = unix_file_read,
    .write = unix_file_write,
    .open = nullptr,
    .release = unix_file_release,
    .lseek = unix_file_lseek,
    .ioctl = nullptr,
    .fsync = nullptr,
    .readdir = nullptr,
    .poll = unix_file_poll,
    .mmap = nullptr,
    .event_epoch = unix_file_event_epoch,
};

} // namespace

const Kernel::FS::FileOperations& unix_socket_file_ops() noexcept {
    return kUnixSocketFileOps;
}

UnixSocket::UnixSocket(int32_t domain, int32_t type) noexcept
    : m_refs(1U), m_domain(domain),
      m_type(static_cast<int32_t>(static_cast<uint32_t>(type) &
                                  static_cast<uint32_t>(Kernel::UAPI::SOCK_TYPE_MASK))) {
    m_bound_addr.sun_family = static_cast<linux_sa_family_t>(Kernel::UAPI::AF_UNIX);
    m_peer_addr.sun_family = static_cast<linux_sa_family_t>(Kernel::UAPI::AF_UNIX);
}

void UnixSocket::retain() noexcept {
    m_refs.fetch_add(1U, std::memory_order_acq_rel);
}

void UnixSocket::release() noexcept {
    if (m_refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
        if (m_owns_rings) {
            while (m_owned_ring_a.rights_count > 0U) {
                release_rights_batch(m_owned_ring_a.rights_queue[m_owned_ring_a.rights_head]);
                m_owned_ring_a.rights_head =
                    (m_owned_ring_a.rights_head + 1U) % kUnixMaxRightsBatches;
                --m_owned_ring_a.rights_count;
            }
            while (m_owned_ring_b.rights_count > 0U) {
                release_rights_batch(m_owned_ring_b.rights_queue[m_owned_ring_b.rights_head]);
                m_owned_ring_b.rights_head =
                    (m_owned_ring_b.rights_head + 1U) % kUnixMaxRightsBatches;
                --m_owned_ring_b.rights_count;
            }
            m_owned_ring_a.~StreamRing();
            m_owned_ring_b.~StreamRing();
        }
        while (m_dgram.count > 0U) {
            release_rights_batch(m_dgram.slots[m_dgram.head].rights);
            m_dgram.head = (m_dgram.head + 1U) % kUnixMaxDgrams;
            --m_dgram.count;
        }
        delete this;
    }
}

void UnixSocket::register_bound_inode(Kernel::FS::Inode* inode, UnixSocket* sock) noexcept {
    if (inode == nullptr || sock == nullptr) {
        return;
    }
    const Sync::IrqGuard irq_guard;
    for (auto& entry : g_bound_registry) {
        if (entry.inode == inode) {
            entry.sock = sock;
            return;
        }
    }
    for (auto& entry : g_bound_registry) {
        if (entry.inode == nullptr) {
            entry.inode = inode;
            entry.sock = sock;
            return;
        }
    }
}

void UnixSocket::unregister_bound_inode(Kernel::FS::Inode* inode, const UnixSocket* sock) noexcept {
    if (inode == nullptr) {
        return;
    }
    const Sync::IrqGuard irq_guard;
    for (auto& entry : g_bound_registry) {
        if (entry.inode == inode && (sock == nullptr || entry.sock == sock)) {
            entry.inode = nullptr;
            entry.sock = nullptr;
        }
    }
}

UnixSocket* UnixSocket::lookup_bound_inode(const Kernel::FS::Inode* inode) noexcept {
    if (inode == nullptr) {
        return nullptr;
    }
    const Sync::IrqGuard irq_guard;
    for (const auto& entry : g_bound_registry) {
        if (entry.inode == inode) {
            return entry.sock;
        }
    }
    return nullptr;
}

void UnixSocket::reset_registry() noexcept {
    const Sync::IrqGuard irq_guard;
    for (auto& entry : g_bound_registry) {
        entry.inode = nullptr;
        entry.sock = nullptr;
    }
}

void UnixSocket::attach_connected_pair(UnixSocket* peer, StreamRing* inbound,
                                       StreamRing* outbound) noexcept {
    m_peer = peer;
    m_rx_ring = inbound;
    m_tx_ring = outbound;
    m_state = UnixSocketState::Connected;
}

void UnixSocket::enqueue_pending_connection(UnixSocket* client) noexcept {
    if (client == nullptr || m_backlog_count >= m_backlog_max ||
        m_backlog_count >= kUnixMaxBacklog) {
        return;
    }
    client->retain();
    m_backlog[m_backlog_tail] = client;
    m_backlog_tail = (m_backlog_tail + 1U) % kUnixMaxBacklog;
    ++m_backlog_count;
    m_accept_wq.wake_one();
}

void UnixSocket::wake_all_waiters() noexcept {
    m_read_wq.wake_all();
    m_write_wq.wake_all();
    m_accept_wq.wake_all();
    m_connect_wq.wake_all();
}

int32_t UnixSocket::bind(const linux_sockaddr_un& addr, Kernel::FS::Dentry* cwd) noexcept {
    const Sync::IrqGuard irq_guard;
    if (m_state != UnixSocketState::Unbound) {
        return Kernel::FS::kEinval;
    }
    if (addr.sun_family != static_cast<linux_sa_family_t>(Kernel::UAPI::AF_UNIX)) {
        return Kernel::FS::kEafnosupport;
    }

    const size_t path_len = bounded_sun_path_len(addr);
    if (path_len == 0U || path_len >= sizeof(addr.sun_path)) {
        return Kernel::FS::kEaddrnotavail;
    }

    Kernel::FS::Dentry* existing = nullptr;
    if (Kernel::FS::vfs_namei(Kernel::FS::StringView(addr.sun_path, path_len), cwd, &existing,
                              false) == Kernel::FS::kOk) {
        if (existing != nullptr) {
            existing->release();
        }
        return Kernel::FS::kEaddrinuse;
    }

    const int32_t mk_rc = Kernel::FS::vfs_mknod_at(
        cwd, Kernel::FS::StringView(addr.sun_path, path_len), Kernel::FS::kModeSock | 0660U, 0ULL);
    if (mk_rc != Kernel::FS::kOk) {
        return mk_rc;
    }

    Kernel::FS::Dentry* created = nullptr;
    const int32_t lookup_rc = Kernel::FS::vfs_namei(Kernel::FS::StringView(addr.sun_path, path_len),
                                                    cwd, &created, false);
    if (lookup_rc != Kernel::FS::kOk || created == nullptr || created->get_inode() == nullptr) {
        if (created != nullptr) {
            created->release();
        }
        return (lookup_rc != Kernel::FS::kOk) ? lookup_rc : Kernel::FS::kEio;
    }

    m_bound_inode = created->get_inode();
    m_bound_inode->retain();
    created->release();

    std::memset(&m_bound_addr, 0, sizeof(m_bound_addr));
    m_bound_addr.sun_family = static_cast<linux_sa_family_t>(Kernel::UAPI::AF_UNIX);
    std::memcpy(m_bound_addr.sun_path, addr.sun_path, path_len);

    register_bound_inode(m_bound_inode, this);
    m_state = UnixSocketState::Bound;
    return Kernel::FS::kOk;
}

int32_t UnixSocket::listen(int32_t backlog) noexcept {
    const Sync::IrqGuard irq_guard;
    if (m_type != Kernel::UAPI::SOCK_STREAM) {
        return Kernel::FS::kEopnotsupp;
    }
    if (m_state != UnixSocketState::Bound && m_state != UnixSocketState::Listening) {
        return Kernel::FS::kEinval;
    }
    const size_t cap = (backlog <= 0) ? 1U : static_cast<size_t>(backlog);
    m_backlog_max = (cap < kUnixMaxBacklog) ? cap : kUnixMaxBacklog;
    m_state = UnixSocketState::Listening;
    return Kernel::FS::kOk;
}

int32_t UnixSocket::connect(const linux_sockaddr_un& addr, bool nonblock,
                            Kernel::FS::Dentry* cwd) noexcept {
    if (m_type != Kernel::UAPI::SOCK_STREAM) {
        return Kernel::FS::kEopnotsupp;
    }
    if (addr.sun_family != static_cast<linux_sa_family_t>(Kernel::UAPI::AF_UNIX)) {
        return Kernel::FS::kEafnosupport;
    }
    if (m_state == UnixSocketState::Connected) {
        return Kernel::FS::kEisconn;
    }
    if (m_state == UnixSocketState::Closed) {
        return Kernel::FS::kEinval;
    }

    const size_t path_len = bounded_sun_path_len(addr);
    if (path_len == 0U || path_len >= sizeof(addr.sun_path)) {
        return Kernel::FS::kEaddrnotavail;
    }

    Kernel::FS::Dentry* target = nullptr;
    const int32_t lrc =
        Kernel::FS::vfs_namei(Kernel::FS::StringView(addr.sun_path, path_len), cwd, &target, true);
    if (lrc != Kernel::FS::kOk || target == nullptr || target->get_inode() == nullptr) {
        if (target != nullptr) {
            target->release();
        }
        return (lrc != Kernel::FS::kOk) ? lrc : Kernel::FS::kEnoent;
    }

    Kernel::FS::Inode* const target_inode = target->get_inode();
    if (!target_inode->is_sock()) {
        target->release();
        return Kernel::FS::kEnotsock;
    }

    UnixSocket* const listener = lookup_bound_inode(target_inode);
    target->release();

    if (listener == nullptr || listener->m_state != UnixSocketState::Listening) {
        return Kernel::FS::kEconnrefused;
    }

    {
        const Sync::IrqGuard irq_guard;
        if (listener->m_state != UnixSocketState::Listening) {
            return Kernel::FS::kEconnrefused;
        }
        if (m_connect_pending) {
            if (nonblock) {
                return Kernel::FS::kEagain;
            }
        } else {
            if (listener->m_backlog_count >= listener->m_backlog_max) {
                return Kernel::FS::kEagain;
            }
            m_connect_pending = true;
            m_connect_accepted = false;
            m_connect_error = 0;
            listener->enqueue_pending_connection(this);
            if (nonblock) {
                return Kernel::FS::kOk;
            }
        }
    }

    while (true) {
        {
            const Sync::IrqGuard irq_guard;
            if (m_connect_error != 0) {
                return m_connect_error;
            }
            if (m_connect_accepted && m_state == UnixSocketState::Connected) {
                m_peer_addr = listener->m_bound_addr;
                return Kernel::FS::kOk;
            }
            if (listener->m_state != UnixSocketState::Listening) {
                return Kernel::FS::kEconnrefused;
            }
            if (has_signal_interrupt()) {
                return Kernel::FS::kEintr;
            }
        }
        m_connect_wq.sleep();
    }
}

int32_t UnixSocket::accept(UnixSocket*& out_accepted, bool nonblock) noexcept {
    out_accepted = nullptr;
    if (m_type != Kernel::UAPI::SOCK_STREAM) {
        return Kernel::FS::kEopnotsupp;
    }

    while (true) {
        {
            const Sync::IrqGuard irq_guard;
            if (m_state != UnixSocketState::Listening) {
                return Kernel::FS::kEinval;
            }
            if (m_backlog_count > 0U) {
                UnixSocket* const client = m_backlog[m_backlog_head];
                m_backlog[m_backlog_head] = nullptr;
                m_backlog_head = (m_backlog_head + 1U) % kUnixMaxBacklog;
                --m_backlog_count;
                if (client == nullptr) {
                    continue;
                }
                if (client->m_state == UnixSocketState::Closed) {
                    client->m_connect_pending = false;
                    client->release();
                    continue;
                }

                auto* const server_ep = new (std::nothrow) UnixSocket(m_domain, m_type);
                if (server_ep == nullptr) {
                    client->m_connect_pending = false;
                    client->m_connect_error = Kernel::FS::kEnomem;
                    client->m_connect_wq.wake_all();
                    client->release();
                    return Kernel::FS::kEnomem;
                }

                auto* const ring_a = new (std::nothrow) StreamRing{};
                auto* const ring_b = new (std::nothrow) StreamRing{};
                if (ring_a == nullptr || ring_b == nullptr) {
                    delete ring_a;
                    delete ring_b;
                    server_ep->release();
                    client->m_connect_pending = false;
                    client->m_connect_error = Kernel::FS::kEnomem;
                    client->m_connect_wq.wake_all();
                    client->release();
                    return Kernel::FS::kEnomem;
                }

                ring_a->heap_allocated = true;
                ring_a->refs = 2U;
                ring_b->heap_allocated = true;
                ring_b->refs = 2U;

                // server_ep reads from ring_a and writes to ring_b;
                // client reads from ring_b and writes to ring_a.
                server_ep->m_owned_ring_a.~StreamRing();
                server_ep->m_owned_ring_b.~StreamRing();
                server_ep->m_owns_rings = false;

                server_ep->attach_connected_pair(client, ring_a, ring_b);
                server_ep->m_bound_addr = m_bound_addr;
                server_ep->m_peer_addr = client->m_bound_addr;
                server_ep->retain();

                client->m_peer = server_ep;
                client->m_rx_ring = ring_b;
                client->m_tx_ring = ring_a;
                client->m_peer_addr = m_bound_addr;
                client->m_state = UnixSocketState::Connected;
                client->m_connect_pending = false;
                client->m_connect_accepted = true;
                client->m_connect_error = 0;
                client->m_connect_wq.wake_all();

                out_accepted = server_ep;
                return Kernel::FS::kOk;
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

int32_t UnixSocket::shutdown_rw(int32_t how) noexcept {
    if (how != Kernel::UAPI::SHUT_RD && how != Kernel::UAPI::SHUT_WR &&
        how != Kernel::UAPI::SHUT_RDWR) {
        return Kernel::FS::kEinval;
    }

    const Sync::IrqGuard irq_guard;
    const bool shut_rd = (how == Kernel::UAPI::SHUT_RD || how == Kernel::UAPI::SHUT_RDWR);
    const bool shut_wr = (how == Kernel::UAPI::SHUT_WR || how == Kernel::UAPI::SHUT_RDWR);

    if (m_type == Kernel::UAPI::SOCK_STREAM) {
        if (shut_wr && m_tx_ring != nullptr) {
            m_tx_ring->write_shutdown = true;
            m_tx_ring->peer_closed = true;
            if (m_peer != nullptr) {
                m_peer->m_read_wq.wake_all();
            }
        }
        if (shut_rd && m_rx_ring != nullptr) {
            m_rx_ring->write_shutdown = true;
            if (m_peer != nullptr) {
                m_peer->m_write_wq.wake_all();
            }
        }
    } else {
        if (shut_rd) {
            m_dgram.read_shutdown = true;
        }
        if (shut_wr) {
            m_dgram.write_shutdown = true;
        }
    }

    wake_all_waiters();
    return Kernel::FS::kOk;
}

void UnixSocket::close_endpoint() noexcept {
    UnixSocket* peer_to_release = nullptr;
    UnixSocket* backlog_to_release[kUnixMaxBacklog]{};
    size_t backlog_release_count = 0U;
    StreamRing* ring_a_to_delete = nullptr;
    StreamRing* ring_b_to_delete = nullptr;

    {
        const Sync::IrqGuard irq_guard;
        if (m_state == UnixSocketState::Closed) {
            return;
        }
        m_state = UnixSocketState::Closed;

        if (m_bound_inode != nullptr) {
            unregister_bound_inode(m_bound_inode, this);
            m_bound_inode->release();
            m_bound_inode = nullptr;
        }

        // Wake any pending unaccepted clients with -ECONNREFUSED
        while (m_backlog_count > 0U) {
            UnixSocket* const client = m_backlog[m_backlog_head];
            m_backlog[m_backlog_head] = nullptr;
            m_backlog_head = (m_backlog_head + 1U) % kUnixMaxBacklog;
            --m_backlog_count;
            if (client != nullptr) {
                client->m_connect_pending = false;
                client->m_connect_error = Kernel::FS::kEconnrefused;
                client->m_connect_accepted = false;
                client->m_connect_wq.wake_all();
                backlog_to_release[backlog_release_count++] = client;
            }
        }

        if (m_tx_ring != nullptr) {
            m_tx_ring->peer_closed = true;
            m_tx_ring->write_shutdown = true;
            if (m_tx_ring->heap_allocated && m_tx_ring->refs > 0U) {
                --m_tx_ring->refs;
                if (m_tx_ring->refs == 0U) {
                    ring_b_to_delete = m_tx_ring;
                }
            }
        }
        if (m_rx_ring != nullptr) {
            m_rx_ring->peer_closed = true;
            if (m_rx_ring->heap_allocated && m_rx_ring->refs > 0U) {
                --m_rx_ring->refs;
                if (m_rx_ring->refs == 0U) {
                    ring_a_to_delete = m_rx_ring;
                }
            }
        }

        if (m_peer != nullptr) {
            peer_to_release = m_peer;
            m_peer->wake_all_waiters();
            m_peer = nullptr;
        }

        m_rx_ring = nullptr;
        m_tx_ring = nullptr;

        m_dgram.closed = true;
        m_dgram.read_shutdown = true;
        m_dgram.write_shutdown = true;
        wake_all_waiters();
    }

    for (size_t i = 0U; i < backlog_release_count; ++i) {
        backlog_to_release[i]->release();
    }
    if (peer_to_release != nullptr) {
        peer_to_release->release();
    }
    if (ring_a_to_delete != nullptr) {
        while (ring_a_to_delete->rights_count > 0U) {
            release_rights_batch(ring_a_to_delete->rights_queue[ring_a_to_delete->rights_head]);
            ring_a_to_delete->rights_head =
                (ring_a_to_delete->rights_head + 1U) % kUnixMaxRightsBatches;
            --ring_a_to_delete->rights_count;
        }
        delete ring_a_to_delete;
    }
    if (ring_b_to_delete != nullptr) {
        while (ring_b_to_delete->rights_count > 0U) {
            release_rights_batch(ring_b_to_delete->rights_queue[ring_b_to_delete->rights_head]);
            ring_b_to_delete->rights_head =
                (ring_b_to_delete->rights_head + 1U) % kUnixMaxRightsBatches;
            --ring_b_to_delete->rights_count;
        }
        delete ring_b_to_delete;
    }
}

int64_t UnixSocket::stream_read(void* dst, size_t count, bool nonblock) noexcept {
    return stream_read_with_rights(dst, count, nonblock, nullptr);
}

int64_t UnixSocket::stream_read_with_rights(void* dst, size_t count, bool nonblock,
                                            UnixRightsBatch* out_rights) noexcept {
    if (out_rights != nullptr) {
        out_rights->count = 0U;
        out_rights->byte_pos = 0ULL;
    }
    if (m_type != Kernel::UAPI::SOCK_STREAM) {
        return Kernel::FS::kEopnotsupp;
    }
    if (count == 0U) {
        return 0;
    }
    if (dst == nullptr) {
        return Kernel::FS::kEinval;
    }

    auto* const out = static_cast<uint8_t*>(dst);

    while (true) {
        UnixRightsBatch dropped_rights{};
        bool have_dropped_rights = false;
        int64_t read_ret = 0;
        bool should_return = false;

        {
            const Sync::IrqGuard irq_guard;
            if (m_state == UnixSocketState::Unbound || m_state == UnixSocketState::Bound ||
                m_state == UnixSocketState::Listening) {
                return Kernel::FS::kEnotconn;
            }
            if (m_rx_ring == nullptr) {
                return 0;
            }
            if (m_rx_ring->count > 0U) {
                size_t to_read = (count < m_rx_ring->count) ? count : m_rx_ring->count;
                const uint64_t read_start_pos = m_rx_ring->total_read;

                // Respect rights batch boundaries so each message receives its exact SCM_RIGHTS
                if (m_rx_ring->rights_count > 0U) {
                    const UnixRightsBatch& head_batch =
                        m_rx_ring->rights_queue[m_rx_ring->rights_head];
                    if (head_batch.byte_pos > read_start_pos) {
                        const uint64_t until_rights = head_batch.byte_pos - read_start_pos;
                        if (until_rights < static_cast<uint64_t>(to_read)) {
                            to_read = static_cast<size_t>(until_rights);
                        }
                    } else {
                        // Pop this rights batch since our read begins at/after its byte_pos
                        if (m_rx_ring->rights_count > 1U) {
                            const size_t next_idx =
                                (m_rx_ring->rights_head + 1U) % kUnixMaxRightsBatches;
                            const uint64_t next_pos = m_rx_ring->rights_queue[next_idx].byte_pos;
                            if (next_pos > read_start_pos) {
                                const uint64_t until_next = next_pos - read_start_pos;
                                if (until_next < static_cast<uint64_t>(to_read)) {
                                    to_read = static_cast<size_t>(until_next);
                                }
                            }
                        }
                        if (out_rights != nullptr) {
                            *out_rights = head_batch;
                        } else {
                            dropped_rights = head_batch;
                            have_dropped_rights = true;
                        }
                        m_rx_ring->rights_queue[m_rx_ring->rights_head] = UnixRightsBatch{};
                        m_rx_ring->rights_head =
                            (m_rx_ring->rights_head + 1U) % kUnixMaxRightsBatches;
                        --m_rx_ring->rights_count;
                    }
                }

                for (size_t idx = 0U; idx < to_read; ++idx) {
                    out[idx] = m_rx_ring->buf[m_rx_ring->head];
                    m_rx_ring->head = (m_rx_ring->head + 1U) % kUnixStreamBufSize;
                }
                m_rx_ring->count -= to_read;
                m_rx_ring->total_read += to_read;
                if (m_peer != nullptr) {
                    m_peer->m_write_wq.wake_all();
                }
                read_ret = static_cast<int64_t>(to_read);
                should_return = true;
            } else if (m_rx_ring->peer_closed || m_rx_ring->write_shutdown ||
                       m_state == UnixSocketState::Closed) {
                return 0; // EOF
            } else if (nonblock) {
                return Kernel::FS::kEagain;
            } else if (has_signal_interrupt()) {
                return Kernel::FS::kEintr;
            }
        }

        if (have_dropped_rights) {
            release_rights_batch(dropped_rights);
        }
        if (should_return) {
            return read_ret;
        }
        m_read_wq.sleep();
    }
}

int64_t UnixSocket::stream_write(const void* src, size_t count, bool nonblock,
                                 bool nosignal) noexcept {
    return stream_write_with_rights(src, count, nonblock, nosignal, nullptr);
}

int64_t UnixSocket::stream_write_with_rights(const void* src, size_t count, bool nonblock,
                                             bool nosignal, UnixRightsBatch* in_rights) noexcept {
    if (m_type != Kernel::UAPI::SOCK_STREAM) {
        return Kernel::FS::kEopnotsupp;
    }
    if (count == 0U) {
        return 0;
    }
    if (src == nullptr) {
        return Kernel::FS::kEinval;
    }

    const auto* const in = static_cast<const uint8_t*>(src);
    size_t total_written = 0U;
    bool rights_pending = (in_rights != nullptr && in_rights->count > 0U);

    while (total_written < count) {
        {
            const Sync::IrqGuard irq_guard;
            if (m_state == UnixSocketState::Unbound || m_state == UnixSocketState::Bound ||
                m_state == UnixSocketState::Listening) {
                return Kernel::FS::kEnotconn;
            }
            if (m_tx_ring == nullptr || m_tx_ring->peer_closed || m_tx_ring->write_shutdown ||
                m_state == UnixSocketState::Closed) {
                if (total_written > 0U) {
                    return static_cast<int64_t>(total_written);
                }
                emit_sigpipe_if_needed(nosignal);
                return Kernel::FS::kEpipe;
            }

            const bool rights_space_ok =
                (!rights_pending || m_tx_ring->rights_count < kUnixMaxRightsBatches);
            if (m_tx_ring->count < kUnixStreamBufSize && rights_space_ok) {
                if (rights_pending) {
                    in_rights->byte_pos = m_tx_ring->total_written;
                    m_tx_ring->rights_queue[m_tx_ring->rights_tail] = *in_rights;
                    m_tx_ring->rights_tail = (m_tx_ring->rights_tail + 1U) % kUnixMaxRightsBatches;
                    ++m_tx_ring->rights_count;
                    *in_rights = UnixRightsBatch{};
                    rights_pending = false;
                }

                const size_t space = kUnixStreamBufSize - m_tx_ring->count;
                const size_t rem = count - total_written;
                const size_t batch = (rem < space) ? rem : space;

                for (size_t idx = 0U; idx < batch; ++idx) {
                    m_tx_ring->buf[m_tx_ring->tail] = in[total_written + idx];
                    m_tx_ring->tail = (m_tx_ring->tail + 1U) % kUnixStreamBufSize;
                }
                m_tx_ring->count += batch;
                m_tx_ring->total_written += batch;
                total_written += batch;
                if (m_peer != nullptr) {
                    m_peer->m_read_wq.wake_all();
                    Kernel::Scheduler::wake_poll_waiters_for(m_peer);
                }
                continue;
            }

            if (nonblock) {
                if (total_written > 0U) {
                    return static_cast<int64_t>(total_written);
                }
                return Kernel::FS::kEagain;
            }
            if (has_signal_interrupt()) {
                return (total_written > 0U) ? static_cast<int64_t>(total_written)
                                            : Kernel::FS::kEintr;
            }
        }
        m_write_wq.sleep();
    }

    return static_cast<int64_t>(total_written);
}

int64_t UnixSocket::dgram_sendto(const void* src, size_t len, const linux_sockaddr_un* dest_addr,
                                 bool has_dest, bool nonblock, bool nosignal,
                                 Kernel::FS::Dentry* cwd, UnixRightsBatch* in_rights) noexcept {
    if (!Kernel::UAPI::is_unix_dgram_like(m_type)) {
        return Kernel::FS::kEopnotsupp;
    }
    if (len > kUnixMaxDgramPayload) {
        return Kernel::FS::kEmsgsize;
    }
    if (len > 0U && src == nullptr) {
        return Kernel::FS::kEinval;
    }

    UnixSocket* dest_sock = nullptr;
    if (has_dest) {
        if (dest_addr == nullptr) {
            return Kernel::FS::kEinval;
        }
        if (dest_addr->sun_family != static_cast<linux_sa_family_t>(Kernel::UAPI::AF_UNIX)) {
            return Kernel::FS::kEafnosupport;
        }
        const size_t path_len = bounded_sun_path_len(*dest_addr);
        if (path_len == 0U || path_len >= sizeof(dest_addr->sun_path)) {
            return Kernel::FS::kEaddrnotavail;
        }

        Kernel::FS::Dentry* target = nullptr;
        const int32_t lrc = Kernel::FS::vfs_namei(
            Kernel::FS::StringView(dest_addr->sun_path, path_len), cwd, &target, true);
        if (lrc != Kernel::FS::kOk || target == nullptr || target->get_inode() == nullptr) {
            if (target != nullptr) {
                target->release();
            }
            return (lrc != Kernel::FS::kOk) ? lrc : Kernel::FS::kEnoent;
        }
        if (!target->get_inode()->is_sock()) {
            target->release();
            return Kernel::FS::kEnotsock;
        }
        dest_sock = lookup_bound_inode(target->get_inode());
        target->release();
        if (dest_sock == nullptr) {
            return Kernel::FS::kEconnrefused;
        }
    } else {
        dest_sock = m_peer;
        if (dest_sock == nullptr) {
            return Kernel::FS::kEnotconn;
        }
    }

    while (true) {
        {
            const Sync::IrqGuard irq_guard;
            if (m_state == UnixSocketState::Closed || m_dgram.write_shutdown) {
                emit_sigpipe_if_needed(nosignal);
                return Kernel::FS::kEpipe;
            }
            if (dest_sock->m_state == UnixSocketState::Closed || dest_sock->m_dgram.closed) {
                return Kernel::FS::kEconnrefused;
            }
            if (dest_sock->m_dgram.count < kUnixMaxDgrams) {
                UnixDgramMessage& slot = dest_sock->m_dgram.slots[dest_sock->m_dgram.tail];
                slot.sender_addr = m_bound_addr;
                slot.len = len;
                if (len > 0U) {
                    std::memcpy(slot.data, src, len);
                }
                if (in_rights != nullptr && in_rights->count > 0U) {
                    slot.rights = *in_rights;
                    *in_rights = UnixRightsBatch{};
                } else {
                    slot.rights = UnixRightsBatch{};
                }
                dest_sock->m_dgram.tail = (dest_sock->m_dgram.tail + 1U) % kUnixMaxDgrams;
                ++dest_sock->m_dgram.count;
                dest_sock->m_read_wq.wake_all();
                return static_cast<int64_t>(len);
            }
            if (nonblock) {
                return Kernel::FS::kEagain;
            }
            if (has_signal_interrupt()) {
                return Kernel::FS::kEintr;
            }
        }
        dest_sock->m_write_wq.sleep();
    }
}

int64_t UnixSocket::dgram_recvfrom(void* dst, size_t max_len, linux_sockaddr_un* out_src_addr,
                                   bool nonblock, UnixRightsBatch* out_rights) noexcept {
    if (out_rights != nullptr) {
        out_rights->count = 0U;
        out_rights->byte_pos = 0ULL;
    }
    if (!Kernel::UAPI::is_unix_dgram_like(m_type)) {
        return Kernel::FS::kEopnotsupp;
    }
    if (max_len > 0U && dst == nullptr) {
        return Kernel::FS::kEinval;
    }

    while (true) {
        UnixRightsBatch dropped_rights{};
        bool have_dropped_rights = false;
        int64_t recv_ret = 0;
        bool should_return = false;
        {
            const Sync::IrqGuard irq_guard;
            if (m_dgram.count > 0U) {
                UnixDgramMessage& slot = m_dgram.slots[m_dgram.head];
                if (max_len < slot.len) {
                    return Kernel::FS::kEmsgsize;
                }
                if (slot.len > 0U) {
                    std::memcpy(dst, slot.data, slot.len);
                }
                if (out_src_addr != nullptr) {
                    *out_src_addr = slot.sender_addr;
                }
                if (slot.rights.count > 0U) {
                    if (out_rights != nullptr) {
                        *out_rights = slot.rights;
                    } else {
                        dropped_rights = slot.rights;
                        have_dropped_rights = true;
                    }
                    slot.rights = UnixRightsBatch{};
                }
                const size_t msg_len = slot.len;
                slot.len = 0U;
                m_dgram.head = (m_dgram.head + 1U) % kUnixMaxDgrams;
                --m_dgram.count;
                m_write_wq.wake_all();
                recv_ret = static_cast<int64_t>(msg_len);
                should_return = true;
            } else if (m_dgram.read_shutdown || (m_dgram.closed && m_dgram.count == 0U)) {
                return 0;
            } else if (nonblock) {
                return Kernel::FS::kEagain;
            } else if (has_signal_interrupt()) {
                return Kernel::FS::kEintr;
            }
        }
        if (have_dropped_rights) {
            release_rights_batch(dropped_rights);
        }
        if (should_return) {
            return recv_ret;
        }
        m_read_wq.sleep();
    }
}

int16_t UnixSocket::poll(int16_t events) const noexcept {
    const Sync::IrqGuard irq_guard;
    const auto req = static_cast<uint16_t>(events);
    constexpr uint16_t kInMask =
        static_cast<uint16_t>(static_cast<uint16_t>(kPollIn) | static_cast<uint16_t>(kPollRdNorm));
    constexpr uint16_t kOutMask =
        static_cast<uint16_t>(static_cast<uint16_t>(kPollOut) | static_cast<uint16_t>(kPollWrNorm));

    uint16_t revents = 0U;

    if (Kernel::UAPI::is_unix_dgram_like(m_type)) {
        const bool peer_closed =
            (m_peer != nullptr &&
             (m_peer->m_state == UnixSocketState::Closed || m_peer->m_dgram.closed));
        if (m_dgram.count > 0U) {
            revents |= static_cast<uint16_t>(req & kInMask);
        }
        if (m_dgram.closed || m_dgram.write_shutdown || peer_closed) {
            revents |= static_cast<uint16_t>(kPollHup);
            if ((req & kOutMask) != 0U) {
                revents |= static_cast<uint16_t>(kPollErr);
            }
        } else if (m_dgram.count < kUnixMaxDgrams) {
            revents |= static_cast<uint16_t>(req & kOutMask);
        }
        return static_cast<int16_t>(revents);
    }

    if (m_state == UnixSocketState::Listening) {
        if (m_backlog_count > 0U) {
            revents |= static_cast<uint16_t>(req & kInMask);
        }
        if (m_state == UnixSocketState::Closed) {
            revents |= static_cast<uint16_t>(kPollHup);
        }
        return static_cast<int16_t>(revents);
    }

    const bool has_unread = (m_rx_ring != nullptr && m_rx_ring->count > 0U);
    const bool peer_eof =
        (m_rx_ring != nullptr && (m_rx_ring->peer_closed || m_rx_ring->write_shutdown));
    const bool can_write =
        (m_state == UnixSocketState::Connected && m_tx_ring != nullptr && !m_tx_ring->peer_closed &&
         !m_tx_ring->write_shutdown && m_tx_ring->count < kUnixStreamBufSize);
    const bool write_broken = (m_state == UnixSocketState::Connected && m_tx_ring != nullptr &&
                               (m_tx_ring->peer_closed || m_tx_ring->write_shutdown));

    if (has_unread) {
        revents |= static_cast<uint16_t>(req & kInMask);
    }
    if (peer_eof || m_state == UnixSocketState::Closed) {
        revents |= static_cast<uint16_t>(kPollHup);
    }
    if (can_write) {
        revents |= static_cast<uint16_t>(req & kOutMask);
    } else if (write_broken) {
        revents |= static_cast<uint16_t>(kPollErr);
    }

    return static_cast<int16_t>(revents);
}

uint64_t UnixSocket::event_epoch() const noexcept {
    const Sync::IrqGuard irq_guard;
    uint64_t epoch = 1ULL + static_cast<uint64_t>(m_state);
    if (Kernel::UAPI::is_unix_dgram_like(m_type)) {
        epoch +=
            (static_cast<uint64_t>(m_dgram.tail) << 16U) + static_cast<uint64_t>(m_dgram.count);
        if (m_dgram.closed || m_dgram.write_shutdown) {
            epoch += 0x100ULL;
        }
        return epoch;
    }
    if (m_state == UnixSocketState::Listening) {
        epoch +=
            (static_cast<uint64_t>(m_backlog_tail) << 16U) + static_cast<uint64_t>(m_backlog_count);
        return epoch;
    }
    if (m_rx_ring != nullptr) {
        epoch += (m_rx_ring->total_written << 4U);
        if (m_rx_ring->peer_closed) {
            epoch += 0x1ULL;
        }
        if (m_rx_ring->write_shutdown) {
            epoch += 0x2ULL;
        }
    }
    return epoch;
}

int32_t UnixSocket::create_socketpair(int32_t type, UnixSocket*& out_a,
                                      UnixSocket*& out_b) noexcept {
    out_a = nullptr;
    out_b = nullptr;

    const auto base_type = static_cast<int32_t>(
        static_cast<uint32_t>(type) & static_cast<uint32_t>(Kernel::UAPI::SOCK_TYPE_MASK));
    if (base_type != Kernel::UAPI::SOCK_STREAM && !Kernel::UAPI::is_unix_dgram_like(base_type)) {
        return Kernel::FS::kEprotonosupport;
    }

    auto* const sock_a = new (std::nothrow) UnixSocket(Kernel::UAPI::AF_UNIX, base_type);
    auto* const sock_b = new (std::nothrow) UnixSocket(Kernel::UAPI::AF_UNIX, base_type);
    if (sock_a == nullptr || sock_b == nullptr) {
        delete sock_a;
        delete sock_b;
        return Kernel::FS::kEnomem;
    }

    if (base_type == Kernel::UAPI::SOCK_STREAM) {
        sock_a->m_owns_rings = true;
        sock_b->m_owns_rings = false;
        sock_a->attach_connected_pair(sock_b, &sock_a->m_owned_ring_a, &sock_a->m_owned_ring_b);
        sock_b->attach_connected_pair(sock_a, &sock_a->m_owned_ring_b, &sock_a->m_owned_ring_a);
        sock_a->retain();
        sock_b->retain();
    } else {
        sock_a->m_peer = sock_b;
        sock_b->m_peer = sock_a;
        sock_a->retain();
        sock_b->retain();
        sock_a->m_state = UnixSocketState::Connected;
        sock_b->m_state = UnixSocketState::Connected;
    }

    out_a = sock_a;
    out_b = sock_b;
    return Kernel::FS::kOk;
}

int32_t UnixSocket::create_file(UnixSocket* sock, uint32_t open_flags,
                                Kernel::FS::File** out_file) noexcept {
    if (sock == nullptr || out_file == nullptr) {
        return Kernel::FS::kEinval;
    }
    *out_file = nullptr;

    auto inode = Kernel::FS::RefPtr<Kernel::FS::Inode>::adopt(Kernel::FS::vfs_alloc_inode(nullptr));
    if (!inode) {
        return Kernel::FS::kEnomem;
    }
    inode->set_ino(4ULL);
    inode->set_mode(Kernel::FS::kModeSock | 0660U);
    inode->set_f_ops(&kUnixSocketFileOps);

    auto file = Kernel::FS::RefPtr<Kernel::FS::File>::adopt(Kernel::FS::vfs_alloc_file());
    if (!file) {
        return Kernel::FS::kEnfile;
    }

    sock->retain();
    inode->retain();
    file->set_inode(inode.get());
    file->set_flags(open_flags);
    file->set_f_ops(&kUnixSocketFileOps);
    file->set_private_data(sock);

    *out_file = file.detach();
    return Kernel::FS::kOk;
}

} // namespace Kernel::Net