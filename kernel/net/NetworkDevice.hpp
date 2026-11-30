// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace Kernel::Net {

inline constexpr size_t ETH_ALEN = 6U;
inline constexpr size_t ETH_HEADER_LEN = 14U;
inline constexpr size_t ETH_DEFAULT_MTU = 1500U;
inline constexpr size_t ETH_MAX_FRAME_LEN = 1514U; // 14-byte Ethernet header + 1500-byte payload

struct MacAddress {
    uint8_t bytes[ETH_ALEN]{};

    [[nodiscard]] constexpr bool is_zero() const noexcept {
        return std::ranges::all_of(bytes, [](uint8_t byte_val) noexcept { return byte_val == 0U; });
    }

    [[nodiscard]] constexpr bool is_multicast() const noexcept { return (bytes[0] & 0x01U) != 0U; }

    [[nodiscard]] constexpr bool operator==(const MacAddress& other) const noexcept {
        for (size_t idx = 0U; idx < ETH_ALEN; ++idx) {
            if (bytes[idx] != other.bytes[idx]) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] constexpr bool operator!=(const MacAddress& other) const noexcept {
        return !(*this == other);
    }
};

struct NetStats {
    uint64_t rx_packets{0ULL};
    uint64_t rx_bytes{0ULL};
    uint64_t rx_dropped{0ULL};
    uint64_t tx_packets{0ULL};
    uint64_t tx_bytes{0ULL};
    uint64_t tx_dropped{0ULL};
    uint64_t irq_count{0ULL};
};

class NetworkDevice {
  public:
    constexpr NetworkDevice() noexcept = default;
    virtual ~NetworkDevice() noexcept = default;

    NetworkDevice(const NetworkDevice&) = delete;
    NetworkDevice& operator=(const NetworkDevice&) = delete;
    NetworkDevice(NetworkDevice&&) = delete;
    NetworkDevice& operator=(NetworkDevice&&) = delete;

    [[nodiscard]] virtual MacAddress mac_address() const noexcept = 0;
    [[nodiscard]] virtual bool link_up() const noexcept = 0;
    [[nodiscard]] virtual size_t mtu() const noexcept { return ETH_DEFAULT_MTU; }

    // Transmits an Ethernet frame (`dst_mac` + `src_mac` + `ethertype` + payload).
    // Returns 0 on success, or negative errno (-EINVAL, -EIO, -EBUSY, -ENODEV) on failure.
    [[nodiscard]] virtual int send_frame(const void* frame, size_t len) noexcept = 0;

    // Copies the next received Ethernet frame into `dst_buf` (up to `max_len` bytes).
    // Returns frame byte length (>= 0), 0 when no frame is queued, or negative errno on error.
    [[nodiscard]] virtual int receive_frame(void* dst_buf, size_t max_len) noexcept = 0;

    // Polls RX and TX virtqueues for completed descriptors and returns drained event count.
    virtual size_t poll() noexcept = 0;

    [[nodiscard]] virtual NetStats stats() const noexcept = 0;
};

} // namespace Kernel::Net