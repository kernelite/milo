// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include "net/NetworkDevice.hpp"

#include <cstddef>
#include <cstdint>

namespace Kernel::Net {

inline constexpr uint16_t ETH_P_IP = 0x0800U;
inline constexpr uint16_t ETH_P_ARP = 0x0806U;

inline constexpr uint16_t ARP_HRD_ETHER = 1U;
inline constexpr uint16_t ARP_OP_REQUEST = 1U;
inline constexpr uint16_t ARP_OP_REPLY = 2U;

inline constexpr uint8_t IP_PROTO_ICMP = 1U;
inline constexpr uint8_t IP_PROTO_TCP = 6U;
inline constexpr uint8_t IP_PROTO_UDP = 17U;

inline constexpr uint8_t ICMP_ECHO_REPLY = 0U;
inline constexpr uint8_t ICMP_ECHO_REQUEST = 8U;

inline constexpr uint8_t TCP_FIN = 0x01U;
inline constexpr uint8_t TCP_SYN = 0x02U;
inline constexpr uint8_t TCP_RST = 0x04U;
inline constexpr uint8_t TCP_PSH = 0x08U;
inline constexpr uint8_t TCP_ACK = 0x10U;

inline constexpr size_t kIpv4HeaderMinLen = 20U;
inline constexpr size_t kArpPacketLen = 28U;
inline constexpr size_t kIcmpHeaderLen = 8U;
inline constexpr size_t kUdpHeaderLen = 8U;
inline constexpr size_t kTcpHeaderMinLen = 20U;
inline constexpr size_t kTcpDefaultMss = 1460U;

// Default QEMU user-net configuration (10.0.2.15/24, gateway 10.0.2.2, DNS 10.0.2.3)
inline constexpr uint32_t kDefaultNicIp = 0x0A00020FU;
inline constexpr uint32_t kDefaultNicMask = 0xFFFFFF00U;
inline constexpr uint32_t kDefaultGatewayIp = 0x0A000202U;
inline constexpr uint32_t kDefaultDnsIp = 0x0A000203U;
inline constexpr uint32_t kLoopbackIp = 0x7F000001U;

[[nodiscard]] constexpr uint16_t bswap16(uint16_t v) noexcept {
    return static_cast<uint16_t>(static_cast<uint32_t>(v >> 8U) | (static_cast<uint32_t>(v) << 8U));
}

[[nodiscard]] constexpr uint32_t bswap32(uint32_t v) noexcept {
    return ((v & 0x000000FFU) << 24U) | ((v & 0x0000FF00U) << 8U) | ((v & 0x00FF0000U) >> 8U) |
           ((v & 0xFF000000U) >> 24U);
}

[[nodiscard]] constexpr uint16_t htons(uint16_t v) noexcept {
    return bswap16(v);
}
[[nodiscard]] constexpr uint16_t ntohs(uint16_t v) noexcept {
    return bswap16(v);
}
[[nodiscard]] constexpr uint32_t htonl(uint32_t v) noexcept {
    return bswap32(v);
}
[[nodiscard]] constexpr uint32_t ntohl(uint32_t v) noexcept {
    return bswap32(v);
}

[[nodiscard]] uint16_t read_be16(const uint8_t* ptr) noexcept;
[[nodiscard]] uint32_t read_be32(const uint8_t* ptr) noexcept;
void write_be16(uint8_t* ptr, uint16_t val) noexcept;
void write_be32(uint8_t* ptr, uint32_t val) noexcept;

[[nodiscard]] uint16_t ipv4_checksum(const void* data, size_t len) noexcept;
[[nodiscard]] uint16_t pseudo_header_checksum(uint32_t src_ip_host, uint32_t dst_ip_host,
                                              uint8_t proto, uint16_t l4_len,
                                              const void* l4_data) noexcept;

struct TcpSegmentView {
    uint32_t src_ip{0U};
    uint32_t dst_ip{0U};
    uint16_t src_port{0U};
    uint16_t dst_port{0U};
    uint32_t seq{0U};
    uint32_t ack{0U};
    uint8_t flags{0U};
    uint16_t window{0U};
    const uint8_t* payload{nullptr};
    size_t payload_len{0U};
};

struct IcmpEchoInfo {
    bool received{false};
    uint32_t src_ip{0U};
    uint16_t id{0U};
    uint16_t seq{0U};
    size_t payload_len{0U};
};

struct NetStackStats {
    uint64_t rx_frames{0ULL};
    uint64_t rx_bytes{0ULL};
    uint64_t rx_dropped{0ULL};
    uint64_t rx_arp{0ULL};
    uint64_t rx_icmp{0ULL};
    uint64_t rx_udp{0ULL};
    uint64_t rx_tcp{0ULL};
    uint64_t tx_frames{0ULL};
    uint64_t tx_bytes{0ULL};
};

class Ipv4Stack final {
  public:
    static Ipv4Stack& instance() noexcept;

    void reset() noexcept;
    void set_nic(NetworkDevice* dev) noexcept;
    [[nodiscard]] NetworkDevice* nic() const noexcept { return m_nic; }

    void configure_nic(uint32_t ip_host, uint32_t mask_host, uint32_t gateway_host) noexcept;
    [[nodiscard]] uint32_t nic_ip() const noexcept { return m_nic_ip; }
    [[nodiscard]] uint32_t nic_mask() const noexcept { return m_nic_mask; }
    [[nodiscard]] uint32_t gateway_ip() const noexcept { return m_gateway_ip; }

    [[nodiscard]] static bool is_loopback_ip(uint32_t ip_host) noexcept {
        return (ip_host & 0xFF000000U) == 0x7F000000U;
    }
    [[nodiscard]] bool is_local_ip(uint32_t ip_host) const noexcept;
    [[nodiscard]] uint32_t select_source_ip(uint32_t dst_ip_host) const noexcept;

    // Processes an incoming Ethernet frame (bounds-checked, drops malformed frames safely).
    void rx_frame(const uint8_t* frame, size_t len) noexcept;

    // Polls the attached NetworkDevice for completed RX frames and feeds rx_frame().
    size_t poll_nic() noexcept;

    // Sends an IPv4 L4 payload to `dst_ip_host` (looping back locally if loopback or local NIC IP).
    [[nodiscard]] int32_t send_ipv4_packet(uint32_t src_ip_host, uint32_t dst_ip_host,
                                           uint8_t proto, const void* l4_data,
                                           size_t l4_len) noexcept;

    // Sends an ICMP Echo Request to `dst_ip_host` (useful for kernel/shell diagnostics).
    [[nodiscard]] int32_t send_icmp_echo(uint32_t dst_ip_host, uint16_t id, uint16_t seq,
                                         const void* payload = nullptr,
                                         size_t payload_len = 0U) noexcept;

    // Sends a raw ARP request for `target_ip_host` on the attached NIC.
    [[nodiscard]] int32_t send_arp_request(uint32_t target_ip_host) noexcept;

    void set_arp_entry(uint32_t ip_host, const MacAddress& mac) noexcept;
    [[nodiscard]] bool lookup_arp(uint32_t ip_host, MacAddress& out_mac) const noexcept;

    [[nodiscard]] IcmpEchoInfo last_echo_reply() const noexcept { return m_last_echo_reply; }
    void clear_last_echo_reply() noexcept { m_last_echo_reply = IcmpEchoInfo{}; }
    [[nodiscard]] NetStackStats stats() const noexcept { return m_stats; }
    [[nodiscard]] uint32_t dns_ip() const noexcept { return m_dns_ip; }
    void set_dns_ip(uint32_t dns_ip_host) noexcept { m_dns_ip = dns_ip_host; }

  private:
    static constexpr size_t kArpCacheSize = 16U;

    struct ArpEntry {
        bool valid{false};
        uint32_t ip_host{0U};
        MacAddress mac{};
    };

    Ipv4Stack() noexcept = default;

    void handle_arp(const uint8_t* pkt, size_t len) noexcept;
    void handle_ipv4(const uint8_t* pkt, size_t len) noexcept;
    void handle_icmp(uint32_t src_ip, uint32_t dst_ip, const uint8_t* pkt, size_t len) noexcept;
    void handle_udp(uint32_t src_ip, uint32_t dst_ip, const uint8_t* pkt, size_t len) noexcept;
    void handle_tcp(uint32_t src_ip, uint32_t dst_ip, const uint8_t* pkt, size_t len) noexcept;

    [[nodiscard]] int32_t send_arp_packet(uint16_t op, const MacAddress& target_mac,
                                          uint32_t target_ip_host) noexcept;
    [[nodiscard]] bool resolve_next_hop_mac(uint32_t dst_ip_host, MacAddress& out_mac) noexcept;

    NetworkDevice* m_nic{nullptr};
    uint32_t m_nic_ip{kDefaultNicIp};
    uint32_t m_nic_mask{kDefaultNicMask};
    uint32_t m_gateway_ip{kDefaultGatewayIp};
    uint32_t m_dns_ip{kDefaultDnsIp};
    ArpEntry m_arp_cache[kArpCacheSize]{};
    uint16_t m_next_ip_id{1U};
    IcmpEchoInfo m_last_echo_reply{};
    NetStackStats m_stats{};
};

} // namespace Kernel::Net
