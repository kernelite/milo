// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "core/KernelHandle.hpp"
#include "process/wait_queue.hpp"
#include "uapi/ipc.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace Kernel::IPC {

class Endpoint final {
  public:
    explicit Endpoint(uint32_t owner_pid) noexcept;
    ~Endpoint() noexcept;

    Endpoint(const Endpoint&) = delete;
    Endpoint& operator=(const Endpoint&) = delete;
    Endpoint(Endpoint&&) = delete;
    Endpoint& operator=(Endpoint&&) = delete;

    [[nodiscard]] static Endpoint* create(uint32_t owner_pid = 0U) noexcept;
    [[nodiscard]] static int32_t create_handle(uint32_t open_flags, uint32_t owner_pid,
                                               Kernel::Core::KernelHandle** out_handle) noexcept;
    [[nodiscard]] static int32_t
    create_handle_for_endpoint(Endpoint* ep, uint32_t open_flags,
                               Kernel::Core::KernelHandle** out_handle) noexcept;
    [[nodiscard]] static Endpoint* from_handle(Kernel::Core::KernelHandle* handle) noexcept;

    void retain() noexcept;
    void release() noexcept;

    [[nodiscard]] int64_t send(const Kernel::UAPI::ipc_message& msg, uint64_t timeout_ns) noexcept;
    [[nodiscard]] int64_t recv(Kernel::UAPI::ipc_message& out_msg, uint64_t timeout_ns) noexcept;
    [[nodiscard]] int64_t call(const Kernel::UAPI::ipc_message& req,
                               Kernel::UAPI::ipc_message& out_reply, uint64_t timeout_ns) noexcept;
    [[nodiscard]] int64_t reply(const Kernel::UAPI::ipc_message& resp) noexcept;
    void close() noexcept;

    [[nodiscard]] int16_t poll(int16_t events) const noexcept;
    [[nodiscard]] bool is_closed() const noexcept;
    [[nodiscard]] uint32_t owner_pid() const noexcept { return m_owner_pid; }
    [[nodiscard]] size_t queued_count() const noexcept;
    [[nodiscard]] size_t pending_call_count() const noexcept;

    static void on_process_exit(uint32_t tgid) noexcept;
    static void on_thread_exit(uint32_t tid) noexcept;
    [[nodiscard]] static size_t active_endpoint_count() noexcept;
    static void reset_registry() noexcept;

  private:
    struct PendingCall {
        bool active{false};
        bool replied{false};
        bool cancelled{false};
        int64_t failed_status{0};
        uint64_t token{0ULL};
        uint32_t caller_tgid{0U};
        uint32_t caller_tid{0U};
        Kernel::UAPI::ipc_message reply_msg{};
    };

    void register_active() noexcept;
    void unregister_active() noexcept;
    void cancel_calls_locked(uint32_t tgid, uint32_t tid, bool match_tgid) noexcept;
    void purge_stale_head_locked() noexcept;
    [[nodiscard]] bool is_call_active_locked(uint64_t token) const noexcept;
    [[nodiscard]] size_t alloc_pending_call_locked(uint32_t caller_tgid, uint32_t caller_tid,
                                                   uint64_t& out_token) noexcept;
    [[nodiscard]] size_t find_pending_call_locked(uint64_t token) const noexcept;
    void enqueue_msg_locked(const Kernel::UAPI::ipc_message& msg) noexcept;
    void dequeue_msg_locked(Kernel::UAPI::ipc_message& out_msg) noexcept;

    std::atomic<uint32_t> m_refs{1U};
    uint32_t m_owner_pid{0U};
    bool m_closed{false};
    bool m_registered{false};
    uint64_t m_next_token{1ULL};

    size_t m_q_head{0U};
    size_t m_q_tail{0U};
    size_t m_q_count{0U};
    Kernel::UAPI::ipc_message m_queue[Kernel::UAPI::IPC_MAX_QUEUE_DEPTH]{};

    PendingCall m_pending_calls[Kernel::UAPI::IPC_MAX_PENDING_CALLS]{};

    Process::WaitQueue m_send_wq;
    Process::WaitQueue m_recv_wq;
    Process::WaitQueue m_reply_wq;

    Endpoint* m_reg_prev{nullptr};
    Endpoint* m_reg_next{nullptr};
};

} // namespace Kernel::IPC
