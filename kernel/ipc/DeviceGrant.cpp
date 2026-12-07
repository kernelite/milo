// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "ipc/DeviceGrant.hpp"

#include "drivers/irq/gicv2.hpp"
#include "hal/cpu.hpp"
#include "hal/platform.hpp"
#include "mm/AddressSpace.hpp"
#include "process/Process.hpp"
#include "process/Signal.hpp"
#include "process/scheduler.hpp"
#include "sync/IrqGuard.hpp"
#include "uapi/errno.hpp"
#include "uapi/event.hpp"
#include "uapi/ipc.hpp"
#include "uapi/sys.hpp"

#include <new>

namespace Kernel::IPC {

namespace {

constexpr uint64_t kNsPerSec = 1000000000ULL;

DeviceGrant* g_dev_list_head = nullptr;
DeviceGrant* g_dev_list_tail = nullptr;
size_t g_dev_count = 0U;
uint64_t g_next_dev_grant_id = 1ULL;

class DeviceGrantRefGuard final {
  public:
    explicit DeviceGrantRefGuard(DeviceGrant* grant) noexcept : m_grant(grant) {
        if (m_grant != nullptr) {
            m_grant->retain();
        }
    }
    ~DeviceGrantRefGuard() noexcept {
        if (m_grant != nullptr) {
            m_grant->release();
        }
    }

    DeviceGrantRefGuard(const DeviceGrantRefGuard&) = delete;
    DeviceGrantRefGuard& operator=(const DeviceGrantRefGuard&) = delete;
    DeviceGrantRefGuard(DeviceGrantRefGuard&&) = delete;
    DeviceGrantRefGuard& operator=(DeviceGrantRefGuard&&) = delete;

  private:
    DeviceGrant* m_grant{nullptr};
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

class DeviceGrantHandle final : public Kernel::Core::KernelHandle {
  public:
    DeviceGrantHandle(DeviceGrant* grant, uint32_t open_flags) noexcept : m_grant(grant) {
        if (m_grant != nullptr) {
            m_grant->retain();
            const uint32_t acc = m_grant->is_mmio_readonly() ? Kernel::Core::kHandleReadOnly
                                                             : Kernel::Core::kHandleReadWrite;
            m_open_flags = acc | (open_flags & Kernel::Core::kHandleNonBlock);
        }
    }
    ~DeviceGrantHandle() noexcept override {
        if (m_grant != nullptr) {
            m_grant->revoke();
            // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDelete)
            m_grant->release();
            m_grant = nullptr;
        }
    }

    DeviceGrantHandle(const DeviceGrantHandle&) = delete;
    DeviceGrantHandle& operator=(const DeviceGrantHandle&) = delete;
    DeviceGrantHandle(DeviceGrantHandle&&) = delete;
    DeviceGrantHandle& operator=(DeviceGrantHandle&&) = delete;

    void retain() noexcept override { m_refs.fetch_add(1U, std::memory_order_relaxed); }
    void release() noexcept override {
        if (m_refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
            delete this;
        }
    }

    [[nodiscard]] Kernel::Core::HandleKind handle_kind() const noexcept override {
        return Kernel::Core::HandleKind::DeviceGrant;
    }
    [[nodiscard]] uint32_t open_flags() const noexcept override { return m_open_flags; }
    void set_status_flags(uint32_t status_flags) noexcept override {
        m_open_flags = (m_open_flags & ~Kernel::Core::kHandleNonBlock) |
                       (status_flags & Kernel::Core::kHandleNonBlock);
    }
    [[nodiscard]] int16_t poll(int16_t events) noexcept override {
        return (m_grant != nullptr) ? m_grant->poll(events) : Kernel::UAPI::POLLNVAL;
    }
    [[nodiscard]] bool requires_direct_mmap() const noexcept override { return true; }
    [[nodiscard]] int32_t mmap(Kernel::MM::AddressSpace& adrsp, uintptr_t map_start, size_t length,
                               HAL::PageFlags page_flags, uint64_t offset) noexcept override {
        if (m_grant == nullptr) {
            return static_cast<int32_t>(Kernel::UAPI::ERR_EBADF);
        }
        if (m_grant->is_revoked()) {
            return static_cast<int32_t>(Kernel::UAPI::ERR_EPIPE);
        }
        if (m_grant->mmio_size() == 0U || m_grant->mmio_paddr() == 0U) {
            return static_cast<int32_t>(Kernel::UAPI::ERR_ENODEV);
        }
        if (HAL::has_flag(page_flags, HAL::PageFlags::Execute)) {
            return static_cast<int32_t>(Kernel::UAPI::ERR_EINVAL);
        }
        if (m_grant->is_mmio_readonly() && HAL::has_flag(page_flags, HAL::PageFlags::Write)) {
            return static_cast<int32_t>(Kernel::UAPI::ERR_EACCES);
        }

        const size_t page_size = HAL::get_platform_info().page_size;
        if (page_size == 0U || length == 0U || (offset % page_size) != 0ULL ||
            (length % page_size) != 0U || offset > m_grant->mmio_size() ||
            length > (m_grant->mmio_size() - offset)) {
            return static_cast<int32_t>(Kernel::UAPI::ERR_EINVAL);
        }

        const HAL::PageFlags dev_flags =
            page_flags | HAL::PageFlags::User | HAL::PageFlags::Device | HAL::PageFlags::Shared;
        size_t mapped_bytes = 0U;
        for (size_t off = 0U; off < length; off += page_size) {
            const uintptr_t va = map_start + off;
            const uintptr_t pa = m_grant->mmio_paddr() + static_cast<uintptr_t>(offset) + off;
            if (!adrsp.map_user_page(va, pa, dev_flags)) {
                for (size_t undo = 0U; undo < mapped_bytes; undo += page_size) {
                    (void)adrsp.unmap_user_page(map_start + undo);
                }
                return static_cast<int32_t>(Kernel::UAPI::ERR_ENOMEM);
            }
            mapped_bytes += page_size;
        }
        return 0;
    }

    [[nodiscard]] DeviceGrant* grant() const noexcept { return m_grant; }

  private:
    std::atomic<uint32_t> m_refs{1U};
    DeviceGrant* m_grant{nullptr};
    uint32_t m_open_flags{Kernel::Core::kHandleReadWrite};
};

} // namespace

DeviceGrant::DeviceGrant(uint64_t id, uint32_t creator_pid, uint32_t owner_pid,
                         uintptr_t mmio_paddr, size_t mmio_size, uint32_t irq_line, uint32_t flags,
                         Endpoint* endpoint) noexcept
    : m_id(id), m_creator_pid(creator_pid), m_owner_pid(owner_pid), m_mmio_paddr(mmio_paddr),
      m_mmio_size(mmio_size), m_irq_line(irq_line), m_flags(flags), m_endpoint(endpoint) {
    if (m_endpoint != nullptr) {
        m_endpoint->retain();
        m_flags |= Kernel::UAPI::DEV_GRANT_FLAG_HAS_ENDPOINT;
    }
}

DeviceGrant::~DeviceGrant() noexcept {
    if (m_irq_bound) {
        (void)HAL::Platform::irq_unregister_handler(m_irq_line);
        m_irq_bound = false;
    }
    {
        const Sync::IrqGuard irq_guard;
        unregister_active_locked();
    }
    if (m_endpoint != nullptr) {
        m_endpoint->release();
        m_endpoint = nullptr;
    }
}

void DeviceGrant::unregister_active_locked() noexcept {
    if (!m_registered) {
        return;
    }
    if (m_reg_prev != nullptr) {
        m_reg_prev->m_reg_next = m_reg_next;
    } else if (g_dev_list_head == this) {
        g_dev_list_head = m_reg_next;
    }
    if (m_reg_next != nullptr) {
        m_reg_next->m_reg_prev = m_reg_prev;
    } else if (g_dev_list_tail == this) {
        g_dev_list_tail = m_reg_prev;
    }
    m_reg_prev = nullptr;
    m_reg_next = nullptr;
    m_registered = false;
    if (g_dev_count > 0U) {
        --g_dev_count;
    }
}

bool DeviceGrant::conflicts_with_active_locked(uintptr_t mmio_paddr, size_t mmio_size,
                                               uint32_t irq_line) noexcept {
    const bool has_mmio = (mmio_size > 0U);
    const uintptr_t mmio_end = has_mmio ? (mmio_paddr + mmio_size) : 0U;
    const bool has_irq = (irq_line != Kernel::UAPI::DEV_IRQ_NONE);

    for (const DeviceGrant* cur = g_dev_list_head; cur != nullptr; cur = cur->m_reg_next) {
        if (cur->m_revoked) {
            continue;
        }
        if (has_irq && cur->m_irq_line == irq_line) {
            return true;
        }
        if (has_mmio && cur->m_mmio_size > 0U) {
            const uintptr_t cur_end = cur->m_mmio_paddr + cur->m_mmio_size;
            if (mmio_paddr < cur_end && cur->m_mmio_paddr < mmio_end) {
                return true;
            }
        }
    }
    return false;
}

int64_t DeviceGrant::create(uint32_t creator_pid, uint32_t target_pid,
                            const Kernel::UAPI::dev_grant_desc& desc, Endpoint* endpoint,
                            DeviceGrant*& out_grant) noexcept {
    out_grant = nullptr;

    constexpr uint32_t kAllowedGrantFlags =
        Kernel::UAPI::DEV_GRANT_FLAG_MMIO_RO | Kernel::UAPI::DEV_GRANT_FLAG_EDGE_IRQ;
    if ((desc.flags & ~kAllowedGrantFlags) != 0U) {
        return Kernel::UAPI::ERR_EINVAL;
    }

    const size_t page_size = HAL::get_platform_info().page_size;
    const bool has_mmio = (desc.mmio_paddr != 0ULL || desc.mmio_size != 0ULL);
    const bool has_irq = (desc.irq_line != Kernel::UAPI::DEV_IRQ_NONE);

    if (!has_mmio && !has_irq) {
        return Kernel::UAPI::ERR_EINVAL;
    }

    if (has_mmio) {
        if (page_size == 0U || desc.mmio_paddr == 0ULL || desc.mmio_size == 0ULL ||
            (desc.mmio_paddr % page_size) != 0ULL || (desc.mmio_size % page_size) != 0ULL ||
            desc.mmio_size >
                (static_cast<uint64_t>(Kernel::UAPI::DEV_MAX_MMIO_PAGES) * page_size)) {
            return Kernel::UAPI::ERR_EINVAL;
        }
        if (!HAL::Platform::is_delegatable_mmio_range(static_cast<uintptr_t>(desc.mmio_paddr),
                                                      static_cast<size_t>(desc.mmio_size))) {
            return Kernel::UAPI::ERR_EPERM;
        }
    }

    if (has_irq) {
        if (desc.irq_line < Kernel::Drivers::IRQ::MIN_SPI_IRQ ||
            desc.irq_line >= Kernel::Drivers::IRQ::MAX_IRQ_LINES) {
            return Kernel::UAPI::ERR_EINVAL;
        }
    }

    const uint32_t eff_owner = (target_pid != 0U) ? target_pid : creator_pid;

    DeviceGrant* grant = nullptr;
    {
        const Sync::IrqGuard irq_guard;
        if (has_irq && HAL::Platform::irq_has_handler(desc.irq_line)) {
            return Kernel::UAPI::ERR_EBUSY;
        }
        if (conflicts_with_active_locked(static_cast<uintptr_t>(desc.mmio_paddr),
                                         static_cast<size_t>(desc.mmio_size), desc.irq_line)) {
            return Kernel::UAPI::ERR_EBUSY;
        }

        uint64_t id = g_next_dev_grant_id++;
        if (id == 0ULL) {
            id = g_next_dev_grant_id++;
        }

        grant = new (std::nothrow)
            DeviceGrant(id, creator_pid, eff_owner, static_cast<uintptr_t>(desc.mmio_paddr),
                        static_cast<size_t>(desc.mmio_size), desc.irq_line, desc.flags, endpoint);
        if (grant == nullptr) {
            return Kernel::UAPI::ERR_ENOMEM;
        }

        grant->m_reg_prev = g_dev_list_tail;
        grant->m_reg_next = nullptr;
        if (g_dev_list_tail != nullptr) {
            g_dev_list_tail->m_reg_next = grant;
        } else {
            g_dev_list_head = grant;
        }
        g_dev_list_tail = grant;
        grant->m_registered = true;
        ++g_dev_count;
    }

    out_grant = grant;
    return static_cast<int64_t>(grant->id());
}

DeviceGrant* DeviceGrant::find_by_id(uint64_t grant_id) noexcept {
    if (grant_id == 0ULL) {
        return nullptr;
    }
    const Sync::IrqGuard irq_guard;
    for (DeviceGrant* cur = g_dev_list_head; cur != nullptr; cur = cur->m_reg_next) {
        if (cur->m_id == grant_id && !cur->m_revoked &&
            cur->m_refs.load(std::memory_order_acquire) > 0U) {
            cur->retain();
            return cur;
        }
    }
    return nullptr;
}

DeviceGrant* DeviceGrant::from_handle(Kernel::Core::KernelHandle* handle) noexcept {
    if (handle == nullptr || handle->handle_kind() != Kernel::Core::HandleKind::DeviceGrant) {
        return nullptr;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
    return static_cast<DeviceGrantHandle*>(handle)->grant();
}

void DeviceGrant::retain() noexcept {
    m_refs.fetch_add(1U, std::memory_order_relaxed);
}

void DeviceGrant::release() noexcept {
    if (m_refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
        delete this;
    }
}

void DeviceGrant::irq_trampoline(uint32_t irq, void* context) noexcept {
    auto* const grant = static_cast<DeviceGrant*>(context);
    if (grant != nullptr) {
        grant->handle_irq_locked(irq);
    }
}

void DeviceGrant::handle_irq_locked(uint32_t irq) noexcept {
    if (m_revoked || irq != m_irq_line) {
        HAL::Platform::irq_disable(irq);
        return;
    }
    if (!is_edge_irq()) {
        // Mask level-triggered SPI until the userspace driver clears device status and calls ack.
        HAL::Platform::irq_disable(irq);
        m_irq_masked = true;
    }
    if (m_pending_irqs < UINT32_MAX) {
        ++m_pending_irqs;
    }
    ++m_total_irqs;
    m_irq_wq.wake_one();
}

int32_t DeviceGrant::claim_handle(uint32_t caller_pid, uint32_t open_flags,
                                  Kernel::Core::KernelHandle** out_handle) noexcept {
    if (out_handle == nullptr) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_EINVAL);
    }
    *out_handle = nullptr;

    {
        const Sync::IrqGuard irq_guard;
        if (m_revoked) {
            return static_cast<int32_t>(Kernel::UAPI::ERR_EPIPE);
        }
        if (m_owner_pid != 0U && caller_pid != m_owner_pid) {
            return static_cast<int32_t>(Kernel::UAPI::ERR_EACCES);
        }
        if (m_claimed) {
            return static_cast<int32_t>(Kernel::UAPI::ERR_EBUSY);
        }
        if (m_irq_line != Kernel::UAPI::DEV_IRQ_NONE) {
            const auto mode = is_edge_irq() ? Kernel::Drivers::IRQ::IrqTriggerMode::EdgeRising
                                            : Kernel::Drivers::IRQ::IrqTriggerMode::LevelHigh;
            if (!HAL::Platform::irq_register_handler(m_irq_line, &DeviceGrant::irq_trampoline, this,
                                                     mode)) {
                return static_cast<int32_t>(Kernel::UAPI::ERR_EBUSY);
            }
            m_irq_bound = true;
            m_irq_masked = false;
        }
        m_claimed = true;
    }

    auto* const handle = new (std::nothrow) DeviceGrantHandle(this, open_flags);
    if (handle == nullptr) {
        const Sync::IrqGuard irq_guard;
        if (m_irq_bound) {
            (void)HAL::Platform::irq_unregister_handler(m_irq_line);
            m_irq_bound = false;
        }
        m_claimed = false;
        return static_cast<int32_t>(Kernel::UAPI::ERR_ENOMEM);
    }

    *out_handle = handle;
    return 0;
}

int64_t DeviceGrant::wait_irq(uint64_t timeout_ns) noexcept {
    if (m_irq_line == Kernel::UAPI::DEV_IRQ_NONE) {
        return Kernel::UAPI::ERR_ENODEV;
    }

    const DeviceGrantRefGuard ref_guard(this);

    const bool immediate = (timeout_ns == Kernel::UAPI::IPC_TIMEOUT_IMMEDIATE);
    const bool has_timeout = !immediate && (timeout_ns != Kernel::UAPI::IPC_NO_TIMEOUT);
    const uint64_t deadline_ns = has_timeout ? compute_deadline_ns(timeout_ns) : 0ULL;

    auto& cpu = HAL::get_cpu();
    while (true) {
        bool need_yield = false;
        {
            const Sync::IrqGuard irq_guard;
            if (m_pending_irqs > 0U) {
                const uint32_t count = m_pending_irqs;
                m_pending_irqs = 0U;
                return static_cast<int64_t>(count);
            }
            if (m_revoked) {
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
                m_irq_wq.sleep();
                cpu.disable_interrupts();
            }
        }
        if (need_yield) {
            yield_or_poll_once();
        }
    }
}

int64_t DeviceGrant::ack_irq() noexcept {
    if (m_irq_line == Kernel::UAPI::DEV_IRQ_NONE) {
        return Kernel::UAPI::ERR_ENODEV;
    }
    const Sync::IrqGuard irq_guard;
    if (m_revoked) {
        return Kernel::UAPI::ERR_EPIPE;
    }
    if (!m_irq_bound) {
        return Kernel::UAPI::ERR_EINVAL;
    }
    if (m_irq_masked) {
        m_irq_masked = false;
        HAL::Platform::irq_enable(m_irq_line);
    }
    return 0;
}

void DeviceGrant::revoke() noexcept {
    bool drop_registry_ref = false;
    {
        const Sync::IrqGuard irq_guard;
        if (m_revoked) {
            return;
        }
        m_revoked = true;
        if (m_irq_bound) {
            HAL::Platform::irq_disable(m_irq_line);
            (void)HAL::Platform::irq_unregister_handler(m_irq_line);
            m_irq_bound = false;
            m_irq_masked = false;
        }
        drop_registry_ref = m_registered;
        unregister_active_locked();
        m_irq_wq.wake_all();
    }
    if (drop_registry_ref) {
        release();
    }
}

int16_t DeviceGrant::poll(int16_t events) const noexcept {
    const Sync::IrqGuard irq_guard;
    const auto req_mask = static_cast<uint16_t>(events);
    if (m_revoked) {
        return static_cast<int16_t>(static_cast<uint16_t>(Kernel::UAPI::POLLHUP) |
                                    static_cast<uint16_t>(Kernel::UAPI::POLLERR));
    }
    uint16_t revents = 0U;
    if (m_pending_irqs > 0U && (req_mask & static_cast<uint16_t>(Kernel::UAPI::POLLIN)) != 0U) {
        revents = static_cast<uint16_t>(revents | static_cast<uint16_t>(Kernel::UAPI::POLLIN));
    }
    return static_cast<int16_t>(revents);
}

Kernel::UAPI::dev_grant_info DeviceGrant::stat_info() const noexcept {
    const Sync::IrqGuard irq_guard;
    return Kernel::UAPI::dev_grant_info{
        .grant_id = m_id,
        .mmio_paddr = m_mmio_paddr,
        .mmio_size = m_mmio_size,
        .irq_line = m_irq_line,
        .owner_pid = m_owner_pid,
        .flags = m_flags,
        .pending_irqs = m_pending_irqs,
        .total_irqs = m_total_irqs,
    };
}

bool DeviceGrant::is_claimed() const noexcept {
    const Sync::IrqGuard irq_guard;
    return m_claimed;
}

bool DeviceGrant::is_revoked() const noexcept {
    const Sync::IrqGuard irq_guard;
    return m_revoked;
}

bool DeviceGrant::is_irq_bound() const noexcept {
    const Sync::IrqGuard irq_guard;
    return m_irq_bound;
}

bool DeviceGrant::is_irq_masked() const noexcept {
    const Sync::IrqGuard irq_guard;
    return m_irq_masked;
}

void DeviceGrant::on_process_exit(uint32_t tgid) noexcept {
    if (tgid == 0U) {
        return;
    }
    while (true) {
        DeviceGrant* to_revoke = nullptr;
        {
            const Sync::IrqGuard irq_guard;
            for (DeviceGrant* cur = g_dev_list_head; cur != nullptr; cur = cur->m_reg_next) {
                if (!cur->m_revoked &&
                    (cur->m_owner_pid == tgid || (cur->m_creator_pid == tgid && !cur->m_claimed))) {
                    to_revoke = cur;
                    break;
                }
            }
        }
        if (to_revoke == nullptr) {
            break;
        }
        to_revoke->revoke();
    }
}

size_t DeviceGrant::active_grant_count() noexcept {
    const Sync::IrqGuard irq_guard;
    return g_dev_count;
}

void DeviceGrant::reset_registry() noexcept {
    while (true) {
        DeviceGrant* head = nullptr;
        {
            const Sync::IrqGuard irq_guard;
            head = g_dev_list_head;
        }
        if (head == nullptr) {
            break;
        }
        head->revoke();
    }
}

} // namespace Kernel::IPC
