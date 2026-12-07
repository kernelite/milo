// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "uapi/errno.hpp"
#include "uapi/shm.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Kernel::IPC {

// Freestanding, lock-free single-producer / single-consumer (SPSC) ring view over a mapped
// shared-memory region. Uses acquire/release atomic ordering on producer head & consumer tail
// so cross-address-space producers and consumers synchronize without per-packet syscalls.
class ShmRingView final {
  public:
    constexpr ShmRingView() noexcept = default;
    ~ShmRingView() noexcept = default;

    ShmRingView(const ShmRingView&) = default;
    ShmRingView& operator=(const ShmRingView&) = default;
    ShmRingView(ShmRingView&&) = default;
    ShmRingView& operator=(ShmRingView&&) = default;

    [[nodiscard]] static constexpr bool is_power_of_two(uint32_t value) noexcept {
        return value != 0U && (value & (value - 1U)) == 0U;
    }

    [[nodiscard]] static constexpr uint32_t floor_power_of_two(size_t bytes) noexcept {
        if (bytes < Kernel::UAPI::SHM_RING_MIN_CAPACITY) {
            return 0U;
        }
        uint32_t cap = Kernel::UAPI::SHM_RING_MIN_CAPACITY;
        while ((static_cast<size_t>(cap) << 1U) <= bytes && cap <= (UINT32_MAX >> 1U)) {
            cap <<= 1U;
        }
        return cap;
    }

    // Initializes a fresh ring header inside [base, base + region_bytes).
    [[nodiscard]] static bool init(void* base, size_t region_bytes,
                                   ShmRingView& out_view) noexcept {
        out_view = ShmRingView{};
        if (base == nullptr || (reinterpret_cast<uintptr_t>(base) & 63U) != 0U ||
            region_bytes <= sizeof(Kernel::UAPI::shm_ring_header)) {
            return false;
        }
        const size_t avail_data = region_bytes - sizeof(Kernel::UAPI::shm_ring_header);
        const uint32_t cap = floor_power_of_two(avail_data);
        if (cap < Kernel::UAPI::SHM_RING_MIN_CAPACITY) {
            return false;
        }

        auto* const hdr = static_cast<Kernel::UAPI::shm_ring_header*>(base);
        *hdr = Kernel::UAPI::shm_ring_header{};
        hdr->version = Kernel::UAPI::SHM_RING_VERSION;
        hdr->capacity = cap;
        hdr->mask = cap - 1U;
        __atomic_store_n(&hdr->head, 0U, __ATOMIC_RELAXED);
        __atomic_store_n(&hdr->tail, 0U, __ATOMIC_RELAXED);
        // Publish magic with release semantics so attaching peers observe initialized metadata.
        __atomic_store_n(&hdr->magic, Kernel::UAPI::SHM_RING_MAGIC, __ATOMIC_RELEASE);

        out_view.m_hdr = hdr;
        out_view.m_data = reinterpret_cast<uint8_t*>(base) + sizeof(Kernel::UAPI::shm_ring_header);
        out_view.m_capacity = cap;
        out_view.m_mask = cap - 1U;
        return true;
    }

    // Attaches to an existing ring header, strictly validating metadata against region_bytes.
    [[nodiscard]] static bool attach(void* base, size_t region_bytes,
                                     ShmRingView& out_view) noexcept {
        out_view = ShmRingView{};
        if (base == nullptr || (reinterpret_cast<uintptr_t>(base) & 63U) != 0U ||
            region_bytes <= sizeof(Kernel::UAPI::shm_ring_header)) {
            return false;
        }

        auto* const hdr = static_cast<Kernel::UAPI::shm_ring_header*>(base);
        const uint32_t magic = __atomic_load_n(&hdr->magic, __ATOMIC_ACQUIRE);
        if (magic != Kernel::UAPI::SHM_RING_MAGIC ||
            hdr->version != Kernel::UAPI::SHM_RING_VERSION) {
            return false;
        }
        const uint32_t cap = hdr->capacity;
        if (cap < Kernel::UAPI::SHM_RING_MIN_CAPACITY || !is_power_of_two(cap) ||
            hdr->mask != (cap - 1U) ||
            static_cast<size_t>(cap) > (region_bytes - sizeof(Kernel::UAPI::shm_ring_header))) {
            return false;
        }

        out_view.m_hdr = hdr;
        out_view.m_data = reinterpret_cast<uint8_t*>(base) + sizeof(Kernel::UAPI::shm_ring_header);
        out_view.m_capacity = cap;
        out_view.m_mask = cap - 1U;
        return true;
    }

    [[nodiscard]] bool valid() const noexcept { return m_hdr != nullptr && m_data != nullptr; }
    [[nodiscard]] uint32_t capacity() const noexcept { return m_capacity; }

    [[nodiscard]] int64_t readable_bytes() const noexcept {
        if (!valid()) {
            return Kernel::UAPI::ERR_EINVAL;
        }
        const uint32_t head = __atomic_load_n(&m_hdr->head, __ATOMIC_ACQUIRE);
        const uint32_t tail = __atomic_load_n(&m_hdr->tail, __ATOMIC_RELAXED);
        const uint32_t used = head - tail;
        if (used > m_capacity) {
            return Kernel::UAPI::ERR_EIO;
        }
        return static_cast<int64_t>(used);
    }

    [[nodiscard]] int64_t writable_bytes() const noexcept {
        if (!valid()) {
            return Kernel::UAPI::ERR_EINVAL;
        }
        const uint32_t head = __atomic_load_n(&m_hdr->head, __ATOMIC_RELAXED);
        const uint32_t tail = __atomic_load_n(&m_hdr->tail, __ATOMIC_ACQUIRE);
        const uint32_t used = head - tail;
        if (used > m_capacity) {
            return Kernel::UAPI::ERR_EIO;
        }
        return static_cast<int64_t>(m_capacity - used);
    }

    // Atomically pushes a framed record (header + payload) without partial writes.
    [[nodiscard]] int64_t push_record(uint32_t type, const void* payload,
                                      uint32_t payload_len) noexcept {
        if (!valid() || (payload_len > 0U && payload == nullptr)) {
            return Kernel::UAPI::ERR_EINVAL;
        }
        constexpr uint32_t kHdrLen =
            static_cast<uint32_t>(sizeof(Kernel::UAPI::shm_ring_record_header));
        if (payload_len > (m_capacity - kHdrLen)) {
            return Kernel::UAPI::ERR_EMSGSIZE;
        }
        const uint32_t total_len = kHdrLen + payload_len;

        const uint32_t head = __atomic_load_n(&m_hdr->head, __ATOMIC_RELAXED);
        const uint32_t tail = __atomic_load_n(&m_hdr->tail, __ATOMIC_ACQUIRE);
        const uint32_t used = head - tail;
        if (used > m_capacity) {
            return Kernel::UAPI::ERR_EIO;
        }
        if ((m_capacity - used) < total_len) {
            return Kernel::UAPI::ERR_EAGAIN;
        }

        const Kernel::UAPI::shm_ring_record_header rec_hdr{.type = type, .length = payload_len};
        write_wrapped(head, &rec_hdr, kHdrLen);
        if (payload_len > 0U) {
            write_wrapped(head + kHdrLen, payload, payload_len);
        }

        __atomic_store_n(&m_hdr->head, head + total_len, __ATOMIC_RELEASE);
        return static_cast<int64_t>(payload_len);
    }

    // Atomically pops the next framed record. Returns ERR_EAGAIN if empty, ERR_EMSGSIZE if
    // out_cap < record length (without consuming the record), or payload length on success.
    [[nodiscard]] int64_t pop_record(uint32_t& out_type, void* out_payload, uint32_t out_cap,
                                     uint32_t& out_len) noexcept {
        out_type = 0U;
        out_len = 0U;
        if (!valid() || (out_cap > 0U && out_payload == nullptr)) {
            return Kernel::UAPI::ERR_EINVAL;
        }
        constexpr uint32_t kHdrLen =
            static_cast<uint32_t>(sizeof(Kernel::UAPI::shm_ring_record_header));

        const uint32_t head = __atomic_load_n(&m_hdr->head, __ATOMIC_ACQUIRE);
        const uint32_t tail = __atomic_load_n(&m_hdr->tail, __ATOMIC_RELAXED);
        const uint32_t used = head - tail;
        if (used > m_capacity) {
            return Kernel::UAPI::ERR_EIO;
        }
        if (used < kHdrLen) {
            return Kernel::UAPI::ERR_EAGAIN;
        }

        Kernel::UAPI::shm_ring_record_header rec_hdr{};
        read_wrapped(tail, &rec_hdr, kHdrLen);
        if (rec_hdr.length > (m_capacity - kHdrLen) || (kHdrLen + rec_hdr.length) > used) {
            return Kernel::UAPI::ERR_EIO;
        }
        if (rec_hdr.length > out_cap) {
            out_type = rec_hdr.type;
            out_len = rec_hdr.length;
            return Kernel::UAPI::ERR_EMSGSIZE;
        }

        if (rec_hdr.length > 0U) {
            read_wrapped(tail + kHdrLen, out_payload, rec_hdr.length);
        }
        __atomic_store_n(&m_hdr->tail, tail + kHdrLen + rec_hdr.length, __ATOMIC_RELEASE);

        out_type = rec_hdr.type;
        out_len = rec_hdr.length;
        return static_cast<int64_t>(rec_hdr.length);
    }

  private:
    void write_wrapped(uint32_t ring_pos, const void* src, uint32_t len) noexcept {
        const uint32_t idx = ring_pos & m_mask;
        const uint32_t first = ((m_capacity - idx) < len) ? (m_capacity - idx) : len;
        const auto* const src_bytes = static_cast<const uint8_t*>(src);
        std::memcpy(m_data + idx, src_bytes, first);
        if (first < len) {
            std::memcpy(m_data, src_bytes + first, len - first);
        }
    }

    void read_wrapped(uint32_t ring_pos, void* dst, uint32_t len) const noexcept {
        const uint32_t idx = ring_pos & m_mask;
        const uint32_t first = ((m_capacity - idx) < len) ? (m_capacity - idx) : len;
        auto* const dst_bytes = static_cast<uint8_t*>(dst);
        std::memcpy(dst_bytes, m_data + idx, first);
        if (first < len) {
            std::memcpy(dst_bytes + first, m_data, len - first);
        }
    }

    Kernel::UAPI::shm_ring_header* m_hdr{nullptr};
    uint8_t* m_data{nullptr};
    uint32_t m_capacity{0U};
    uint32_t m_mask{0U};
};

} // namespace Kernel::IPC
