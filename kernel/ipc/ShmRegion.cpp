// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "ipc/ShmRegion.hpp"

#include "fs/Vfs.hpp"
#include "hal/platform.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "sync/IrqGuard.hpp"
#include "uapi/errno.hpp"

#include <cstring>
#include <new>

namespace Kernel::IPC {

namespace {

ShmRegion* g_shm_list_head = nullptr;
ShmRegion* g_shm_list_tail = nullptr;
size_t g_shm_count = 0U;
uint64_t g_next_shm_id = 1ULL;

Kernel::FS::Superblock g_shm_sb{};
bool g_shm_sb_initialized = false;

int32_t shm_inode_get_page(Kernel::FS::Inode* inode, uint64_t page_offset, size_t page_size,
                           uintptr_t& out_paddr) noexcept {
    out_paddr = 0U;
    if (inode == nullptr || inode->get_fs_private() == nullptr) {
        return Kernel::FS::kEinval;
    }
    const auto* const region = static_cast<const ShmRegion*>(inode->get_fs_private());
    return region->get_page(page_offset, page_size, out_paddr);
}

void shm_destroy_inode(Kernel::FS::Inode* inode) noexcept {
    if (inode == nullptr) {
        return;
    }
    auto* const region = static_cast<ShmRegion*>(inode->get_fs_private());
    inode->reset();
    if (region != nullptr) {
        region->release();
    }
}

int64_t shm_file_lseek(Kernel::FS::File* /*file*/, int64_t /*offset*/,
                       Kernel::FS::SeekWhence /*whence*/) noexcept {
    return Kernel::FS::kEspipe;
}

const Kernel::FS::SuperblockOperations kShmSbOps{
    .destroy_inode = shm_destroy_inode,
};

const Kernel::FS::InodeOperations kShmInodeOps{
    .lookup = nullptr,
    .create = nullptr,
    .mkdir = nullptr,
    .unlink = nullptr,
    .rmdir = nullptr,
    .rename = nullptr,
    .truncate = nullptr,
    .readlink = nullptr,
    .mknod = nullptr,
    .get_page = shm_inode_get_page,
};

const Kernel::FS::FileOperations kShmFileOps{
    .read = nullptr,
    .write = nullptr,
    .open = nullptr,
    .release = nullptr,
    .lseek = shm_file_lseek,
    .ioctl = nullptr,
    .fsync = nullptr,
    .readdir = nullptr,
    .poll = nullptr,
};

Kernel::FS::Superblock* ensure_shm_superblock() noexcept {
    const Sync::IrqGuard irq_guard;
    if (!g_shm_sb_initialized || !g_shm_sb.is_active()) {
        g_shm_sb.reset();
        g_shm_sb.set_fs_type("shm");
        g_shm_sb.set_block_size(static_cast<uint32_t>(HAL::get_platform_info().page_size));
        g_shm_sb.set_flags(0U);
        g_shm_sb.set_ops(&kShmSbOps);
        g_shm_sb.set_active(true);
        g_shm_sb_initialized = true;
    }
    return &g_shm_sb;
}

[[nodiscard]] uint64_t alloc_shm_id() noexcept {
    const Sync::IrqGuard irq_guard;
    uint64_t id = g_next_shm_id++;
    if (id == 0ULL) {
        id = g_next_shm_id++;
    }
    return id;
}

} // namespace

ShmRegion::ShmRegion(uint64_t id, uint32_t owner_pid, size_t num_pages, size_t page_size,
                     uintptr_t* pages) noexcept
    : m_id(id), m_owner_pid(owner_pid), m_num_pages(num_pages), m_page_size(page_size),
      m_size_bytes(num_pages * page_size), m_pages(pages) {
    register_active();
}

ShmRegion::~ShmRegion() noexcept {
    unregister_active();
    if (m_pages != nullptr) {
        for (size_t idx = 0U; idx < m_num_pages; ++idx) {
            if (m_pages[idx] != 0U) {
                Kernel::MM::page_put(m_pages[idx]);
                m_pages[idx] = 0U;
            }
        }
        delete[] m_pages;
        m_pages = nullptr;
    }
}

void ShmRegion::register_active() noexcept {
    const Sync::IrqGuard irq_guard;
    if (m_registered) {
        return;
    }
    m_reg_prev = g_shm_list_tail;
    m_reg_next = nullptr;
    if (g_shm_list_tail != nullptr) {
        g_shm_list_tail->m_reg_next = this;
    } else {
        g_shm_list_head = this;
    }
    g_shm_list_tail = this;
    m_registered = true;
    ++g_shm_count;
}

void ShmRegion::unregister_active() noexcept {
    const Sync::IrqGuard irq_guard;
    if (!m_registered) {
        return;
    }
    if (m_reg_prev != nullptr) {
        m_reg_prev->m_reg_next = m_reg_next;
    } else if (g_shm_list_head == this) {
        g_shm_list_head = m_reg_next;
    }
    if (m_reg_next != nullptr) {
        m_reg_next->m_reg_prev = m_reg_prev;
    } else if (g_shm_list_tail == this) {
        g_shm_list_tail = m_reg_prev;
    }
    m_reg_prev = nullptr;
    m_reg_next = nullptr;
    m_registered = false;
    if (g_shm_count > 0U) {
        --g_shm_count;
    }
}

ShmRegion* ShmRegion::create(size_t size_bytes, uint32_t owner_pid) noexcept {
    const size_t page_size = HAL::get_platform_info().page_size;
    if (size_bytes == 0U || page_size == 0U) {
        return nullptr;
    }
    if (size_bytes > (SIZE_MAX - (page_size - 1U))) {
        return nullptr;
    }
    const size_t num_pages = (size_bytes + (page_size - 1U)) / page_size;
    if (num_pages == 0U || num_pages > Kernel::UAPI::SHM_MAX_PAGES) {
        return nullptr;
    }

    auto* const pages = new (std::nothrow) uintptr_t[num_pages]{};
    if (pages == nullptr) {
        return nullptr;
    }

    for (size_t idx = 0U; idx < num_pages; ++idx) {
        const uintptr_t pa = Kernel::MM::alloc_frame();
        if (pa == 0U) {
            for (size_t clean = 0U; clean < idx; ++clean) {
                Kernel::MM::page_put(pages[clean]);
            }
            delete[] pages;
            return nullptr;
        }
        std::memset(reinterpret_cast<void*>(Kernel::MM::phys_to_virt(pa)), 0, page_size);
        pages[idx] = pa;
    }

    const uint64_t id = alloc_shm_id();
    auto* const region = new (std::nothrow) ShmRegion(id, owner_pid, num_pages, page_size, pages);
    if (region == nullptr) {
        for (size_t idx = 0U; idx < num_pages; ++idx) {
            Kernel::MM::page_put(pages[idx]);
        }
        delete[] pages;
        return nullptr;
    }
    return region;
}

int32_t ShmRegion::create_file_for_region(ShmRegion* region, uint32_t open_flags,
                                          Kernel::FS::File** out_file) noexcept {
    if (region == nullptr || out_file == nullptr) {
        return Kernel::FS::kEinval;
    }
    *out_file = nullptr;

    Kernel::FS::Superblock* const sb = ensure_shm_superblock();
    auto* const inode = Kernel::FS::vfs_alloc_inode(sb);
    if (inode == nullptr) {
        return Kernel::FS::kEnomem;
    }

    region->retain();
    inode->set_ino(region->id());
    inode->set_mode(Kernel::FS::kModeReg | 0600U);
    inode->set_size(region->size_bytes());
    inode->set_i_ops(&kShmInodeOps);
    inode->set_f_ops(&kShmFileOps);
    inode->set_fs_private(region);

    auto* const file = Kernel::FS::vfs_alloc_file();
    if (file == nullptr) {
        inode->release(); // Calls shm_destroy_inode -> region->release()
        return Kernel::FS::kEnfile;
    }

    const uint32_t acc = open_flags & Kernel::FS::kOpenAccessMask;
    const uint32_t eff_acc =
        (acc == Kernel::FS::kOpenReadOnly) ? Kernel::FS::kOpenReadOnly : Kernel::FS::kOpenReadWrite;

    file->set_inode(inode);
    file->set_flags(eff_acc);
    file->set_f_ops(&kShmFileOps);
    file->set_private_data(region);
    *out_file = file;
    return Kernel::FS::kOk;
}

int32_t ShmRegion::create_file(size_t size_bytes, uint32_t open_flags, uint32_t owner_pid,
                               Kernel::FS::File** out_file) noexcept {
    if (out_file == nullptr) {
        return Kernel::FS::kEinval;
    }
    *out_file = nullptr;

    auto* const region = create(size_bytes, owner_pid);
    if (region == nullptr) {
        return Kernel::FS::kEnomem;
    }

    const int32_t rc = create_file_for_region(region, open_flags, out_file);
    region->release(); // File's Inode now owns the active reference
    return rc;
}

ShmRegion* ShmRegion::from_file(Kernel::FS::File* file) noexcept {
    if (file == nullptr || file->get_f_ops() != &kShmFileOps) {
        return nullptr;
    }
    return static_cast<ShmRegion*>(file->get_private_data());
}

ShmRegion* ShmRegion::find_by_id(uint64_t shm_id) noexcept {
    if (shm_id == 0ULL) {
        return nullptr;
    }
    const Sync::IrqGuard irq_guard;
    for (ShmRegion* reg = g_shm_list_head; reg != nullptr; reg = reg->m_reg_next) {
        if (reg->m_id == shm_id && reg->m_refs.load(std::memory_order_acquire) > 0U) {
            reg->retain();
            return reg;
        }
    }
    return nullptr;
}

void ShmRegion::retain() noexcept {
    m_refs.fetch_add(1U, std::memory_order_relaxed);
}

void ShmRegion::release() noexcept {
    if (m_refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
        delete this;
    }
}

uintptr_t ShmRegion::page_paddr(size_t page_index) const noexcept {
    if (m_pages == nullptr || page_index >= m_num_pages) {
        return 0U;
    }
    return m_pages[page_index];
}

void* ShmRegion::kernel_page_vaddr(size_t page_index) const noexcept {
    const uintptr_t pa = page_paddr(page_index);
    if (pa == 0U) {
        return nullptr;
    }
    return reinterpret_cast<void*>(Kernel::MM::phys_to_virt(pa));
}

int32_t ShmRegion::get_page(uint64_t page_offset, size_t page_size,
                            uintptr_t& out_paddr) const noexcept {
    out_paddr = 0U;
    if (page_size == 0U || page_size != m_page_size || (page_offset % page_size) != 0ULL) {
        return Kernel::FS::kEinval;
    }
    const auto page_idx = static_cast<size_t>(page_offset / page_size);
    const uintptr_t pa = page_paddr(page_idx);
    if (pa == 0U) {
        return Kernel::FS::kEinval;
    }
    Kernel::MM::page_get(pa);
    out_paddr = pa;
    return Kernel::FS::kOk;
}

int64_t ShmRegion::grant(uint32_t peer_pid, bool read_only) noexcept {
    if (peer_pid == 0U) {
        return Kernel::UAPI::ERR_EINVAL;
    }
    const Sync::IrqGuard irq_guard;
    for (auto& entry : m_grants) {
        if (entry.active && entry.peer_pid == peer_pid) {
            entry.read_only = read_only;
            return static_cast<int64_t>(m_id);
        }
    }
    for (auto& entry : m_grants) {
        if (!entry.active) {
            entry = PeerGrant{.active = true, .peer_pid = peer_pid, .read_only = read_only};
            return static_cast<int64_t>(m_id);
        }
    }
    return Kernel::UAPI::ERR_ENOSPC;
}

int64_t ShmRegion::revoke(uint32_t peer_pid) noexcept {
    if (peer_pid == 0U) {
        return Kernel::UAPI::ERR_EINVAL;
    }
    const Sync::IrqGuard irq_guard;
    revoke_locked(peer_pid);
    return 0;
}

void ShmRegion::revoke_locked(uint32_t peer_pid) noexcept {
    for (auto& entry : m_grants) {
        if (entry.active && entry.peer_pid == peer_pid) {
            entry = PeerGrant{};
        }
    }
}

bool ShmRegion::is_authorized(uint32_t caller_pid, bool& out_read_only) const noexcept {
    out_read_only = false;
    if (m_owner_pid == 0U || (caller_pid != 0U && caller_pid == m_owner_pid)) {
        return true;
    }
    if (caller_pid == 0U) {
        return false;
    }
    const Sync::IrqGuard irq_guard;
    for (const auto& entry : m_grants) {
        if (entry.active && entry.peer_pid == caller_pid) {
            out_read_only = entry.read_only;
            return true;
        }
    }
    return false;
}

void ShmRegion::on_process_exit(uint32_t tgid) noexcept {
    if (tgid == 0U) {
        return;
    }
    const Sync::IrqGuard irq_guard;
    for (ShmRegion* reg = g_shm_list_head; reg != nullptr; reg = reg->m_reg_next) {
        reg->revoke_locked(tgid);
    }
}

size_t ShmRegion::active_region_count() noexcept {
    const Sync::IrqGuard irq_guard;
    return g_shm_count;
}

void ShmRegion::reset_registry() noexcept {
    const Sync::IrqGuard irq_guard;
    for (ShmRegion* reg = g_shm_list_head; reg != nullptr;) {
        ShmRegion* const next = reg->m_reg_next;
        reg->m_reg_prev = nullptr;
        reg->m_reg_next = nullptr;
        reg->m_registered = false;
        reg = next;
    }
    g_shm_list_head = nullptr;
    g_shm_list_tail = nullptr;
    g_shm_count = 0U;
    g_shm_sb_initialized = false;
}

} // namespace Kernel::IPC
