// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "ipc/DeviceGrant.hpp"
#include "ipc/Endpoint.hpp"
#include "mm/AddressSpace.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/device.hpp"
#include "uapi/ipc.hpp"

namespace Kernel::Syscalls {

namespace {

[[nodiscard]] int64_t lookup_device_grant(Kernel::Process::Process& proc, int32_t fd,
                                          Kernel::IPC::DeviceGrant*& out_grant,
                                          bool* out_nonblock = nullptr) noexcept {
    out_grant = nullptr;
    if (out_nonblock != nullptr) {
        *out_nonblock = false;
    }
    if (fd < 0) {
        return ERR_EBADF;
    }
    Kernel::Core::KernelHandle* const handle = proc.fds().get_handle(static_cast<uint64_t>(fd));
    if (handle == nullptr) {
        return ERR_EBADF;
    }
    auto* const grant = Kernel::IPC::DeviceGrant::from_handle(handle);
    if (grant == nullptr) {
        return ERR_EINVAL;
    }
    if (out_nonblock != nullptr) {
        *out_nonblock = (handle->open_flags() & Kernel::Core::kHandleNonBlock) != 0U;
    }
    grant->retain();
    out_grant = grant;
    return 0;
}

class ScopedDevGrantRef final {
  public:
    explicit ScopedDevGrantRef(Kernel::IPC::DeviceGrant* grant) noexcept : m_grant(grant) {}
    ~ScopedDevGrantRef() noexcept {
        if (m_grant != nullptr) {
            m_grant->release();
        }
    }

    ScopedDevGrantRef(const ScopedDevGrantRef&) = delete;
    ScopedDevGrantRef& operator=(const ScopedDevGrantRef&) = delete;
    ScopedDevGrantRef(ScopedDevGrantRef&&) = delete;
    ScopedDevGrantRef& operator=(ScopedDevGrantRef&&) = delete;

  private:
    Kernel::IPC::DeviceGrant* m_grant{nullptr};
};

} // namespace

int64_t sys_milo_dev_grant(uint32_t target_pid, uintptr_t user_desc) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (user_desc == 0U) {
        return ERR_EFAULT;
    }

    Kernel::UAPI::dev_grant_desc desc{};
    if (Kernel::MM::copy_from_user(proc->address_space(), &desc, user_desc, sizeof(desc)) < 0) {
        return ERR_EFAULT;
    }

    Kernel::IPC::Endpoint* attached_ep = nullptr;
    if (desc.endpoint_fd >= 0) {
        Kernel::Core::KernelHandle* const ep_handle =
            proc->fds().get_handle(static_cast<uint64_t>(desc.endpoint_fd));
        if (ep_handle == nullptr) {
            return ERR_EBADF;
        }
        attached_ep = Kernel::IPC::Endpoint::from_handle(ep_handle);
        if (attached_ep == nullptr) {
            return ERR_EINVAL;
        }
    }

    Kernel::IPC::DeviceGrant* grant = nullptr;
    return Kernel::IPC::DeviceGrant::create(proc->tgid(), target_pid, desc, attached_ep, grant);
}

int64_t sys_milo_dev_claim(uint64_t grant_id, uint32_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    constexpr uint32_t kAllowedClaimFlags =
        Kernel::UAPI::DEV_GRANT_FLAG_CLOEXEC | Kernel::UAPI::DEV_GRANT_FLAG_NONBLOCK;
    if (grant_id == 0ULL || (flags & ~kAllowedClaimFlags) != 0U) {
        return ERR_EINVAL;
    }

    Kernel::IPC::DeviceGrant* const grant = Kernel::IPC::DeviceGrant::find_by_id(grant_id);
    if (grant == nullptr) {
        return ERR_ENOENT;
    }
    const ScopedDevGrantRef ref_guard(grant);

    const int fd = proc->fds().allocate(proc->rlim_nofile().rlim_cur);
    if (fd < 0) {
        return fd;
    }

    const uint32_t open_flags = ((flags & Kernel::UAPI::DEV_GRANT_FLAG_NONBLOCK) != 0U)
                                    ? Kernel::Core::kHandleNonBlock
                                    : 0U;

    Kernel::Core::KernelHandle* dev_handle = nullptr;
    const int32_t rc = grant->claim_handle(proc->tgid(), open_flags, &dev_handle);
    if (rc != 0 || dev_handle == nullptr) {
        return (rc != 0) ? rc : ERR_ENOMEM;
    }

    const uint32_t fd_flags = ((flags & Kernel::UAPI::DEV_GRANT_FLAG_CLOEXEC) != 0U)
                                  ? Kernel::Process::FD_FLAG_CLOEXEC
                                  : 0U;
    if (!proc->fds().install(static_cast<size_t>(fd), dev_handle, fd_flags)) {
        dev_handle->release();
        return ERR_EMFILE;
    }
    return fd;
}

int64_t sys_milo_dev_map_mmio(int32_t fd, uintptr_t hint_vaddr, uint64_t prot, uint64_t offset,
                              uint64_t length) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    Kernel::IPC::DeviceGrant* grant = nullptr;
    const int64_t lrc = lookup_device_grant(*proc, fd, grant);
    if (lrc < 0) {
        return lrc;
    }
    const ScopedDevGrantRef ref_guard(grant);

    if (grant->is_revoked()) {
        return ERR_EPIPE;
    }
    if (grant->mmio_size() == 0U || grant->mmio_paddr() == 0U) {
        return ERR_ENODEV;
    }
    // W^X: MMIO pages are strictly non-executable
    if (prot == 0ULL || (prot & ~(PROT_READ | PROT_WRITE)) != 0ULL) {
        return ERR_EINVAL;
    }
    if (grant->is_mmio_readonly() && (prot & PROT_WRITE) != 0ULL) {
        return ERR_EACCES;
    }

    const uint64_t eff_len =
        (length == 0ULL && offset < grant->mmio_size()) ? (grant->mmio_size() - offset) : length;
    if (eff_len == 0ULL) {
        return ERR_EINVAL;
    }

    return sys_mmap(hint_vaddr, eff_len, prot, MAP_SHARED, static_cast<uint64_t>(fd), offset);
}

int64_t sys_milo_dev_irq_wait(int32_t fd, uint64_t timeout_ns) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    Kernel::IPC::DeviceGrant* grant = nullptr;
    bool nonblock = false;
    const int64_t lrc = lookup_device_grant(*proc, fd, grant, &nonblock);
    if (lrc < 0) {
        return lrc;
    }
    const ScopedDevGrantRef ref_guard(grant);

    const uint64_t eff_timeout = nonblock ? Kernel::UAPI::IPC_TIMEOUT_IMMEDIATE : timeout_ns;
    return grant->wait_irq(eff_timeout);
}

int64_t sys_milo_dev_irq_ack(int32_t fd) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    Kernel::IPC::DeviceGrant* grant = nullptr;
    const int64_t lrc = lookup_device_grant(*proc, fd, grant);
    if (lrc < 0) {
        return lrc;
    }
    const ScopedDevGrantRef ref_guard(grant);

    return grant->ack_irq();
}

int64_t sys_milo_dev_stat(int32_t fd, uintptr_t user_info) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (user_info == 0U) {
        return ERR_EFAULT;
    }

    Kernel::IPC::DeviceGrant* grant = nullptr;
    const int64_t lrc = lookup_device_grant(*proc, fd, grant);
    if (lrc < 0) {
        return lrc;
    }
    const ScopedDevGrantRef ref_guard(grant);

    const Kernel::UAPI::dev_grant_info info = grant->stat_info();
    if (Kernel::MM::copy_to_user(proc->address_space(), user_info, &info, sizeof(info)) < 0) {
        return ERR_EFAULT;
    }
    return 0;
}

int64_t sys_milo_dev_revoke(uint64_t grant_id) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (grant_id == 0ULL) {
        return ERR_EINVAL;
    }

    Kernel::IPC::DeviceGrant* const grant = Kernel::IPC::DeviceGrant::find_by_id(grant_id);
    if (grant == nullptr) {
        return ERR_ENOENT;
    }
    const ScopedDevGrantRef ref_guard(grant);

    if (grant->creator_pid() != proc->tgid() && grant->owner_pid() != proc->tgid()) {
        return ERR_EPERM;
    }

    grant->revoke();
    return 0;
}

} // namespace Kernel::Syscalls
