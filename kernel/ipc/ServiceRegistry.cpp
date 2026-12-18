// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "ipc/ServiceRegistry.hpp"

#include "boot/initrd_cpio.hpp"
#include "loader/elf_loader.hpp"
#include "mm/heap.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "process/stack_builder.hpp"
#include "sync/SpinLock.hpp"
#include "uapi/errno.hpp"

#include <cstring>

namespace Kernel::IPC {

namespace {

constinit Sync::IrqSpinLock g_svc_registry_lock{};

constexpr size_t kMaxServerElfBytes = 4UL * 1024UL * 1024UL;

struct ServiceSlot {
    Endpoint* endpoint{nullptr};
    uint32_t owner_pid{0U};
    uint32_t flags{0U};
    int32_t fallback_errno{0};
    char name[Kernel::UAPI::SERVICE_NAME_MAX]{};
    Kernel::UAPI::ServiceKind kind{Kernel::UAPI::ServiceKind::Generic};
    Kernel::UAPI::ServiceState state{Kernel::UAPI::ServiceState::Absent};
    bool in_use{false};
};

ServiceSlot g_services[Kernel::UAPI::SERVICE_MAX_ENTRIES]{};
ServiceRegistry::ElfReaderFn g_elf_reader = nullptr;
const Kernel::Boot::InitrdLocation* g_initrd = nullptr;

[[nodiscard]] bool is_valid_service_kind(uint32_t raw_kind) noexcept {
    return raw_kind <= static_cast<uint32_t>(Kernel::UAPI::ServiceKind::DeviceDriver);
}

[[nodiscard]] bool is_valid_service_name(const char* name, size_t& out_len) noexcept {
    out_len = 0U;
    if (name == nullptr) {
        return false;
    }
    for (size_t idx = 0U; idx < Kernel::UAPI::SERVICE_NAME_MAX; ++idx) {
        const char ch = name[idx];
        if (ch == '\0') {
            out_len = idx;
            return idx > 0U;
        }
        const bool is_alpha = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
        const bool is_digit = (ch >= '0' && ch <= '9');
        const bool is_punct = (ch == '.' || ch == '_' || ch == '-' || ch == '/');
        if (!is_alpha && !is_digit && !is_punct) {
            return false;
        }
    }
    return false; // Missing NUL terminator within SERVICE_NAME_MAX
}

[[nodiscard]] bool name_eq(const char* lhs, const char* rhs) noexcept {
    if (lhs == nullptr || rhs == nullptr) {
        return false;
    }
    for (size_t idx = 0U; idx < Kernel::UAPI::SERVICE_NAME_MAX; ++idx) {
        if (lhs[idx] != rhs[idx]) {
            return false;
        }
        if (lhs[idx] == '\0') {
            return true;
        }
    }
    return true;
}

[[nodiscard]] size_t find_slot_locked(const char* name) noexcept {
    for (size_t idx = 0U; idx < Kernel::UAPI::SERVICE_MAX_ENTRIES; ++idx) {
        if (g_services[idx].in_use && name_eq(g_services[idx].name, name)) {
            return idx;
        }
    }
    return Kernel::UAPI::SERVICE_MAX_ENTRIES;
}

[[nodiscard]] size_t alloc_slot_locked() noexcept {
    for (size_t idx = 0U; idx < Kernel::UAPI::SERVICE_MAX_ENTRIES; ++idx) {
        if (!g_services[idx].in_use) {
            return idx;
        }
    }
    // Reuse a Stopped optional tombstone only if the table is completely full
    for (size_t idx = 0U; idx < Kernel::UAPI::SERVICE_MAX_ENTRIES; ++idx) {
        if (g_services[idx].state == Kernel::UAPI::ServiceState::Stopped &&
            g_services[idx].endpoint == nullptr) {
            return idx;
        }
    }
    return Kernel::UAPI::SERVICE_MAX_ENTRIES;
}

[[nodiscard]] int64_t slot_fallback_errno(const ServiceSlot& slot) noexcept {
    if (slot.fallback_errno < 0) {
        return static_cast<int64_t>(slot.fallback_errno);
    }
    return ServiceRegistry::default_fallback_errno(slot.kind, slot.state);
}

[[nodiscard]] Kernel::UAPI::ServiceKind
infer_well_known_kind(const char* name, Kernel::UAPI::ServiceKind default_kind) noexcept {
    if (name_eq(name, Kernel::UAPI::SVC_NAME_NET_TCPIP)) {
        return Kernel::UAPI::ServiceKind::NetStack;
    }
    if (name_eq(name, Kernel::UAPI::SVC_NAME_VFS)) {
        return Kernel::UAPI::ServiceKind::Filesystem;
    }
    if (name_eq(name, Kernel::UAPI::SVC_NAME_BLK)) {
        return Kernel::UAPI::ServiceKind::DeviceDriver;
    }
    return default_kind;
}

} // namespace

int64_t ServiceRegistry::default_fallback_errno(Kernel::UAPI::ServiceKind kind,
                                                Kernel::UAPI::ServiceState /*state*/) noexcept {
    switch (kind) {
    case Kernel::UAPI::ServiceKind::NetStack:
        return Kernel::UAPI::ERR_ENETDOWN;
    case Kernel::UAPI::ServiceKind::SocketDomain:
        return Kernel::UAPI::ERR_EAFNOSUPPORT;
    case Kernel::UAPI::ServiceKind::DeviceDriver:
        return Kernel::UAPI::ERR_ENODEV;
    case Kernel::UAPI::ServiceKind::Filesystem:
    case Kernel::UAPI::ServiceKind::Generic:
    default:
        return Kernel::UAPI::ERR_ENOSYS;
    }
}

int64_t ServiceRegistry::register_service(const Kernel::UAPI::service_desc& desc,
                                          uint32_t owner_pid, Endpoint* endpoint) noexcept {
    size_t name_len = 0U;
    if (!is_valid_service_name(desc.name, name_len) || !is_valid_service_kind(desc.kind) ||
        desc.fallback_errno > 0 || endpoint == nullptr || endpoint->is_closed()) {
        return Kernel::UAPI::ERR_EINVAL;
    }
    constexpr uint32_t kAllowedFlags = Kernel::UAPI::SERVICE_FLAG_OPTIONAL;
    if ((desc.flags & ~kAllowedFlags) != 0U) {
        return Kernel::UAPI::ERR_EINVAL;
    }

    Endpoint* old_ep = nullptr;
    {
        const Sync::IrqSpinLockGuard irq_guard(g_svc_registry_lock);
        size_t idx = find_slot_locked(desc.name);
        if (idx < Kernel::UAPI::SERVICE_MAX_ENTRIES) {
            auto& slot = g_services[idx];
            if (slot.state == Kernel::UAPI::ServiceState::Ready) {
                if (slot.endpoint != nullptr && !slot.endpoint->is_closed()) {
                    return Kernel::UAPI::ERR_EEXIST;
                }
                old_ep = slot.endpoint;
                slot.endpoint = nullptr;
            } else if (slot.state == Kernel::UAPI::ServiceState::Starting) {
                if (slot.owner_pid != 0U && owner_pid != slot.owner_pid) {
                    return Kernel::UAPI::ERR_EPERM;
                }
            }
        } else {
            idx = alloc_slot_locked();
            if (idx >= Kernel::UAPI::SERVICE_MAX_ENTRIES) {
                return Kernel::UAPI::ERR_ENOSPC;
            }
        }

        auto& slot = g_services[idx];
        old_ep = (old_ep != nullptr) ? old_ep : slot.endpoint;
        slot = ServiceSlot{};
        slot.in_use = true;
        std::memcpy(slot.name, desc.name, name_len + 1U);
        slot.kind = static_cast<Kernel::UAPI::ServiceKind>(desc.kind);
        slot.state = Kernel::UAPI::ServiceState::Ready;
        slot.owner_pid = owner_pid;
        slot.flags = desc.flags;
        slot.fallback_errno = desc.fallback_errno;
        endpoint->retain();
        slot.endpoint = endpoint;
    }

    if (old_ep != nullptr) {
        old_ep->release();
    }
    return 0;
}

int64_t ServiceRegistry::unregister_service(const char* name, uint32_t caller_pid) noexcept {
    size_t name_len = 0U;
    if (!is_valid_service_name(name, name_len)) {
        return Kernel::UAPI::ERR_EINVAL;
    }

    Endpoint* ep_to_release = nullptr;
    {
        const Sync::IrqSpinLockGuard irq_guard(g_svc_registry_lock);
        const size_t idx = find_slot_locked(name);
        if (idx >= Kernel::UAPI::SERVICE_MAX_ENTRIES) {
            return Kernel::UAPI::ERR_ENOENT;
        }
        auto& slot = g_services[idx];
        if (slot.owner_pid != 0U && caller_pid != slot.owner_pid) {
            return Kernel::UAPI::ERR_EPERM;
        }
        ep_to_release = slot.endpoint;
        slot.endpoint = nullptr;

        if ((slot.flags & Kernel::UAPI::SERVICE_FLAG_OPTIONAL) != 0U) {
            slot.state = Kernel::UAPI::ServiceState::Stopped;
            slot.owner_pid = 0U;
        } else {
            slot = ServiceSlot{};
        }
    }

    if (ep_to_release != nullptr) {
        ep_to_release->release();
    }
    return 0;
}

int64_t ServiceRegistry::lookup_endpoint(const char* name, Endpoint*& out_endpoint,
                                         Kernel::UAPI::ServiceKind default_kind) noexcept {
    out_endpoint = nullptr;
    size_t name_len = 0U;
    if (!is_valid_service_name(name, name_len)) {
        return Kernel::UAPI::ERR_EINVAL;
    }

    Endpoint* stale_ep = nullptr;
    int64_t rc = 0;
    {
        const Sync::IrqSpinLockGuard irq_guard(g_svc_registry_lock);
        const size_t idx = find_slot_locked(name);
        if (idx >= Kernel::UAPI::SERVICE_MAX_ENTRIES) {
            const auto inferred = infer_well_known_kind(name, default_kind);
            return default_fallback_errno(inferred, Kernel::UAPI::ServiceState::Absent);
        }

        auto& slot = g_services[idx];
        if (slot.state == Kernel::UAPI::ServiceState::Ready) {
            if (slot.endpoint != nullptr && !slot.endpoint->is_closed()) {
                slot.endpoint->retain();
                out_endpoint = slot.endpoint;
                return 0;
            }
            // Server endpoint closed without explicit unregister -> transition cleanly to Stopped
            stale_ep = slot.endpoint;
            slot.endpoint = nullptr;
            slot.state = Kernel::UAPI::ServiceState::Stopped;
            slot.owner_pid = 0U;
        }
        rc = slot_fallback_errno(slot);
    }

    if (stale_ep != nullptr) {
        stale_ep->release();
    }
    return rc;
}

int64_t ServiceRegistry::lookup_handle(const char* name, uint32_t open_flags,
                                       Kernel::Core::KernelHandle** out_handle,
                                       Kernel::UAPI::ServiceKind default_kind) noexcept {
    if (out_handle == nullptr) {
        return Kernel::UAPI::ERR_EINVAL;
    }
    *out_handle = nullptr;

    Endpoint* ep = nullptr;
    const int64_t rc = lookup_endpoint(name, ep, default_kind);
    if (rc < 0 || ep == nullptr) {
        return (rc < 0) ? rc : Kernel::UAPI::ERR_ENOSYS;
    }

    const int32_t frc = Endpoint::create_handle_for_endpoint(ep, open_flags, out_handle);
    ep->release();
    return (frc == 0) ? 0 : static_cast<int64_t>(frc);
}

int64_t ServiceRegistry::mark_starting(const char* name, Kernel::UAPI::ServiceKind kind,
                                       uint32_t flags, int32_t fallback_errno,
                                       uint32_t owner_pid) noexcept {
    size_t name_len = 0U;
    if (!is_valid_service_name(name, name_len) ||
        !is_valid_service_kind(static_cast<uint32_t>(kind)) || fallback_errno > 0) {
        return Kernel::UAPI::ERR_EINVAL;
    }
    constexpr uint32_t kAllowedFlags = Kernel::UAPI::SERVICE_FLAG_OPTIONAL;
    if ((flags & ~kAllowedFlags) != 0U) {
        return Kernel::UAPI::ERR_EINVAL;
    }

    const Sync::IrqSpinLockGuard irq_guard(g_svc_registry_lock);
    size_t idx = find_slot_locked(name);
    if (idx < Kernel::UAPI::SERVICE_MAX_ENTRIES) {
        const auto& existing = g_services[idx];
        if (existing.state == Kernel::UAPI::ServiceState::Ready) {
            return Kernel::UAPI::ERR_EEXIST;
        }
        if (existing.state == Kernel::UAPI::ServiceState::Starting) {
            return Kernel::UAPI::ERR_EBUSY;
        }
    } else {
        idx = alloc_slot_locked();
        if (idx >= Kernel::UAPI::SERVICE_MAX_ENTRIES) {
            return Kernel::UAPI::ERR_ENOSPC;
        }
    }

    auto& slot = g_services[idx];
    slot = ServiceSlot{};
    slot.in_use = true;
    std::memcpy(slot.name, name, name_len + 1U);
    slot.kind = kind;
    slot.state = Kernel::UAPI::ServiceState::Starting;
    slot.owner_pid = owner_pid;
    slot.flags = flags;
    slot.fallback_errno = fallback_errno;
    return 0;
}

int64_t ServiceRegistry::spawn_server(const char* elf_path, const char* service_name,
                                      Kernel::UAPI::ServiceKind kind, uint32_t flags,
                                      uint32_t parent_pid, uint32_t& out_pid) noexcept {
    out_pid = 0U;
    size_t name_len = 0U;
    if (elf_path == nullptr || elf_path[0] == '\0' ||
        !is_valid_service_name(service_name, name_len) ||
        !is_valid_service_kind(static_cast<uint32_t>(kind))) {
        return Kernel::UAPI::ERR_EINVAL;
    }
    constexpr uint32_t kAllowedFlags = Kernel::UAPI::SERVICE_FLAG_OPTIONAL;
    if ((flags & ~kAllowedFlags) != 0U) {
        return Kernel::UAPI::ERR_EINVAL;
    }

    {
        const Sync::IrqSpinLockGuard irq_guard(g_svc_registry_lock);
        const size_t existing_idx = find_slot_locked(service_name);
        if (existing_idx < Kernel::UAPI::SERVICE_MAX_ENTRIES) {
            if (g_services[existing_idx].state == Kernel::UAPI::ServiceState::Ready) {
                return Kernel::UAPI::ERR_EEXIST;
            }
            if (g_services[existing_idx].state == Kernel::UAPI::ServiceState::Starting) {
                return Kernel::UAPI::ERR_EBUSY;
            }
        }
    }

    const uint8_t* elf_bytes = nullptr;
    size_t elf_len = 0U;
    uint8_t* owned_elf_buf = nullptr;

    if (g_elf_reader != nullptr) {
        const int64_t rrc = g_elf_reader(elf_path, kMaxServerElfBytes, owned_elf_buf, elf_len);
        if (rrc < 0 && rrc != Kernel::UAPI::ERR_ENOENT) {
            return rrc;
        }
        if (rrc == 0 && owned_elf_buf != nullptr) {
            elf_bytes = owned_elf_buf;
        }
    }

    if (elf_bytes == nullptr) {
        if (g_initrd == nullptr ||
            !Kernel::Boot::initrd_lookup_file(*g_initrd, elf_path, elf_bytes, elf_len)) {
            return Kernel::UAPI::ERR_ENOENT;
        }
        if (elf_len == 0U || elf_len > kMaxServerElfBytes) {
            return Kernel::UAPI::ERR_ENOEXEC;
        }
    }

    auto load_res = Kernel::Loader::load_elf(elf_bytes, elf_len);
    if (owned_elf_buf != nullptr) {
        Kernel::MM::kfree(owned_elf_buf);
    }
    if (!load_res.is_ok()) {
        return Kernel::UAPI::ERR_ENOEXEC;
    }

    auto* const child = Kernel::Process::Process::create(parent_pid);
    if (child == nullptr) {
        load_res->address_space.destroy();
        return Kernel::UAPI::ERR_ENOMEM;
    }

    Kernel::Loader::Elf64_auxv_t auxv[Kernel::Process::STANDARD_AUXV_COUNT]{};
    const size_t auxv_count = Kernel::Process::populate_standard_auxv(
        *load_res, auxv, Kernel::Process::STANDARD_AUXV_COUNT);
    child->attach_elf(static_cast<Kernel::Loader::LoadedElf&&>(*load_res));
    child->set_exe_path(elf_path);

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(child->address_space());
    if (!stack_res.is_ok()) {
        Kernel::Process::Process::destroy(*child);
        return Kernel::UAPI::ERR_ENOMEM;
    }
    child->set_user_stack(stack_res.value());

    const char* const argv[] = {elf_path, service_name, nullptr};
    const char* const envp[] = {"PATH=/bin", nullptr};
    auto abi_res = Kernel::Process::UserStackBuilder::build_abi_layout(child->user_stack(), 2, argv,
                                                                       envp, auxv, auxv_count);
    if (!abi_res.is_ok()) {
        Kernel::Process::Process::destroy(*child);
        return Kernel::UAPI::ERR_ENOMEM;
    }

    Kernel::Process::init_user_cpu_context(
        child->context(), child->entry_point(), child->user_stack().final_sp_el0,
        child->user_stack().argc, child->user_stack().argv_vaddr);

    const int64_t mark_rc = mark_starting(service_name, kind, flags, 0, child->tgid());
    if (mark_rc < 0) {
        Kernel::Process::Process::destroy(*child);
        return mark_rc;
    }

    out_pid = child->tgid();
    Kernel::Scheduler::enqueue(child);
    return static_cast<int64_t>(out_pid);
}

int64_t ServiceRegistry::stat_service(const char* name,
                                      Kernel::UAPI::service_info& out_info) noexcept {
    out_info = Kernel::UAPI::service_info{};
    size_t name_len = 0U;
    if (!is_valid_service_name(name, name_len)) {
        return Kernel::UAPI::ERR_EINVAL;
    }

    const Sync::IrqSpinLockGuard irq_guard(g_svc_registry_lock);
    const size_t idx = find_slot_locked(name);
    if (idx >= Kernel::UAPI::SERVICE_MAX_ENTRIES) {
        const auto inferred = infer_well_known_kind(name, Kernel::UAPI::ServiceKind::Generic);
        std::memcpy(out_info.name, name, name_len + 1U);
        out_info.kind = static_cast<uint32_t>(inferred);
        out_info.state = static_cast<uint32_t>(Kernel::UAPI::ServiceState::Absent);
        out_info.fallback_errno = static_cast<int32_t>(
            default_fallback_errno(inferred, Kernel::UAPI::ServiceState::Absent));
        return 0;
    }

    const auto& slot = g_services[idx];
    std::memcpy(out_info.name, slot.name, Kernel::UAPI::SERVICE_NAME_MAX);
    out_info.kind = static_cast<uint32_t>(slot.kind);
    out_info.state = static_cast<uint32_t>(slot.state);
    out_info.owner_pid = slot.owner_pid;
    out_info.flags = slot.flags;
    out_info.fallback_errno = static_cast<int32_t>(slot_fallback_errno(slot));
    return 0;
}

Kernel::UAPI::ServiceState ServiceRegistry::query_state(const char* name) noexcept {
    size_t name_len = 0U;
    if (!is_valid_service_name(name, name_len)) {
        return Kernel::UAPI::ServiceState::Absent;
    }
    const Sync::IrqSpinLockGuard irq_guard(g_svc_registry_lock);
    const size_t idx = find_slot_locked(name);
    if (idx >= Kernel::UAPI::SERVICE_MAX_ENTRIES) {
        return Kernel::UAPI::ServiceState::Absent;
    }
    return g_services[idx].state;
}

size_t ServiceRegistry::active_service_count() noexcept {
    const Sync::IrqSpinLockGuard irq_guard(g_svc_registry_lock);
    size_t count = 0U;
    for (const auto& slot : g_services) {
        if (slot.in_use && (slot.state == Kernel::UAPI::ServiceState::Ready ||
                            slot.state == Kernel::UAPI::ServiceState::Starting)) {
            ++count;
        }
    }
    return count;
}

void ServiceRegistry::on_process_exit(uint32_t tgid) noexcept {
    if (tgid == 0U) {
        return;
    }
    Endpoint* to_release[Kernel::UAPI::SERVICE_MAX_ENTRIES]{};
    size_t release_count = 0U;

    {
        const Sync::IrqSpinLockGuard irq_guard(g_svc_registry_lock);
        for (auto& slot : g_services) {
            if (!slot.in_use || slot.owner_pid != tgid) {
                continue;
            }
            if (slot.endpoint != nullptr) {
                to_release[release_count++] = slot.endpoint;
                slot.endpoint = nullptr;
            }
            if ((slot.flags & Kernel::UAPI::SERVICE_FLAG_OPTIONAL) != 0U) {
                slot.state = Kernel::UAPI::ServiceState::Stopped;
                slot.owner_pid = 0U;
            } else {
                slot = ServiceSlot{};
            }
        }
    }

    for (size_t idx = 0U; idx < release_count; ++idx) {
        to_release[idx]->release();
    }
}

void ServiceRegistry::set_elf_reader(ElfReaderFn reader) noexcept {
    g_elf_reader = reader;
}

void ServiceRegistry::set_initrd(const Kernel::Boot::InitrdLocation* initrd) noexcept {
    g_initrd = initrd;
}

const Kernel::Boot::InitrdLocation* ServiceRegistry::get_initrd() noexcept {
    return g_initrd;
}

void ServiceRegistry::reset() noexcept {
    Endpoint* to_release[Kernel::UAPI::SERVICE_MAX_ENTRIES]{};
    size_t release_count = 0U;
    {
        const Sync::IrqSpinLockGuard irq_guard(g_svc_registry_lock);
        for (auto& slot : g_services) {
            if (slot.endpoint != nullptr) {
                to_release[release_count++] = slot.endpoint;
            }
            slot = ServiceSlot{};
        }
    }
    for (size_t idx = 0U; idx < release_count; ++idx) {
        to_release[idx]->release();
    }
}

} // namespace Kernel::IPC
