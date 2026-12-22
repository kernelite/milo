// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/tmpfs/tmpfs.hpp"

#include "hal/cpu.hpp"
#include "hal/platform.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "time/Duration.hpp"
#include "uapi/fs.hpp"

#include <cstring>

namespace Kernel::FS {

namespace {

class TmpfsNode final {
  public:
    constexpr TmpfsNode() noexcept = default;
    ~TmpfsNode() noexcept { reset(); }

    TmpfsNode(const TmpfsNode&) = delete;
    TmpfsNode& operator=(const TmpfsNode&) = delete;
    TmpfsNode(TmpfsNode&&) = delete;
    TmpfsNode& operator=(TmpfsNode&&) = delete;

    static constexpr size_t kDirectPages = 32U;
    static constexpr size_t kIndirectPages = kTmpfsMaxPagesPerFile - kDirectPages;

    [[nodiscard]] bool is_active() const noexcept { return m_active; }

    void activate() noexcept {
        release_all_pages();
        m_active = true;
    }

    void reset() noexcept {
        release_all_pages();
        m_active = false;
    }

    void reset_for_reinit() noexcept {
        for (size_t idx = 0U; idx < kDirectPages; ++idx) {
            m_direct[idx] = 0U;
        }
        m_indirect = nullptr;
        m_active = false;
    }

    [[nodiscard]] uintptr_t page_at(size_t page_idx) const noexcept {
        if (page_idx < kDirectPages) {
            return m_direct[page_idx];
        }
        if (m_indirect != nullptr && page_idx < kTmpfsMaxPagesPerFile) {
            return m_indirect[page_idx - kDirectPages];
        }
        return 0U;
    }

    [[nodiscard]] uintptr_t ensure_page(size_t page_idx, size_t page_size) noexcept {
        if (page_idx >= kTmpfsMaxPagesPerFile) {
            return 0U;
        }
        uintptr_t* slot = nullptr;
        if (page_idx < kDirectPages) {
            slot = &m_direct[page_idx];
        } else {
            if (m_indirect == nullptr) {
                m_indirect = static_cast<uintptr_t*>(
                    Kernel::MM::kzalloc(kIndirectPages * sizeof(uintptr_t), alignof(uintptr_t)));
                if (m_indirect == nullptr) {
                    return 0U;
                }
            }
            slot = &m_indirect[page_idx - kDirectPages];
        }
        if (*slot == 0U) {
            const uintptr_t frame = Kernel::MM::alloc_frame();
            if (frame == 0U) {
                return 0U;
            }
            auto* const page_kva = reinterpret_cast<void*>(Kernel::MM::phys_to_virt(frame));
            std::memset(page_kva, 0, page_size);
            *slot = frame;
        }
        return *slot;
    }

    void truncate_pages(uint64_t new_size, size_t page_size) noexcept {
        const auto keep_pages = static_cast<size_t>((new_size + page_size - 1U) / page_size);
        for (size_t page_idx = keep_pages; page_idx < kDirectPages; ++page_idx) {
            if (m_direct[page_idx] != 0U) {
                Kernel::MM::page_put(m_direct[page_idx]);
                m_direct[page_idx] = 0U;
            }
        }
        if (m_indirect != nullptr) {
            const size_t start = (keep_pages > kDirectPages) ? (keep_pages - kDirectPages) : 0U;
            for (size_t idx = start; idx < kIndirectPages; ++idx) {
                if (m_indirect[idx] != 0U) {
                    Kernel::MM::page_put(m_indirect[idx]);
                    m_indirect[idx] = 0U;
                }
            }
            if (keep_pages <= kDirectPages) {
                Kernel::MM::kfree(m_indirect);
                m_indirect = nullptr;
            }
        }

        const auto tail_off = static_cast<size_t>(new_size % page_size);
        if (tail_off != 0U) {
            const auto tail_idx = static_cast<size_t>(new_size / page_size);
            const uintptr_t tail_pa = page_at(tail_idx);
            if (tail_pa != 0U) {
                auto* const page_kva =
                    reinterpret_cast<uint8_t*>(Kernel::MM::phys_to_virt(tail_pa));
                std::memset(page_kva + tail_off, 0, page_size - tail_off);
            }
        }
    }

  private:
    void release_all_pages() noexcept {
        for (size_t idx = 0U; idx < kDirectPages; ++idx) {
            if (m_direct[idx] != 0U) {
                Kernel::MM::page_put(m_direct[idx]);
                m_direct[idx] = 0U;
            }
        }
        if (m_indirect != nullptr) {
            for (size_t idx = 0U; idx < kIndirectPages; ++idx) {
                if (m_indirect[idx] != 0U) {
                    Kernel::MM::page_put(m_indirect[idx]);
                    m_indirect[idx] = 0U;
                }
            }
            Kernel::MM::kfree(m_indirect);
            m_indirect = nullptr;
        }
    }

    uintptr_t m_direct[kDirectPages]{};
    uintptr_t* m_indirect{nullptr};
    bool m_active{false};
};

TmpfsNode g_tmpfs_nodes[kTmpfsMaxInodes]{};
Superblock* g_tmpfs_sb = nullptr;
Superblock g_memfd_fallback_sb{};
uint64_t g_next_tmpfs_ino = 2ULL;

[[nodiscard]] uint64_t current_time_ns() noexcept {
    const uint64_t freq = HAL::Platform::timer_frequency_hz();
    const uint64_t ticks = HAL::Platform::timer_counter_ticks();
    if (freq == 0ULL) {
        return Kernel::Time::wall_time_ns(0ULL);
    }
    const uint64_t secs = ticks / freq;
    const uint64_t rem = ticks % freq;
    const uint64_t mono_ns = (secs * 1000000000ULL) + ((rem * 1000000000ULL) / freq);
    return Kernel::Time::wall_time_ns(mono_ns);
}

[[nodiscard]] TmpfsNode* alloc_tmpfs_node() noexcept {
    for (auto& slot : g_tmpfs_nodes) {
        if (!slot.is_active()) {
            slot.activate();
            return &slot;
        }
    }
    return nullptr;
}

extern const InodeOperations kTmpfsInodeOps;
extern const FileOperations kTmpfsFileOps;

int32_t tmpfs_mknod(Inode* dir, Dentry* target, uint32_t mode, uint64_t rdev) noexcept {
    if (dir == nullptr || target == nullptr || dir->get_sb() == nullptr) {
        return kEinval;
    }
    if (dir->get_sb()->is_read_only()) {
        return kErofs;
    }

    const uint32_t node_type = ((mode & kModeTypeMask) != 0U) ? (mode & kModeTypeMask) : kModeSock;
    TmpfsNode* node = nullptr;
    if (node_type == kModeReg) {
        node = alloc_tmpfs_node();
        if (node == nullptr) {
            return kEnomem;
        }
    }

    auto inode = RefPtr<Inode>::adopt(vfs_alloc_inode(dir->get_sb()));
    if (!inode) {
        if (node != nullptr) {
            node->reset();
        }
        return kEnomem;
    }

    const uint64_t now_ns = current_time_ns();
    inode->set_ino(g_next_tmpfs_ino++);
    inode->set_mode(node_type | (mode & 07777U));
    inode->set_rdev(rdev);
    inode->set_nlink(1U);
    inode->set_size(0U);
    inode->set_atime_ns(now_ns);
    inode->set_mtime_ns(now_ns);
    inode->set_ctime_ns(now_ns);
    inode->set_i_ops(&kTmpfsInodeOps);
    inode->set_f_ops(&kTmpfsFileOps);
    inode->set_fs_private(node);

    target->bind_inode(inode.detach());
    dir->set_mtime_ns(now_ns);
    dir->set_ctime_ns(now_ns);
    return kOk;
}

int32_t tmpfs_symlink(Inode* dir, Dentry* target, StringView symname) noexcept {
    if (dir == nullptr || target == nullptr || dir->get_sb() == nullptr || symname.empty()) {
        return kEinval;
    }
    if (dir->get_sb()->is_read_only()) {
        return kErofs;
    }
    if (symname.size() >= 4096U) {
        return kEnametoolong;
    }

    TmpfsNode* const node = alloc_tmpfs_node();
    if (node == nullptr) {
        return kEnomem;
    }
    const uintptr_t frame = node->ensure_page(0U, 4096U);
    if (frame == 0U) {
        node->reset();
        return kEnomem;
    }
    auto* const dst = reinterpret_cast<char*>(Kernel::MM::phys_to_virt(frame));
    std::memcpy(dst, symname.data(), symname.size());
    dst[symname.size()] = '\0';

    auto inode = RefPtr<Inode>::adopt(vfs_alloc_inode(dir->get_sb()));
    if (!inode) {
        node->reset();
        return kEnomem;
    }

    const uint64_t now_ns = current_time_ns();
    inode->set_ino(g_next_tmpfs_ino++);
    inode->set_mode(kModeLnk | 0777U);
    inode->set_nlink(1U);
    inode->set_size(symname.size());
    inode->set_atime_ns(now_ns);
    inode->set_mtime_ns(now_ns);
    inode->set_ctime_ns(now_ns);
    inode->set_i_ops(&kTmpfsInodeOps);
    inode->set_f_ops(&kTmpfsFileOps);
    inode->set_fs_private(node);

    target->bind_inode(inode.detach());
    dir->set_mtime_ns(now_ns);
    dir->set_ctime_ns(now_ns);
    return kOk;
}

int32_t tmpfs_readlink(Inode* inode, char* buf, size_t buf_size, size_t* out_len) noexcept {
    if (inode == nullptr || !inode->is_symlink() || buf == nullptr || out_len == nullptr) {
        return kEinval;
    }
    const auto* const node = static_cast<const TmpfsNode*>(inode->get_fs_private());
    if (node == nullptr) {
        return kEio;
    }
    const uintptr_t frame = node->page_at(0U);
    if (frame == 0U) {
        *out_len = 0U;
        return kOk;
    }
    const size_t target_len = inode->get_size();
    const size_t copy_len = (target_len < buf_size) ? target_len : buf_size;
    std::memcpy(buf, reinterpret_cast<const void*>(Kernel::MM::phys_to_virt(frame)), copy_len);
    *out_len = copy_len;
    return kOk;
}

int32_t tmpfs_link(Dentry* old_dentry, Inode* dir, Dentry* new_dentry) noexcept {
    if (old_dentry == nullptr || dir == nullptr || new_dentry == nullptr ||
        old_dentry->get_inode() == nullptr) {
        return kEinval;
    }
    if (dir->get_sb() != nullptr && dir->get_sb()->is_read_only()) {
        return kErofs;
    }
    Inode* const old_inode = old_dentry->get_inode();
    if (old_inode->is_dir()) {
        return kEperm;
    }

    const uint64_t now_ns = current_time_ns();
    old_inode->set_nlink(old_inode->get_nlink() + 1U);
    old_inode->set_ctime_ns(now_ns);
    old_inode->retain();
    new_dentry->bind_inode(old_inode);

    dir->set_mtime_ns(now_ns);
    dir->set_ctime_ns(now_ns);
    return kOk;
}

int32_t tmpfs_statfs(Superblock* sb, VfsStatfs* out) noexcept {
    if (sb == nullptr || out == nullptr) {
        return kEinval;
    }
    const uint64_t free_pages = Kernel::MM::pfa_free_pages_count();
    size_t used_nodes = 0U;
    for (const auto& slot : g_tmpfs_nodes) {
        if (slot.is_active()) {
            ++used_nodes;
        }
    }
    const size_t free_nodes = (used_nodes < kTmpfsMaxInodes) ? (kTmpfsMaxInodes - used_nodes) : 0U;

    *out = VfsStatfs{};
    out->f_type = Kernel::UAPI::TMPFS_MAGIC;
    out->f_bsize = 4096;
    out->f_blocks = free_pages;
    out->f_bfree = free_pages;
    out->f_bavail = free_pages;
    out->f_files = kTmpfsMaxInodes;
    out->f_ffree = free_nodes;
    out->f_namelen = static_cast<int64_t>(kMaxNameLen);
    out->f_frsize = 4096;
    out->f_flags = static_cast<int64_t>(sb->get_flags());
    return kOk;
}

void tmpfs_destroy_inode(Inode* inode) noexcept {
    if (inode == nullptr) {
        return;
    }
    if (inode->get_fs_private() != nullptr) {
        auto* const node = static_cast<TmpfsNode*>(inode->get_fs_private());
        node->reset();
        inode->set_fs_private(nullptr);
    }
    inode->reset();
}

int64_t tmpfs_read(File* file, void* buf, size_t count, uint64_t* offset) noexcept {
    if (file == nullptr || file->get_inode() == nullptr || offset == nullptr) {
        return kEinval;
    }
    Inode* const inode = file->get_inode();
    if (inode->is_dir()) {
        return kEisdir;
    }
    if (count == 0U) {
        return 0;
    }
    if (buf == nullptr) {
        return kEinval;
    }

    if (*offset >= inode->get_size()) {
        return 0;
    }

    const auto* const node = static_cast<const TmpfsNode*>(inode->get_fs_private());
    if (node == nullptr) {
        return kEio;
    }

    const size_t page_size = HAL::get_platform_info().page_size;
    const uint64_t avail = inode->get_size() - *offset;
    const size_t to_read =
        (static_cast<uint64_t>(count) < avail) ? count : static_cast<size_t>(avail);

    auto* const dst = static_cast<uint8_t*>(buf);
    size_t total_read = 0U;

    while (total_read < to_read) {
        const auto page_idx = static_cast<size_t>(*offset / page_size);
        const auto page_off = static_cast<size_t>(*offset % page_size);
        const size_t page_rem = page_size - page_off;
        const size_t rem = to_read - total_read;
        const size_t chunk = (rem < page_rem) ? rem : page_rem;

        const uintptr_t frame = node->page_at(page_idx);
        if (frame == 0U) {
            std::memset(dst + total_read, 0, chunk);
        } else {
            const auto* const src =
                reinterpret_cast<const uint8_t*>(Kernel::MM::phys_to_virt(frame));
            std::memcpy(dst + total_read, src + page_off, chunk);
        }

        *offset += chunk;
        total_read += chunk;
    }

    inode->set_atime_ns(current_time_ns());
    return static_cast<int64_t>(total_read);
}

int64_t tmpfs_write(File* file, const void* buf, size_t count, uint64_t* offset) noexcept {
    if (file == nullptr || file->get_inode() == nullptr || offset == nullptr) {
        return kEinval;
    }
    Inode* const inode = file->get_inode();
    if (inode->is_dir()) {
        return kEisdir;
    }
    if (count == 0U) {
        return 0;
    }
    if (buf == nullptr) {
        return kEinval;
    }

    auto* const node = static_cast<TmpfsNode*>(inode->get_fs_private());
    if (node == nullptr) {
        return kEio;
    }

    const size_t page_size = HAL::get_platform_info().page_size;
    const auto* const src = static_cast<const uint8_t*>(buf);
    size_t total_written = 0U;

    while (total_written < count) {
        const auto page_idx = static_cast<size_t>(*offset / page_size);
        if (page_idx >= kTmpfsMaxPagesPerFile) {
            if (total_written > 0U) {
                break;
            }
            return kEnospc;
        }

        const uintptr_t frame = node->ensure_page(page_idx, page_size);
        if (frame == 0U) {
            if (total_written > 0U) {
                break;
            }
            return kEnomem;
        }

        const auto page_off = static_cast<size_t>(*offset % page_size);
        const size_t page_rem = page_size - page_off;
        const size_t rem = count - total_written;
        const size_t chunk = (rem < page_rem) ? rem : page_rem;

        auto* const dst = reinterpret_cast<uint8_t*>(Kernel::MM::phys_to_virt(frame));
        std::memcpy(dst + page_off, src + total_written, chunk);

        *offset += chunk;
        total_written += chunk;
    }

    if (*offset > inode->get_size()) {
        inode->set_size(*offset);
    }
    const uint64_t now_ns = current_time_ns();
    inode->set_mtime_ns(now_ns);
    inode->set_ctime_ns(now_ns);
    return static_cast<int64_t>(total_written);
}

int32_t tmpfs_readdir(File* file, DirEntryInfo* out_entry) noexcept {
    if (file == nullptr || file->get_dentry() == nullptr || out_entry == nullptr) {
        return kEinval;
    }
    const uint64_t target_idx = file->get_offset();
    uint64_t idx = 0U;
    for (Dentry* child = file->get_dentry()->get_first_child(); child != nullptr;
         child = child->get_next_sibling()) {
        Inode* const child_inode = child->get_inode();
        if (!child->is_active() || child_inode == nullptr) {
            continue;
        }
        if (idx == target_idx) {
            out_entry->ino = child_inode->get_ino();
            out_entry->type = child_inode->get_mode() & kModeTypeMask;
            const StringView child_name = child->name_view();
            for (size_t name_idx = 0U; name_idx <= kMaxNameLen; ++name_idx) {
                out_entry->name[name_idx] =
                    (name_idx < child_name.size()) ? child_name[name_idx] : '\0';
            }
            file->set_offset(target_idx + 1U);
            return kOk;
        }
        ++idx;
    }
    return kEnoent;
}

int32_t tmpfs_truncate(Inode* inode, uint64_t new_size) noexcept {
    if (inode == nullptr) {
        return kEinval;
    }
    if (inode->is_dir()) {
        return kEisdir;
    }

    auto* const node = static_cast<TmpfsNode*>(inode->get_fs_private());
    if (node == nullptr) {
        return kEio;
    }

    const size_t page_size = HAL::get_platform_info().page_size;
    const uint64_t max_bytes = static_cast<uint64_t>(kTmpfsMaxPagesPerFile) * page_size;
    if (new_size > max_bytes) {
        return kEnospc;
    }

    if (new_size < inode->get_size()) {
        node->truncate_pages(new_size, page_size);
    }

    inode->set_size(new_size);
    const uint64_t now_ns = current_time_ns();
    inode->set_mtime_ns(now_ns);
    inode->set_ctime_ns(now_ns);
    return kOk;
}

int32_t tmpfs_fallocate(Inode* inode, uint32_t mode, uint64_t offset, uint64_t len) noexcept {
    if (inode == nullptr) {
        return kEinval;
    }
    if ((mode & ~Kernel::UAPI::FALLOC_FL_KEEP_SIZE) != 0U) {
        return kEopnotsupp;
    }
    auto* const node = static_cast<TmpfsNode*>(inode->get_fs_private());
    if (node == nullptr) {
        return kEio;
    }

    const size_t page_size = HAL::get_platform_info().page_size;
    const uint64_t max_bytes = static_cast<uint64_t>(kTmpfsMaxPagesPerFile) * page_size;
    if (len == 0U || offset > max_bytes || len > (max_bytes - offset)) {
        return kEnospc;
    }
    const uint64_t end_size = offset + len;
    const size_t first_page = static_cast<size_t>(offset / page_size);
    const size_t last_page = static_cast<size_t>((end_size - 1U) / page_size);
    for (size_t page_idx = first_page; page_idx <= last_page; ++page_idx) {
        if (node->ensure_page(page_idx, page_size) == 0U) {
            return kEnomem;
        }
    }

    if ((mode & Kernel::UAPI::FALLOC_FL_KEEP_SIZE) == 0U && end_size > inode->get_size()) {
        inode->set_size(end_size);
    }
    const uint64_t now_ns = current_time_ns();
    inode->set_mtime_ns(now_ns);
    inode->set_ctime_ns(now_ns);
    return kOk;
}

int32_t tmpfs_create(Inode* dir, Dentry* target, uint32_t mode) noexcept {
    if (dir == nullptr || target == nullptr || dir->get_sb() == nullptr) {
        return kEinval;
    }

    TmpfsNode* const node = alloc_tmpfs_node();
    if (node == nullptr) {
        return kEnomem;
    }

    auto inode = RefPtr<Inode>::adopt(vfs_alloc_inode(dir->get_sb()));
    if (!inode) {
        node->reset();
        return kEnomem;
    }

    const uint64_t now_ns = current_time_ns();
    inode->set_ino(g_next_tmpfs_ino++);
    inode->set_mode(kModeReg | (mode & 07777U));
    inode->set_nlink(1U);
    inode->set_size(0U);
    inode->set_atime_ns(now_ns);
    inode->set_mtime_ns(now_ns);
    inode->set_ctime_ns(now_ns);
    inode->set_i_ops(&kTmpfsInodeOps);
    inode->set_f_ops(&kTmpfsFileOps);
    inode->set_fs_private(node);

    target->bind_inode(inode.detach());
    dir->set_mtime_ns(now_ns);
    dir->set_ctime_ns(now_ns);
    return kOk;
}

int32_t tmpfs_mkdir(Inode* dir, Dentry* target, uint32_t mode) noexcept {
    if (dir == nullptr || target == nullptr || dir->get_sb() == nullptr) {
        return kEinval;
    }

    auto inode = RefPtr<Inode>::adopt(vfs_alloc_inode(dir->get_sb()));
    if (!inode) {
        return kEnomem;
    }

    const uint64_t now_ns = current_time_ns();
    inode->set_ino(g_next_tmpfs_ino++);
    inode->set_mode(kModeDir | (mode & 07777U));
    inode->set_nlink(2U);
    inode->set_size(0U);
    inode->set_atime_ns(now_ns);
    inode->set_mtime_ns(now_ns);
    inode->set_ctime_ns(now_ns);
    inode->set_i_ops(&kTmpfsInodeOps);
    inode->set_f_ops(&kTmpfsFileOps);

    target->bind_inode(inode.detach());
    dir->set_nlink(dir->get_nlink() + 1U);
    dir->set_mtime_ns(now_ns);
    dir->set_ctime_ns(now_ns);
    return kOk;
}

int32_t tmpfs_unlink(Inode* dir, Dentry* target) noexcept {
    if (dir == nullptr || target == nullptr || target->get_inode() == nullptr) {
        return kEinval;
    }

    Inode* const target_inode = target->get_inode();
    const uint64_t now_ns = current_time_ns();
    if (target_inode->get_nlink() > 0U) {
        target_inode->set_nlink(target_inode->get_nlink() - 1U);
    }
    target_inode->set_ctime_ns(now_ns);
    dir->set_mtime_ns(now_ns);
    dir->set_ctime_ns(now_ns);
    return kOk;
}

int32_t tmpfs_rmdir(Inode* dir, Dentry* target) noexcept {
    if (dir == nullptr || target == nullptr || target->get_inode() == nullptr) {
        return kEinval;
    }

    Inode* const target_inode = target->get_inode();
    const uint64_t now_ns = current_time_ns();
    if (dir->get_nlink() > 0U) {
        dir->set_nlink(dir->get_nlink() - 1U);
    }
    target_inode->set_nlink(0U);
    target_inode->set_ctime_ns(now_ns);
    dir->set_mtime_ns(now_ns);
    dir->set_ctime_ns(now_ns);
    return kOk;
}

int32_t tmpfs_rename(Inode* old_dir, Dentry* old_dentry, Inode* new_dir,
                     Dentry* new_dentry) noexcept {
    if (old_dir == nullptr || old_dentry == nullptr || new_dir == nullptr) {
        return kEinval;
    }

    const uint64_t now_ns = current_time_ns();

    if (new_dentry != nullptr) {
        if (Inode* const dst_inode = new_dentry->get_inode(); dst_inode != nullptr) {
            if (dst_inode->is_dir() && new_dir->get_nlink() > 0U) {
                new_dir->set_nlink(new_dir->get_nlink() - 1U);
            }
            if (dst_inode->get_nlink() > 0U) {
                dst_inode->set_nlink(dst_inode->get_nlink() - 1U);
            }
            dst_inode->set_ctime_ns(now_ns);
        }
    }

    if (Inode* const src_inode = old_dentry->get_inode(); src_inode != nullptr) {
        if (src_inode->is_dir() && old_dir != new_dir) {
            if (old_dir->get_nlink() > 0U) {
                old_dir->set_nlink(old_dir->get_nlink() - 1U);
            }
            new_dir->set_nlink(new_dir->get_nlink() + 1U);
        }
        src_inode->set_ctime_ns(now_ns);
    }

    old_dir->set_mtime_ns(now_ns);
    old_dir->set_ctime_ns(now_ns);
    new_dir->set_mtime_ns(now_ns);
    new_dir->set_ctime_ns(now_ns);
    return kOk;
}

int32_t tmpfs_get_page(Inode* inode, uint64_t page_offset, size_t page_size,
                       uintptr_t& out_paddr) noexcept {
    out_paddr = 0U;
    if (inode == nullptr || page_size == 0U || inode->is_dir()) {
        return kEinval;
    }
    auto* const node = static_cast<TmpfsNode*>(inode->get_fs_private());
    if (node == nullptr) {
        return kEio;
    }
    const auto page_idx = static_cast<size_t>(page_offset / page_size);
    if (page_idx >= kTmpfsMaxPagesPerFile) {
        return kEnospc;
    }
    const uintptr_t frame = node->ensure_page(page_idx, page_size);
    if (frame == 0U) {
        return kEnomem;
    }
    Kernel::MM::page_get(frame);
    out_paddr = frame;
    return kOk;
}

const SuperblockOperations kTmpfsSbOps{
    .sync_fs = nullptr,
    .alloc_inode = nullptr,
    .destroy_inode = tmpfs_destroy_inode,
    .statfs = tmpfs_statfs,
};

const InodeOperations kTmpfsInodeOps{
    .lookup = nullptr,
    .create = tmpfs_create,
    .mkdir = tmpfs_mkdir,
    .unlink = tmpfs_unlink,
    .rmdir = tmpfs_rmdir,
    .rename = tmpfs_rename,
    .truncate = tmpfs_truncate,
    .readlink = tmpfs_readlink,
    .mknod = tmpfs_mknod,
    .symlink = tmpfs_symlink,
    .link = tmpfs_link,
    .fallocate = tmpfs_fallocate,
    .get_page = tmpfs_get_page,
};

const FileOperations kTmpfsFileOps{
    .read = tmpfs_read,
    .write = tmpfs_write,
    .open = nullptr,
    .release = nullptr,
    .lseek = nullptr,
    .ioctl = nullptr,
    .fsync = nullptr,
    .readdir = tmpfs_readdir,
    .poll = nullptr,
};

} // namespace

void tmpfs_reset() noexcept {
    for (auto& slot : g_tmpfs_nodes) {
        slot.reset_for_reinit();
    }
    g_tmpfs_sb = nullptr;
    g_next_tmpfs_ino = 2ULL;
}

int32_t tmpfs_create_sb(Superblock** out_sb) noexcept {
    if (out_sb == nullptr) {
        return kEinval;
    }
    *out_sb = nullptr;

    Superblock* superblock = vfs_alloc_superblock();
    if (superblock == nullptr) {
        return kEnomem;
    }
    superblock->set_fs_type("tmpfs");
    superblock->set_block_size(4096U);
    superblock->set_flags(0U);
    superblock->set_ops(&kTmpfsSbOps);

    auto root_inode = RefPtr<Inode>::adopt(vfs_alloc_inode(superblock));
    if (!root_inode) {
        vfs_free_superblock(superblock);
        return kEnomem;
    }

    const uint64_t now_ns = current_time_ns();
    root_inode->set_ino(1ULL);
    root_inode->set_mode(kModeDir | 01777U);
    root_inode->set_nlink(2U);
    root_inode->set_atime_ns(now_ns);
    root_inode->set_mtime_ns(now_ns);
    root_inode->set_ctime_ns(now_ns);
    root_inode->set_i_ops(&kTmpfsInodeOps);
    root_inode->set_f_ops(&kTmpfsFileOps);

    auto root_dentry = RefPtr<Dentry>::adopt(vfs_alloc_dentry(superblock, nullptr, "tmp"));
    if (!root_dentry) {
        vfs_free_superblock(superblock);
        return kEnomem;
    }
    root_dentry->bind_inode(root_inode.detach());
    superblock->set_root(root_dentry.detach());

    *out_sb = superblock;
    return kOk;
}

int32_t tmpfs_init_and_mount() noexcept {
    if (g_tmpfs_sb != nullptr) {
        return kEbusy;
    }

    Superblock* superblock = nullptr;
    const int32_t create_res = tmpfs_create_sb(&superblock);
    if (create_res != kOk) {
        return create_res;
    }

    const int32_t mount_res = vfs_mount("/tmp", superblock);
    if (mount_res != kOk) {
        if (Dentry* const root = superblock->get_root(); root != nullptr) {
            root->release();
        }
        vfs_free_superblock(superblock);
        return mount_res;
    }

    g_tmpfs_sb = superblock;
    return kOk;
}

int32_t tmpfs_create_anon_file(uint32_t open_flags, File** out_file) noexcept {
    if (out_file == nullptr) {
        return kEinval;
    }
    *out_file = nullptr;

    TmpfsNode* const node = alloc_tmpfs_node();
    if (node == nullptr) {
        return kEnomem;
    }

    Superblock* sb = g_tmpfs_sb;
    if (sb == nullptr) {
        g_memfd_fallback_sb.set_fs_type("tmpfs");
        g_memfd_fallback_sb.set_block_size(4096U);
        g_memfd_fallback_sb.set_flags(0U);
        g_memfd_fallback_sb.set_ops(&kTmpfsSbOps);
        g_memfd_fallback_sb.set_active(true);
        sb = &g_memfd_fallback_sb;
    }

    auto inode = RefPtr<Inode>::adopt(vfs_alloc_inode(sb));
    if (!inode) {
        node->reset();
        return kEnomem;
    }

    const uint64_t now_ns = current_time_ns();
    inode->set_ino(g_next_tmpfs_ino++);
    inode->set_mode(kModeReg | 0600U);
    inode->set_nlink(0U);
    inode->set_size(0U);
    inode->set_atime_ns(now_ns);
    inode->set_mtime_ns(now_ns);
    inode->set_ctime_ns(now_ns);
    inode->set_i_ops(&kTmpfsInodeOps);
    inode->set_f_ops(&kTmpfsFileOps);
    inode->set_fs_private(node);

    File* const file = vfs_alloc_file();
    if (file == nullptr) {
        return kEnomem;
    }
    file->set_inode(inode.detach());
    file->set_flags(open_flags);
    file->set_f_ops(&kTmpfsFileOps);
    *out_file = file;
    return kOk;
}

} // namespace Kernel::FS