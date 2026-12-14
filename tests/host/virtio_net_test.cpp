// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/irq/gicv2.hpp"
#include "drivers/virtio/SplitVirtqueue.hpp"
#include "drivers/virtio/VirtioMmioBus.hpp"
#include "drivers/virtio/VirtioMmioTransport.hpp"
#include "drivers/virtio/virtio_net.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "net/NetworkDevice.hpp"

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>
#include <vector>

namespace {

using namespace Kernel::Drivers::Virtio;
using namespace Kernel::Drivers::IRQ;
using namespace Kernel::Net;

constexpr size_t MMIO_MAGIC_VALUE = 0x000U;
constexpr size_t MMIO_VERSION = 0x004U;
constexpr size_t MMIO_DEVICE_ID = 0x008U;
constexpr size_t MMIO_VENDOR_ID = 0x00CU;
constexpr size_t MMIO_DEVICE_FEATURES = 0x010U;
constexpr size_t MMIO_QUEUE_NUM_MAX = 0x034U;
constexpr size_t MMIO_QUEUE_READY = 0x044U;
constexpr size_t MMIO_INTERRUPT_STATUS = 0x060U;
constexpr size_t MMIO_INTERRUPT_ACK = 0x064U;
constexpr size_t MMIO_STATUS = 0x070U;
constexpr size_t MMIO_CONFIG = 0x100U;

struct SimulatedGic {
    alignas(16) std::array<uint32_t, 0x1000U / sizeof(uint32_t)> gicd{};
    alignas(16) std::array<uint32_t, 0x1000U / sizeof(uint32_t)> gicc{};

    void install() noexcept {
        gicd[0x004U / sizeof(uint32_t)] = 7U;
        GicV2::set_mmio_bases(reinterpret_cast<uintptr_t>(gicd.data()),
                              reinterpret_cast<uintptr_t>(gicc.data()));
        GicV2::init(0U, 0U);
    }
};

struct SentWireFrame {
    VirtioNetHdr hdr{};
    std::vector<uint8_t> eth_frame;
};

class SimulatedVirtioNetBackend final {
  public:
    SimulatedVirtioNetBackend(bool advertise_mac, const MacAddress& mac,
                              uint16_t max_queue_size = 16U)
        : m_paddr(Kernel::MM::alloc_frame()), m_advertise_mac(advertise_mac) {
        REQUIRE(m_paddr != 0U);
        m_regs = reinterpret_cast<volatile uint8_t*>(Kernel::MM::phys_to_virt(m_paddr));
        std::memset(const_cast<uint8_t*>(m_regs), 0, HostTest::SIM_PAGE_SIZE);

        write_reg32(MMIO_MAGIC_VALUE, VIRTIO_MMIO_MAGIC);
        write_reg32(MMIO_VERSION, VIRTIO_MMIO_VERSION_MODERN);
        write_reg32(MMIO_DEVICE_ID, VIRTIO_DEV_ID_NET);
        write_reg32(MMIO_VENDOR_ID, 0x554D4551U);

        // Passive MMIO memory returns the same 32-bit cell at 0x010 for both feature words
        // (sel=0 and sel=1). ORing feat_hi (bit 0 == VIRTIO_F_VERSION_1 >> 32) with feat_lo
        // exposes VIRTIO_F_VERSION_1 in word 1 and VIRTIO_NET_F_MAC/STATUS in word 0.
        const uint32_t feat_lo = m_advertise_mac
                                     ? static_cast<uint32_t>(VIRTIO_NET_F_MAC | VIRTIO_NET_F_STATUS)
                                     : static_cast<uint32_t>(VIRTIO_NET_F_STATUS);
        const uint32_t feat_hi = static_cast<uint32_t>(VIRTIO_F_VERSION_1 >> 32U);
        write_reg32(MMIO_DEVICE_FEATURES, feat_lo | feat_hi);

        write_reg32(MMIO_QUEUE_NUM_MAX, max_queue_size);

        if (m_advertise_mac) {
            for (size_t idx = 0U; idx < ETH_ALEN; ++idx) {
                const_cast<uint8_t*>(m_regs)[MMIO_CONFIG + VIRTIO_NET_CFG_MAC_OFFSET + idx] =
                    mac.bytes[idx];
            }
        }
        const_cast<uint8_t*>(m_regs)[MMIO_CONFIG + VIRTIO_NET_CFG_STATUS_OFFSET] =
            static_cast<uint8_t>(VIRTIO_NET_S_LINK_UP);
    }

    ~SimulatedVirtioNetBackend() noexcept {
        if (m_paddr != 0U) {
            Kernel::MM::free_frame(m_paddr);
        }
    }

    SimulatedVirtioNetBackend(const SimulatedVirtioNetBackend&) = delete;
    SimulatedVirtioNetBackend& operator=(const SimulatedVirtioNetBackend&) = delete;
    SimulatedVirtioNetBackend(SimulatedVirtioNetBackend&&) = delete;
    SimulatedVirtioNetBackend& operator=(SimulatedVirtioNetBackend&&) = delete;

    void attach(VirtioNetDevice& dev) noexcept {
        dev.set_host_queue_setup_callback(&SimulatedVirtioNetBackend::on_queue_setup, this);
        dev.set_host_notify_callback(&SimulatedVirtioNetBackend::on_notify, this);
    }

    [[nodiscard]] uintptr_t paddr() const noexcept { return m_paddr; }
    [[nodiscard]] uint32_t read_reg32(size_t offset) const noexcept {
        return *reinterpret_cast<const volatile uint32_t*>(m_regs + offset);
    }
    void write_reg32(size_t offset, uint32_t val) noexcept {
        *reinterpret_cast<volatile uint32_t*>(m_regs + offset) = val;
    }
    void reset_queue_ready_latch() noexcept { write_reg32(MMIO_QUEUE_READY, 0U); }

    [[nodiscard]] const std::vector<SentWireFrame>& sent_frames() const noexcept {
        return m_sent_frames;
    }

    void inject_rx_frame(VirtioNetDevice& dev, const std::vector<uint8_t>& eth_frame,
                         bool via_irq = true) {
        SplitVirtqueue& vq = dev.rx_queue();
        const VringDesc* const descs = vq.desc_table();
        const VringAvailHeader* const avail_hdr = vq.avail_header();
        const uint16_t* const avail_ring = vq.avail_ring();
        VringUsedHeader* const used_hdr = vq.used_header();
        VringUsedElem* const used_ring = vq.used_ring();
        const uint16_t qsz = vq.queue_size();

        REQUIRE(m_rx_last_avail != avail_hdr->idx);
        const uint16_t head = avail_ring[m_rx_last_avail % qsz];
        const VringDesc& desc = descs[head];
        REQUIRE((desc.flags & VRING_DESC_F_WRITE) != 0U);
        REQUIRE(desc.len >= sizeof(VirtioNetHdr) + eth_frame.size());

        auto* const dst = reinterpret_cast<uint8_t*>(Kernel::MM::phys_to_virt(desc.addr));
        VirtioNetHdr hdr{.num_buffers = 1U};
        std::memcpy(dst, &hdr, sizeof(hdr));
        std::memcpy(dst + sizeof(hdr), eth_frame.data(), eth_frame.size());

        const auto total_written = static_cast<uint32_t>(sizeof(hdr) + eth_frame.size());
        used_ring[m_rx_used_idx % qsz] = VringUsedElem{.id = head, .len = total_written};
        m_rx_used_idx = static_cast<uint16_t>(m_rx_used_idx + 1U);
        used_hdr->idx = m_rx_used_idx;
        m_rx_last_avail = static_cast<uint16_t>(m_rx_last_avail + 1U);

        if (via_irq) {
            write_reg32(MMIO_INTERRUPT_ACK, 0U);
            write_reg32(MMIO_INTERRUPT_STATUS, VIRTIO_MMIO_INT_VRING);
            dev.handle_irq();
            const uint32_t acked = read_reg32(MMIO_INTERRUPT_ACK);
            if (acked != 0U) {
                write_reg32(MMIO_INTERRUPT_STATUS, read_reg32(MMIO_INTERRUPT_STATUS) & ~acked);
            }
            CHECK(read_reg32(MMIO_INTERRUPT_STATUS) == 0U);
        }
    }

  private:
    static void on_queue_setup(VirtioNetDevice& /*dev*/, uint32_t /*queue_idx*/,
                               void* ctx) noexcept {
        auto* const self = static_cast<SimulatedVirtioNetBackend*>(ctx);
        if (self != nullptr) {
            // Passive host MMIO buffer does not bank QueueReady per QueueSel; clear latch so
            // subsequent virtqueues (TX queue 1) observe QueueReady == 0 before setup.
            self->reset_queue_ready_latch();
        }
    }

    static void on_notify(VirtioNetDevice& dev, uint32_t queue_idx, void* ctx) noexcept {
        auto* const self = static_cast<SimulatedVirtioNetBackend*>(ctx);
        if (self == nullptr) {
            return;
        }
        if (queue_idx == VIRTIO_NET_TX_QUEUE_IDX) {
            self->drain_tx(dev);
        }
    }

    void drain_tx(VirtioNetDevice& dev) {
        SplitVirtqueue& vq = dev.tx_queue();
        const VringDesc* const descs = vq.desc_table();
        const VringAvailHeader* const avail_hdr = vq.avail_header();
        const uint16_t* const avail_ring = vq.avail_ring();
        VringUsedHeader* const used_hdr = vq.used_header();
        VringUsedElem* const used_ring = vq.used_ring();
        const uint16_t qsz = vq.queue_size();

        while (m_tx_last_avail != avail_hdr->idx) {
            const uint16_t head = avail_ring[m_tx_last_avail % qsz];
            const VringDesc& d0 = descs[head];
            REQUIRE((d0.flags & VRING_DESC_F_NEXT) != 0U);
            REQUIRE((d0.flags & VRING_DESC_F_WRITE) == 0U);
            REQUIRE(d0.len == sizeof(VirtioNetHdr));

            const VringDesc& d1 = descs[d0.next];
            REQUIRE((d1.flags & VRING_DESC_F_NEXT) == 0U);
            REQUIRE((d1.flags & VRING_DESC_F_WRITE) == 0U);

            VirtioNetHdr hdr{};
            std::memcpy(&hdr, reinterpret_cast<const void*>(Kernel::MM::phys_to_virt(d0.addr)),
                        sizeof(hdr));

            std::vector<uint8_t> payload(d1.len, 0U);
            std::memcpy(payload.data(),
                        reinterpret_cast<const void*>(Kernel::MM::phys_to_virt(d1.addr)), d1.len);

            m_sent_frames.push_back(SentWireFrame{.hdr = hdr, .eth_frame = std::move(payload)});

            used_ring[m_tx_used_idx % qsz] = VringUsedElem{.id = head, .len = d1.len};
            m_tx_used_idx = static_cast<uint16_t>(m_tx_used_idx + 1U);
            used_hdr->idx = m_tx_used_idx;
            m_tx_last_avail = static_cast<uint16_t>(m_tx_last_avail + 1U);
        }
    }

    uintptr_t m_paddr{0U};
    volatile uint8_t* m_regs{nullptr};
    bool m_advertise_mac{false};
    uint16_t m_rx_last_avail{0U};
    uint16_t m_rx_used_idx{0U};
    uint16_t m_tx_last_avail{0U};
    uint16_t m_tx_used_idx{0U};
    std::vector<SentWireFrame> m_sent_frames;
};

void init_net_test_env(SimulatedGic& gic) noexcept {
    HostTest::reset_host_hal();
    HAL::get_mmu().activate();
    gic.install();

    Kernel::Boot::MemoryMap mem_map{};
    mem_map.regions[0] = Kernel::Boot::MemoryRegion{
        .base_paddr = HostTest::SIM_RAM_BASE,
        .size = HostTest::SIM_RAM_SIZE,
    };
    mem_map.count = 1U;
    mem_map.min_paddr = HostTest::SIM_RAM_BASE;
    mem_map.max_paddr = HostTest::SIM_RAM_BASE + HostTest::SIM_RAM_SIZE;
    mem_map.total_usable_bytes = HostTest::SIM_RAM_SIZE;

    Kernel::MM::pfa_init(mem_map, HostTest::SIM_RAM_BASE,
                         HostTest::SIM_RAM_BASE + HostTest::SIM_PAGE_SIZE, 0U, 0U, 0U, 0U, nullptr);
    VirtioMmioBus::instance().reset();
}

} // namespace

TEST_CASE("VirtioNetDevice negotiates MAC/fallback, exchanges RX/TX frames, and cleans up",
          "[virtio][net]") {
    SimulatedGic gic{};
    init_net_test_env(gic);
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();

    {
        const MacAddress hw_mac{.bytes = {0x52U, 0x54U, 0x00U, 0x12U, 0x34U, 0x56U}};
        SimulatedVirtioNetBackend nic_hw(/*advertise_mac=*/true, hw_mac, 16U);

        auto& bus = VirtioMmioBus::instance();
        REQUIRE(bus.register_slot(VirtioMmioSlotConfig{
            .base_paddr = nic_hw.paddr(),
            .spi_irq = 55U,
            .irq_trigger = IrqTriggerMode::EdgeRising,
        }));

        VirtioMmioSlot* const slot = bus.find_slot_by_paddr(nic_hw.paddr());
        REQUIRE(slot != nullptr);

        VirtioNetDevice nic{};
        nic_hw.attach(nic);
        nic_hw.reset_queue_ready_latch();
        REQUIRE(nic.bind(*slot, 8U));

        CHECK(nic.is_initialized());
        CHECK(nic.link_up());
        CHECK(nic.mtu() == ETH_DEFAULT_MTU);
        CHECK(nic.mac_address() == hw_mac);
        CHECK(nic.rx_buffer_count() == 8U);
        CHECK(nic.rx_queue().avail_idx() == 8U);
        CHECK((nic_hw.read_reg32(MMIO_STATUS) & VIRTIO_STATUS_DRIVER_OK) != 0U);
        CHECK(GicV2::has_handler(55U));

        std::vector<uint8_t> tx_frame(64U, 0U);
        std::memcpy(tx_frame.data(), "\xFF\xFF\xFF\xFF\xFF\xFF", ETH_ALEN);
        std::memcpy(tx_frame.data() + ETH_ALEN, hw_mac.bytes, ETH_ALEN);
        tx_frame[12] = 0x08U;
        tx_frame[13] = 0x06U;
        tx_frame[63] = 0x99U;

        CHECK(nic.send_frame(nullptr, 64U) == -EINVAL);
        CHECK(nic.send_frame(tx_frame.data(), 8U) == -EINVAL);
        CHECK(nic.send_frame(tx_frame.data(), ETH_MAX_FRAME_LEN + 1U) == -EMSGSIZE);
        REQUIRE(nic.send_frame(tx_frame.data(), tx_frame.size()) == 0);

        REQUIRE(nic_hw.sent_frames().size() == 1U);
        CHECK(nic_hw.sent_frames()[0].hdr.num_buffers == 1U);
        CHECK(nic_hw.sent_frames()[0].eth_frame == tx_frame);
        CHECK(nic.tx_queue().num_free() == nic.tx_queue().queue_size());
        CHECK(nic.stats().tx_packets == 1ULL);
        CHECK(nic.stats().tx_bytes == 64ULL);

        std::vector<uint8_t> rx_frame(60U, 0x2AU);
        std::memcpy(rx_frame.data(), hw_mac.bytes, ETH_ALEN);
        rx_frame[12] = 0x08U;
        rx_frame[13] = 0x00U;
        nic_hw.inject_rx_frame(nic, rx_frame, /*via_irq=*/true);

        CHECK(nic.stats().irq_count == 1ULL);
        CHECK(nic.stats().rx_packets == 1ULL);
        CHECK(nic.stats().rx_bytes == 60ULL);
        CHECK(nic.rx_queue().avail_idx() == 9U);

        uint8_t small_buf[16]{};
        CHECK(nic.receive_frame(small_buf, sizeof(small_buf)) == -EMSGSIZE);

        std::vector<uint8_t> out_buf(128U, 0U);
        const int got_len = nic.receive_frame(out_buf.data(), out_buf.size());
        REQUIRE(got_len == 60);
        out_buf.resize(static_cast<size_t>(got_len));
        CHECK(out_buf == rx_frame);
        CHECK(nic.receive_frame(out_buf.data(), out_buf.size()) == 0);

        nic.shutdown();
        CHECK_FALSE(nic.is_initialized());
        CHECK_FALSE(nic.link_up());
        CHECK_FALSE(GicV2::has_handler(55U));
        bus.reset();
    }

    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
}

TEST_CASE("VirtioNetDevice falls back to unicast MAC when VIRTIO_F_MAC is absent",
          "[virtio][net][fallback]") {
    SimulatedGic gic{};
    init_net_test_env(gic);
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();

    {
        const MacAddress unused{};
        SimulatedVirtioNetBackend nic_hw(/*advertise_mac=*/false, unused, 8U);

        auto& bus = VirtioMmioBus::instance();
        REQUIRE(bus.register_slot(VirtioMmioSlotConfig{
            .base_paddr = nic_hw.paddr(),
            .spi_irq = 56U,
        }));
        VirtioMmioSlot* const slot = bus.find_slot_by_paddr(nic_hw.paddr());
        REQUIRE(slot != nullptr);

        VirtioNetDevice nic{};
        nic_hw.attach(nic);
        nic_hw.reset_queue_ready_latch();
        REQUIRE(nic.bind(*slot, 4U));

        CHECK_FALSE(nic.has_mac_feature());
        CHECK(nic.mac_address() == VIRTIO_NET_FALLBACK_MAC);
        CHECK_FALSE(nic.mac_address().is_zero());
        CHECK_FALSE(nic.mac_address().is_multicast());

        nic.shutdown();
        bus.reset();
    }

    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
}

TEST_CASE("VirtioNetDevice IRQ dispatch, poll, bind_from_bus, and error guards",
          "[virtio][net][edge]") {
    SimulatedGic gic{};
    init_net_test_env(gic);
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();

    {
        VirtioNetDevice nic{};
        uint8_t dummy_buf[64]{};

        // Uninitialized guards
        CHECK(nic.send_frame(dummy_buf, sizeof(dummy_buf)) == -ENODEV);
        CHECK(nic.receive_frame(dummy_buf, sizeof(dummy_buf)) == -ENODEV);
        CHECK(nic.poll() == 0U);
        nic.handle_irq();
        VirtioNetDevice::irq_trampoline(56U, nullptr);

        const MacAddress mac{.bytes = {0x52U, 0x54U, 0x00U, 0x12U, 0x34U, 0x56U}};
        SimulatedVirtioNetBackend nic_hw(/*advertise_mac=*/true, mac, 8U);

        auto& bus = VirtioMmioBus::instance();
        REQUIRE(bus.register_slot(VirtioMmioSlotConfig{
            .base_paddr = nic_hw.paddr(),
            .spi_irq = 57U,
        }));
        VirtioMmioSlot* const slot = bus.find_slot_by_paddr(nic_hw.paddr());
        REQUIRE(slot != nullptr);

        CHECK_FALSE(VirtioNetDevice::bind_from_bus(*slot, nullptr));
        nic_hw.attach(nic);
        nic_hw.reset_queue_ready_latch();
        REQUIRE(bus.bind_device(VIRTIO_DEV_ID_NET, &VirtioNetDevice::bind_from_bus, &nic));

        // Invalid send_frame parameters
        CHECK(nic.send_frame(nullptr, 64U) == -EINVAL);
        CHECK(nic.send_frame(dummy_buf, 4U) == -EINVAL);
        CHECK(nic.send_frame(dummy_buf, Kernel::Net::ETH_MAX_FRAME_LEN + 1U) == -EMSGSIZE);

        // Dispatch IRQ with ISR == 0, then INT_CONFIG, then INT_VRING after RX frame
        nic_hw.write_reg32(MMIO_INTERRUPT_STATUS, 0U);
        CHECK(GicV2::dispatch_irq(57U));
        CHECK(nic.stats().irq_count == 0ULL);

        nic_hw.write_reg32(MMIO_INTERRUPT_STATUS, VIRTIO_MMIO_INT_CONFIG);
        CHECK(GicV2::dispatch_irq(57U));
        CHECK(nic.stats().irq_count == 1ULL);

        uint8_t rx_frame[60]{};
        rx_frame[12] = 0x08U;
        rx_frame[13] = 0x00U;
        nic_hw.inject_rx_frame(nic, std::vector<uint8_t>(rx_frame, rx_frame + sizeof(rx_frame)));
        nic_hw.write_reg32(MMIO_INTERRUPT_STATUS, VIRTIO_MMIO_INT_VRING);
        CHECK(GicV2::dispatch_irq(57U));
        CHECK(nic.stats().irq_count == 3ULL);

        // receive_frame error (-EMSGSIZE) then valid drain
        CHECK(nic.receive_frame(nullptr, sizeof(dummy_buf)) == -EMSGSIZE);
        CHECK(nic.receive_frame(dummy_buf, 10U) == -EMSGSIZE);
        CHECK(nic.receive_frame(dummy_buf, sizeof(dummy_buf)) ==
              static_cast<int>(sizeof(rx_frame)));
        CHECK(nic.poll() == 0U);

        nic.shutdown();
        bus.reset();
    }

    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
}