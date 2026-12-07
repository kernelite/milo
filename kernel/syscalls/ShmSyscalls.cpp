// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "hal/platform.hpp"
#include "ipc/ShmRegion.hpp"
#include "mm/AddressSpace.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/shm.hpp"

namespace Kernel::Syscalls {

namespace {

[[nodiscard]] int64_t lookup_shm_region(Kernel::Process::Process& proc, int32_t fd,
                                        Kernel::IPC::ShmRegion*& out_region,
                                        bool* out_readonly = nullptr) noexcept {
    out_region = nullptr;
    if (out_readonly != nullptr) {
        *out_readonly = false;
    }
    if (fd < 0) {
        return ERR_EBADF;
    }
    Kernel::Core::KernelHandle* const handle = proc.fds().get_handle(static_cast<uint64_t>(fd));
    if (handle == nullptr) {
        return ERR_EBADF;
    }
    auto* const region = Kernel::IPC::ShmRegion::from_handle(handle);
    if (region == nullptr) {
        return ERR_EINVAL;
    }
    if (out_readonly != nullptr) {
        const uint32_t acc = handle->open_flags() & Kernel::Core::kHandleAccessMask;
        *out_readonly = (acc == Kernel::Core::kHandleReadOnly);
    }
    region->retain();
    out_region = region;
    return 0;
}

class ScopedShmRef final {
  public:
    explicit ScopedShmRef(Kernel::IPC::ShmRegion* region) noexcept : m_region(region) {}
    ~ScopedShmRef() noexcept {
        if (m_region != nullptr) {
            m_region->release();
        }
    }

    ScopedShmRef(const ScopedShmRef&) = delete;
    ScopedShmRef& operator=(const ScopedShmRef&) = delete;
    ScopedShmRef(ScopedShmRef&&) = delete;
    ScopedShmRef& operator=(ScopedShmRef&&) = delete;

  private:
    Kernel::IPC::ShmRegion* m_region{nullptr};
};

} // namespace

int64_t sys_milo_shm_create(uint64_t size_bytes, uint32_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    constexpr uint32_t kAllowedFlags =
        Kernel::UAPI::SHM_FLAG_CLOEXEC | Kernel::UAPI::SHM_FLAG_READONLY;
    if ((flags & ~kAllowedFlags) != 0U) {
        return ERR_EINVAL;
    }

    const size_t page_size = HAL::get_platform_info().page_size;
    if (size_bytes == 0ULL || page_size == 0U ||
        size_bytes > (static_cast<uint64_t>(Kernel::UAPI::SHM_MAX_PAGES) * page_size)) {
        return ERR_EINVAL;
    }

    const int fd = proc->fds().allocate(proc->rlim_nofile().rlim_cur);
    if (fd < 0) {
        return fd;
    }

    const uint32_t open_flags = ((flags & Kernel::UAPI::SHM_FLAG_READONLY) != 0U)
                                    ? Kernel::Core::kHandleReadOnly
                                    : Kernel::Core::kHandleReadWrite;

    Kernel::Core::KernelHandle* shm_handle = nullptr;
    const int32_t rc = Kernel::IPC::ShmRegion::create_handle(static_cast<size_t>(size_bytes),
                                                             open_flags, proc->tgid(), &shm_handle);
    if (rc != 0 || shm_handle == nullptr) {
        return (rc != 0) ? rc : ERR_ENOMEM;
    }

    const uint32_t fd_flags =
        ((flags & Kernel::UAPI::SHM_FLAG_CLOEXEC) != 0U) ? Kernel::Process::FD_FLAG_CLOEXEC : 0U;
    if (!proc->fds().install(static_cast<size_t>(fd), shm_handle, fd_flags)) {
        shm_handle->release();
        return ERR_EMFILE;
    }
    return fd;
}

int64_t sys_milo_shm_map(int32_t fd, uintptr_t hint_vaddr, uint64_t prot, uint64_t offset,
                         uint64_t length) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }

    Kernel::IPC::ShmRegion* region = nullptr;
    bool fd_readonly = false;
    const int64_t lrc = lookup_shm_region(*proc, fd, region, &fd_readonly);
    if (lrc < 0) {
        return lrc;
    }
    const ScopedShmRef ref_guard(region);

    // Enforce W^X: shared memory data/ring regions allow READ and optional WRITE only
    if (prot == 0ULL || (prot & ~(PROT_READ | PROT_WRITE)) != 0ULL) {
        return ERR_EINVAL;
    }
    if (fd_readonly && (prot & PROT_WRITE) != 0ULL) {
        return ERR_EACCES;
    }

    const size_t page_size = HAL::get_platform_info().page_size;
    const uint64_t page_mask = static_cast<uint64_t>(page_size - 1U);
    if ((offset & page_mask) != 0ULL) {
        return ERR_EINVAL;
    }

    const uint64_t req_len = (length == 0ULL && offset < region->size_bytes())
                                 ? (region->size_bytes() - offset)
                                 : length;
    if (req_len == 0ULL || req_len > (UINT64_MAX - page_mask)) {
        return ERR_EINVAL;
    }
    const uint64_t aligned_len = (req_len + page_mask) & ~page_mask;
    if (offset > region->size_bytes() || aligned_len > (region->size_bytes() - offset)) {
        return ERR_EINVAL;
    }

    const int64_t mapped =
        sys_mmap(hint_vaddr, aligned_len, prot, MAP_SHARED, static_cast<uint64_t>(fd), offset);
    if (mapped < 0) {
        return mapped;
    }

    // Eagerly resolve shared PTEs so zero-copy server rings incur zero hot-path page faults
    const auto base_va = static_cast<uintptr_t>(mapped);
    const uintptr_t root_pa = proc->address_space().root_paddr();
    const bool require_write = (prot & PROT_WRITE) != 0ULL;

    for (uint64_t off = 0ULL; off < aligned_len; off += page_size) {
        uintptr_t resolved_pa = 0U;
        if (!Kernel::MM::AddressSpace::resolve_file_backed_page(
                root_pa, base_va + static_cast<uintptr_t>(off), require_write, false,
                resolved_pa)) {
            (void)sys_munmap(base_va, aligned_len);
            return ERR_ENOMEM;
        }
    }

    return mapped;
}

int64_t sys_milo_shm_unmap(uintptr_t vaddr, uint64_t length) noexcept {
    return sys_munmap(vaddr, length);
}

int64_t sys_milo_shm_grant(int32_t fd, uint32_t target_pid, uint32_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if ((flags & ~Kernel::UAPI::SHM_FLAG_READONLY) != 0U) {
        return ERR_EINVAL;
    }

    Kernel::IPC::ShmRegion* region = nullptr;
    const int64_t lrc = lookup_shm_region(*proc, fd, region);
    if (lrc < 0) {
        return lrc;
    }
    const ScopedShmRef ref_guard(region);

    if (region->owner_pid() != 0U && region->owner_pid() != proc->tgid()) {
        return ERR_EPERM;
    }

    const bool read_only = (flags & Kernel::UAPI::SHM_FLAG_READONLY) != 0U;
    return region->grant(target_pid, read_only);
}

int64_t sys_milo_shm_attach(uint64_t shm_id, uint32_t flags) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    constexpr uint32_t kAllowedFlags =
        Kernel::UAPI::SHM_FLAG_CLOEXEC | Kernel::UAPI::SHM_FLAG_READONLY;
    if (shm_id == 0ULL || (flags & ~kAllowedFlags) != 0U) {
        return ERR_EINVAL;
    }

    Kernel::IPC::ShmRegion* const region = Kernel::IPC::ShmRegion::find_by_id(shm_id);
    if (region == nullptr) {
        return ERR_ENOENT;
    }
    const ScopedShmRef ref_guard(region);

    bool grant_readonly = false;
    if (!region->is_authorized(proc->tgid(), grant_readonly)) {
        return ERR_EACCES;
    }

    const int fd = proc->fds().allocate(proc->rlim_nofile().rlim_cur);
    if (fd < 0) {
        return fd;
    }

    const bool eff_readonly = grant_readonly || ((flags & Kernel::UAPI::SHM_FLAG_READONLY) != 0U);
    const uint32_t open_flags =
        eff_readonly ? Kernel::Core::kHandleReadOnly : Kernel::Core::kHandleReadWrite;

    Kernel::Core::KernelHandle* shm_handle = nullptr;
    const int32_t rc =
        Kernel::IPC::ShmRegion::create_handle_for_region(region, open_flags, &shm_handle);
    if (rc != 0 || shm_handle == nullptr) {
        return (rc != 0) ? rc : ERR_ENOMEM;
    }

    const uint32_t fd_flags =
        ((flags & Kernel::UAPI::SHM_FLAG_CLOEXEC) != 0U) ? Kernel::Process::FD_FLAG_CLOEXEC : 0U;
    if (!proc->fds().install(static_cast<size_t>(fd), shm_handle, fd_flags)) {
        shm_handle->release();
        return ERR_EMFILE;
    }
    return fd;
}

int64_t sys_milo_shm_stat(int32_t fd, uintptr_t user_info) noexcept {
    auto* const proc = Kernel::Process::Process::current();
    if (proc == nullptr) {
        return ERR_EINVAL;
    }
    if (user_info == 0U) {
        return ERR_EFAULT;
    }

    Kernel::IPC::ShmRegion* region = nullptr;
    bool fd_readonly = false;
    const int64_t lrc = lookup_shm_region(*proc, fd, region, &fd_readonly);
    if (lrc < 0) {
        return lrc;
    }
    const ScopedShmRef ref_guard(region);

    const Kernel::UAPI::shm_region_info info{
        .shm_id = region->id(),
        .size_bytes = region->size_bytes(),
        .owner_pid = region->owner_pid(),
        .flags = fd_readonly ? Kernel::UAPI::SHM_FLAG_READONLY : 0U,
    };
    if (Kernel::MM::copy_to_user(proc->address_space(), user_info, &info, sizeof(info)) < 0) {
        return ERR_EFAULT;
    }
    return 0;
}

} // namespace Kernel::Syscalls
