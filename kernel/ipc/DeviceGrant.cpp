// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "ipc/DeviceGrant.hpp"

#include "drivers/irq/gicv2.hpp"
#include "fs/Vfs.hpp"
#include "hal/cpu.hpp"
#include "hal/platform.hpp"
#include "mm/AddressSpace.hpp"
#include "process/Process.hpp"
#include "process/Signal.hpp"
#include "process/scheduler.hpp"
#include "sync/IrqGuard.hpp"
#include "uapi/errno.hpp"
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

Kernel::FS::Superblock g_dev_sb{};
bool g_dev_sb_initialized = false;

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

void dev_destroy_inode(Kernel::FS::Inode* inode) noexcept {
    if (inode == nullptr) {
        return;
    }
    auto* const grant = static_cast<DeviceGrant*>(inode->get_fs_private());
    inode->reset();
    if (grant != nullptr) {
        grant->release();
    }
}

int32_t dev_file_release(Kernel::FS::Inode* /*inode*/, Kernel::FS::File* file) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::FS::kOk;
    }
    auto* const grant = static_cast<DeviceGrant*>(file->get_private_data());
    file->set_private_data(nullptr);
    grant->revoke();
    return Kernel::FS::kOk;
}

int64_t dev_file_lseek(Kernel::FS::File* /*file*/, int64_t /*offset*/,
                       Kernel::FS::SeekWhence /*whence*/) noexcept {
    return Kernel::FS::kEspipe;
}

int16_t dev_file_poll(Kernel::FS::File* file, int16_t events) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::UAPI::POLLNVAL;
    }
    const auto* const grant = static_cast<const DeviceGrant*>(file->get_private_data());
    return grant->poll(events);
}

int32_t dev_file_mmap(Kernel::FS::File* file, Kernel::MM::AddressSpace& adrsp, uintptr_t map_start,
                      size_t length, HAL::PageFlags page_flags, uint64_t offset) noexcept {
    if (file == nullptr || file->get_private_data() == nullptr) {
        return Kernel::FS::kEbadf;
    }
    auto* const grant = static_cast<DeviceGrant*>(file->get_private_data());
    if (grant->is_revoked()) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_EPIPE);
    }
    if (grant->mmio_size() == 0U || grant->mmio_paddr() == 0U) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_ENODEV);
    }
    if (HAL::has_flag(page_flags, HAL::PageFlags::Execute)) {
        return Kernel::FS::kEinval;
    }
    if (grant->is_mmio_readonly() && HAL::has_flag(page_flags, HAL::PageFlags::Write)) {
        return Kernel::FS::kEacces;
    }

    const size_t page_size = HAL::get_platform_info().page_size;
    if (page_size == 0U || length == 0U || (offset % page_size) != 0ULL ||
        (length % page_size) != 0U || offset > grant->mmio_size() ||
        length > (grant->mmio_size() - offset)) {
        return Kernel::FS::kEinval;
    }

    const HAL::PageFlags dev_flags =
        page_flags | HAL::PageFlags::User | HAL::PageFlags::Device | HAL::PageFlags::Shared;
    size_t mapped_bytes = 0U;
    for (size_t off = 0U; off < length; off += page_size) {
        const uintptr_t va = map_start + off;
        const uintptr_t pa = grant->mmio_paddr() + static_cast<uintptr_t>(offset) + off;
        if (!adrsp.map_user_page(va, pa, dev_flags)) {
            for (size_t undo = 0U; undo < mapped_bytes; undo += page_size) {
                (void)adrsp.unmap_user_page(map_start + undo);
            }
            return Kernel::FS::kEnomem;
        }
        mapped_bytes += page_size;
    }
    return Kernel::FS::kOk;
}

const Kernel::FS::SuperblockOperations kDevSbOps{
    .destroy_inode = dev_destroy_inode,
};

const Kernel::FS::FileOperations kDevFileOps{
    .read = nullptr,
    .write = nullptr,
    .open = nullptr,
    .release = dev_file_release,
    .lseek = dev_file_lseek,
    .ioctl = nullptr,
    .fsync = nullptr,
    .readdir = nullptr,
    .poll = dev_file_poll,
    .mmap = dev_file_mmap,
};

Kernel::FS::Superblock* ensure_dev_superblock() noexcept {
    const Sync::IrqGuard irq_guard;
    if (!g_dev_sb_initialized || !g_dev_sb.is_active()) {
        g_dev_sb.reset();
        g_dev_sb.set_fs_type("devgrant");
        g_dev_sb.set_block_size(static_cast<uint32_t>(HAL::get_platform_info().page_size));
        g_dev_sb.set_flags(0U);
        g_dev_sb.set_ops(&kDevSbOps);
        g_dev_sb.set_active(true);
        g_dev_sb_initialized = true;
    }
    return &g_dev_sb;
}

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

DeviceGrant* DeviceGrant::from_file(Kernel::FS::File* file) noexcept {
    if (file == nullptr || file->get_f_ops() != &kDevFileOps) {
        return nullptr;
    }
    return static_cast<DeviceGrant*>(file->get_private_data());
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

int32_t DeviceGrant::claim_file(uint32_t caller_pid, uint32_t open_flags,
                                Kernel::FS::File** out_file) noexcept {
    if (out_file == nullptr) {
        return Kernel::FS::kEinval;
    }
    *out_file = nullptr;

    {
        const Sync::IrqGuard irq_guard;
        if (m_revoked) {
            return static_cast<int32_t>(Kernel::UAPI::ERR_EPIPE);
        }
        if (m_owner_pid != 0U && caller_pid != m_owner_pid) {
            return Kernel::FS::kEacces;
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

    Kernel::FS::Superblock* const sb = ensure_dev_superblock();
    auto* const inode = Kernel::FS::vfs_alloc_inode(sb);
    if (inode == nullptr) {
        const Sync::IrqGuard irq_guard;
        if (m_irq_bound) {
            (void)HAL::Platform::irq_unregister_handler(m_irq_line);
            m_irq_bound = false;
        }
        m_claimed = false;
        return Kernel::FS::kEnomem;
    }

    retain(); // Owned by Inode until dev_destroy_inode()
    inode->set_ino(m_id);
    inode->set_mode(Kernel::FS::kModeChr | 0600U);
    inode->set_size(m_mmio_size);
    inode->set_f_ops(&kDevFileOps);
    inode->set_fs_private(this);

    auto* const file = Kernel::FS::vfs_alloc_file();
    if (file == nullptr) {
        {
            const Sync::IrqGuard irq_guard;
            if (m_irq_bound) {
                (void)HAL::Platform::irq_unregister_handler(m_irq_line);
                m_irq_bound = false;
            }
            m_claimed = false;
        }
        inode->release(); // Drops Inode's grant ref
        return Kernel::FS::kEnfile;
    }

    const uint32_t acc_flags =
        is_mmio_readonly() ? Kernel::FS::kOpenReadOnly : Kernel::FS::kOpenReadWrite;
    file->set_inode(inode);
    file->set_flags(acc_flags | (open_flags & Kernel::FS::kOpenNonBlock));
    file->set_f_ops(&kDevFileOps);
    file->set_private_data(this);
    *out_file = file;
    return Kernel::FS::kOk;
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
    const Sync::IrqGuard irq_guard;
    g_dev_sb_initialized = false;
}

} // namespace Kernel::IPC
