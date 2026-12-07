// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "core/KernelHandle.hpp"
#include "mm/MemoryObject.hpp"
#include "uapi/shm.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace Kernel::IPC {

class ShmRegion final : public Kernel::MM::MemoryObject {
  public:
    ShmRegion(uint64_t id, uint32_t owner_pid, size_t num_pages, size_t page_size,
              uintptr_t* pages) noexcept;
    ~ShmRegion() noexcept override;

    ShmRegion(const ShmRegion&) = delete;
    ShmRegion& operator=(const ShmRegion&) = delete;
    ShmRegion(ShmRegion&&) = delete;
    ShmRegion& operator=(ShmRegion&&) = delete;

    [[nodiscard]] static ShmRegion* create(size_t size_bytes, uint32_t owner_pid = 0U) noexcept;
    [[nodiscard]] static int32_t create_handle(size_t size_bytes, uint32_t open_flags,
                                               uint32_t owner_pid,
                                               Kernel::Core::KernelHandle** out_handle) noexcept;
    [[nodiscard]] static int32_t
    create_handle_for_region(ShmRegion* region, uint32_t open_flags,
                             Kernel::Core::KernelHandle** out_handle) noexcept;
    [[nodiscard]] static ShmRegion* from_handle(Kernel::Core::KernelHandle* handle) noexcept;
    [[nodiscard]] static ShmRegion* find_by_id(uint64_t shm_id) noexcept;

    void retain() noexcept override;
    void release() noexcept override;
    [[nodiscard]] int32_t resolve_page(uint64_t page_offset, size_t page_size,
                                       uintptr_t& out_paddr) noexcept override {
        return get_page(page_offset, page_size, out_paddr);
    }

    [[nodiscard]] uint64_t id() const noexcept { return m_id; }
    [[nodiscard]] uint32_t owner_pid() const noexcept { return m_owner_pid; }
    [[nodiscard]] size_t num_pages() const noexcept { return m_num_pages; }
    [[nodiscard]] size_t size_bytes() const noexcept { return m_size_bytes; }

    [[nodiscard]] uintptr_t page_paddr(size_t page_index) const noexcept;
    [[nodiscard]] void* kernel_page_vaddr(size_t page_index) const noexcept;
    [[nodiscard]] int32_t get_page(uint64_t page_offset, size_t page_size,
                                   uintptr_t& out_paddr) const noexcept;

    [[nodiscard]] int64_t grant(uint32_t peer_pid, bool read_only) noexcept;
    [[nodiscard]] int64_t revoke(uint32_t peer_pid) noexcept;
    [[nodiscard]] bool is_authorized(uint32_t caller_pid, bool& out_read_only) const noexcept;

    static void on_process_exit(uint32_t tgid) noexcept;
    [[nodiscard]] static size_t active_region_count() noexcept;
    static void reset_registry() noexcept;

  private:
    struct PeerGrant {
        bool active{false};
        uint32_t peer_pid{0U};
        bool read_only{false};
    };

    void register_active() noexcept;
    void unregister_active() noexcept;
    void revoke_locked(uint32_t peer_pid) noexcept;

    std::atomic<uint32_t> m_refs{1U};
    uint64_t m_id{0ULL};
    uint32_t m_owner_pid{0U};
    size_t m_num_pages{0U};
    size_t m_page_size{4096U};
    size_t m_size_bytes{0U};
    uintptr_t* m_pages{nullptr};
    bool m_registered{false};

    PeerGrant m_grants[Kernel::UAPI::SHM_MAX_GRANTS]{};

    ShmRegion* m_reg_prev{nullptr};
    ShmRegion* m_reg_next{nullptr};
};

} // namespace Kernel::IPC
