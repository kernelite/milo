// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "boot/fdt.hpp"
#include "fs/File.hpp"
#include "fs/Inode.hpp"
#include "fs/PageCache.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"

#include <cstdint>
#include <cstring>
#include <pthread.h>
#include <snitch/snitch.hpp>

namespace {

constexpr uint32_t kNumThreads = 4U;

void init_pfa_and_heap() noexcept {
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

struct PfaWorkerCtx {
    uint32_t cpu_id{0U};
    bool ok{true};
};

void* pfa_worker(void* arg) {
    auto* const ctx = static_cast<PfaWorkerCtx*>(arg);
    HostTest::set_mock_cpu_id(ctx->cpu_id);

    for (uint32_t iter = 0U; iter < 300U; ++iter) {
        const uintptr_t single = Kernel::MM::alloc_frame();
        if (single == 0U || (single & 0xFFFU) != 0U) {
            ctx->ok = false;
            break;
        }
        auto* const ptr = reinterpret_cast<uint8_t*>(Kernel::MM::phys_to_virt(single));
        ptr[0] = static_cast<uint8_t>(ctx->cpu_id + 1U);
        if (ptr[0] != static_cast<uint8_t>(ctx->cpu_id + 1U)) {
            ctx->ok = false;
        }
        Kernel::MM::free_frame(single);

        if ((iter & 7U) == 0U) {
            const uintptr_t run = Kernel::MM::alloc_frames(4U);
            if (run == 0U || (run & 0xFFFU) != 0U) {
                ctx->ok = false;
                break;
            }
            Kernel::MM::free_frames(run, 4U);
        }
    }
    return nullptr;
}

struct HeapWorkerCtx {
    uint32_t cpu_id{0U};
    bool ok{true};
};

void* heap_worker(void* arg) {
    auto* const ctx = static_cast<HeapWorkerCtx*>(arg);
    HostTest::set_mock_cpu_id(ctx->cpu_id);

    constexpr size_t kSizes[5] = {24U, 96U, 384U, 1500U, 8192U};
    for (uint32_t iter = 0U; iter < 250U; ++iter) {
        const size_t sz = kSizes[(iter + ctx->cpu_id) % 5U];
        auto* const buf = static_cast<uint8_t*>(Kernel::MM::kmalloc(sz));
        if (buf == nullptr) {
            ctx->ok = false;
            break;
        }
        const auto tag = static_cast<uint8_t>((ctx->cpu_id << 4U) | (iter & 0x0FU));
        buf[0] = tag;
        buf[sz - 1U] = tag;
        if (buf[0] != tag || buf[sz - 1U] != tag) {
            ctx->ok = false;
        }
        Kernel::MM::kfree(buf);
    }
    return nullptr;
}

int64_t synthetic_inode_read(Kernel::FS::File* /*file*/, void* buf, size_t count,
                             uint64_t* offset) noexcept {
    if (buf == nullptr || offset == nullptr) {
        return Kernel::FS::kEinval;
    }
    auto* const out = static_cast<uint8_t*>(buf);
    const auto fill = static_cast<uint8_t>(0xA0U + ((*offset >> 12U) & 0x0FU));
    std::memset(out, fill, count);
    *offset += count;
    return static_cast<int64_t>(count);
}

const Kernel::FS::FileOperations kSyntheticFileOps{
    .read = synthetic_inode_read,
};

struct PageCacheWorkerCtx {
    Kernel::FS::Inode* inode{nullptr};
    uint32_t cpu_id{0U};
    bool ok{true};
};

void* page_cache_worker(void* arg) {
    auto* const ctx = static_cast<PageCacheWorkerCtx*>(arg);
    HostTest::set_mock_cpu_id(ctx->cpu_id);

    for (uint32_t iter = 0U; iter < 200U; ++iter) {
        const uint64_t page_idx = (iter + ctx->cpu_id) % 8U;
        const uint64_t off = page_idx * 4096ULL;
        uintptr_t paddr = 0U;
        const int32_t rc =
            Kernel::FS::PageCache::instance().get_or_load_page(ctx->inode, off, 4096U, paddr);
        if (rc != Kernel::FS::kOk || paddr == 0U) {
            ctx->ok = false;
            break;
        }
        const auto* const bytes = reinterpret_cast<const uint8_t*>(Kernel::MM::phys_to_virt(paddr));
        const auto expected = static_cast<uint8_t>(0xA0U + (page_idx & 0x0FU));
        if (bytes[0] != expected || bytes[4095] != expected) {
            ctx->ok = false;
        }
        Kernel::MM::page_put(paddr);
    }
    return nullptr;
}

} // namespace

TEST_CASE("PFA, KernelHeap, and PageCache remain consistent under 4-thread SMP contention",
          "[smp][mm]") {
    init_pfa_and_heap();
    const size_t initial_free = Kernel::MM::pfa_free_pages_count();

    SECTION("Concurrent PFA alloc_frame / alloc_frames / free") {
        pthread_t threads[kNumThreads]{};
        PfaWorkerCtx ctxs[kNumThreads]{};
        for (uint32_t i = 0U; i < kNumThreads; ++i) {
            ctxs[i] = PfaWorkerCtx{.cpu_id = i, .ok = true};
            REQUIRE(pthread_create(&threads[i], nullptr, pfa_worker, &ctxs[i]) == 0);
        }
        for (uint32_t i = 0U; i < kNumThreads; ++i) {
            REQUIRE(pthread_join(threads[i], nullptr) == 0);
            CHECK(ctxs[i].ok);
        }
        CHECK(Kernel::MM::pfa_free_pages_count() == initial_free);
    }

    SECTION("Concurrent KernelHeap kmalloc / kfree across slab and compound sizes") {
        pthread_t threads[kNumThreads]{};
        HeapWorkerCtx ctxs[kNumThreads]{};
        for (uint32_t i = 0U; i < kNumThreads; ++i) {
            ctxs[i] = HeapWorkerCtx{.cpu_id = i, .ok = true};
            REQUIRE(pthread_create(&threads[i], nullptr, heap_worker, &ctxs[i]) == 0);
        }
        for (uint32_t i = 0U; i < kNumThreads; ++i) {
            REQUIRE(pthread_join(threads[i], nullptr) == 0);
            CHECK(ctxs[i].ok);
        }
        // Slab caches may retain at most a few empty slab pages; a second identical
        // contention pass must not consume any additional PFA frames (zero leaks).
        const size_t after_warmup = Kernel::MM::pfa_free_pages_count();
        CHECK(after_warmup + 16U >= initial_free);
        for (uint32_t i = 0U; i < kNumThreads; ++i) {
            ctxs[i] = HeapWorkerCtx{.cpu_id = i, .ok = true};
            REQUIRE(pthread_create(&threads[i], nullptr, heap_worker, &ctxs[i]) == 0);
        }
        for (uint32_t i = 0U; i < kNumThreads; ++i) {
            REQUIRE(pthread_join(threads[i], nullptr) == 0);
            CHECK(ctxs[i].ok);
        }
        CHECK(Kernel::MM::pfa_free_pages_count() >= after_warmup);
    }

    SECTION("Concurrent PageCache get_or_load_page deduplicates racing misses") {
        Kernel::FS::PageCache::instance().reset();
        Kernel::FS::Inode inode{};
        inode.set_mode(Kernel::FS::kModeReg | 0644U);
        inode.set_size(8ULL * 4096ULL);
        inode.set_f_ops(&kSyntheticFileOps);

        pthread_t threads[kNumThreads]{};
        PageCacheWorkerCtx ctxs[kNumThreads]{};
        for (uint32_t i = 0U; i < kNumThreads; ++i) {
            ctxs[i] = PageCacheWorkerCtx{.inode = &inode, .cpu_id = i, .ok = true};
            REQUIRE(pthread_create(&threads[i], nullptr, page_cache_worker, &ctxs[i]) == 0);
        }
        for (uint32_t i = 0U; i < kNumThreads; ++i) {
            REQUIRE(pthread_join(threads[i], nullptr) == 0);
            CHECK(ctxs[i].ok);
        }

        // At most 8 distinct pages for offsets 0..7 (no duplicate entries from concurrent misses)
        CHECK(Kernel::FS::PageCache::instance().entry_count_for_inode(&inode) == 8U);
        Kernel::FS::PageCache::instance().reset();
        CHECK(Kernel::MM::pfa_free_pages_count() == initial_free);
    }
}
