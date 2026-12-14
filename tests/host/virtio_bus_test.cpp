// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/irq/gicv2.hpp"
#include "drivers/virtio/SplitVirtqueue.hpp"
#include "drivers/virtio/VirtioMmioBus.hpp"
#include "drivers/virtio/VirtioMmioTransport.hpp"
#include "drivers/virtio/virtio_blk.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>

namespace {

using namespace Kernel::Drivers::Virtio;
using namespace Kernel::Drivers::IRQ;

constexpr size_t MMIO_MAGIC_VALUE = 0x000U;
constexpr size_t MMIO_VERSION = 0x004U;
constexpr size_t MMIO_DEVICE_ID = 0x008U;
constexpr size_t MMIO_VENDOR_ID = 0x00CU;
constexpr size_t MMIO_DEVICE_FEATURES = 0x010U;
constexpr size_t MMIO_QUEUE_SEL = 0x030U;
constexpr size_t MMIO_QUEUE_NUM_MAX = 0x034U;
constexpr size_t MMIO_QUEUE_READY = 0x044U;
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

class SimulatedMmioSlotDevice {
  public:
    SimulatedMmioSlotDevice(uint32_t device_id, uint32_t vendor_id, uint64_t features,
                            uint16_t max_queue_size = 32U, uint64_t blk_sectors = 16ULL)
        : m_paddr(Kernel::MM::alloc_frame()) {
        REQUIRE(m_paddr != 0U);
        m_regs = reinterpret_cast<volatile uint8_t*>(Kernel::MM::phys_to_virt(m_paddr));
        std::memset(const_cast<uint8_t*>(m_regs), 0, HostTest::SIM_PAGE_SIZE);

        write_reg32(MMIO_MAGIC_VALUE, VIRTIO_MMIO_MAGIC);
        write_reg32(MMIO_VERSION, VIRTIO_MMIO_VERSION_MODERN);
        write_reg32(MMIO_DEVICE_ID, device_id);
        write_reg32(MMIO_VENDOR_ID, vendor_id);
        write_reg32(MMIO_DEVICE_FEATURES, static_cast<uint32_t>(features >> 32U));
        write_reg32(MMIO_QUEUE_NUM_MAX, max_queue_size);
        write_reg32(MMIO_CONFIG + 0U, static_cast<uint32_t>(blk_sectors & 0xFFFFFFFFULL));
        write_reg32(MMIO_CONFIG + 4U, static_cast<uint32_t>(blk_sectors >> 32U));
    }

    ~SimulatedMmioSlotDevice() noexcept {
        if (m_paddr != 0U) {
            Kernel::MM::free_frame(m_paddr);
        }
    }

    SimulatedMmioSlotDevice(const SimulatedMmioSlotDevice&) = delete;
    SimulatedMmioSlotDevice& operator=(const SimulatedMmioSlotDevice&) = delete;
    SimulatedMmioSlotDevice(SimulatedMmioSlotDevice&&) = delete;
    SimulatedMmioSlotDevice& operator=(SimulatedMmioSlotDevice&&) = delete;

    [[nodiscard]] uintptr_t paddr() const noexcept { return m_paddr; }

    [[nodiscard]] uint32_t read_reg32(size_t offset) const noexcept {
        return *reinterpret_cast<const volatile uint32_t*>(m_regs + offset);
    }

    void write_reg32(size_t offset, uint32_t val) noexcept {
        *reinterpret_cast<volatile uint32_t*>(m_regs + offset) = val;
    }

    void reset_queue_ready_latch() noexcept { write_reg32(MMIO_QUEUE_READY, 0U); }

  private:
    uintptr_t m_paddr{0U};
    volatile uint8_t* m_regs{nullptr};
};

struct MockInputDriver {
    explicit MockInputDriver(SimulatedMmioSlotDevice* dev) noexcept : hw(dev) {}

    SimulatedMmioSlotDevice* hw{nullptr};
    SplitVirtqueue eventq;
    SplitVirtqueue statusq;
    uint32_t irq_count{0U};
    uint32_t last_irq{0U};
    uint32_t status_before_driver_ok{0U};
    bool bound{false};

    static void on_irq(uint32_t irq, void* ctx) noexcept {
        auto* const self = static_cast<MockInputDriver*>(ctx);
        if (self != nullptr) {
            ++self->irq_count;
            self->last_irq = irq;
        }
    }

    static bool bind_fn(VirtioMmioSlot& slot, void* ctx) noexcept {
        auto* const self = static_cast<MockInputDriver*>(ctx);
        if (self == nullptr || !slot.begin_binding(VIRTIO_F_VERSION_1)) {
            return false;
        }
        if (self->hw != nullptr) {
            self->hw->reset_queue_ready_latch();
        }
        if (!slot.configure_queue(0U, self->eventq, 16U)) {
            slot.fail_binding();
            return false;
        }
        // Passive host MMIO buffer does not bank QueueReady per QueueSel; clear latch for queue 1
        if (self->hw != nullptr) {
            self->hw->reset_queue_ready_latch();
        }
        if (!slot.configure_queue(1U, self->statusq, 16U)) {
            self->eventq.destroy();
            slot.fail_binding();
            return false;
        }
        if (!slot.register_irq(&MockInputDriver::on_irq, self)) {
            self->statusq.destroy();
            self->eventq.destroy();
            slot.fail_binding();
            return false;
        }
        self->status_before_driver_ok = slot.transport().status();
        slot.complete_binding();
        self->bound = true;
        return true;
    }

    void cleanup() noexcept {
        statusq.destroy();
        eventq.destroy();
        bound = false;
    }
};

void init_bus_test_env(SimulatedGic& gic) noexcept {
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

TEST_CASE("VirtioMmioBus discovers multiple device IDs, binds by ID, and routes IRQs",
          "[virtio][bus]") {
    SimulatedGic gic{};
    init_bus_test_env(gic);
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();

    {
        SimulatedMmioSlotDevice net_slot(VIRTIO_DEV_ID_NET, 0x554D4551U, VIRTIO_F_VERSION_1, 32U);
        SimulatedMmioSlotDevice blk_slot(VIRTIO_DEV_ID_BLK, 0x554D4551U, VIRTIO_F_VERSION_1, 64U,
                                         64ULL);
        SimulatedMmioSlotDevice input_slot(VIRTIO_DEV_ID_INPUT, 0x554D4551U, VIRTIO_F_VERSION_1,
                                           16U);

        // Unused slot with DEVICE_ID == 0 must be ignored during slot registration
        SimulatedMmioSlotDevice empty_slot(VIRTIO_DEV_ID_INVALID, 0x554D4551U, VIRTIO_F_VERSION_1,
                                           16U);

        auto& bus = VirtioMmioBus::instance();
        CHECK(bus.register_slot(VirtioMmioSlotConfig{
            .base_paddr = net_slot.paddr(),
            .spi_irq = 48U,
            .irq_trigger = IrqTriggerMode::EdgeRising,
        }));
        CHECK(bus.register_slot(VirtioMmioSlotConfig{
            .base_paddr = blk_slot.paddr(),
            .spi_irq = 49U,
            .irq_trigger = IrqTriggerMode::EdgeRising,
        }));
        CHECK(bus.register_slot(VirtioMmioSlotConfig{
            .base_paddr = input_slot.paddr(),
            .spi_irq = 50U,
            .irq_trigger = IrqTriggerMode::LevelHigh,
        }));
        CHECK_FALSE(bus.register_slot(VirtioMmioSlotConfig{
            .base_paddr = empty_slot.paddr(),
            .spi_irq = 51U,
        }));

        // Duplicate registration of an existing base_paddr is idempotent
        CHECK(bus.register_slot(VirtioMmioSlotConfig{
            .base_paddr = blk_slot.paddr(),
            .spi_irq = 49U,
        }));

        CHECK(bus.slot_count() == 3U);
        CHECK(bus.active_device_count() == 3U);
        CHECK(bus.bound_device_count() == 0U);
        CHECK(bus.count_devices(VIRTIO_DEV_ID_NET) == 1U);
        CHECK(bus.count_devices(VIRTIO_DEV_ID_BLK) == 1U);
        CHECK(bus.count_devices(VIRTIO_DEV_ID_INPUT) == 1U);

        // Discovered slots must remain in reset (not DRIVER_OK) until a driver binds them
        CHECK(net_slot.read_reg32(MMIO_STATUS) == VIRTIO_STATUS_RESET);
        CHECK(blk_slot.read_reg32(MMIO_STATUS) == VIRTIO_STATUS_RESET);
        CHECK(input_slot.read_reg32(MMIO_STATUS) == VIRTIO_STATUS_RESET);

        // Bind VirtioBlkDevice by device ID
        VirtioBlkDevice blk_dev{};
        REQUIRE(bus.bind_device(VIRTIO_DEV_ID_BLK, &VirtioBlkDevice::bind_from_bus, &blk_dev));
        CHECK(blk_dev.is_initialized());
        CHECK(blk_dev.sector_count() == 64ULL);
        CHECK(blk_dev.spi_irq() == 49U);
        CHECK(bus.bound_device_count() == 1U);
        CHECK((blk_slot.read_reg32(MMIO_STATUS) & VIRTIO_STATUS_DRIVER_OK) != 0U);
        CHECK(GicV2::has_handler(49U));

        // Attempting to bind a second block driver fails cleanly because the single slot is claimed
        VirtioBlkDevice second_blk{};
        CHECK_FALSE(
            bus.bind_device(VIRTIO_DEV_ID_BLK, &VirtioBlkDevice::bind_from_bus, &second_blk));
        CHECK_FALSE(second_blk.is_initialized());

        // Bind multi-queue MockInputDriver by VIRTIO_DEV_ID_INPUT and verify spec transitions
        MockInputDriver input_drv{&input_slot};
        REQUIRE(bus.bind_device(VIRTIO_DEV_ID_INPUT, &MockInputDriver::bind_fn, &input_drv));
        CHECK(input_drv.bound);
        CHECK(bus.bound_device_count() == 2U);
        CHECK((input_drv.status_before_driver_ok & VIRTIO_STATUS_FEATURES_OK) != 0U);
        CHECK((input_drv.status_before_driver_ok & VIRTIO_STATUS_DRIVER_OK) == 0U);
        CHECK((input_slot.read_reg32(MMIO_STATUS) & VIRTIO_STATUS_DRIVER_OK) != 0U);
        CHECK(input_slot.read_reg32(MMIO_QUEUE_SEL) == 1U);
        CHECK(input_drv.eventq.queue_size() == 16U);
        CHECK(input_drv.statusq.queue_size() == 16U);

        // Dispatch SPI 50 via GICv2 and verify routing to MockInputDriver
        REQUIRE(GicV2::has_handler(50U));
        CHECK(GicV2::dispatch_irq(50U));
        CHECK(input_drv.irq_count == 1U);
        CHECK(input_drv.last_irq == 50U);

        // Unbound VIRTIO_DEV_ID_NET remains untouched and available
        VirtioMmioSlot* const net_handle = bus.find_unbound_by_device_id(VIRTIO_DEV_ID_NET);
        REQUIRE(net_handle != nullptr);
        CHECK(net_handle->base_paddr() == net_slot.paddr());
        CHECK(net_slot.read_reg32(MMIO_STATUS) == VIRTIO_STATUS_RESET);

        // Clean teardown releases all driver PFA frames and GIC handlers
        blk_dev.shutdown();
        if (auto* const in_slot = bus.find_slot_by_paddr(input_slot.paddr()); in_slot != nullptr) {
            in_slot->unbind();
        }
        input_drv.cleanup();
        CHECK(bus.bound_device_count() == 0U);
        CHECK_FALSE(GicV2::has_handler(49U));
        CHECK_FALSE(GicV2::has_handler(50U));

        bus.reset();
    }

    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
}

TEST_CASE("VirtioMmioBus rolls back failed driver bindings and rejects legacy devices",
          "[virtio][bus][errors]") {
    SimulatedGic gic{};
    init_bus_test_env(gic);
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();

    {
        // Device missing VIRTIO_F_VERSION_1 fails feature negotiation cleanly
        SimulatedMmioSlotDevice legacy_features_slot(VIRTIO_DEV_ID_GPU, 0x554D4551U, 0ULL, 16U);
        auto& bus = VirtioMmioBus::instance();
        REQUIRE(bus.register_slot(VirtioMmioSlotConfig{
            .base_paddr = legacy_features_slot.paddr(),
            .spi_irq = 52U,
        }));

        MockInputDriver gpu_stub{&legacy_features_slot};
        CHECK_FALSE(bus.bind_device(VIRTIO_DEV_ID_GPU, &MockInputDriver::bind_fn, &gpu_stub));
        CHECK_FALSE(gpu_stub.bound);
        CHECK(bus.bound_device_count() == 0U);
        CHECK_FALSE(GicV2::has_handler(52U));
        CHECK(legacy_features_slot.read_reg32(MMIO_STATUS) == VIRTIO_STATUS_RESET);

        bus.reset();
    }

    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
}

TEST_CASE("VirtioMmioBus covers bind_all, slot lookups, discover, and error guards",
          "[virtio][bus][edge]") {
    SimulatedGic gic{};
    init_bus_test_env(gic);
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();

    {
        auto& bus = VirtioMmioBus::instance();
        const auto& cbus = bus;

        // Invalid guards
        CHECK_FALSE(bus.register_slot(VirtioMmioSlotConfig{.base_paddr = 0U, .spi_irq = 48U}));
        CHECK_FALSE(bus.bind_device(VIRTIO_DEV_ID_INVALID, &MockInputDriver::bind_fn, nullptr));
        CHECK_FALSE(bus.bind_device(VIRTIO_DEV_ID_NET, nullptr, nullptr));
        CHECK(bus.bind_all(VIRTIO_DEV_ID_INVALID, &MockInputDriver::bind_fn, nullptr) == 0U);
        CHECK(bus.bind_all(VIRTIO_DEV_ID_NET, nullptr, nullptr) == 0U);
        CHECK(bus.slot_at(0U) == nullptr);
        CHECK(cbus.slot_at(0U) == nullptr);
        CHECK(bus.find_slot_by_paddr(0x12345000ULL) == nullptr);
        CHECK(bus.find_unbound_by_device_id(VIRTIO_DEV_ID_NET) == nullptr);

        // Device ID names
        CHECK(std::strcmp(virtio_device_id_name(VIRTIO_DEV_ID_NET), "virtio-net") == 0);
        CHECK(std::strcmp(virtio_device_id_name(VIRTIO_DEV_ID_BLK), "virtio-blk") == 0);
        CHECK(std::strcmp(virtio_device_id_name(VIRTIO_DEV_ID_CONSOLE), "virtio-console") == 0);
        CHECK(std::strcmp(virtio_device_id_name(VIRTIO_DEV_ID_RNG), "virtio-rng") == 0);
        CHECK(std::strcmp(virtio_device_id_name(VIRTIO_DEV_ID_GPU), "virtio-gpu") == 0);
        CHECK(std::strcmp(virtio_device_id_name(VIRTIO_DEV_ID_INPUT), "virtio-input") == 0);
        CHECK(std::strcmp(virtio_device_id_name(9999U), "virtio-unknown") == 0);

        // Slot-level error guards and bind_all across multiple slots
        SimulatedMmioSlotDevice dev_ok(VIRTIO_DEV_ID_INPUT, 0x554D4551U, VIRTIO_F_VERSION_1, 1024U);
        SimulatedMmioSlotDevice dev_fail(VIRTIO_DEV_ID_INPUT, 0x554D4551U, 0ULL, 16U);

        REQUIRE(bus.register_slot(VirtioMmioSlotConfig{
            .base_paddr = dev_ok.paddr(),
            .spi_irq = 53U,
        }));
        REQUIRE(bus.register_slot(VirtioMmioSlotConfig{
            .base_paddr = dev_fail.paddr(),
            .spi_irq = 54U,
        }));

        CHECK(bus.slot_at(0U) != nullptr);
        CHECK(cbus.slot_at(0U) != nullptr);
        CHECK(bus.slot_at(99U) == nullptr);
        CHECK(cbus.slot_at(99U) == nullptr);

        VirtioMmioSlot* const slot0 = bus.slot_at(0U);
        REQUIRE(slot0 != nullptr);
        SplitVirtqueue tmp_vq{};
        CHECK_FALSE(slot0->configure_queue(0U, tmp_vq, 16U));                // not bound yet
        CHECK_FALSE(slot0->register_irq(&MockInputDriver::on_irq, nullptr)); // not bound yet

        MockInputDriver drv_ok{&dev_ok};
        CHECK(bus.bind_all(VIRTIO_DEV_ID_INPUT, &MockInputDriver::bind_fn, &drv_ok) == 1U);
        CHECK(drv_ok.bound);
        CHECK_FALSE(slot0->begin_binding(VIRTIO_F_VERSION_1)); // already bound
        CHECK_FALSE(slot0->configure_queue(0U, tmp_vq, 0U));   // preferred size 0
        CHECK_FALSE(slot0->register_irq(nullptr, nullptr));    // null handler
        // Re-registering IRQ unregisters previous handler cleanly
        CHECK(slot0->register_irq(&MockInputDriver::on_irq, &drv_ok));

        slot0->unbind();
        drv_ok.cleanup();
        bus.reset();

        // Discover fallback path (dtb_paddr == 0) + idempotent second call
        const size_t found = bus.discover(0U);
        CHECK(bus.discover(0U) == found);
        bus.reset();
    }

    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
}