// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "ipc/Inotify.hpp"

#include "process/Process.hpp"
#include "process/Signal.hpp"
#include "sync/SpinLock.hpp"
#include "uapi/errno.hpp"

#include <cstring>
#include <new>

namespace Kernel::IPC {

namespace {

constinit Sync::IrqSpinLock g_inotify_lock{};

constexpr uint32_t kPollIn = 0x0001U;
constexpr uint32_t kPollRdNorm = 0x0040U;

InotifyInstance* g_inotify_instances[kInotifyMaxInstances]{};
uint32_t g_next_cookie = 1U;

bool has_signal_interrupt() noexcept {
    const auto* const cur = Kernel::Process::Process::current();
    return cur != nullptr && Kernel::Process::has_unblocked_pending_signal(*cur);
}

uint32_t compute_padded_name_len(const char* name, size_t& out_raw_len) noexcept {
    if (name == nullptr || name[0] == '\0') {
        out_raw_len = 0U;
        return 0U;
    }
    size_t len = 0U;
    while (len + 1U < kInotifyMaxNameLen && name[len] != '\0') {
        ++len;
    }
    out_raw_len = len;
    const size_t with_nul = len + 1U;
    constexpr size_t kAlign = sizeof(linux_inotify_event);
    return static_cast<uint32_t>((with_nul + kAlign - 1U) & ~(kAlign - 1U));
}

class InotifyHandle final : public Kernel::Core::KernelHandle {
  public:
    InotifyHandle(InotifyInstance* inst, uint32_t open_flags) noexcept
        : m_inst(inst), m_open_flags(open_flags & Kernel::Core::kHandleNonBlock) {
        if (m_inst != nullptr) {
            m_inst->retain();
        }
    }

    ~InotifyHandle() noexcept override {
        if (m_inst != nullptr) {
            m_inst->detach_all_watches();
            m_inst->release();
            m_inst = nullptr;
        }
    }

    InotifyHandle(const InotifyHandle&) = delete;
    InotifyHandle& operator=(const InotifyHandle&) = delete;
    InotifyHandle(InotifyHandle&&) = delete;
    InotifyHandle& operator=(InotifyHandle&&) = delete;

    [[nodiscard]] InotifyInstance* instance() const noexcept { return m_inst; }

    void retain() noexcept override { m_refs.fetch_add(1U, std::memory_order_relaxed); }
    void release() noexcept override {
        if (m_refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
            delete this;
        }
    }

    [[nodiscard]] Kernel::Core::HandleKind handle_kind() const noexcept override {
        return Kernel::Core::HandleKind::Inotify;
    }

    [[nodiscard]] int64_t read(void* buf, size_t count) noexcept override {
        if (m_inst == nullptr) {
            return Kernel::UAPI::ERR_EBADF;
        }
        return m_inst->read_events(buf, count,
                                   (m_open_flags & Kernel::Core::kHandleNonBlock) != 0U);
    }

    [[nodiscard]] int64_t write(const void* /*buf*/, size_t /*count*/) noexcept override {
        return Kernel::UAPI::ERR_EINVAL;
    }

    [[nodiscard]] int16_t poll(int16_t events) noexcept override {
        if (m_inst == nullptr) {
            return 0;
        }
        return m_inst->poll(events);
    }

    [[nodiscard]] uint32_t open_flags() const noexcept override {
        return Kernel::Core::kHandleReadOnly | m_open_flags;
    }

    void set_status_flags(uint32_t status_flags) noexcept override {
        m_open_flags = status_flags & Kernel::Core::kHandleNonBlock;
    }

  private:
    std::atomic<uint32_t> m_refs{1U};
    InotifyInstance* m_inst{nullptr};
    uint32_t m_open_flags{0U};
};

} // namespace

InotifyInstance::InotifyInstance() noexcept {
    register_instance(this);
}

InotifyInstance::~InotifyInstance() noexcept {
    unregister_instance(this);
    detach_all_watches();
}

void InotifyInstance::retain() noexcept {
    m_refs.fetch_add(1U, std::memory_order_relaxed);
}

void InotifyInstance::release() noexcept {
    if (m_refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
        delete this;
    }
}

void InotifyInstance::reset_registry() noexcept {
    const Sync::IrqSpinLockGuard irq_guard(g_inotify_lock);
    for (auto& slot : g_inotify_instances) {
        slot = nullptr;
    }
    g_next_cookie = 1U;
}

uint32_t InotifyInstance::next_cookie() noexcept {
    const Sync::IrqSpinLockGuard irq_guard(g_inotify_lock);
    return g_next_cookie++;
}

void InotifyInstance::register_instance(InotifyInstance* inst) noexcept {
    if (inst == nullptr) {
        return;
    }
    const Sync::IrqSpinLockGuard irq_guard(g_inotify_lock);
    for (auto& slot : g_inotify_instances) {
        if (slot == inst) {
            return;
        }
    }
    for (auto& slot : g_inotify_instances) {
        if (slot == nullptr) {
            slot = inst;
            return;
        }
    }
}

void InotifyInstance::unregister_instance(const InotifyInstance* inst) noexcept {
    const Sync::IrqSpinLockGuard irq_guard(g_inotify_lock);
    for (auto& slot : g_inotify_instances) {
        if (slot == inst) {
            slot = nullptr;
        }
    }
}

void InotifyInstance::detach_all_watches() noexcept {
    void* to_release[kInotifyMaxWatches]{};
    ReleaseInodeFn release_fns[kInotifyMaxWatches]{};
    size_t release_count = 0U;

    {
        const Sync::IrqSpinLockGuard irq_guard(g_inotify_lock);
        for (auto& w : m_watches) {
            if (w.active) {
                to_release[release_count] = w.inode_ctx;
                release_fns[release_count] = w.release_fn;
                ++release_count;
                w = WatchEntry{};
            }
        }
    }

    for (size_t i = 0U; i < release_count; ++i) {
        if (release_fns[i] != nullptr && to_release[i] != nullptr) {
            release_fns[i](to_release[i]);
        }
    }
}

void InotifyInstance::push_event_locked(int32_t wd, uint32_t mask, uint32_t cookie,
                                        const char* name) noexcept {
    if (m_count >= kInotifyMaxEvents - 1U) {
        if (!m_overflow_queued && m_count < kInotifyMaxEvents) {
            QueuedEvent& ovf = m_events[m_tail];
            ovf = QueuedEvent{};
            ovf.wd = -1;
            ovf.mask = Kernel::UAPI::IN_Q_OVERFLOW;
            ovf.cookie = 0U;
            ovf.padded_name_len = 0U;
            m_tail = (m_tail + 1U) % kInotifyMaxEvents;
            ++m_count;
            m_overflow_queued = true;
            m_read_wq.wake_all();
        }
        return;
    }

    size_t raw_len = 0U;
    const uint32_t padded_len = compute_padded_name_len(name, raw_len);

    QueuedEvent& ev = m_events[m_tail];
    ev = QueuedEvent{};
    ev.wd = wd;
    ev.mask = mask;
    ev.cookie = cookie;
    ev.padded_name_len = padded_len;
    if (name != nullptr && raw_len > 0U) {
        std::memcpy(ev.name, name, raw_len);
    }

    m_tail = (m_tail + 1U) % kInotifyMaxEvents;
    ++m_count;
    m_read_wq.wake_all();
}

int32_t InotifyInstance::add_watch(const void* inode_key, void* inode_ctx,
                                   ReleaseInodeFn release_fn, uint32_t mask) noexcept {
    if (inode_key == nullptr || (mask & Kernel::UAPI::IN_ALL_EVENTS) == 0U) {
        if (release_fn != nullptr && inode_ctx != nullptr) {
            release_fn(inode_ctx);
        }
        return static_cast<int32_t>(Kernel::UAPI::ERR_EINVAL);
    }

    void* duplicate_ctx = nullptr;
    ReleaseInodeFn duplicate_fn = nullptr;
    int32_t result_wd = static_cast<int32_t>(Kernel::UAPI::ERR_ENOSPC);

    {
        const Sync::IrqSpinLockGuard irq_guard(g_inotify_lock);
        for (auto& w : m_watches) {
            if (w.active && w.inode_key == inode_key) {
                if ((mask & Kernel::UAPI::IN_MASK_ADD) != 0U) {
                    w.mask |= mask;
                } else {
                    w.mask = mask;
                }
                duplicate_ctx = inode_ctx;
                duplicate_fn = release_fn;
                result_wd = w.wd;
                break;
            }
        }
        if (result_wd < 0) {
            for (auto& w : m_watches) {
                if (!w.active) {
                    w.active = true;
                    w.wd = m_next_wd++;
                    w.inode_key = inode_key;
                    w.inode_ctx = inode_ctx;
                    w.release_fn = release_fn;
                    w.mask = mask;
                    result_wd = w.wd;
                    break;
                }
            }
            if (result_wd < 0) {
                duplicate_ctx = inode_ctx;
                duplicate_fn = release_fn;
            }
        }
    }

    if (duplicate_fn != nullptr && duplicate_ctx != nullptr) {
        duplicate_fn(duplicate_ctx);
    }
    return result_wd;
}

int32_t InotifyInstance::rm_watch(int32_t wd) noexcept {
    if (wd <= 0) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_EINVAL);
    }

    void* ctx_to_release = nullptr;
    ReleaseInodeFn release_fn = nullptr;
    bool found = false;

    {
        const Sync::IrqSpinLockGuard irq_guard(g_inotify_lock);
        for (auto& w : m_watches) {
            if (w.active && w.wd == wd) {
                ctx_to_release = w.inode_ctx;
                release_fn = w.release_fn;
                w = WatchEntry{};
                push_event_locked(wd, Kernel::UAPI::IN_IGNORED, 0U, nullptr);
                found = true;
                break;
            }
        }
    }

    if (found && release_fn != nullptr && ctx_to_release != nullptr) {
        release_fn(ctx_to_release);
    }
    return found ? 0 : static_cast<int32_t>(Kernel::UAPI::ERR_EINVAL);
}

int64_t InotifyInstance::read_events(void* dst, size_t count, bool nonblock) noexcept {
    if (count > 0U && dst == nullptr) {
        return Kernel::UAPI::ERR_EFAULT;
    }

    for (;;) {
        {
            const Sync::IrqSpinLockGuard irq_guard(g_inotify_lock);
            if (m_count > 0U) {
                const QueuedEvent& first = m_events[m_head];
                const size_t first_size = sizeof(linux_inotify_event) + first.padded_name_len;
                if (count < first_size) {
                    return Kernel::UAPI::ERR_EINVAL;
                }

                auto* const out = static_cast<uint8_t*>(dst);
                size_t offset = 0U;

                while (m_count > 0U) {
                    const QueuedEvent& ev = m_events[m_head];
                    const size_t ev_size = sizeof(linux_inotify_event) + ev.padded_name_len;
                    if (offset + ev_size > count) {
                        break;
                    }

                    linux_inotify_event hdr{};
                    hdr.wd = ev.wd;
                    hdr.mask = ev.mask;
                    hdr.cookie = ev.cookie;
                    hdr.len = ev.padded_name_len;
                    std::memcpy(out + offset, &hdr, sizeof(hdr));
                    if (ev.padded_name_len > 0U) {
                        std::memset(out + offset + sizeof(hdr), 0, ev.padded_name_len);
                        std::memcpy(out + offset + sizeof(hdr), ev.name,
                                    (ev.padded_name_len < kInotifyMaxNameLen) ? ev.padded_name_len
                                                                              : kInotifyMaxNameLen);
                    }

                    if (ev.mask == Kernel::UAPI::IN_Q_OVERFLOW) {
                        m_overflow_queued = false;
                    }
                    offset += ev_size;
                    m_head = (m_head + 1U) % kInotifyMaxEvents;
                    --m_count;
                }
                return static_cast<int64_t>(offset);
            }
            if (nonblock) {
                return Kernel::UAPI::ERR_EAGAIN;
            }
            if (has_signal_interrupt()) {
                return Kernel::UAPI::ERR_EINTR;
            }
        }
        m_read_wq.sleep();
    }
}

int16_t InotifyInstance::poll(int16_t events) const noexcept {
    const Sync::IrqSpinLockGuard irq_guard(g_inotify_lock);
    const uint32_t req = static_cast<uint16_t>(events);
    uint32_t revents = 0U;
    if (m_count > 0U) {
        revents |= req & (kPollIn | kPollRdNorm);
    }
    return static_cast<int16_t>(revents);
}

void InotifyInstance::handle_notify(const void* dir_inode_key, const void* target_inode_key,
                                    uint32_t mask, uint32_t cookie, const char* name) noexcept {
    const uint32_t base_mask = mask & Kernel::UAPI::IN_ALL_EVENTS;
    if (base_mask == 0U) {
        return;
    }

    struct PendingRelease {
        void* ctx{nullptr};
        ReleaseInodeFn fn{nullptr};
    } releases[2]{};
    size_t rel_cnt = 0U;

    {
        const Sync::IrqSpinLockGuard irq_guard(g_inotify_lock);
        for (auto& w : m_watches) {
            if (!w.active || (w.mask & base_mask) == 0U) {
                continue;
            }
            if (dir_inode_key != nullptr && w.inode_key == dir_inode_key) {
                push_event_locked(w.wd, mask, cookie, name);
                if ((w.mask & Kernel::UAPI::IN_ONESHOT) != 0U) {
                    releases[rel_cnt++] = PendingRelease{w.inode_ctx, w.release_fn};
                    const int32_t removed_wd = w.wd;
                    w = WatchEntry{};
                    push_event_locked(removed_wd, Kernel::UAPI::IN_IGNORED, 0U, nullptr);
                }
            } else if (target_inode_key != nullptr && w.inode_key == target_inode_key) {
                push_event_locked(w.wd, mask & ~Kernel::UAPI::IN_ISDIR, cookie, nullptr);
                if ((w.mask & Kernel::UAPI::IN_ONESHOT) != 0U) {
                    releases[rel_cnt++] = PendingRelease{w.inode_ctx, w.release_fn};
                    const int32_t removed_wd = w.wd;
                    w = WatchEntry{};
                    push_event_locked(removed_wd, Kernel::UAPI::IN_IGNORED, 0U, nullptr);
                }
            }
        }
    }

    for (size_t i = 0U; i < rel_cnt; ++i) {
        if (releases[i].fn != nullptr && releases[i].ctx != nullptr) {
            releases[i].fn(releases[i].ctx);
        }
    }
}

void InotifyInstance::notify(const void* dir_inode_key, const void* target_inode_key, uint32_t mask,
                             uint32_t cookie, const char* name) noexcept {
    InotifyInstance* snapshot[kInotifyMaxInstances]{};
    size_t count = 0U;
    {
        const Sync::IrqSpinLockGuard irq_guard(g_inotify_lock);
        for (auto* const inst : g_inotify_instances) {
            if (inst != nullptr) {
                inst->retain();
                snapshot[count++] = inst;
            }
        }
    }
    for (size_t i = 0U; i < count; ++i) {
        snapshot[i]->handle_notify(dir_inode_key, target_inode_key, mask, cookie, name);
        snapshot[i]->release();
    }
}

int32_t InotifyInstance::create_handle(uint32_t open_flags,
                                       Kernel::Core::KernelHandle** out_handle) noexcept {
    if (out_handle == nullptr) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_EINVAL);
    }
    *out_handle = nullptr;

    auto* const inst = new (std::nothrow) InotifyInstance{};
    if (inst == nullptr) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_ENOMEM);
    }
    auto* const handle = new (std::nothrow) InotifyHandle(inst, open_flags);
    inst->release();
    if (handle == nullptr) {
        return static_cast<int32_t>(Kernel::UAPI::ERR_ENOMEM);
    }
    *out_handle = handle;
    return 0;
}

InotifyInstance* InotifyInstance::from_handle(Kernel::Core::KernelHandle* handle) noexcept {
    if (handle == nullptr || handle->handle_kind() != Kernel::Core::HandleKind::Inotify) {
        return nullptr;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
    return static_cast<InotifyHandle*>(handle)->instance();
}

} // namespace Kernel::IPC
