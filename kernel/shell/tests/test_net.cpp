// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/log.hpp"
#include "drivers/irq/gicv2.hpp"
#include "drivers/virtio/virtio_net.hpp"
#include "hal/platform.hpp"
#if MILO_ENABLE_AF_UNIX
#include "net/Ipv4Stack.hpp"
#endif
#include "net/NetworkDevice.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Kernel::Shell::Tests {

void cmd_test_net() noexcept {
    Kernel::Log::info(kTestTag, "Running VirtIO-MMIO Ethernet NIC Verification Suite...");

#if !MILO_ENABLE_VIRTIO_NET
    Kernel::Log::info(kTestTag,
                      "VirtIO-Net disabled in this build (ENABLE_VIRTIO_NET=0); skipping.");
#else
    assert_test(sizeof(Kernel::Drivers::Virtio::VirtioNetHdr) == 12U,
                "VirtioNetHdr matches modern VirtIO v1.2 12-byte header size");

    const size_t nic_count = HAL::Platform::network_device_count();
    auto* const primary = HAL::Platform::primary_network_device();
    if (nic_count == 0U || primary == nullptr) {
        Kernel::Log::info(kTestTag,
                          "No VirtIO-Net device attached (attach -netdev user,id=net0 "
                          "-device virtio-net-device,netdev=net0 in QEMU to test live TX/RX)");
        return;
    }

    auto* const vnet = HAL::Platform::network_device(0U);
    assert_test(vnet != nullptr && vnet->is_initialized() && vnet->rx_buffer_count() > 0U &&
                    vnet->rx_queue().is_initialized() && vnet->tx_queue().is_initialized(),
                "Primary VirtIO-Net NIC initialized with RX (q0) and TX (q1) virtqueues");

    if (vnet != nullptr && vnet->spi_irq() >= Kernel::Drivers::IRQ::MIN_SPI_IRQ) {
        assert_test(Kernel::Drivers::IRQ::GicV2::has_handler(vnet->spi_irq()),
                    "VirtIO-Net SPI interrupt handler registered on GICv2");
    }

    const auto mac = primary->mac_address();
    assert_test(!mac.is_zero() && !mac.is_multicast(),
                "NIC exposes valid non-zero unicast MAC address");
    assert_test(primary->mtu() == Kernel::Net::ETH_DEFAULT_MTU && primary->link_up(),
                "NIC reports 1500-byte MTU and link up");

    // Construct an Ethernet ARP-like probe frame from the NIC's MAC to broadcast
    uint8_t frame[60]{};
    std::memset(frame, 0xFF, Kernel::Net::ETH_ALEN);
    std::memcpy(frame + Kernel::Net::ETH_ALEN, mac.bytes, Kernel::Net::ETH_ALEN);
    frame[12] = 0x08U;
    frame[13] = 0x06U;
    for (size_t idx = Kernel::Net::ETH_HEADER_LEN; idx < sizeof(frame); ++idx) {
        frame[idx] = static_cast<uint8_t>(idx ^ 0x5AU);
    }

    const auto stats_before = primary->stats();
    const int send_rc = primary->send_frame(frame, sizeof(frame));
    assert_test(send_rc == 0, "send_frame queued Ethernet frame on VirtIO TX queue");

    (void)primary->poll();
    const auto stats_after = primary->stats();
    assert_test(stats_after.tx_packets >= stats_before.tx_packets + 1ULL &&
                    stats_after.tx_bytes >= stats_before.tx_bytes + sizeof(frame),
                "TX packet and byte counters recorded transmitted frame");

    uint8_t rx_buf[Kernel::Net::ETH_MAX_FRAME_LEN]{};
    const int rx_rc = primary->receive_frame(rx_buf, sizeof(rx_buf));
    assert_test(rx_rc >= 0, "receive_frame drained queued RX ring without error");

#if MILO_ENABLE_AF_UNIX
    // Verify IPv4/ICMP loopback and gateway ARP/ICMP probe over virtio-net
    auto& ip_stack = Kernel::Net::Ipv4Stack::instance();
    ip_stack.set_nic(primary);
    ip_stack.clear_last_echo_reply();
    const uint8_t ping_payload[4] = {0x4DU, 0x49U, 0x4CU, 0x4FU};
    assert_test(ip_stack.send_icmp_echo(Kernel::Net::kLoopbackIp, 0x1234U, 1U, ping_payload,
                                        sizeof(ping_payload)) == 0,
                "Ipv4Stack loopback ICMP echo request succeeded");
    assert_test(ip_stack.last_echo_reply().received && ip_stack.last_echo_reply().id == 0x1234U &&
                    ip_stack.last_echo_reply().seq == 1U,
                "Ipv4Stack loopback ICMP echo reply received with matching id/seq");

    (void)ip_stack.send_arp_request(ip_stack.gateway_ip());
    (void)ip_stack.poll_nic();
#endif
#endif
}

} // namespace Kernel::Shell::Tests