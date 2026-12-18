// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "boot/fdt.hpp"
#include "core/KernelHandle.hpp"
#include "fs/Vfs.hpp"
#include "input/InputQueue.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/FdTable.hpp"

#include <atomic>
#include <cstdint>
#include <pthread.h>
#include <snitch/snitch.hpp>

namespace {

constexpr uint32_t kWorkers = 4U;

void init_mm_for_subsystem_test() noexcept {
    HostTest::reset_host_hal();
    Kernel::Boot::MemoryMap mem_map{};
    mem_map.count = 1U;
    mem_map.regions[0] = Kernel::Boot::MemoryRegion{
        .base_paddr = HostTest::SIM_RAM_BASE,
        .size = HostTest::SIM_RAM_SIZE,
    };
    mem_map.min_paddr = HostTest::SIM_RAM_BASE;
    mem_map.max_paddr = HostTest::SIM_RAM_BASE + HostTest::SIM_RAM_SIZE;
    mem_map.total_usable_bytes = HostTest::SIM_RAM_SIZE;
    Kernel::MM::pfa_init(mem_map, 0U, 0U, 0U, 0U, 0U, 0U);
    Kernel::MM::heap_init();
}

struct InputWorkerCtx {
    Kernel::Input::InputQueue* queue{nullptr};
    std::atomic<uint64_t>* popped_total{nullptr};
    uint32_t cpu_id{0U};
    bool is_producer{false};
};

void* input_queue_worker(void* arg) {
    auto* const ctx = static_cast<InputWorkerCtx*>(arg);
    HostTest::set_mock_cpu_id(ctx->cpu_id);
    if (ctx->is_producer) {
        for (uint32_t i = 0U; i < 400U; ++i) {
            Kernel::Input::InputEvent ev{};
            ev.raw_type = 1U;
            ev.code = static_cast<uint16_t>(ctx->cpu_id);
            ev.value = static_cast<int32_t>(i);
            ctx->queue->push(ev);
        }
    } else {
        for (uint32_t i = 0U; i < 600U; ++i) {
            Kernel::Input::InputEvent ev{};
            if (ctx->queue->pop(ev)) {
                ctx->popped_total->fetch_add(1ULL, std::memory_order_relaxed);
            } else {
                HAL::get_cpu().cpu_relax();
            }
        }
    }
    return nullptr;
}

class DummyHandle final : public Kernel::Core::KernelHandle {
  public:
    void retain() noexcept override { m_refs.fetch_add(1U, std::memory_order_relaxed); }
    void release() noexcept override { m_refs.fetch_sub(1U, std::memory_order_acq_rel); }
    [[nodiscard]] Kernel::Core::HandleKind handle_kind() const noexcept override {
        return Kernel::Core::HandleKind::Generic;
    }
    [[nodiscard]] bool is_active() const noexcept override { return true; }
    [[nodiscard]] uint32_t open_flags() const noexcept override { return 0U; }
    void set_status_flags(uint32_t /*flags*/) noexcept override {}
    [[nodiscard]] bool is_tty() const noexcept override { return false; }
    [[nodiscard]] int64_t read(void* /*buf*/, size_t /*count*/) noexcept override { return 0; }
    [[nodiscard]] int64_t write(const void* /*buf*/, size_t /*count*/) noexcept override {
        return 0;
    }
    [[nodiscard]] int32_t ioctl(uint64_t /*req*/, uint64_t /*arg*/) noexcept override { return 0; }
    [[nodiscard]] int16_t poll(int16_t /*events*/) noexcept override { return 0; }
    [[nodiscard]] uint32_t refs() const noexcept { return m_refs.load(std::memory_order_acquire); }

  private:
    std::atomic<uint32_t> m_refs{1U};
};

struct FdWorkerCtx {
    Kernel::Process::FdTable* table{nullptr};
    DummyHandle* handle{nullptr};
    uint32_t cpu_id{0U};
    bool ok{true};
};

void* fd_table_worker(void* arg) {
    auto* const ctx = static_cast<FdWorkerCtx*>(arg);
    HostTest::set_mock_cpu_id(ctx->cpu_id);
    const size_t base_fd = static_cast<size_t>(ctx->cpu_id) * 4U;
    for (uint32_t iter = 0U; iter < 200U; ++iter) {
        const size_t slot = base_fd + (iter % 4U);
        ctx->handle->retain();
        if (!ctx->table->install(slot, ctx->handle, 0U)) {
            ctx->handle->release();
            ctx->ok = false;
            break;
        }
        if (ctx->table->get_handle(slot) != ctx->handle) {
            ctx->ok = false;
        }
        ctx->table->close(slot);
    }
    return nullptr;
}

struct VfsAllocWorkerCtx {
    uint32_t cpu_id{0U};
    bool ok{true};
};

void* vfs_pool_worker(void* arg) {
    auto* const ctx = static_cast<VfsAllocWorkerCtx*>(arg);
    HostTest::set_mock_cpu_id(ctx->cpu_id);
    for (uint32_t iter = 0U; iter < 150U; ++iter) {
        Kernel::FS::File* const file = Kernel::FS::vfs_alloc_file();
        if (file == nullptr) {
            ctx->ok = false;
            break;
        }
        file->release();
    }
    return nullptr;
}

} // namespace

TEST_CASE("InputQueue, FdTable, and VFS slab pools remain consistent under 4-thread SMP contention",
          "[smp][subsystems]") {
    init_mm_for_subsystem_test();

    SECTION("InputQueue 2-producer 2-consumer ring safety") {
        auto& q = Kernel::Input::InputQueue::instance();
        q.reset();
        std::atomic<uint64_t> popped{0ULL};
        pthread_t threads[kWorkers]{};
        InputWorkerCtx ctxs[kWorkers]{};
        for (uint32_t i = 0U; i < kWorkers; ++i) {
            ctxs[i] = InputWorkerCtx{
                .queue = &q,
                .popped_total = &popped,
                .cpu_id = i,
                .is_producer = (i < 2U),
            };
            REQUIRE(pthread_create(&threads[i], nullptr, input_queue_worker, &ctxs[i]) == 0);
        }
        for (uint32_t i = 0U; i < kWorkers; ++i) {
            REQUIRE(pthread_join(threads[i], nullptr) == 0);
        }
        Kernel::Input::InputEvent ev{};
        while (q.pop(ev)) {
            popped.fetch_add(1ULL, std::memory_order_relaxed);
        }
        CHECK(q.total_pushed() == 800ULL);
        CHECK(popped.load(std::memory_order_relaxed) + q.dropped_count() == 800ULL);
        q.reset();
    }

    SECTION("FdTable 4-thread concurrent install/get_handle/close") {
        Kernel::Process::FdTable table{};
        REQUIRE(table.init(32U));
        DummyHandle handle{};

        pthread_t threads[kWorkers]{};
        FdWorkerCtx ctxs[kWorkers]{};
        for (uint32_t i = 0U; i < kWorkers; ++i) {
            ctxs[i] = FdWorkerCtx{.table = &table, .handle = &handle, .cpu_id = i, .ok = true};
            REQUIRE(pthread_create(&threads[i], nullptr, fd_table_worker, &ctxs[i]) == 0);
        }
        for (uint32_t i = 0U; i < kWorkers; ++i) {
            REQUIRE(pthread_join(threads[i], nullptr) == 0);
            CHECK(ctxs[i].ok);
        }
        CHECK(handle.refs() == 1U);
        table.destroy();
    }

    SECTION("VFS File slab pool 4-thread concurrent alloc/release") {
        Kernel::FS::vfs_reset();
        pthread_t threads[kWorkers]{};
        VfsAllocWorkerCtx ctxs[kWorkers]{};
        for (uint32_t i = 0U; i < kWorkers; ++i) {
            ctxs[i] = VfsAllocWorkerCtx{.cpu_id = i, .ok = true};
            REQUIRE(pthread_create(&threads[i], nullptr, vfs_pool_worker, &ctxs[i]) == 0);
        }
        for (uint32_t i = 0U; i < kWorkers; ++i) {
            REQUIRE(pthread_join(threads[i], nullptr) == 0);
            CHECK(ctxs[i].ok);
        }
        CHECK(Kernel::FS::vfs_stats().active_files == 0U);
    }
}
