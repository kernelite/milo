// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "ipc/Endpoint.hpp"

#include "fs/Vfs.hpp"
#include "hal/cpu.hpp"
#include "hal/platform.hpp"
#include "process/Process.hpp"
#include "process/Signal.hpp"
#include "process/scheduler.hpp"
#include "sync/IrqGuard.hpp"
#include "uapi/errno.hpp"
#include "uapi/sys.hpp"

#include <cstring>
#include <new>

namespace Kernel::IPC {

namespace {

constexpr uint64_t kNsPerSec = 1000000000ULL;

Endpoint* g_endpoint_list_head = nullptr;
Endpoint* g_endpoint_list_tail = nullptr;
size_t g_endpoint_count = 0U;

class EndpointRefGuard final {
  public:
    explicit EndpointRefGuard(Endpoint* ep) noexcept : m_ep(ep) {
        if (m_ep != nullptr) {
            m_ep->retain();
        }
    }
    ~EndpointRefGuard() noexcept {
        if (m_ep != nullptr) {
            m_ep->release();
        }
    }

    EndpointRefGuard(const EndpointRefGuard&) = delete;
    EndpointRefGuard& operator=(const EndpointRefGuard&) = delete;
    EndpointRefGuard(EndpointRefGuard&&) = delete;
    EndpointRefGuard& operator=(EndpointRefGuard&&) = delete;

  private:
    Endpoint* m_ep{nullptr};
};

[[nodiscard]] uint64_t monotonic_now_ns() noexcept {
    const uint64_t freq = HAL::Platform::timer_frequency_hz();
    const uint64_t ticks = HAL::Platform::timer_counter_ticks();
    if (freq == 0ULL) {
        return 0ULL;
    }
    const uint64_t secs = ticks / freq;
    const uint64_t rem = ticks % freq;
    return (secs * kNsPerSec) + ((rem * kNsPerSec) / freq);
}

[[nodiscard]] uint64_t compute_deadline_ns(uint64_t timeout_ns) noexcept {
    const uint64_t now = monotonic_now_ns();
    if (timeout_ns >= (UINT64_MAX - 1ULL) - now) {
        return UINT64_MAX - 1ULL;
    }
    return now + timeout_ns;
}

[[nodiscard]] bool has_signal_interrupt() noexcept {
    const auto* const cur = Kernel::Process::Process::current();
    return cur != nullptr && Kernel::Process::has_unblocked_pending_signal(*cur);
}

void yield_or_poll_once() noexcept {
    if (Kernel::Process::Process::has_runnable()) {
        Kernel::Scheduler::yield();
    } else {
        HAL::get_cpu().poll_interrupts_once();
    }
}

void copy_message_clean(Kernel::UAPI::ipc_message& dst,
                        const Kernel::UAPI::ipc_message& src) noexcept {
    dst.header = src.header;
    const size_t len = (src.header.payload_len <= Kernel::UAPI::IPC_MAX_MSG_BYTES)
                           ? src.header.payload_len
                           : Kernel::UAPI::IPC_MAX_MSG_BYTES;
    if (len > 0U) {
        std::memcpy(dst.payload, src.payload, len);
    }
    if (len < Kernel::UAPI::IPC_MAX_MSG_BYTES) {
        std::memset(dst.payload + len, 0, Kernel::UAPI::IPC_MAX_MSG_BYTES - len);
    }
}

int32_t endpoint_file_release(Kernel::FS::Inode* /*inode*/, Kernel::FS::File* file) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::FS::kOk;
    }
    auto* const ep = static_cast<Endpoint*>(file->get_private_data());
    file->set_private_data(nullptr);
    ep->release();
    return Kernel::FS::kOk;
}

int64_t endpoint_file_lseek(Kernel::FS::File* /*file*/, int64_t /*offset*/,
                            Kernel::FS::SeekWhence /*whence*/) noexcept {
    return Kernel::FS::kEspipe;
}

int16_t endpoint_file_poll(Kernel::FS::File* file, int16_t events) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::UAPI::POLLNVAL;
    }
    const auto* const ep = static_cast<const Endpoint*>(file->get_private_data());
    return ep->poll(events);
}

const Kernel::FS::FileOperations kEndpointFileOps{
    .read = nullptr,
    .write = nullptr,
    .open = nullptr,
    .release = endpoint_file_release,
    .lseek = endpoint_file_lseek,
    .ioctl = nullptr,
    .fsync = nullptr,
    .readdir = nullptr,
    .poll = endpoint_file_poll,
};

} // namespace

Endpoint::Endpoint(uint32_t owner_pid) noexcept : m_owner_pid(owner_pid) {
    register_active();
}

Endpoint::~Endpoint() noexcept {
    close();
    unregister_active();
}

void Endpoint::register_active() noexcept {
    const Sync::IrqGuard irq_guard;
    if (m_registered) {
        return;
    }
    m_reg_prev = g_endpoint_list_tail;
    m_reg_next = nullptr;
    if (g_endpoint_list_tail != nullptr) {
        g_endpoint_list_tail->m_reg_next = this;
    } else {
        g_endpoint_list_head = this;
    }
    g_endpoint_list_tail = this;
    m_registered = true;
    ++g_endpoint_count;
}

void Endpoint::unregister_active() noexcept {
    const Sync::IrqGuard irq_guard;
    if (!m_registered) {
        return;
    }
    if (m_reg_prev != nullptr) {
        m_reg_prev->m_reg_next = m_reg_next;
    } else if (g_endpoint_list_head == this) {
        g_endpoint_list_head = m_reg_next;
    }
    if (m_reg_next != nullptr) {
        m_reg_next->m_reg_prev = m_reg_prev;
    } else if (g_endpoint_list_tail == this) {
        g_endpoint_list_tail = m_reg_prev;
    }
    m_reg_prev = nullptr;
    m_reg_next = nullptr;
    m_registered = false;
    if (g_endpoint_count > 0U) {
        --g_endpoint_count;
    }
}

Endpoint* Endpoint::create(uint32_t owner_pid) noexcept {
    return new (std::nothrow) Endpoint(owner_pid);
}

int32_t Endpoint::create_file_for_endpoint(Endpoint* ep, uint32_t open_flags,
                                           Kernel::FS::File** out_file) noexcept {
    if (ep == nullptr || out_file == nullptr) {
        return Kernel::FS::kEinval;
    }
    *out_file = nullptr;

    auto* const inode = Kernel::FS::vfs_alloc_inode(nullptr);
    if (inode == nullptr) {
        return Kernel::FS::kEnomem;
    }
    inode->set_ino(7ULL);
    inode->set_mode(Kernel::FS::kModeReg | 0600U);
    inode->set_f_ops(&kEndpointFileOps);

    auto* const file = Kernel::FS::vfs_alloc_file();
    if (file == nullptr) {
        inode->release();
        return Kernel::FS::kEnfile;
    }

    ep->retain();
    file->set_inode(inode);
    file->set_flags(Kernel::FS::kOpenReadWrite | (open_flags & Kernel::FS::kOpenNonBlock));
    file->set_f_ops(&kEndpointFileOps);
    file->set_private_data(ep);
    *out_file = file;
    return Kernel::FS::kOk;
}

int32_t Endpoint::create_file(uint32_t open_flags, uint32_t owner_pid,
                              Kernel::FS::File** out_file) noexcept {
    if (out_file == nullptr) {
        return Kernel::FS::kEinval;
    }
    *out_file = nullptr;

    auto* const ep = create(owner_pid);
    if (ep == nullptr) {
        return Kernel::FS::kEnomem;
    }

    const int32_t rc = create_file_for_endpoint(ep, open_flags, out_file);
    ep->release(); // File now owns the active reference (or drops it on failure)
    return rc;
}

Endpoint* Endpoint::from_file(Kernel::FS::File* file) noexcept {
    if (file == nullptr || file->get_f_ops() != &kEndpointFileOps) {
        return nullptr;
    }
    return static_cast<Endpoint*>(file->get_private_data());
}

void Endpoint::retain() noexcept {
    m_refs.fetch_add(1U, std::memory_order_relaxed);
}

void Endpoint::release() noexcept {
    if (m_refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
        delete this;
    }
}

bool Endpoint::is_call_active_locked(uint64_t token) const noexcept {
    const size_t idx = find_pending_call_locked(token);
    return idx < Kernel::UAPI::IPC_MAX_PENDING_CALLS && !m_pending_calls[idx].cancelled;
}

void Endpoint::purge_stale_head_locked() noexcept {
    bool freed_any = false;
    while (m_q_count > 0U) {
        const auto& head = m_queue[m_q_head];
        const bool expects_reply = (head.header.flags & Kernel::UAPI::IPC_FLAG_EXPECT_REPLY) != 0U;
        if (expects_reply && !is_call_active_locked(head.header.reply_token)) {
            m_q_head = (m_q_head + 1U) % Kernel::UAPI::IPC_MAX_QUEUE_DEPTH;
            --m_q_count;
            freed_any = true;
        } else {
            break;
        }
    }
    if (freed_any) {
        m_send_wq.wake_all();
    }
}

size_t Endpoint::alloc_pending_call_locked(uint32_t caller_tgid, uint32_t caller_tid,
                                           uint64_t& out_token) noexcept {
    for (size_t idx = 0U; idx < Kernel::UAPI::IPC_MAX_PENDING_CALLS; ++idx) {
        if (!m_pending_calls[idx].active) {
            uint64_t token = m_next_token++;
            if (token == 0ULL) {
                token = m_next_token++;
            }
            m_pending_calls[idx] = PendingCall{
                .active = true,
                .replied = false,
                .cancelled = false,
                .failed_status = 0,
                .token = token,
                .caller_tgid = caller_tgid,
                .caller_tid = caller_tid,
                .reply_msg = {},
            };
            out_token = token;
            return idx;
        }
    }
    out_token = 0ULL;
    return Kernel::UAPI::IPC_MAX_PENDING_CALLS;
}

size_t Endpoint::find_pending_call_locked(uint64_t token) const noexcept {
    if (token == 0ULL) {
        return Kernel::UAPI::IPC_MAX_PENDING_CALLS;
    }
    for (size_t idx = 0U; idx < Kernel::UAPI::IPC_MAX_PENDING_CALLS; ++idx) {
        if (m_pending_calls[idx].active && m_pending_calls[idx].token == token) {
            return idx;
        }
    }
    return Kernel::UAPI::IPC_MAX_PENDING_CALLS;
}

void Endpoint::enqueue_msg_locked(const Kernel::UAPI::ipc_message& msg) noexcept {
    copy_message_clean(m_queue[m_q_tail], msg);
    m_q_tail = (m_q_tail + 1U) % Kernel::UAPI::IPC_MAX_QUEUE_DEPTH;
    ++m_q_count;
}

void Endpoint::dequeue_msg_locked(Kernel::UAPI::ipc_message& out_msg) noexcept {
    copy_message_clean(out_msg, m_queue[m_q_head]);
    m_q_head = (m_q_head + 1U) % Kernel::UAPI::IPC_MAX_QUEUE_DEPTH;
    --m_q_count;
}

int64_t Endpoint::send(const Kernel::UAPI::ipc_message& msg, uint64_t timeout_ns) noexcept {
    if (msg.header.payload_len > Kernel::UAPI::IPC_MAX_MSG_BYTES) {
        return Kernel::UAPI::ERR_EMSGSIZE;
    }

    const EndpointRefGuard ref_guard(this);

    const auto* const cur = Kernel::Process::Process::current();
    Kernel::UAPI::ipc_message staged{};
    copy_message_clean(staged, msg);
    staged.header.flags &= ~(Kernel::UAPI::IPC_FLAG_EXPECT_REPLY | Kernel::UAPI::IPC_FLAG_IS_REPLY);
    staged.header.reply_token = 0ULL;
    staged.header.sender_pid = (cur != nullptr) ? cur->tgid() : 0U;

    const bool immediate = (timeout_ns == Kernel::UAPI::IPC_TIMEOUT_IMMEDIATE);
    const bool has_timeout = !immediate && (timeout_ns != Kernel::UAPI::IPC_NO_TIMEOUT);
    const uint64_t deadline_ns = has_timeout ? compute_deadline_ns(timeout_ns) : 0ULL;

    auto& cpu = HAL::get_cpu();
    while (true) {
        bool need_yield = false;
        {
            const Sync::IrqGuard irq_guard;
            if (m_closed) {
                return Kernel::UAPI::ERR_EPIPE;
            }
            purge_stale_head_locked();
            if (m_q_count < Kernel::UAPI::IPC_MAX_QUEUE_DEPTH) {
                enqueue_msg_locked(staged);
                m_recv_wq.wake_one();
                return 0;
            }
            if (immediate) {
                return Kernel::UAPI::ERR_EAGAIN;
            }
            if (has_signal_interrupt()) {
                return Kernel::UAPI::ERR_EINTR;
            }
            if (has_timeout) {
                if (monotonic_now_ns() >= deadline_ns) {
                    return Kernel::UAPI::ERR_ETIMEDOUT;
                }
                need_yield = true;
            } else {
                if (Kernel::Process::Process::current() == nullptr) {
                    return Kernel::UAPI::ERR_EAGAIN;
                }
                m_send_wq.sleep();
                cpu.disable_interrupts();
            }
        }
        if (need_yield) {
            yield_or_poll_once();
        }
    }
}

int64_t Endpoint::recv(Kernel::UAPI::ipc_message& out_msg, uint64_t timeout_ns) noexcept {
    const EndpointRefGuard ref_guard(this);

    const bool immediate = (timeout_ns == Kernel::UAPI::IPC_TIMEOUT_IMMEDIATE);
    const bool has_timeout = !immediate && (timeout_ns != Kernel::UAPI::IPC_NO_TIMEOUT);
    const uint64_t deadline_ns = has_timeout ? compute_deadline_ns(timeout_ns) : 0ULL;

    auto& cpu = HAL::get_cpu();
    while (true) {
        bool need_yield = false;
        {
            const Sync::IrqGuard irq_guard;
            purge_stale_head_locked();
            if (m_q_count > 0U) {
                dequeue_msg_locked(out_msg);
                m_send_wq.wake_one();
                return 0;
            }
            if (m_closed) {
                return Kernel::UAPI::ERR_EPIPE;
            }
            if (immediate) {
                return Kernel::UAPI::ERR_EAGAIN;
            }
            if (has_signal_interrupt()) {
                return Kernel::UAPI::ERR_EINTR;
            }
            if (has_timeout) {
                if (monotonic_now_ns() >= deadline_ns) {
                    return Kernel::UAPI::ERR_ETIMEDOUT;
                }
                need_yield = true;
            } else {
                if (Kernel::Process::Process::current() == nullptr) {
                    return Kernel::UAPI::ERR_EAGAIN;
                }
                m_recv_wq.sleep();
                cpu.disable_interrupts();
            }
        }
        if (need_yield) {
            yield_or_poll_once();
        }
    }
}

int64_t Endpoint::call(const Kernel::UAPI::ipc_message& req, Kernel::UAPI::ipc_message& out_reply,
                       uint64_t timeout_ns) noexcept {
    if (req.header.payload_len > Kernel::UAPI::IPC_MAX_MSG_BYTES) {
        return Kernel::UAPI::ERR_EMSGSIZE;
    }

    const EndpointRefGuard ref_guard(this);

    const auto* const cur = Kernel::Process::Process::current();
    const uint32_t caller_tgid = (cur != nullptr) ? cur->tgid() : 0U;
    const uint32_t caller_tid = (cur != nullptr) ? cur->pid() : 0U;

    Kernel::UAPI::ipc_message staged{};
    copy_message_clean(staged, req);
    staged.header.flags = (staged.header.flags & ~Kernel::UAPI::IPC_FLAG_IS_REPLY) |
                          Kernel::UAPI::IPC_FLAG_EXPECT_REPLY;
    staged.header.sender_pid = caller_tgid;

    const bool immediate = (timeout_ns == Kernel::UAPI::IPC_TIMEOUT_IMMEDIATE);
    const bool has_timeout = !immediate && (timeout_ns != Kernel::UAPI::IPC_NO_TIMEOUT);
    const uint64_t deadline_ns = has_timeout ? compute_deadline_ns(timeout_ns) : 0ULL;

    size_t slot_idx = Kernel::UAPI::IPC_MAX_PENDING_CALLS;
    uint64_t token = 0ULL;

    auto& cpu = HAL::get_cpu();
    // Phase 1: reserve pending-call transaction and enqueue request
    while (slot_idx >= Kernel::UAPI::IPC_MAX_PENDING_CALLS) {
        bool need_yield = false;
        {
            const Sync::IrqGuard irq_guard;
            if (m_closed) {
                return Kernel::UAPI::ERR_EPIPE;
            }
            purge_stale_head_locked();
            if (m_q_count < Kernel::UAPI::IPC_MAX_QUEUE_DEPTH) {
                slot_idx = alloc_pending_call_locked(caller_tgid, caller_tid, token);
                if (slot_idx < Kernel::UAPI::IPC_MAX_PENDING_CALLS) {
                    staged.header.reply_token = token;
                    enqueue_msg_locked(staged);
                    m_recv_wq.wake_one();
                    break;
                }
            }
            if (immediate) {
                return Kernel::UAPI::ERR_EAGAIN;
            }
            if (has_signal_interrupt()) {
                return Kernel::UAPI::ERR_EINTR;
            }
            if (has_timeout) {
                if (monotonic_now_ns() >= deadline_ns) {
                    return Kernel::UAPI::ERR_ETIMEDOUT;
                }
                need_yield = true;
            } else {
                if (Kernel::Process::Process::current() == nullptr) {
                    return Kernel::UAPI::ERR_EAGAIN;
                }
                m_send_wq.sleep();
                cpu.disable_interrupts();
            }
        }
        if (need_yield) {
            yield_or_poll_once();
        }
    }

    // Phase 2: await matching reply (or teardown / timeout / signal)
    while (true) {
        bool need_yield = false;
        {
            const Sync::IrqGuard irq_guard;
            auto& slot = m_pending_calls[slot_idx];
            if (!slot.active || slot.token != token) {
                return Kernel::UAPI::ERR_EPIPE;
            }
            if (slot.replied) {
                copy_message_clean(out_reply, slot.reply_msg);
                slot = PendingCall{};
                m_send_wq.wake_one();
                return 0;
            }
            if (slot.failed_status < 0) {
                const int64_t err = slot.failed_status;
                slot = PendingCall{};
                m_send_wq.wake_one();
                return err;
            }
            if (slot.cancelled || m_closed) {
                slot = PendingCall{};
                purge_stale_head_locked();
                m_send_wq.wake_one();
                return Kernel::UAPI::ERR_EPIPE;
            }
            if (immediate) {
                slot = PendingCall{};
                purge_stale_head_locked();
                m_send_wq.wake_one();
                return Kernel::UAPI::ERR_ETIMEDOUT;
            }
            if (has_signal_interrupt()) {
                slot = PendingCall{};
                purge_stale_head_locked();
                m_send_wq.wake_one();
                return Kernel::UAPI::ERR_EINTR;
            }
            if (has_timeout) {
                if (monotonic_now_ns() >= deadline_ns) {
                    slot = PendingCall{};
                    purge_stale_head_locked();
                    m_send_wq.wake_one();
                    return Kernel::UAPI::ERR_ETIMEDOUT;
                }
                need_yield = true;
            } else {
                if (Kernel::Process::Process::current() == nullptr) {
                    slot = PendingCall{};
                    purge_stale_head_locked();
                    m_send_wq.wake_one();
                    return Kernel::UAPI::ERR_EAGAIN;
                }
                m_reply_wq.sleep();
                cpu.disable_interrupts();
            }
        }
        if (need_yield) {
            yield_or_poll_once();
        }
    }
}

int64_t Endpoint::reply(const Kernel::UAPI::ipc_message& resp) noexcept {
    if (resp.header.payload_len > Kernel::UAPI::IPC_MAX_MSG_BYTES) {
        return Kernel::UAPI::ERR_EMSGSIZE;
    }
    if (resp.header.reply_token == 0ULL) {
        return Kernel::UAPI::ERR_EINVAL;
    }

    const EndpointRefGuard ref_guard(this);
    const auto* const cur = Kernel::Process::Process::current();
    const uint32_t replier_pid = (cur != nullptr) ? cur->tgid() : 0U;

    const Sync::IrqGuard irq_guard;
    if (m_closed) {
        return Kernel::UAPI::ERR_EPIPE;
    }

    const size_t slot_idx = find_pending_call_locked(resp.header.reply_token);
    if (slot_idx >= Kernel::UAPI::IPC_MAX_PENDING_CALLS) {
        return Kernel::UAPI::ERR_ENOENT;
    }

    auto& slot = m_pending_calls[slot_idx];
    if (slot.replied || slot.cancelled || slot.failed_status < 0) {
        return Kernel::UAPI::ERR_ENOENT;
    }

    copy_message_clean(slot.reply_msg, resp);
    slot.reply_msg.header.flags =
        (slot.reply_msg.header.flags & ~Kernel::UAPI::IPC_FLAG_EXPECT_REPLY) |
        Kernel::UAPI::IPC_FLAG_IS_REPLY;
    slot.reply_msg.header.sender_pid = replier_pid;
    slot.replied = true;
    m_reply_wq.wake_all();
    return 0;
}

void Endpoint::close() noexcept {
    const Sync::IrqGuard irq_guard;
    if (m_closed) {
        return;
    }
    m_closed = true;
    m_q_head = 0U;
    m_q_tail = 0U;
    m_q_count = 0U;

    for (auto& slot : m_pending_calls) {
        if (slot.active && !slot.replied) {
            slot.failed_status = Kernel::UAPI::ERR_EPIPE;
        }
    }

    m_send_wq.wake_all();
    m_recv_wq.wake_all();
    m_reply_wq.wake_all();
}

int16_t Endpoint::poll(int16_t events) const noexcept {
    const Sync::IrqGuard irq_guard;
    const auto req_mask = static_cast<uint16_t>(events);
    uint16_t revents = 0U;
    if (m_closed) {
        revents = static_cast<uint16_t>(static_cast<uint16_t>(Kernel::UAPI::POLLHUP) |
                                        static_cast<uint16_t>(Kernel::UAPI::POLLERR));
        return static_cast<int16_t>(revents);
    }
    if (m_q_count > 0U && (req_mask & static_cast<uint16_t>(Kernel::UAPI::POLLIN)) != 0U) {
        revents = static_cast<uint16_t>(revents | static_cast<uint16_t>(Kernel::UAPI::POLLIN));
    }
    if (m_q_count < Kernel::UAPI::IPC_MAX_QUEUE_DEPTH &&
        (req_mask & static_cast<uint16_t>(Kernel::UAPI::POLLOUT)) != 0U) {
        revents = static_cast<uint16_t>(revents | static_cast<uint16_t>(Kernel::UAPI::POLLOUT));
    }
    return static_cast<int16_t>(revents);
}

bool Endpoint::is_closed() const noexcept {
    const Sync::IrqGuard irq_guard;
    return m_closed;
}

size_t Endpoint::queued_count() const noexcept {
    const Sync::IrqGuard irq_guard;
    return m_q_count;
}

size_t Endpoint::pending_call_count() const noexcept {
    const Sync::IrqGuard irq_guard;
    size_t count = 0U;
    for (const auto& slot : m_pending_calls) {
        if (slot.active) {
            ++count;
        }
    }
    return count;
}

void Endpoint::cancel_calls_locked(uint32_t tgid, uint32_t tid, bool match_tgid) noexcept {
    bool changed = false;
    for (auto& slot : m_pending_calls) {
        if (!slot.active) {
            continue;
        }
        const bool matched = match_tgid ? (slot.caller_tgid == tgid) : (slot.caller_tid == tid);
        if (matched) {
            slot = PendingCall{};
            changed = true;
        }
    }
    if (changed) {
        purge_stale_head_locked();
        m_send_wq.wake_all();
        m_reply_wq.wake_all();
    }
}

void Endpoint::on_process_exit(uint32_t tgid) noexcept {
    if (tgid == 0U) {
        return;
    }
    const Sync::IrqGuard irq_guard;
    for (Endpoint* ep = g_endpoint_list_head; ep != nullptr;) {
        Endpoint* const next = ep->m_reg_next;
        if (ep->m_owner_pid == tgid) {
            ep->close();
        } else {
            ep->cancel_calls_locked(tgid, 0U, true);
        }
        ep = next;
    }
}

void Endpoint::on_thread_exit(uint32_t tid) noexcept {
    if (tid == 0U) {
        return;
    }
    const Sync::IrqGuard irq_guard;
    for (Endpoint* ep = g_endpoint_list_head; ep != nullptr;) {
        Endpoint* const next = ep->m_reg_next;
        ep->cancel_calls_locked(0U, tid, false);
        ep = next;
    }
}

size_t Endpoint::active_endpoint_count() noexcept {
    const Sync::IrqGuard irq_guard;
    return g_endpoint_count;
}

void Endpoint::reset_registry() noexcept {
    const Sync::IrqGuard irq_guard;
    for (Endpoint* ep = g_endpoint_list_head; ep != nullptr;) {
        Endpoint* const next = ep->m_reg_next;
        ep->m_reg_prev = nullptr;
        ep->m_reg_next = nullptr;
        ep->m_registered = false;
        ep = next;
    }
    g_endpoint_list_head = nullptr;
    g_endpoint_list_tail = nullptr;
    g_endpoint_count = 0U;
}

} // namespace Kernel::IPC
