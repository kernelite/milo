// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/irq/gicv2.hpp"
#include "drivers/virtio/SplitVirtqueue.hpp"
#include "drivers/virtio/VirtioMmioBus.hpp"
#include "drivers/virtio/VirtioMmioTransport.hpp"
#include "drivers/virtio/virtio_input.hpp"
#include "input/InputEvent.hpp"
#include "input/InputQueue.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "uapi/input.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>
#include <string_view>
#include <vector>

namespace {

using namespace Kernel::Drivers::Virtio;
using namespace Kernel::Drivers::IRQ;
using namespace Kernel::Input;

constexpr size_t MMIO_MAGIC_VALUE = 0x000U;
constexpr size_t MMIO_VERSION = 0x004U;
constexpr size_t MMIO_DEVICE_ID = 0x008U;
constexpr size_t MMIO_VENDOR_ID = 0x00CU;
constexpr size_t MMIO_DEVICE_FEATURES = 0x010U;
constexpr size_t MMIO_QUEUE_NUM_MAX = 0x034U;
constexpr size_t MMIO_QUEUE_READY = 0x044U;
constexpr size_t MMIO_INTERRUPT_STATUS = 0x060U;
constexpr size_t MMIO_INTERRUPT_ACK = 0x064U;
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

class SimulatedVirtioInputBackend final {
  public:
    SimulatedVirtioInputBackend(std::string_view name, uint16_t product_id, bool is_tablet,
                                uint16_t max_queue_size = 16U)
        : m_paddr(Kernel::MM::alloc_frame()), m_name(name), m_is_tablet(is_tablet) {
        REQUIRE(m_paddr != 0U);
        m_regs = reinterpret_cast<volatile uint8_t*>(Kernel::MM::phys_to_virt(m_paddr));
        std::memset(const_cast<uint8_t*>(m_regs), 0, HostTest::SIM_PAGE_SIZE);

        write_reg32(MMIO_MAGIC_VALUE, VIRTIO_MMIO_MAGIC);
        write_reg32(MMIO_VERSION, VIRTIO_MMIO_VERSION_MODERN);
        write_reg32(MMIO_DEVICE_ID, VIRTIO_DEV_ID_INPUT);
        write_reg32(MMIO_VENDOR_ID, 0x554D4551U);
        write_reg32(MMIO_DEVICE_FEATURES, static_cast<uint32_t>(VIRTIO_F_VERSION_1 >> 32U));
        write_reg32(MMIO_QUEUE_NUM_MAX, max_queue_size);

        m_dev_ids = VirtioInputDevIds{
            .bustype = 0x0006U,
            .vendor = 0x0627U,
            .product = product_id,
            .version = 0x0001U,
        };
        m_abs_x = VirtioInputAbsInfo{
            .min = 0U,
            .max = 32767U,
            .fuzz = 0U,
            .flat = 0U,
            .res = 0U,
        };
        m_abs_y = VirtioInputAbsInfo{
            .min = 0U,
            .max = 32767U,
            .fuzz = 0U,
            .flat = 0U,
            .res = 0U,
        };
    }

    ~SimulatedVirtioInputBackend() noexcept {
        if (m_paddr != 0U) {
            Kernel::MM::free_frame(m_paddr);
        }
    }

    SimulatedVirtioInputBackend(const SimulatedVirtioInputBackend&) = delete;
    SimulatedVirtioInputBackend& operator=(const SimulatedVirtioInputBackend&) = delete;
    SimulatedVirtioInputBackend(SimulatedVirtioInputBackend&&) = delete;
    SimulatedVirtioInputBackend& operator=(SimulatedVirtioInputBackend&&) = delete;

    void attach(VirtioInputDevice& dev) noexcept {
        dev.set_host_callbacks(&SimulatedVirtioInputBackend::on_config_select,
                               &SimulatedVirtioInputBackend::on_notify, this);
    }

    [[nodiscard]] uintptr_t paddr() const noexcept { return m_paddr; }
    [[nodiscard]] size_t notify_count() const noexcept { return m_notify_count; }

    void reset_queue_ready_latch() noexcept { write_reg32(MMIO_QUEUE_READY, 0U); }

    [[nodiscard]] uint32_t read_reg32(size_t offset) const noexcept {
        return *reinterpret_cast<const volatile uint32_t*>(m_regs + offset);
    }

    void write_reg32(size_t offset, uint32_t val) noexcept {
        *reinterpret_cast<volatile uint32_t*>(m_regs + offset) = val;
    }

    // Simulates hypervisor consuming the next available eventq descriptor, writing a
    // VirtioInputEvent into it, advancing the Used Ring, and asserting VIRTIO_MMIO_INT_VRING.
    void inject_device_events(VirtioInputDevice& dev, const std::vector<VirtioInputEvent>& events) {
        SplitVirtqueue& vq = dev.event_queue();
        const VringDesc* const descs = vq.desc_table();
        const VringAvailHeader* const avail_hdr = vq.avail_header();
        const uint16_t* const avail_ring = vq.avail_ring();
        VringUsedHeader* const used_hdr = vq.used_header();
        VringUsedElem* const used_ring = vq.used_ring();
        const uint16_t qsz = vq.queue_size();

        for (const VirtioInputEvent& ev : events) {
            REQUIRE(m_last_avail_idx != avail_hdr->idx);
            const uint16_t head = avail_ring[m_last_avail_idx % qsz];
            const VringDesc& desc = descs[head];
            REQUIRE((desc.flags & VRING_DESC_F_WRITE) != 0U);
            REQUIRE(desc.len >= sizeof(VirtioInputEvent));

            auto* const dst =
                reinterpret_cast<VirtioInputEvent*>(Kernel::MM::phys_to_virt(desc.addr));
            *dst = ev;

            used_ring[m_used_idx % qsz] = VringUsedElem{
                .id = head,
                .len = sizeof(VirtioInputEvent),
            };
            m_used_idx = static_cast<uint16_t>(m_used_idx + 1U);
            used_hdr->idx = m_used_idx;
            m_last_avail_idx = static_cast<uint16_t>(m_last_avail_idx + 1U);
        }

        write_reg32(MMIO_INTERRUPT_ACK, 0U);
        write_reg32(MMIO_INTERRUPT_STATUS, VIRTIO_MMIO_INT_VRING);
        dev.handle_irq();
        CHECK(read_reg32(MMIO_INTERRUPT_ACK) == VIRTIO_MMIO_INT_VRING);
        CHECK(read_reg32(MMIO_INTERRUPT_STATUS) == 0U);
    }

  private:
    static void on_config_select(VirtioMmioTransport& /*transport*/, uint8_t select, uint8_t subsel,
                                 void* ctx) noexcept {
        auto* const self = static_cast<SimulatedVirtioInputBackend*>(ctx);
        if (self != nullptr) {
            self->populate_config(select, subsel);
        }
    }

    static void on_notify(VirtioInputDevice& /*dev*/, uint32_t queue_idx, void* ctx) noexcept {
        auto* const self = static_cast<SimulatedVirtioInputBackend*>(ctx);
        if (self != nullptr && queue_idx == VIRTIO_INPUT_EVENTQ_IDX) {
            ++self->m_notify_count;
            self->reset_queue_ready_latch();
            const uint32_t acked = self->read_reg32(MMIO_INTERRUPT_ACK);
            if (acked != 0U) {
                self->write_reg32(MMIO_INTERRUPT_STATUS,
                                  self->read_reg32(MMIO_INTERRUPT_STATUS) & ~acked);
            }
        }
    }

    void populate_config(uint8_t select, uint8_t subsel) noexcept {
        auto* const cfg = const_cast<uint8_t*>(m_regs + MMIO_CONFIG);
        std::memset(cfg + VIRTIO_INPUT_CFG_SIZE_OFF, 0,
                    VIRTIO_INPUT_CFG_MAX_DATA + (VIRTIO_INPUT_CFG_DATA_OFF - 2U));

        if (select == VIRTIO_INPUT_CFG_ID_NAME) {
            const auto sz = static_cast<uint8_t>(m_name.size());
            cfg[VIRTIO_INPUT_CFG_SIZE_OFF] = sz;
            std::memcpy(cfg + VIRTIO_INPUT_CFG_DATA_OFF, m_name.data(), sz);
            return;
        }

        if (select == VIRTIO_INPUT_CFG_ID_DEVIDS) {
            cfg[VIRTIO_INPUT_CFG_SIZE_OFF] = sizeof(VirtioInputDevIds);
            std::memcpy(cfg + VIRTIO_INPUT_CFG_DATA_OFF, &m_dev_ids, sizeof(m_dev_ids));
            return;
        }

        if (select == VIRTIO_INPUT_CFG_EV_BITS) {
            if (subsel == Kernel::UAPI::EV_KEY) {
                cfg[VIRTIO_INPUT_CFG_SIZE_OFF] = 8U;
                cfg[VIRTIO_INPUT_CFG_DATA_OFF] = 0xFFU;
            } else if (m_is_tablet && subsel == Kernel::UAPI::EV_ABS) {
                cfg[VIRTIO_INPUT_CFG_SIZE_OFF] = 4U;
                cfg[VIRTIO_INPUT_CFG_DATA_OFF] = 0x03U; // ABS_X | ABS_Y
            }
            return;
        }

        if (select == VIRTIO_INPUT_CFG_ABS_INFO && m_is_tablet) {
            if (subsel == Kernel::UAPI::ABS_X) {
                cfg[VIRTIO_INPUT_CFG_SIZE_OFF] = sizeof(VirtioInputAbsInfo);
                std::memcpy(cfg + VIRTIO_INPUT_CFG_DATA_OFF, &m_abs_x, sizeof(m_abs_x));
            } else if (subsel == Kernel::UAPI::ABS_Y) {
                cfg[VIRTIO_INPUT_CFG_SIZE_OFF] = sizeof(VirtioInputAbsInfo);
                std::memcpy(cfg + VIRTIO_INPUT_CFG_DATA_OFF, &m_abs_y, sizeof(m_abs_y));
            }
        }
    }

    uintptr_t m_paddr{0U};
    volatile uint8_t* m_regs{nullptr};
    std::string_view m_name;
    bool m_is_tablet{false};
    VirtioInputDevIds m_dev_ids{};
    VirtioInputAbsInfo m_abs_x{};
    VirtioInputAbsInfo m_abs_y{};
    uint16_t m_last_avail_idx{0U};
    uint16_t m_used_idx{0U};
    size_t m_notify_count{0U};
};

void init_input_test_env(SimulatedGic& gic) noexcept {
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
    InputQueue::instance().reset();
}

} // namespace

TEST_CASE("VirtioInputDevice queries config, pre-populates eventq, and translates keyboard/tablet "
          "events",
          "[virtio][input]") {
    SimulatedGic gic{};
    init_input_test_env(gic);
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();

    {
        SimulatedVirtioInputBackend kbd_hw("QEMU Virtio Keyboard", 0x0001U, /*is_tablet=*/false,
                                           16U);
        SimulatedVirtioInputBackend tab_hw("QEMU Virtio Tablet", 0x0002U, /*is_tablet=*/true, 16U);

        auto& bus = VirtioMmioBus::instance();
        REQUIRE(bus.register_slot(VirtioMmioSlotConfig{
            .base_paddr = kbd_hw.paddr(),
            .spi_irq = 53U,
            .irq_trigger = IrqTriggerMode::EdgeRising,
        }));
        REQUIRE(bus.register_slot(VirtioMmioSlotConfig{
            .base_paddr = tab_hw.paddr(),
            .spi_irq = 54U,
            .irq_trigger = IrqTriggerMode::EdgeRising,
        }));

        VirtioInputDevice kbd_dev{};
        kbd_hw.attach(kbd_dev);
        VirtioMmioSlot* const kbd_slot = bus.find_slot_by_paddr(kbd_hw.paddr());
        REQUIRE(kbd_slot != nullptr);
        kbd_hw.reset_queue_ready_latch();
        REQUIRE(kbd_dev.bind(*kbd_slot, 8U, nullptr, /*bind_status_queue=*/false));

        CHECK(kbd_dev.is_initialized());
        CHECK(kbd_dev.device_kind() == InputDeviceKind::Keyboard);
        CHECK(std::string_view(kbd_dev.device_name()) == "QEMU Virtio Keyboard");
        CHECK(kbd_dev.device_ids().product == 0x0001U);
        CHECK(kbd_dev.supports_ev_type(Kernel::UAPI::EV_KEY));
        CHECK_FALSE(kbd_dev.supports_ev_type(Kernel::UAPI::EV_ABS));
        CHECK(kbd_dev.event_buffer_count() == 8U);
        CHECK(kbd_dev.event_queue().avail_idx() == 8U);
        CHECK(kbd_dev.event_queue().num_free() == 0U);
        CHECK(GicV2::has_handler(53U));

        VirtioInputDevice tab_dev{};
        tab_hw.attach(tab_dev);
        VirtioMmioSlot* const tab_slot = bus.find_slot_by_paddr(tab_hw.paddr());
        REQUIRE(tab_slot != nullptr);
        tab_hw.reset_queue_ready_latch();
        REQUIRE(tab_dev.bind(*tab_slot, 8U, nullptr, /*bind_status_queue=*/false));

        CHECK(tab_dev.is_initialized());
        CHECK(tab_dev.device_kind() == InputDeviceKind::Tablet);
        CHECK(std::string_view(tab_dev.device_name()) == "QEMU Virtio Tablet");
        CHECK(tab_dev.supports_ev_type(Kernel::UAPI::EV_ABS));
        CHECK(tab_dev.abs_x_info().max == 32767U);
        CHECK(tab_dev.abs_y_info().max == 32767U);
        CHECK(GicV2::has_handler(54U));

        // Inject keyboard press/release + SYN_REPORT into isolated keyboard queue
        kbd_hw.inject_device_events(
            kbd_dev,
            {
                VirtioInputEvent{.type = Kernel::UAPI::EV_KEY,
                                 .code = Kernel::UAPI::KEY_A,
                                 .value = static_cast<uint32_t>(Kernel::UAPI::KEY_VALUE_PRESS)},
                VirtioInputEvent{
                    .type = Kernel::UAPI::EV_SYN, .code = Kernel::UAPI::SYN_REPORT, .value = 0U},
                VirtioInputEvent{.type = Kernel::UAPI::EV_KEY,
                                 .code = Kernel::UAPI::KEY_A,
                                 .value = static_cast<uint32_t>(Kernel::UAPI::KEY_VALUE_RELEASE)},
                VirtioInputEvent{
                    .type = Kernel::UAPI::EV_SYN, .code = Kernel::UAPI::SYN_REPORT, .value = 0U},
            });

        // Verify all 4 consumed buffers were replenished back into eventq
        CHECK(kbd_dev.events_processed() == 4ULL);
        CHECK(kbd_dev.event_queue().avail_idx() == 12U);
        CHECK(kbd_dev.event_queue().num_free() == 0U);
        CHECK(InputQueue::instance().empty());

        // Inject tablet absolute pointer coordinates + left click + SYN_REPORT into tablet queue
        tab_hw.inject_device_events(
            tab_dev,
            {
                VirtioInputEvent{
                    .type = Kernel::UAPI::EV_ABS, .code = Kernel::UAPI::ABS_X, .value = 16384U},
                VirtioInputEvent{
                    .type = Kernel::UAPI::EV_ABS, .code = Kernel::UAPI::ABS_Y, .value = 8192U},
                VirtioInputEvent{.type = Kernel::UAPI::EV_KEY,
                                 .code = Kernel::UAPI::BTN_LEFT,
                                 .value = static_cast<uint32_t>(Kernel::UAPI::KEY_VALUE_PRESS)},
                VirtioInputEvent{
                    .type = Kernel::UAPI::EV_SYN, .code = Kernel::UAPI::SYN_REPORT, .value = 0U},
            });

        CHECK(tab_dev.events_processed() == 4ULL);
        CHECK(tab_dev.event_queue().avail_idx() == 12U);
        CHECK(InputQueue::instance().empty());

        // Drain and verify isolated keyboard stream
        auto& kbd_queue = kbd_dev.event_stream_queue();
        REQUIRE(kbd_queue.size() == 4U);

        InputEvent ev{};
        REQUIRE(kbd_queue.pop(ev));
        CHECK(ev.device_kind == InputDeviceKind::Keyboard);
        CHECK(ev.is_key_press());
        CHECK(ev.code == Kernel::UAPI::KEY_A);

        const linux_input_event linux_ev = ev.to_linux_input_event();
        CHECK(linux_ev.type == Kernel::UAPI::EV_KEY);
        CHECK(linux_ev.code == Kernel::UAPI::KEY_A);
        CHECK(linux_ev.value == Kernel::UAPI::KEY_VALUE_PRESS);

        REQUIRE(kbd_queue.pop(ev));
        CHECK(ev.kind == InputEventKind::Sync);

        REQUIRE(kbd_queue.pop(ev));
        CHECK(ev.is_key_release());
        CHECK(ev.code == Kernel::UAPI::KEY_A);

        REQUIRE(kbd_queue.pop(ev));
        CHECK(ev.kind == InputEventKind::Sync);
        CHECK(kbd_queue.empty());

        // Drain and verify isolated tablet stream
        auto& tab_queue = tab_dev.event_stream_queue();
        REQUIRE(tab_queue.size() == 4U);

        REQUIRE(tab_queue.pop(ev));
        CHECK(ev.device_kind == InputDeviceKind::Tablet);
        CHECK(ev.kind == InputEventKind::AbsoluteAxis);
        CHECK(ev.code == Kernel::UAPI::ABS_X);
        CHECK(ev.value == 16384);

        REQUIRE(tab_queue.pop(ev));
        CHECK(ev.kind == InputEventKind::AbsoluteAxis);
        CHECK(ev.code == Kernel::UAPI::ABS_Y);
        CHECK(ev.value == 8192);

        REQUIRE(tab_queue.pop(ev));
        CHECK(ev.is_pointer_button());
        CHECK(ev.is_key_press());
        CHECK(ev.code == Kernel::UAPI::BTN_LEFT);

        REQUIRE(tab_queue.pop(ev));
        CHECK(ev.kind == InputEventKind::Sync);
        CHECK(tab_queue.empty());

        kbd_dev.shutdown();
        tab_dev.shutdown();
        CHECK_FALSE(GicV2::has_handler(53U));
        CHECK_FALSE(GicV2::has_handler(54U));
        bus.reset();
    }

    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
}

TEST_CASE("InputQueue ring wrap-around drops oldest event on overflow without losing newest",
          "[input][queue]") {
    InputQueue& queue = InputQueue::instance();
    queue.reset();

    for (size_t idx = 0U; idx < INPUT_QUEUE_CAPACITY + 5U; ++idx) {
        queue.push(InputEvent{
            .timestamp_ns = static_cast<uint64_t>(idx),
            .device_id = 0U,
            .device_kind = InputDeviceKind::Keyboard,
            .kind = InputEventKind::Key,
            .raw_type = Kernel::UAPI::EV_KEY,
            .code = static_cast<uint16_t>(idx),
            .value = 1,
        });
    }

    CHECK(queue.size() == INPUT_QUEUE_CAPACITY);
    CHECK(queue.dropped_count() == 5ULL);

    InputEvent first{};
    REQUIRE(queue.pop(first));
    CHECK(first.code == 5U);

    // drain() edge cases and batching
    CHECK(queue.drain(nullptr, 4U) == 0U);
    InputEvent batch[4]{};
    CHECK(queue.drain(batch, 0U) == 0U);
    CHECK(queue.drain(batch, 4U) == 4U);
    CHECK(batch[0].code == 6U);

    // pop_blocking() when non-empty, when empty with nonblock=true, and with null current process
    InputEvent blocked_ev{};
    REQUIRE(queue.pop_blocking(blocked_ev, true));
    CHECK(blocked_ev.code == 10U);

    queue.reset();
    CHECK_FALSE(queue.pop_blocking(blocked_ev, true));
    CHECK_FALSE(queue.pop_blocking(blocked_ev, false));
}

TEST_CASE("VirtioInputDevice IRQ dispatch, standalone init, and VirtioMmioTransport edge paths",
          "[virtio][input][transport][edge]") {
    SimulatedGic gic{};
    init_input_test_env(gic);
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();

    {
        // Uninitialized VirtioInputDevice guards
        VirtioInputDevice dev;
        CHECK(dev.poll_events() == 0U);
        dev.handle_irq();
        VirtioInputDevice::irq_trampoline(53U, nullptr);

        // Standalone init() failure on invalid paddr
        CHECK_FALSE(dev.init(0U, 55U));

        // Bind via bus with statusq disabled, then test IRQ dispatch & re-bind
        SimulatedVirtioInputBackend hw("QEMU Virtio Mouse", 0x0001U, /*is_tablet=*/true, 16U);
        auto& bus = VirtioMmioBus::instance();
        REQUIRE(bus.register_slot(VirtioMmioSlotConfig{
            .base_paddr = hw.paddr(),
            .spi_irq = 55U,
        }));
        VirtioMmioSlot* const slot = bus.find_slot_by_paddr(hw.paddr());
        REQUIRE(slot != nullptr);

        hw.attach(dev);
        hw.reset_queue_ready_latch();
        REQUIRE(dev.bind(*slot, 16U, nullptr, /*bind_status_queue=*/false));

        // Dispatch IRQ when ISR == 0 (no-op)
        hw.write_reg32(MMIO_INTERRUPT_STATUS, 0U);
        CHECK(GicV2::dispatch_irq(55U));
        CHECK(dev.irq_count() == 0ULL);

        // Push a key event and dispatch IRQ via GicV2
        hw.inject_device_events(dev, {VirtioInputEvent{
                                         .type = Kernel::UAPI::EV_KEY,
                                         .code = Kernel::UAPI::KEY_A,
                                         .value = 1U,
                                     }});
        hw.write_reg32(MMIO_INTERRUPT_STATUS, VIRTIO_MMIO_INT_VRING);
        CHECK(GicV2::dispatch_irq(55U));
        CHECK(dev.irq_count() == 2ULL);
        CHECK(dev.events_processed() == 1ULL);

        // Re-bind while already initialized exercises shutdown-on-reinit
        hw.reset_queue_ready_latch();
        REQUIRE(dev.bind(*slot, 16U, nullptr, /*bind_status_queue=*/false));
        dev.shutdown();
        bus.reset();

        // VirtioMmioTransport uninitialized & out-of-bounds guards
        VirtioMmioTransport tr;
        CHECK(tr.max_queue_size(0U) == 0U);
        CHECK(tr.read_interrupt_status() == 0U);
        tr.ack_interrupt(1U);
        tr.notify_queue(0U);
        tr.set_driver_ok();
        tr.set_failed();
        CHECK(tr.status() == 0U);
        CHECK(tr.read_config8(0U) == 0U);
        CHECK(tr.read_config32(0U) == 0U);
        CHECK(tr.read_config64(0U) == 0U);
        tr.write_config8(0U, 1U);
        SplitVirtqueue uninit_vq;
        CHECK_FALSE(tr.setup_queue(0U, uninit_vq));
        CHECK_FALSE(tr.init(0U, HostTest::SIM_PAGE_SIZE, VIRTIO_F_VERSION_1));

        // Valid transport init + config64 + out-of-bounds config reads/writes
        REQUIRE(tr.init(hw.paddr(), HostTest::SIM_PAGE_SIZE, VIRTIO_F_VERSION_1));
        CHECK((tr.status() & VIRTIO_STATUS_DRIVER_OK) != 0U);
        (void)tr.read_config64(0U);
        CHECK(tr.read_config8(HostTest::SIM_PAGE_SIZE) == 0U);
        CHECK(tr.read_config32(HostTest::SIM_PAGE_SIZE) == 0U);
        tr.write_config8(HostTest::SIM_PAGE_SIZE, 0xFFU);
        tr.ack_interrupt(0U);
        tr.set_failed();
        tr.reset();
    }

    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
}