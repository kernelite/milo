// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "core/KernelHandle.hpp"
#include "process/wait_queue.hpp"
#include "uapi/event.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace Kernel::IPC {

inline constexpr size_t kInotifyMaxWatches = 32U;
inline constexpr size_t kInotifyMaxEvents = 64U;
inline constexpr size_t kInotifyMaxInstances = 32U;
inline constexpr size_t kInotifyMaxNameLen = 256U;

class InotifyInstance final {
  public:
    using ReleaseInodeFn = void (*)(void* inode_ctx) noexcept;

    InotifyInstance() noexcept;
    ~InotifyInstance() noexcept;

    InotifyInstance(const InotifyInstance&) = delete;
    InotifyInstance& operator=(const InotifyInstance&) = delete;
    InotifyInstance(InotifyInstance&&) = delete;
    InotifyInstance& operator=(InotifyInstance&&) = delete;

    void retain() noexcept;
    void release() noexcept;

    [[nodiscard]] int32_t add_watch(const void* inode_key, void* inode_ctx,
                                    ReleaseInodeFn release_fn, uint32_t mask) noexcept;
    [[nodiscard]] int32_t rm_watch(int32_t wd) noexcept;
    void detach_all_watches() noexcept;

    [[nodiscard]] int64_t read_events(void* dst, size_t count, bool nonblock) noexcept;
    [[nodiscard]] int16_t poll(int16_t events) const noexcept;

    static void notify(const void* dir_inode_key, const void* target_inode_key, uint32_t mask,
                       uint32_t cookie = 0U, const char* name = nullptr) noexcept;
    [[nodiscard]] static uint32_t next_cookie() noexcept;
    static void reset_registry() noexcept;

    [[nodiscard]] static int32_t create_handle(uint32_t open_flags,
                                               Kernel::Core::KernelHandle** out_handle) noexcept;
    [[nodiscard]] static InotifyInstance* from_handle(Kernel::Core::KernelHandle* handle) noexcept;

  private:
    struct WatchEntry {
        bool active{false};
        int32_t wd{0};
        const void* inode_key{nullptr};
        void* inode_ctx{nullptr};
        ReleaseInodeFn release_fn{nullptr};
        uint32_t mask{0U};
    };

    struct QueuedEvent {
        int32_t wd{0};
        uint32_t mask{0U};
        uint32_t cookie{0U};
        uint32_t padded_name_len{0U};
        char name[kInotifyMaxNameLen]{};
    };

    void push_event_locked(int32_t wd, uint32_t mask, uint32_t cookie, const char* name) noexcept;
    void handle_notify(const void* dir_inode_key, const void* target_inode_key, uint32_t mask,
                       uint32_t cookie, const char* name) noexcept;

    static void register_instance(InotifyInstance* inst) noexcept;
    static void unregister_instance(const InotifyInstance* inst) noexcept;

    std::atomic<uint32_t> m_refs{1U};
    int32_t m_next_wd{1};
    WatchEntry m_watches[kInotifyMaxWatches]{};

    QueuedEvent m_events[kInotifyMaxEvents]{};
    size_t m_head{0U};
    size_t m_tail{0U};
    size_t m_count{0U};
    bool m_overflow_queued{false};

    Kernel::Process::WaitQueue m_read_wq;
};

} // namespace Kernel::IPC
