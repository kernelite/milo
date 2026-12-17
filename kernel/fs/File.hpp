// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "core/KernelHandle.hpp"
#include "fs/VfsTypes.hpp"

namespace HAL {
enum class PageFlags : uint8_t;
} // namespace HAL

namespace Kernel::MM {
class AddressSpace;
} // namespace Kernel::MM

namespace Kernel::FS {

struct FileOperations {
    int64_t (*read)(File* file, void* buf, size_t count, uint64_t* offset){nullptr};
    int64_t (*write)(File* file, const void* buf, size_t count, uint64_t* offset){nullptr};
    int32_t (*open)(Inode* inode, File* file){nullptr};
    int32_t (*release)(Inode* inode, File* file){nullptr};
    int64_t (*lseek)(File* file, int64_t offset, SeekWhence whence){nullptr};
    int32_t (*ioctl)(File* file, uint64_t request, uint64_t arg){nullptr};
    int32_t (*fsync)(File* file, int32_t datasync){nullptr};
    int32_t (*readdir)(File* file, DirEntryInfo* out_entry){nullptr};
    int16_t (*poll)(File* file, int16_t events){nullptr};
    int32_t (*mmap)(File* file, Kernel::MM::AddressSpace& as, uintptr_t vaddr, size_t length,
                    HAL::PageFlags page_flags, uint64_t file_offset){nullptr};
    uint64_t (*event_epoch)(File* file){nullptr};
};

class File final : public Kernel::Core::KernelHandle {
  public:
    constexpr File() noexcept = default;
    ~File() noexcept override = default;

    File(const File&) = delete;
    File& operator=(const File&) = delete;
    File(File&&) = delete;
    File& operator=(File&&) = delete;

    void reset() noexcept {
        m_inode = nullptr;
        m_dentry = nullptr;
        m_offset = 0U;
        m_flags = 0U;
        m_refcount = 0U;
        m_f_ops = nullptr;
        m_private_data = nullptr;
        m_active = false;
    }

    void activate() noexcept {
        reset();
        m_refcount = 1U;
        m_active = true;
    }

    void retain() noexcept override;
    void release() noexcept override;

    [[nodiscard]] static File* from_handle(Kernel::Core::KernelHandle* handle) noexcept {
        return (handle != nullptr && handle->handle_kind() == Kernel::Core::HandleKind::VfsFile)
                   // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
                   ? static_cast<File*>(handle)
                   : nullptr;
    }

    [[nodiscard]] Kernel::Core::HandleKind handle_kind() const noexcept override {
        return Kernel::Core::HandleKind::VfsFile;
    }

    [[nodiscard]] constexpr Inode* get_inode() const noexcept { return m_inode; }
    constexpr void set_inode(Inode* new_inode) noexcept { m_inode = new_inode; }

    [[nodiscard]] constexpr Dentry* get_dentry() const noexcept { return m_dentry; }
    constexpr void set_dentry(Dentry* new_dentry) noexcept { m_dentry = new_dentry; }

    [[nodiscard]] constexpr uint64_t get_offset() const noexcept { return m_offset; }
    constexpr void set_offset(uint64_t new_offset) noexcept { m_offset = new_offset; }

    [[nodiscard]] constexpr uint32_t get_flags() const noexcept { return m_flags; }
    constexpr void set_flags(uint32_t new_flags) noexcept { m_flags = new_flags; }
    [[nodiscard]] uint32_t open_flags() const noexcept override { return m_flags; }
    void set_status_flags(uint32_t status_flags) noexcept override {
        constexpr uint32_t kMutableStatusMask = kOpenNonBlock | kOpenAppend;
        m_flags = (m_flags & ~kMutableStatusMask) | (status_flags & kMutableStatusMask);
    }
    [[nodiscard]] bool is_tty() const noexcept override;

    [[nodiscard]] constexpr const FileOperations* get_f_ops() const noexcept { return m_f_ops; }
    constexpr void set_f_ops(const FileOperations* new_ops) noexcept { m_f_ops = new_ops; }

    [[nodiscard]] constexpr void* get_private_data() const noexcept { return m_private_data; }
    constexpr void set_private_data(void* new_data) noexcept { m_private_data = new_data; }
    [[nodiscard]] const void* poll_key() const noexcept override {
        return (m_private_data != nullptr) ? m_private_data : static_cast<const void*>(this);
    }

    [[nodiscard]] constexpr uint32_t get_refcount() const noexcept { return m_refcount; }
    constexpr void set_refcount(uint32_t new_refcount) noexcept { m_refcount = new_refcount; }

    [[nodiscard]] bool is_active() const noexcept override { return m_active; }
    constexpr void set_active(bool active) noexcept { m_active = active; }

    [[nodiscard]] int64_t read(void* buf, size_t count) noexcept override;
    [[nodiscard]] int64_t write(const void* buf, size_t count) noexcept override;
    [[nodiscard]] int64_t pread(void* buf, size_t count, uint64_t offset) noexcept override;
    [[nodiscard]] int64_t pwrite(const void* buf, size_t count, uint64_t offset) noexcept override;
    [[nodiscard]] int64_t seek(int64_t delta, SeekWhence whence) noexcept;
    [[nodiscard]] int64_t seek_raw(int64_t offset, int32_t whence) noexcept override;
    [[nodiscard]] int32_t ioctl(uint64_t request, uint64_t arg) noexcept override;
    [[nodiscard]] int16_t poll(int16_t events) noexcept override;
    [[nodiscard]] uint64_t event_epoch() noexcept override;
    [[nodiscard]] int32_t readdir(DirEntryInfo* out_entry) noexcept;
    [[nodiscard]] int32_t fsync(int32_t datasync = 0) noexcept override;
    [[nodiscard]] int32_t mmap(Kernel::MM::AddressSpace& as, uintptr_t vaddr, size_t length,
                               HAL::PageFlags page_flags, uint64_t file_offset) noexcept override;
    [[nodiscard]] Kernel::MM::MemoryObject* backing_memory_object() noexcept override;
    [[nodiscard]] bool is_read_only_backing() const noexcept override;
    [[nodiscard]] bool requires_direct_mmap() const noexcept override;

  private:
    Inode* m_inode{nullptr};
    Dentry* m_dentry{nullptr};
    uint64_t m_offset{0U};
    uint32_t m_flags{0U};
    uint32_t m_refcount{0U};
    const FileOperations* m_f_ops{nullptr};
    void* m_private_data{nullptr};
    bool m_active{false};
};

} // namespace Kernel::FS