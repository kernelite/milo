// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/irq/gicv2.hpp"
#include "drivers/virtio/SplitVirtqueue.hpp"
#include "drivers/virtio/VirtioMmioBus.hpp"
#include "drivers/virtio/VirtioMmioTransport.hpp"
#include "drivers/virtio/virtio_gpu.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <new>
#include <snitch/snitch.hpp>
#include <vector>

namespace {

using namespace Kernel::Drivers::Virtio;
using namespace Kernel::Drivers::IRQ;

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

struct RecordedGpuCmd {
    uint32_t type{0U};
    uint32_t resource_id{0U};
    uint32_t scanout_id{0U};
    uint32_t format{0U};
    uint32_t width{0U};
    uint32_t height{0U};
    uint32_t nr_entries{0U};
    uint64_t offset{0ULL};
    virtio_gpu_rect rect{};
    std::vector<virtio_gpu_mem_entry> mem_entries;
};

class SimulatedVirtioGpuBackend final {
  public:
    SimulatedVirtioGpuBackend(uint32_t mode_w, uint32_t mode_h, uint32_t mode_enabled,
                              uint16_t max_queue_size = 32U)
        : m_paddr(Kernel::MM::alloc_frame()), m_mode_w(mode_w), m_mode_h(mode_h),
          m_mode_enabled(mode_enabled) {
        REQUIRE(m_paddr != 0U);
        m_regs = reinterpret_cast<volatile uint8_t*>(Kernel::MM::phys_to_virt(m_paddr));
        std::memset(const_cast<uint8_t*>(m_regs), 0, HostTest::SIM_PAGE_SIZE);

        write_reg32(MMIO_MAGIC_VALUE, VIRTIO_MMIO_MAGIC);
        write_reg32(MMIO_VERSION, VIRTIO_MMIO_VERSION_MODERN);
        write_reg32(MMIO_DEVICE_ID, VIRTIO_DEV_ID_GPU);
        write_reg32(MMIO_VENDOR_ID, 0x554D4551U);
        write_reg32(MMIO_DEVICE_FEATURES, static_cast<uint32_t>(VIRTIO_F_VERSION_1 >> 32U));
        write_reg32(MMIO_QUEUE_NUM_MAX, max_queue_size);
    }

    ~SimulatedVirtioGpuBackend() noexcept {
        if (m_paddr != 0U) {
            Kernel::MM::free_frame(m_paddr);
        }
    }

    SimulatedVirtioGpuBackend(const SimulatedVirtioGpuBackend&) = delete;
    SimulatedVirtioGpuBackend& operator=(const SimulatedVirtioGpuBackend&) = delete;
    SimulatedVirtioGpuBackend(SimulatedVirtioGpuBackend&&) = delete;
    SimulatedVirtioGpuBackend& operator=(SimulatedVirtioGpuBackend&&) = delete;

    void attach(VirtioGpuDevice& dev) noexcept {
        dev.set_host_callbacks(&SimulatedVirtioGpuBackend::on_queue_setup,
                               &SimulatedVirtioGpuBackend::on_notify, this);
    }

    [[nodiscard]] uintptr_t paddr() const noexcept { return m_paddr; }
    [[nodiscard]] uint32_t read_reg32(size_t offset) const noexcept {
        return *reinterpret_cast<const volatile uint32_t*>(m_regs + offset);
    }
    void write_reg32(size_t offset, uint32_t val) noexcept {
        *reinterpret_cast<volatile uint32_t*>(m_regs + offset) = val;
    }
    void reset_queue_ready_latch() noexcept { write_reg32(MMIO_QUEUE_READY, 0U); }

    void set_fail_create_2d(bool fail) noexcept { m_fail_create_2d = fail; }
    void set_fail_set_scanout(bool fail) noexcept { m_fail_set_scanout = fail; }
    [[nodiscard]] const std::vector<RecordedGpuCmd>& commands() const noexcept { return m_cmds; }

  private:
    static void on_queue_setup(VirtioGpuDevice& /*dev*/, uint32_t /*queue_idx*/,
                               void* ctx) noexcept {
        auto* const self = static_cast<SimulatedVirtioGpuBackend*>(ctx);
        if (self != nullptr) {
            self->reset_queue_ready_latch();
        }
    }

    static void on_notify(VirtioGpuDevice& dev, uint32_t queue_idx, void* ctx) noexcept {
        auto* const self = static_cast<SimulatedVirtioGpuBackend*>(ctx);
        if (self != nullptr && queue_idx == VIRTIO_GPU_CONTROLQ_IDX) {
            self->process_controlq(dev);
        }
    }

    void process_controlq(VirtioGpuDevice& dev) {
        SplitVirtqueue& vq = dev.control_queue();
        const VringDesc* const descs = vq.desc_table();
        const VringAvailHeader* const avail_hdr = vq.avail_header();
        const uint16_t* const avail_ring = vq.avail_ring();
        VringUsedHeader* const used_hdr = vq.used_header();
        VringUsedElem* const used_ring = vq.used_ring();
        const uint16_t qsz = vq.queue_size();

        while (m_last_avail != avail_hdr->idx) {
            const uint16_t head = avail_ring[m_last_avail % qsz];
            const VringDesc& d0 = descs[head];
            REQUIRE((d0.flags & VRING_DESC_F_NEXT) != 0U);
            REQUIRE((d0.flags & VRING_DESC_F_WRITE) == 0U);
            REQUIRE(d0.len >= sizeof(virtio_gpu_ctrl_hdr));

            const auto* const req_hdr =
                reinterpret_cast<const virtio_gpu_ctrl_hdr*>(Kernel::MM::phys_to_virt(d0.addr));

            RecordedGpuCmd rec{.type = req_hdr->type, .mem_entries = {}};
            uint16_t resp_desc_idx = d0.next;

            if (req_hdr->type == VIRTIO_GPU_CMD_GET_DISPLAY_INFO) {
                REQUIRE(d0.len == sizeof(virtio_gpu_ctrl_hdr));
                const VringDesc& d_resp = descs[resp_desc_idx];
                REQUIRE((d_resp.flags & VRING_DESC_F_WRITE) != 0U);
                REQUIRE(d_resp.len == sizeof(virtio_gpu_resp_display_info));

                auto* const resp =
                    new (reinterpret_cast<void*>(Kernel::MM::phys_to_virt(d_resp.addr)))
                        virtio_gpu_resp_display_info{};
                resp->hdr.type = VIRTIO_GPU_RESP_OK_DISPLAY_INFO;
                resp->pmodes[0] = virtio_gpu_display_one{
                    .r = virtio_gpu_rect{.x = 0U, .y = 0U, .width = m_mode_w, .height = m_mode_h},
                    .enabled = m_mode_enabled,
                    .flags = 0U,
                };
            } else if (req_hdr->type == VIRTIO_GPU_CMD_RESOURCE_CREATE_2D) {
                REQUIRE(d0.len == sizeof(virtio_gpu_resource_create_2d));
                const auto* const cmd = reinterpret_cast<const virtio_gpu_resource_create_2d*>(
                    Kernel::MM::phys_to_virt(d0.addr));
                rec.resource_id = cmd->resource_id;
                rec.format = cmd->format;
                rec.width = cmd->width;
                rec.height = cmd->height;

                const VringDesc& d_resp = descs[resp_desc_idx];
                auto* const resp =
                    reinterpret_cast<virtio_gpu_ctrl_hdr*>(Kernel::MM::phys_to_virt(d_resp.addr));
                resp->type = m_fail_create_2d ? VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY
                                              : VIRTIO_GPU_RESP_OK_NODATA;
            } else if (req_hdr->type == VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING) {
                REQUIRE(d0.len == sizeof(virtio_gpu_resource_attach_backing));
                const auto* const cmd = reinterpret_cast<const virtio_gpu_resource_attach_backing*>(
                    Kernel::MM::phys_to_virt(d0.addr));
                rec.resource_id = cmd->resource_id;
                rec.nr_entries = cmd->nr_entries;

                const VringDesc& d_entries = descs[d0.next];
                REQUIRE((d_entries.flags & VRING_DESC_F_NEXT) != 0U);
                REQUIRE((d_entries.flags & VRING_DESC_F_WRITE) == 0U);
                REQUIRE(d_entries.len == cmd->nr_entries * sizeof(virtio_gpu_mem_entry));

                const auto* const entry_ptr = reinterpret_cast<const virtio_gpu_mem_entry*>(
                    Kernel::MM::phys_to_virt(d_entries.addr));
                rec.mem_entries.assign(entry_ptr, entry_ptr + cmd->nr_entries);

                resp_desc_idx = d_entries.next;
                const VringDesc& d_resp = descs[resp_desc_idx];
                auto* const resp =
                    reinterpret_cast<virtio_gpu_ctrl_hdr*>(Kernel::MM::phys_to_virt(d_resp.addr));
                resp->type = VIRTIO_GPU_RESP_OK_NODATA;
            } else if (req_hdr->type == VIRTIO_GPU_CMD_SET_SCANOUT) {
                REQUIRE(d0.len == sizeof(virtio_gpu_set_scanout));
                const auto* const cmd = reinterpret_cast<const virtio_gpu_set_scanout*>(
                    Kernel::MM::phys_to_virt(d0.addr));
                rec.resource_id = cmd->resource_id;
                rec.scanout_id = cmd->scanout_id;
                rec.width = cmd->r.width;
                rec.height = cmd->r.height;
                rec.rect = cmd->r;

                const VringDesc& d_resp = descs[resp_desc_idx];
                auto* const resp =
                    reinterpret_cast<virtio_gpu_ctrl_hdr*>(Kernel::MM::phys_to_virt(d_resp.addr));
                resp->type = m_fail_set_scanout ? VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID
                                                : VIRTIO_GPU_RESP_OK_NODATA;
            } else if (req_hdr->type == VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D) {
                REQUIRE(d0.len == sizeof(virtio_gpu_transfer_to_host_2d));
                const auto* const cmd = reinterpret_cast<const virtio_gpu_transfer_to_host_2d*>(
                    Kernel::MM::phys_to_virt(d0.addr));
                rec.resource_id = cmd->resource_id;
                rec.offset = cmd->offset;
                rec.rect = cmd->r;

                const VringDesc& d_resp = descs[resp_desc_idx];
                auto* const resp =
                    reinterpret_cast<virtio_gpu_ctrl_hdr*>(Kernel::MM::phys_to_virt(d_resp.addr));
                resp->type = VIRTIO_GPU_RESP_OK_NODATA;
            } else if (req_hdr->type == VIRTIO_GPU_CMD_RESOURCE_FLUSH) {
                REQUIRE(d0.len == sizeof(virtio_gpu_resource_flush));
                const auto* const cmd = reinterpret_cast<const virtio_gpu_resource_flush*>(
                    Kernel::MM::phys_to_virt(d0.addr));
                rec.resource_id = cmd->resource_id;
                rec.rect = cmd->r;

                const VringDesc& d_resp = descs[resp_desc_idx];
                auto* const resp =
                    reinterpret_cast<virtio_gpu_ctrl_hdr*>(Kernel::MM::phys_to_virt(d_resp.addr));
                resp->type = VIRTIO_GPU_RESP_OK_NODATA;
            } else if (req_hdr->type == VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING) {
                REQUIRE(d0.len == sizeof(virtio_gpu_resource_detach_backing));
                const auto* const cmd = reinterpret_cast<const virtio_gpu_resource_detach_backing*>(
                    Kernel::MM::phys_to_virt(d0.addr));
                rec.resource_id = cmd->resource_id;

                const VringDesc& d_resp = descs[resp_desc_idx];
                auto* const resp =
                    reinterpret_cast<virtio_gpu_ctrl_hdr*>(Kernel::MM::phys_to_virt(d_resp.addr));
                resp->type = VIRTIO_GPU_RESP_OK_NODATA;
            } else if (req_hdr->type == VIRTIO_GPU_CMD_RESOURCE_UNREF) {
                REQUIRE(d0.len == sizeof(virtio_gpu_resource_unref));
                const auto* const cmd = reinterpret_cast<const virtio_gpu_resource_unref*>(
                    Kernel::MM::phys_to_virt(d0.addr));
                rec.resource_id = cmd->resource_id;

                const VringDesc& d_resp = descs[resp_desc_idx];
                auto* const resp =
                    reinterpret_cast<virtio_gpu_ctrl_hdr*>(Kernel::MM::phys_to_virt(d_resp.addr));
                resp->type = VIRTIO_GPU_RESP_OK_NODATA;
            }

            m_cmds.push_back(std::move(rec));

            used_ring[m_used_idx % qsz] =
                VringUsedElem{.id = head, .len = sizeof(virtio_gpu_ctrl_hdr)};
            m_used_idx = static_cast<uint16_t>(m_used_idx + 1U);
            used_hdr->idx = m_used_idx;
            m_last_avail = static_cast<uint16_t>(m_last_avail + 1U);
        }

        write_reg32(MMIO_INTERRUPT_ACK, 0U);
        write_reg32(MMIO_INTERRUPT_STATUS, VIRTIO_MMIO_INT_VRING);
        dev.handle_irq();
        const uint32_t acked = read_reg32(MMIO_INTERRUPT_ACK);
        if (acked != 0U) {
            write_reg32(MMIO_INTERRUPT_STATUS, read_reg32(MMIO_INTERRUPT_STATUS) & ~acked);
        }
        CHECK(read_reg32(MMIO_INTERRUPT_STATUS) == 0U);
    }

    uintptr_t m_paddr{0U};
    volatile uint8_t* m_regs{nullptr};
    uint32_t m_mode_w{0U};
    uint32_t m_mode_h{0U};
    uint32_t m_mode_enabled{0U};
    uint16_t m_last_avail{0U};
    uint16_t m_used_idx{0U};
    bool m_fail_create_2d{false};
    bool m_fail_set_scanout{false};
    std::vector<RecordedGpuCmd> m_cmds;
};

void init_gpu_test_env(SimulatedGic& gic) noexcept {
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

TEST_CASE("VirtioGpuDevice negotiates features, sets up scanout, flushes rects, and cleans up",
          "[virtio][gpu]") {
    SimulatedGic gic{};
    init_gpu_test_env(gic);

    {
        SimulatedVirtioGpuBackend gpu_hw(/*mode_w=*/64U, /*mode_h=*/32U, /*mode_enabled=*/1U, 32U);
        const size_t baseline_free = Kernel::MM::pfa_free_pages_count();
        auto& bus = VirtioMmioBus::instance();
        REQUIRE(bus.register_slot(VirtioMmioSlotConfig{
            .base_paddr = gpu_hw.paddr(),
            .spi_irq = 57U,
            .irq_trigger = IrqTriggerMode::EdgeRising,
        }));

        VirtioMmioSlot* const slot = bus.find_slot_by_paddr(gpu_hw.paddr());
        REQUIRE(slot != nullptr);

        VirtioGpuDevice gpu{};
        gpu_hw.attach(gpu);
        gpu_hw.reset_queue_ready_latch();
        REQUIRE(gpu.bind(*slot, 16U));

        CHECK(gpu.is_initialized());
        CHECK(gpu.resource_id() == VIRTIO_GPU_DEFAULT_RESOURCE_ID);
        CHECK(gpu.scanout_id() == VIRTIO_GPU_DEFAULT_SCANOUT_ID);
        CHECK(gpu.framebuffer().is_initialized());
        CHECK(gpu.framebuffer().width() == 64U);
        CHECK(gpu.framebuffer().height() == 32U);
        CHECK((gpu_hw.read_reg32(MMIO_STATUS) & VIRTIO_STATUS_DRIVER_OK) != 0U);
        CHECK(GicV2::has_handler(57U));

        REQUIRE(gpu_hw.commands().size() == 6U);
        CHECK(gpu_hw.commands()[0].type == VIRTIO_GPU_CMD_GET_DISPLAY_INFO);
        CHECK(gpu_hw.commands()[1].type == VIRTIO_GPU_CMD_RESOURCE_CREATE_2D);
        CHECK(gpu_hw.commands()[1].format == VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM);
        CHECK(gpu_hw.commands()[1].width == 64U);
        CHECK(gpu_hw.commands()[1].height == 32U);
        CHECK(gpu_hw.commands()[2].type == VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING);
        CHECK(gpu_hw.commands()[2].nr_entries == 2U); // 64*32*4 = 8192 bytes = 2 pages
        REQUIRE(gpu_hw.commands()[2].mem_entries.size() == 2U);
        CHECK(gpu_hw.commands()[2].mem_entries[0].addr == gpu.framebuffer().phys_base());
        CHECK(gpu_hw.commands()[2].mem_entries[0].length == HostTest::SIM_PAGE_SIZE);
        CHECK(gpu_hw.commands()[3].type == VIRTIO_GPU_CMD_SET_SCANOUT);
        CHECK(gpu_hw.commands()[3].width == 64U);
        CHECK(gpu_hw.commands()[3].height == 32U);
        CHECK(gpu_hw.commands()[4].type == VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);
        CHECK(gpu_hw.commands()[5].type == VIRTIO_GPU_CMD_RESOURCE_FLUSH);

        // Flush dirty rectangle via Framebuffer hook and verify TRANSFER_TO_HOST_2D +
        // RESOURCE_FLUSH
        gpu.framebuffer().fill_rect(4U, 2U, 8U, 3U, 0x00112233U);
        gpu.framebuffer().flush_rect(4U, 2U, 8U, 3U);

        CHECK(gpu.flushes_completed() == 2ULL); // 1 from bind() flush + 1 flush_rect
        REQUIRE(gpu_hw.commands().size() == 8U);

        const RecordedGpuCmd& xfer = gpu_hw.commands()[6];
        const RecordedGpuCmd& fl = gpu_hw.commands()[7];
        CHECK(xfer.type == VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);
        CHECK(xfer.resource_id == VIRTIO_GPU_DEFAULT_RESOURCE_ID);
        CHECK(xfer.rect.x == 4U);
        CHECK(xfer.rect.y == 2U);
        CHECK(xfer.rect.width == 8U);
        CHECK(xfer.rect.height == 3U);
        CHECK(xfer.offset == ((2ULL * 64ULL * 4ULL) + (4ULL * 4ULL)));

        CHECK(fl.type == VIRTIO_GPU_CMD_RESOURCE_FLUSH);
        CHECK(fl.resource_id == VIRTIO_GPU_DEFAULT_RESOURCE_ID);
        CHECK(fl.rect.x == 4U);
        CHECK(fl.rect.y == 2U);
        CHECK(fl.rect.width == 8U);
        CHECK(fl.rect.height == 3U);

        gpu.shutdown();
        CHECK_FALSE(gpu.is_initialized());
        CHECK_FALSE(gpu.framebuffer().is_initialized());
        CHECK_FALSE(GicV2::has_handler(57U));
        bus.reset();
        CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
    }
}

TEST_CASE("VirtioGpuDevice falls back to 1024x768 and rolls back cleanly on GPU errors",
          "[virtio][gpu][edge]") {
    SimulatedGic gic{};
    init_gpu_test_env(gic);

    SECTION("disabled pmodes[0] falls back cleanly to 1024x768") {
        SimulatedVirtioGpuBackend gpu_hw(/*mode_w=*/0U, /*mode_h=*/0U, /*mode_enabled=*/0U, 32U);
        const size_t baseline_free = Kernel::MM::pfa_free_pages_count();
        auto& bus = VirtioMmioBus::instance();
        REQUIRE(bus.register_slot(VirtioMmioSlotConfig{
            .base_paddr = gpu_hw.paddr(),
            .spi_irq = 58U,
        }));
        VirtioMmioSlot* const slot = bus.find_slot_by_paddr(gpu_hw.paddr());
        REQUIRE(slot != nullptr);

        VirtioGpuDevice gpu{};
        gpu_hw.attach(gpu);
        gpu_hw.reset_queue_ready_latch();
        REQUIRE(gpu.bind(*slot, 16U));
        CHECK(gpu.framebuffer().width() == VIRTIO_GPU_DEFAULT_WIDTH);
        CHECK(gpu.framebuffer().height() == VIRTIO_GPU_DEFAULT_HEIGHT);

        gpu.shutdown();
        bus.reset();
        CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
    }

    SECTION("RESOURCE_CREATE_2D or SET_SCANOUT error rolls back and allows fallback") {
        SimulatedVirtioGpuBackend gpu_hw(/*mode_w=*/64U, /*mode_h=*/32U, /*mode_enabled=*/1U, 32U);
        const size_t baseline_free = Kernel::MM::pfa_free_pages_count();
        gpu_hw.set_fail_create_2d(true);

        auto& bus = VirtioMmioBus::instance();
        REQUIRE(bus.register_slot(VirtioMmioSlotConfig{
            .base_paddr = gpu_hw.paddr(),
            .spi_irq = 59U,
        }));
        VirtioMmioSlot* const slot = bus.find_slot_by_paddr(gpu_hw.paddr());
        REQUIRE(slot != nullptr);

        VirtioGpuDevice gpu{};
        gpu_hw.attach(gpu);
        gpu_hw.reset_queue_ready_latch();
        CHECK_FALSE(gpu.bind(*slot, 16U));
        CHECK_FALSE(gpu.is_initialized());
        CHECK_FALSE(slot->is_bound());
        CHECK_FALSE(GicV2::has_handler(59U));
        CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);

        gpu_hw.set_fail_create_2d(false);
        gpu_hw.set_fail_set_scanout(true);
        gpu_hw.reset_queue_ready_latch();
        CHECK_FALSE(gpu.bind(*slot, 16U));
        CHECK_FALSE(gpu.is_initialized());
        CHECK_FALSE(slot->is_bound());
        CHECK_FALSE(GicV2::has_handler(59U));
        CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);

        bus.reset();
        CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
    }
}

TEST_CASE("VirtioGpuDevice standalone init, IRQ dispatch, bind_from_bus, and flush_rect guards",
          "[virtio][gpu][edge]") {
    SimulatedGic gic{};
    init_gpu_test_env(gic);
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();

    {
        VirtioGpuDevice gpu{};
        CHECK_FALSE(gpu.flush_rect(0U, 0U, 10U, 10U)); // uninitialized
        gpu.handle_irq();                              // uninitialized (m_slot == &m_owned_slot)
        VirtioGpuDevice::irq_trampoline(58U, nullptr);
        CHECK_FALSE(gpu.init(0U, 60U)); // invalid paddr

        SimulatedVirtioGpuBackend gpu_hw(64U, 64U, 16U);
        gpu_hw.attach(gpu);
        gpu_hw.reset_queue_ready_latch();
        REQUIRE(gpu.init(gpu_hw.paddr(), 60U, HostTest::SIM_PAGE_SIZE, 16U));
        CHECK(gpu.is_initialized());

        // IRQ dispatch: ISR == 0 then ISR == VIRTIO_MMIO_INT_VRING
        const uint64_t base_irqs = gpu.irq_count();
        gpu_hw.write_reg32(MMIO_INTERRUPT_STATUS, 0U);
        CHECK(GicV2::dispatch_irq(60U));
        CHECK(gpu.irq_count() == base_irqs);

        gpu_hw.write_reg32(MMIO_INTERRUPT_STATUS, VIRTIO_MMIO_INT_VRING);
        CHECK(GicV2::dispatch_irq(60U));
        CHECK(gpu.irq_count() == base_irqs + 1ULL);

        // flush_rect edge cases: zero rect & out-of-bounds rect
        CHECK_FALSE(gpu.flush_rect(0U, 0U, 0U, 10U));
        CHECK_FALSE(gpu.flush_rect(100U, 0U, 10U, 10U));
        CHECK_FALSE(gpu.flush_rect(0U, 100U, 10U, 10U));

        // Re-init while initialized exercises shutdown-on-reinit
        gpu_hw.reset_queue_ready_latch();
        REQUIRE(gpu.init(gpu_hw.paddr(), 60U, HostTest::SIM_PAGE_SIZE, 16U));
        gpu.shutdown();

        // bind_from_bus via VirtioMmioBus
        auto& bus = VirtioMmioBus::instance();
        REQUIRE(bus.register_slot(VirtioMmioSlotConfig{
            .base_paddr = gpu_hw.paddr(),
            .spi_irq = 61U,
        }));
        VirtioMmioSlot* const slot = bus.find_slot_by_paddr(gpu_hw.paddr());
        REQUIRE(slot != nullptr);
        CHECK_FALSE(VirtioGpuDevice::bind_from_bus(*slot, nullptr));
        gpu_hw.reset_queue_ready_latch();
        REQUIRE(bus.bind_device(VIRTIO_DEV_ID_GPU, &VirtioGpuDevice::bind_from_bus, &gpu));
        gpu.shutdown();
        bus.reset();
    }

    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
}