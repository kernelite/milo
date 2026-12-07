// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "core/KernelHandle.hpp"
#include "ipc/Endpoint.hpp"
#include "process/wait_queue.hpp"
#include "uapi/device.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace Kernel::IPC {

class DeviceGrant final {
  public:
    DeviceGrant(uint64_t id, uint32_t creator_pid, uint32_t owner_pid, uintptr_t mmio_paddr,
                size_t mmio_size, uint32_t irq_line, uint32_t flags, Endpoint* endpoint) noexcept;
    ~DeviceGrant() noexcept;

    DeviceGrant(const DeviceGrant&) = delete;
    DeviceGrant& operator=(const DeviceGrant&) = delete;
    DeviceGrant(DeviceGrant&&) = delete;
    DeviceGrant& operator=(DeviceGrant&&) = delete;

    [[nodiscard]] static int64_t create(uint32_t creator_pid, uint32_t target_pid,
                                        const Kernel::UAPI::dev_grant_desc& desc,
                                        Endpoint* endpoint, DeviceGrant*& out_grant) noexcept;
    [[nodiscard]] static DeviceGrant* find_by_id(uint64_t grant_id) noexcept;
    [[nodiscard]] static DeviceGrant* from_handle(Kernel::Core::KernelHandle* handle) noexcept;

    void retain() noexcept;
    void release() noexcept;

    [[nodiscard]] int32_t claim_handle(uint32_t caller_pid, uint32_t open_flags,
                                       Kernel::Core::KernelHandle** out_handle) noexcept;
    [[nodiscard]] int64_t wait_irq(uint64_t timeout_ns) noexcept;
    [[nodiscard]] int64_t ack_irq() noexcept;
    void revoke() noexcept;

    [[nodiscard]] int16_t poll(int16_t events) const noexcept;
    [[nodiscard]] Kernel::UAPI::dev_grant_info stat_info() const noexcept;

    [[nodiscard]] uint64_t id() const noexcept { return m_id; }
    [[nodiscard]] uint32_t creator_pid() const noexcept { return m_creator_pid; }
    [[nodiscard]] uint32_t owner_pid() const noexcept { return m_owner_pid; }
    [[nodiscard]] uintptr_t mmio_paddr() const noexcept { return m_mmio_paddr; }
    [[nodiscard]] size_t mmio_size() const noexcept { return m_mmio_size; }
    [[nodiscard]] uint32_t irq_line() const noexcept { return m_irq_line; }
    [[nodiscard]] uint32_t flags() const noexcept { return m_flags; }
    [[nodiscard]] bool is_mmio_readonly() const noexcept {
        return (m_flags & Kernel::UAPI::DEV_GRANT_FLAG_MMIO_RO) != 0U;
    }
    [[nodiscard]] bool is_edge_irq() const noexcept {
        return (m_flags & Kernel::UAPI::DEV_GRANT_FLAG_EDGE_IRQ) != 0U;
    }
    [[nodiscard]] bool is_claimed() const noexcept;
    [[nodiscard]] bool is_revoked() const noexcept;
    [[nodiscard]] bool is_irq_bound() const noexcept;
    [[nodiscard]] bool is_irq_masked() const noexcept;
    [[nodiscard]] Endpoint* endpoint() const noexcept { return m_endpoint; }

    static void on_process_exit(uint32_t tgid) noexcept;
    [[nodiscard]] static size_t active_grant_count() noexcept;
    static void reset_registry() noexcept;

  private:
    static void irq_trampoline(uint32_t irq, void* context) noexcept;
    void handle_irq_locked(uint32_t irq) noexcept;
    void unregister_active_locked() noexcept;
    [[nodiscard]] static bool conflicts_with_active_locked(uintptr_t mmio_paddr, size_t mmio_size,
                                                           uint32_t irq_line) noexcept;

    std::atomic<uint32_t> m_refs{1U};
    uint64_t m_id{0ULL};
    uint32_t m_creator_pid{0U};
    uint32_t m_owner_pid{0U};
    uintptr_t m_mmio_paddr{0U};
    size_t m_mmio_size{0U};
    uint32_t m_irq_line{Kernel::UAPI::DEV_IRQ_NONE};
    uint32_t m_flags{0U};

    bool m_registered{false};
    bool m_claimed{false};
    bool m_revoked{false};
    bool m_irq_bound{false};
    bool m_irq_masked{false};

    uint32_t m_pending_irqs{0U};
    uint64_t m_total_irqs{0ULL};

    Endpoint* m_endpoint{nullptr};
    Process::WaitQueue m_irq_wq;

    DeviceGrant* m_reg_prev{nullptr};
    DeviceGrant* m_reg_next{nullptr};
};

} // namespace Kernel::IPC
