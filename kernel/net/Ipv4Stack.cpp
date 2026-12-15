// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "net/Ipv4Stack.hpp"

#include "fs/VfsTypes.hpp"
#include "net/InetSocket.hpp"

#include <cstring>

namespace Kernel::Net {

namespace {

constexpr size_t kMaxArpPollAttempts = 32U;
constexpr size_t kMaxPollDrainFrames = 64U;

uint32_t fold_checksum(uint32_t sum) noexcept {
    while ((sum >> 16U) != 0U) {
        sum = (sum & 0xFFFFU) + (sum >> 16U);
    }
    return sum;
}

uint32_t sum_bytes(const uint8_t* bytes, size_t len) noexcept {
    uint32_t sum = 0U;
    size_t idx = 0U;
    while (idx + 1U < len) {
        sum += (static_cast<uint32_t>(bytes[idx]) << 8U) | static_cast<uint32_t>(bytes[idx + 1U]);
        idx += 2U;
    }
    if (idx < len) {
        sum += static_cast<uint32_t>(static_cast<uint16_t>(bytes[idx]) << 8U);
    }
    return sum;
}

} // namespace

uint16_t read_be16(const uint8_t* ptr) noexcept {
    return static_cast<uint16_t>((static_cast<uint32_t>(ptr[0]) << 8U) |
                                 static_cast<uint32_t>(ptr[1]));
}

uint32_t read_be32(const uint8_t* ptr) noexcept {
    return (static_cast<uint32_t>(ptr[0]) << 24U) | (static_cast<uint32_t>(ptr[1]) << 16U) |
           (static_cast<uint32_t>(ptr[2]) << 8U) | static_cast<uint32_t>(ptr[3]);
}

void write_be16(uint8_t* ptr, uint16_t val) noexcept {
    ptr[0] = static_cast<uint8_t>((static_cast<uint32_t>(val) >> 8U) & 0xFFU);
    ptr[1] = static_cast<uint8_t>(static_cast<uint32_t>(val) & 0xFFU);
}

void write_be32(uint8_t* ptr, uint32_t val) noexcept {
    ptr[0] = static_cast<uint8_t>((val >> 24U) & 0xFFU);
    ptr[1] = static_cast<uint8_t>((val >> 16U) & 0xFFU);
    ptr[2] = static_cast<uint8_t>((val >> 8U) & 0xFFU);
    ptr[3] = static_cast<uint8_t>(val & 0xFFU);
}

uint16_t ipv4_checksum(const void* data, size_t len) noexcept {
    if (data == nullptr || len == 0U) {
        return 0U;
    }
    const uint32_t sum = fold_checksum(sum_bytes(static_cast<const uint8_t*>(data), len));
    return static_cast<uint16_t>(~sum & 0xFFFFU);
}

uint16_t pseudo_header_checksum(uint32_t src_ip_host, uint32_t dst_ip_host, uint8_t proto,
                                uint16_t l4_len, const void* l4_data) noexcept {
    uint32_t sum = 0U;
    sum += (src_ip_host >> 16U) & 0xFFFFU;
    sum += src_ip_host & 0xFFFFU;
    sum += (dst_ip_host >> 16U) & 0xFFFFU;
    sum += dst_ip_host & 0xFFFFU;
    sum += static_cast<uint32_t>(proto);
    sum += static_cast<uint32_t>(l4_len);
    if (l4_data != nullptr && l4_len > 0U) {
        sum += sum_bytes(static_cast<const uint8_t*>(l4_data), l4_len);
    }
    return static_cast<uint16_t>(~fold_checksum(sum) & 0xFFFFU);
}

Ipv4Stack& Ipv4Stack::instance() noexcept {
    static Ipv4Stack s_instance;
    return s_instance;
}

void Ipv4Stack::reset() noexcept {
    m_nic = nullptr;
    m_nic_ip = kDefaultNicIp;
    m_nic_mask = kDefaultNicMask;
    m_gateway_ip = kDefaultGatewayIp;
    for (auto& entry : m_arp_cache) {
        entry = ArpEntry{};
    }
    m_next_ip_id = 1U;
    m_last_echo_reply = IcmpEchoInfo{};
    m_stats = NetStackStats{};
}

void Ipv4Stack::set_nic(NetworkDevice* dev) noexcept {
    m_nic = dev;
}

void Ipv4Stack::configure_nic(uint32_t ip_host, uint32_t mask_host,
                              uint32_t gateway_host) noexcept {
    m_nic_ip = ip_host;
    m_nic_mask = mask_host;
    m_gateway_ip = gateway_host;
}

bool Ipv4Stack::is_local_ip(uint32_t ip_host) const noexcept {
    if (is_loopback_ip(ip_host)) {
        return true;
    }
    return m_nic != nullptr && ip_host == m_nic_ip;
}

uint32_t Ipv4Stack::select_source_ip(uint32_t dst_ip_host) const noexcept {
    if (is_loopback_ip(dst_ip_host) || m_nic == nullptr) {
        return kLoopbackIp;
    }
    return m_nic_ip;
}

void Ipv4Stack::set_arp_entry(uint32_t ip_host, const MacAddress& mac) noexcept {
    if (ip_host == 0U || mac.is_zero()) {
        return;
    }
    for (auto& entry : m_arp_cache) {
        if (entry.valid && entry.ip_host == ip_host) {
            entry.mac = mac;
            return;
        }
    }
    for (auto& entry : m_arp_cache) {
        if (!entry.valid) {
            entry.valid = true;
            entry.ip_host = ip_host;
            entry.mac = mac;
            return;
        }
    }
    m_arp_cache[0] = ArpEntry{.valid = true, .ip_host = ip_host, .mac = mac};
}

bool Ipv4Stack::lookup_arp(uint32_t ip_host, MacAddress& out_mac) const noexcept {
    for (const auto& entry : m_arp_cache) {
        if (entry.valid && entry.ip_host == ip_host) {
            out_mac = entry.mac;
            return true;
        }
    }
    return false;
}

void Ipv4Stack::rx_frame(const uint8_t* frame, size_t len) noexcept {
    ++m_stats.rx_frames;
    m_stats.rx_bytes += len;
    if (frame == nullptr || len < ETH_HEADER_LEN || len > ETH_MAX_FRAME_LEN + 4U) {
        ++m_stats.rx_dropped;
        return;
    }

    const uint16_t ethertype = read_be16(frame + 12);
    const uint8_t* const payload = frame + ETH_HEADER_LEN;
    const size_t payload_len = len - ETH_HEADER_LEN;

    if (ethertype == ETH_P_ARP) {
        handle_arp(payload, payload_len);
    } else if (ethertype == ETH_P_IP) {
        handle_ipv4(payload, payload_len);
    } else {
        ++m_stats.rx_dropped;
    }
}

size_t Ipv4Stack::poll_nic() noexcept {
    if (m_nic == nullptr || !m_nic->link_up()) {
        return 0U;
    }
    (void)m_nic->poll();
    size_t drained = 0U;
    uint8_t frame_buf[ETH_MAX_FRAME_LEN + 4U]{};
    while (drained < kMaxPollDrainFrames) {
        const int rx_len = m_nic->receive_frame(frame_buf, sizeof(frame_buf));
        if (rx_len <= 0) {
            break;
        }
        rx_frame(frame_buf, static_cast<size_t>(rx_len));
        ++drained;
    }
    return drained;
}

void Ipv4Stack::handle_arp(const uint8_t* pkt, size_t len) noexcept {
    if (pkt == nullptr || len < kArpPacketLen) {
        ++m_stats.rx_dropped;
        return;
    }
    const uint16_t htype = read_be16(pkt + 0);
    const uint16_t ptype = read_be16(pkt + 2);
    const uint8_t hlen = pkt[4];
    const uint8_t plen = pkt[5];
    const uint16_t op = read_be16(pkt + 6);

    if (htype != ARP_HRD_ETHER || ptype != ETH_P_IP || hlen != ETH_ALEN || plen != 4U) {
        ++m_stats.rx_dropped;
        return;
    }

    ++m_stats.rx_arp;

    MacAddress sender_mac{};
    std::memcpy(sender_mac.bytes, pkt + 8, ETH_ALEN);
    const uint32_t sender_ip = read_be32(pkt + 14);
    const uint32_t target_ip = read_be32(pkt + 24);

    set_arp_entry(sender_ip, sender_mac);

    if (op == ARP_OP_REQUEST && m_nic != nullptr && target_ip == m_nic_ip) {
        (void)send_arp_packet(ARP_OP_REPLY, sender_mac, sender_ip);
    }
}

void Ipv4Stack::handle_ipv4(const uint8_t* pkt, size_t len) noexcept {
    if (pkt == nullptr || len < kIpv4HeaderMinLen) {
        ++m_stats.rx_dropped;
        return;
    }

    const uint8_t version = static_cast<uint8_t>(pkt[0] >> 4U);
    const size_t ihl = static_cast<size_t>(pkt[0] & 0x0FU) * 4U;
    if (version != 4U || ihl < kIpv4HeaderMinLen || ihl > len) {
        ++m_stats.rx_dropped;
        return;
    }

    const uint16_t total_len = read_be16(pkt + 2);
    if (total_len < ihl || total_len > len) {
        ++m_stats.rx_dropped;
        return;
    }

    if (ipv4_checksum(pkt, ihl) != 0U) {
        ++m_stats.rx_dropped;
        return;
    }

    const uint8_t proto = pkt[9];
    const uint32_t src_ip = read_be32(pkt + 12);
    const uint32_t dst_ip = read_be32(pkt + 16);

    if (!is_local_ip(dst_ip) && dst_ip != 0xFFFFFFFFU) {
        ++m_stats.rx_dropped;
        return;
    }

    const uint8_t* const l4_ptr = pkt + ihl;
    const size_t l4_len = static_cast<size_t>(total_len) - ihl;

    if (proto == IP_PROTO_ICMP) {
        handle_icmp(src_ip, dst_ip, l4_ptr, l4_len);
    } else if (proto == IP_PROTO_UDP) {
        handle_udp(src_ip, dst_ip, l4_ptr, l4_len);
    } else if (proto == IP_PROTO_TCP) {
        handle_tcp(src_ip, dst_ip, l4_ptr, l4_len);
    } else {
        ++m_stats.rx_dropped;
    }
}

void Ipv4Stack::handle_icmp(uint32_t src_ip, uint32_t dst_ip, const uint8_t* pkt,
                            size_t len) noexcept {
    if (pkt == nullptr || len < kIcmpHeaderLen || len > ETH_DEFAULT_MTU - kIpv4HeaderMinLen) {
        ++m_stats.rx_dropped;
        return;
    }
    if (ipv4_checksum(pkt, len) != 0U) {
        ++m_stats.rx_dropped;
        return;
    }

    ++m_stats.rx_icmp;

    const uint8_t type = pkt[0];
    const uint8_t code = pkt[1];
    const uint16_t id = read_be16(pkt + 4);
    const uint16_t seq = read_be16(pkt + 6);

    if (type == ICMP_ECHO_REQUEST && code == 0U) {
        uint8_t reply[ETH_DEFAULT_MTU - kIpv4HeaderMinLen]{};
        std::memcpy(reply, pkt, len);
        reply[0] = ICMP_ECHO_REPLY;
        reply[1] = 0U;
        reply[2] = 0U;
        reply[3] = 0U;
        const uint16_t csum = ipv4_checksum(reply, len);
        write_be16(reply + 2, csum);
        // NOLINTNEXTLINE(readability-suspicious-call-argument)
        (void)send_ipv4_packet(dst_ip, src_ip, IP_PROTO_ICMP, reply, len);
    } else if (type == ICMP_ECHO_REPLY && code == 0U) {
        m_last_echo_reply = IcmpEchoInfo{
            .received = true,
            .src_ip = src_ip,
            .id = id,
            .seq = seq,
            .payload_len = len - kIcmpHeaderLen,
        };
    }
}

void Ipv4Stack::handle_udp(uint32_t src_ip, uint32_t dst_ip, const uint8_t* pkt,
                           size_t len) noexcept {
    if (pkt == nullptr || len < kUdpHeaderLen) {
        ++m_stats.rx_dropped;
        return;
    }

    const uint16_t udp_len = read_be16(pkt + 4);
    if (udp_len < kUdpHeaderLen || udp_len > len) {
        ++m_stats.rx_dropped;
        return;
    }

    const uint16_t rx_csum = read_be16(pkt + 6);
    if (rx_csum != 0U && pseudo_header_checksum(src_ip, dst_ip, IP_PROTO_UDP, udp_len, pkt) != 0U) {
        ++m_stats.rx_dropped;
        return;
    }

    ++m_stats.rx_udp;

    const uint16_t src_port = read_be16(pkt + 0);
    const uint16_t dst_port = read_be16(pkt + 2);
    InetSocket::deliver_udp(src_ip, src_port, dst_ip, dst_port, pkt + kUdpHeaderLen,
                            static_cast<size_t>(udp_len) - kUdpHeaderLen);
}

void Ipv4Stack::handle_tcp(uint32_t src_ip, uint32_t dst_ip, const uint8_t* pkt,
                           size_t len) noexcept {
    if (pkt == nullptr || len < kTcpHeaderMinLen) {
        ++m_stats.rx_dropped;
        return;
    }

    const size_t data_offset = static_cast<size_t>(pkt[12] >> 4U) * 4U;
    if (data_offset < kTcpHeaderMinLen || data_offset > len) {
        ++m_stats.rx_dropped;
        return;
    }

    if (pseudo_header_checksum(src_ip, dst_ip, IP_PROTO_TCP, static_cast<uint16_t>(len), pkt) !=
        0U) {
        ++m_stats.rx_dropped;
        return;
    }

    ++m_stats.rx_tcp;

    TcpSegmentView seg{};
    seg.src_ip = src_ip;
    seg.dst_ip = dst_ip;
    seg.src_port = read_be16(pkt + 0);
    seg.dst_port = read_be16(pkt + 2);
    seg.seq = read_be32(pkt + 4);
    seg.ack = read_be32(pkt + 8);
    seg.flags = pkt[13];
    seg.window = read_be16(pkt + 14);
    seg.payload = (len > data_offset) ? (pkt + data_offset) : nullptr;
    seg.payload_len = len - data_offset;
    InetSocket::deliver_tcp(seg);
}

int32_t Ipv4Stack::send_arp_packet(uint16_t op, const MacAddress& target_mac,
                                   uint32_t target_ip_host) noexcept {
    if (m_nic == nullptr || !m_nic->link_up()) {
        return Kernel::FS::kEnetunreach;
    }

    uint8_t frame[60]{};
    const MacAddress src_mac = m_nic->mac_address();
    if (op == ARP_OP_REQUEST) {
        std::memset(frame, 0xFF, ETH_ALEN);
    } else {
        std::memcpy(frame, target_mac.bytes, ETH_ALEN);
    }
    std::memcpy(frame + ETH_ALEN, src_mac.bytes, ETH_ALEN);
    write_be16(frame + 12, ETH_P_ARP);

    uint8_t* const arp = frame + ETH_HEADER_LEN;
    write_be16(arp + 0, ARP_HRD_ETHER);
    write_be16(arp + 2, ETH_P_IP);
    arp[4] = static_cast<uint8_t>(ETH_ALEN);
    arp[5] = 4U;
    write_be16(arp + 6, op);
    std::memcpy(arp + 8, src_mac.bytes, ETH_ALEN);
    write_be32(arp + 14, m_nic_ip);
    if (op == ARP_OP_REPLY) {
        std::memcpy(arp + 18, target_mac.bytes, ETH_ALEN);
    }
    write_be32(arp + 24, target_ip_host);

    const int rc = m_nic->send_frame(frame, sizeof(frame));
    if (rc == 0) {
        ++m_stats.tx_frames;
        m_stats.tx_bytes += sizeof(frame);
    }
    return rc;
}

int32_t Ipv4Stack::send_arp_request(uint32_t target_ip_host) noexcept {
    return send_arp_packet(ARP_OP_REQUEST, MacAddress{}, target_ip_host);
}

bool Ipv4Stack::resolve_next_hop_mac(uint32_t dst_ip_host, MacAddress& out_mac) noexcept {
    if (dst_ip_host == 0xFFFFFFFFU) {
        std::memset(out_mac.bytes, 0xFF, ETH_ALEN);
        return true;
    }
    const uint32_t next_hop =
        ((dst_ip_host & m_nic_mask) == (m_nic_ip & m_nic_mask)) ? dst_ip_host : m_gateway_ip;
    if (lookup_arp(next_hop, out_mac)) {
        return true;
    }
    if (send_arp_request(next_hop) < 0) {
        return false;
    }
    for (size_t attempt = 0U; attempt < kMaxArpPollAttempts; ++attempt) {
        (void)poll_nic();
        if (lookup_arp(next_hop, out_mac)) {
            return true;
        }
    }
    return false;
}

int32_t Ipv4Stack::send_ipv4_packet(uint32_t src_ip_host, uint32_t dst_ip_host, uint8_t proto,
                                    const void* l4_data, size_t l4_len) noexcept {
    if (l4_data == nullptr || l4_len == 0U || kIpv4HeaderMinLen + l4_len > ETH_DEFAULT_MTU) {
        return Kernel::FS::kEinval;
    }

    const uint32_t effective_src =
        (src_ip_host != 0U) ? src_ip_host : select_source_ip(dst_ip_host);

    uint8_t ip_pkt[ETH_DEFAULT_MTU]{};
    const uint16_t total_len = static_cast<uint16_t>(kIpv4HeaderMinLen + l4_len);

    ip_pkt[0] = 0x45U;
    ip_pkt[1] = 0x00U;
    write_be16(ip_pkt + 2, total_len);
    write_be16(ip_pkt + 4, m_next_ip_id++);
    write_be16(ip_pkt + 6, 0x4000U); // Don't Fragment
    ip_pkt[8] = 64U;                 // TTL
    ip_pkt[9] = proto;
    write_be16(ip_pkt + 10, 0U);
    write_be32(ip_pkt + 12, effective_src);
    write_be32(ip_pkt + 16, dst_ip_host);
    write_be16(ip_pkt + 10, ipv4_checksum(ip_pkt, kIpv4HeaderMinLen));

    std::memcpy(ip_pkt + kIpv4HeaderMinLen, l4_data, l4_len);

    if (is_loopback_ip(dst_ip_host) || (m_nic != nullptr && dst_ip_host == m_nic_ip)) {
        handle_ipv4(ip_pkt, total_len);
        return 0;
    }

    if (m_nic == nullptr || !m_nic->link_up()) {
        return Kernel::FS::kEnetunreach;
    }

    MacAddress dst_mac{};
    if (!resolve_next_hop_mac(dst_ip_host, dst_mac)) {
        return Kernel::FS::kEhostunreach;
    }

    uint8_t frame[ETH_MAX_FRAME_LEN]{};
    const MacAddress src_mac = m_nic->mac_address();
    std::memcpy(frame, dst_mac.bytes, ETH_ALEN);
    std::memcpy(frame + ETH_ALEN, src_mac.bytes, ETH_ALEN);
    write_be16(frame + 12, ETH_P_IP);
    std::memcpy(frame + ETH_HEADER_LEN, ip_pkt, total_len);

    const size_t frame_len = ETH_HEADER_LEN + total_len;
    const int rc = m_nic->send_frame(frame, frame_len);
    if (rc == 0) {
        ++m_stats.tx_frames;
        m_stats.tx_bytes += frame_len;
    }
    return rc;
}

int32_t Ipv4Stack::send_icmp_echo(uint32_t dst_ip_host, uint16_t id, uint16_t seq,
                                  const void* payload, size_t payload_len) noexcept {
    if (kIcmpHeaderLen + payload_len > ETH_DEFAULT_MTU - kIpv4HeaderMinLen) {
        return Kernel::FS::kEinval;
    }
    uint8_t icmp[ETH_DEFAULT_MTU - kIpv4HeaderMinLen]{};
    icmp[0] = ICMP_ECHO_REQUEST;
    icmp[1] = 0U;
    write_be16(icmp + 2, 0U);
    write_be16(icmp + 4, id);
    write_be16(icmp + 6, seq);
    if (payload != nullptr && payload_len > 0U) {
        std::memcpy(icmp + kIcmpHeaderLen, payload, payload_len);
    }
    const size_t total_icmp = kIcmpHeaderLen + payload_len;
    write_be16(icmp + 2, ipv4_checksum(icmp, total_icmp));
    return send_ipv4_packet(0U, dst_ip_host, IP_PROTO_ICMP, icmp, total_icmp);
}

} // namespace Kernel::Net
