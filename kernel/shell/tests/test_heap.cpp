// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_heap.cpp
// ==========================================================================

#include "core/log.hpp"
#include "hal/cpu.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstddef>
#include <cstdint>
#include <new>

namespace Kernel::Shell::Tests {

void cmd_test_heap() noexcept {
    Kernel::Log::info(kTestTag, "Running Kernel Slab & Compound Heap Allocator Suite...");

    const size_t pfa_free_before = Kernel::MM::pfa_free_pages_count();
    const auto stats_before = Kernel::MM::heap_get_stats();

    struct HeapObject {
        uint64_t magic;
        uint32_t id;
        uint32_t* dtor_counter;

        HeapObject(uint64_t m, uint32_t idx, uint32_t* counter) noexcept
            : magic(m), id(idx), dtor_counter(counter) {}

        HeapObject(const HeapObject&) = delete;
        HeapObject& operator=(const HeapObject&) = delete;
        HeapObject(HeapObject&&) = delete;
        HeapObject& operator=(HeapObject&&) = delete;

        ~HeapObject() noexcept {
            if (dtor_counter != nullptr) {
                (*dtor_counter)++;
            }
        }
    };
    struct alignas(64) OverAlignedObject {
        uint64_t payload[8];
    };

    uint32_t dtor_count = 0U;
    auto* const obj = new HeapObject(0xCAFEBABE12345678ULL, 7U, &dtor_count);
    assert_test(obj != nullptr && (reinterpret_cast<uintptr_t>(obj) % 16U) == 0U &&
                    obj->magic == 0xCAFEBABE12345678ULL && obj->id == 7U,
                "C++ operator new allocated 16-byte aligned object and ran constructor");
    delete obj;
    assert_test(dtor_count == 1U, "C++ operator delete invoked destructor and reclaimed slot");

    uint32_t arr_dtors = 0U;
    auto* const arr = new HeapObject[4]{
        {1ULL, 0U, &arr_dtors},
        {2ULL, 1U, &arr_dtors},
        {3ULL, 2U, &arr_dtors},
        {4ULL, 3U, &arr_dtors},
    };
    assert_test(arr != nullptr && arr[2].magic == 3ULL && arr[3].id == 3U,
                "C++ operator new[] constructed array elements cleanly");
    delete[] arr;
    assert_test(arr_dtors == 4U, "C++ operator delete[] destroyed all array elements");

    auto* const aligned64 = new (std::align_val_t{64U}) OverAlignedObject{};
    assert_test(aligned64 != nullptr && (reinterpret_cast<uintptr_t>(aligned64) % 64U) == 0U,
                "Over-aligned operator new(align_val_t{64}) satisfied 64-byte alignment");
    ::operator delete(aligned64, std::align_val_t{64U});

    void* const page_aligned = ::operator new(256U, std::align_val_t{4096U});
    assert_test(page_aligned != nullptr &&
                    (reinterpret_cast<uintptr_t>(page_aligned) % 4096U) == 0U,
                "Page-aligned operator new(align_val_t{4096}) yielded 4 KiB aligned frame");
    ::operator delete(page_aligned, 256U, std::align_val_t{4096U});

    auto* const nothrow_ok = new (std::nothrow) uint8_t[128];
    const size_t oom_bytes = HAL::get_platform_info().ram_size + (64ULL * 1024ULL * 1024ULL);
    auto* const nothrow_oom = new (std::nothrow) uint8_t[oom_bytes];
    assert_test(nothrow_ok != nullptr && nothrow_oom == nullptr,
                "std::nothrow operator new succeeds normally and returns nullptr on OOM");
    delete[] nothrow_ok;
    delete[] nothrow_oom;

    void* const z0 = Kernel::MM::kmalloc(0U);
    void* const z1 = Kernel::MM::kmalloc(0U);
    assert_test(z0 != nullptr && z1 != nullptr && z0 != z1 &&
                    (reinterpret_cast<uintptr_t>(z0) % 16U) == 0U,
                "kmalloc(0) returns distinct, valid, 16-byte aligned pointers");
    Kernel::MM::kfree(z0);
    Kernel::MM::kfree(z1);

    constexpr size_t steps[] = {16U, 32U, 64U, 256U, 1024U, 4096U, 16384U, 512U, 32U};
    auto* buf = static_cast<uint8_t*>(Kernel::MM::kzalloc(16U));
    bool realloc_ok = (buf != nullptr);
    size_t prev_len = 16U;
    if (realloc_ok) {
        for (size_t i = 0U; i < prev_len; ++i) {
            if (buf[i] != 0U) {
                realloc_ok = false;
            }
            buf[i] = static_cast<uint8_t>(i ^ 0x5AU);
        }
    }

    for (size_t step_idx = 1U; realloc_ok && step_idx < (sizeof(steps) / sizeof(steps[0]));
         ++step_idx) {
        const size_t next_len = steps[step_idx];
        auto* const next_buf = static_cast<uint8_t*>(Kernel::MM::krealloc(buf, next_len));
        if (next_buf == nullptr) {
            realloc_ok = false;
            break;
        }
        buf = next_buf;
        const size_t check_len = (prev_len < next_len) ? prev_len : next_len;
        for (size_t i = 0U; i < check_len; ++i) {
            if (buf[i] != static_cast<uint8_t>(i ^ 0x5AU)) {
                realloc_ok = false;
                break;
            }
        }
        for (size_t i = 0U; i < next_len; ++i) {
            buf[i] = static_cast<uint8_t>(i ^ 0x5AU);
        }
        prev_len = next_len;
    }
    Kernel::MM::kfree(buf);
    assert_test(
        realloc_ok,
        "kzalloc & krealloc preserved data across slab growth, compound promotion, and shrink");

    void* const s0 = Kernel::MM::kmalloc(2048U);
    void* const s1 = Kernel::MM::kmalloc(2048U);
    void* const s2 = Kernel::MM::kmalloc(2048U);
    assert_test(s0 != nullptr && s1 != nullptr && s2 != nullptr,
                "Multi-slab expansion allocated across multiple 4 KiB slab pages");
    Kernel::MM::kfree(s0);
    Kernel::MM::kfree(s1);
    Kernel::MM::kfree(s2);

    const auto stats_after = Kernel::MM::heap_get_stats();
    const size_t pfa_free_after = Kernel::MM::pfa_free_pages_count();
    assert_test(stats_after.active_slab_objects == stats_before.active_slab_objects &&
                    stats_after.compound_pages == stats_before.compound_pages &&
                    stats_after.active_bytes == stats_before.active_bytes,
                "All slab objects and compound pages released cleanly");
    assert_test((pfa_free_after + stats_after.slab_pages) ==
                    (pfa_free_before + stats_before.slab_pages),
                "PFA free page count returned strictly to baseline after teardown");
}

} // namespace Kernel::Shell::Tests