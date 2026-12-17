// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "hal/mmu.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::MM {
class AddressSpace;
class MemoryObject;
} // namespace Kernel::MM

namespace Kernel::Core {

enum class HandleKind : uint8_t {
    Generic = 0U,
    VfsFile = 1U,
    Endpoint = 2U,
    ShmRegion = 3U,
    DeviceGrant = 4U,
    PipeEnd = 5U,
    EventFd = 6U,
    TimerFd = 7U,
    Epoll = 8U,
    ServerProxy = 9U,
    SignalFd = 10U,
    Inotify = 11U,
};

inline constexpr uint32_t kHandleReadOnly = 0x0000U;
inline constexpr uint32_t kHandleWriteOnly = 0x0001U;
inline constexpr uint32_t kHandleReadWrite = 0x0002U;
inline constexpr uint32_t kHandleAccessMask = 0x0003U;
inline constexpr uint32_t kHandleAppend = 0x0400U;
inline constexpr uint32_t kHandleNonBlock = 0x0800U;

class KernelHandle {
  public:
    constexpr KernelHandle() noexcept = default;
    virtual ~KernelHandle() noexcept = default;

    KernelHandle(const KernelHandle&) = delete;
    KernelHandle& operator=(const KernelHandle&) = delete;
    KernelHandle(KernelHandle&&) = delete;
    KernelHandle& operator=(KernelHandle&&) = delete;

    virtual void retain() noexcept = 0;
    virtual void release() noexcept = 0;

    [[nodiscard]] virtual HandleKind handle_kind() const noexcept = 0;
    [[nodiscard]] virtual bool is_active() const noexcept { return true; }
    [[nodiscard]] virtual uint32_t open_flags() const noexcept { return kHandleReadWrite; }
    virtual void set_status_flags(uint32_t /*status_flags*/) noexcept {}
    [[nodiscard]] virtual bool is_tty() const noexcept { return false; }

    [[nodiscard]] virtual int64_t read(void* /*buf*/, size_t /*count*/) noexcept { return -22; }
    [[nodiscard]] virtual int64_t write(const void* /*buf*/, size_t /*count*/) noexcept {
        return -22;
    }
    [[nodiscard]] virtual int64_t pread(void* /*buf*/, size_t /*count*/,
                                        uint64_t /*offset*/) noexcept {
        return -29;
    }
    [[nodiscard]] virtual int64_t pwrite(const void* /*buf*/, size_t /*count*/,
                                         uint64_t /*offset*/) noexcept {
        return -29;
    }
    [[nodiscard]] virtual int64_t seek_raw(int64_t /*offset*/, int32_t /*whence*/) noexcept {
        return -29;
    }
    [[nodiscard]] virtual int32_t ioctl(uint64_t /*request*/, uint64_t /*arg*/) noexcept {
        return -25;
    }
    [[nodiscard]] virtual int16_t poll(int16_t /*events*/) noexcept { return 0; }
    [[nodiscard]] virtual uint64_t event_epoch() noexcept { return 0ULL; }
    [[nodiscard]] virtual const void* poll_key() const noexcept { return this; }
    [[nodiscard]] virtual int32_t fsync(int32_t /*datasync*/) noexcept { return -22; }
    [[nodiscard]] virtual int32_t mmap(Kernel::MM::AddressSpace& /*as*/, uintptr_t /*vaddr*/,
                                       size_t /*length*/, HAL::PageFlags /*page_flags*/,
                                       uint64_t /*file_offset*/) noexcept {
        return -19;
    }
    [[nodiscard]] virtual Kernel::MM::MemoryObject* backing_memory_object() noexcept {
        return nullptr;
    }
    [[nodiscard]] virtual bool is_read_only_backing() const noexcept { return false; }
    [[nodiscard]] virtual bool requires_direct_mmap() const noexcept { return false; }
};

} // namespace Kernel::Core
