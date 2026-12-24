// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "core/PerCpu.hpp"
#include "hal/cpu.hpp"
#include "mocks/host_hal.hpp"
#include "sync/Mutex.hpp"
#include "sync/SpinLock.hpp"

#include <cstdint>
#include <pthread.h>
#include <snitch/snitch.hpp>

namespace {

constexpr uint32_t kNumWorkerThreads = 4U;
constexpr uint32_t kIterationsPerThread = 25000U;

struct SpinContentionCtx {
    Kernel::Sync::SpinLock* lock{nullptr};
    uint64_t* shared_counter{nullptr};
    uint32_t cpu_id{0U};
};

void* spin_contention_worker(void* arg) {
    auto* const ctx = static_cast<SpinContentionCtx*>(arg);
    HostTest::set_mock_cpu_id(ctx->cpu_id);
    for (uint32_t i = 0U; i < kIterationsPerThread; ++i) {
        const Kernel::Sync::SpinLockGuard guard(*ctx->lock);
        ++(*ctx->shared_counter);
    }
    return nullptr;
}

struct IrqSpinContentionCtx {
    Kernel::Sync::IrqSpinLock* lock{nullptr};
    uint64_t* shared_counter{nullptr};
    uint32_t cpu_id{0U};
    bool irq_restored_ok{true};
};

void* irq_spin_contention_worker(void* arg) {
    auto* const ctx = static_cast<IrqSpinContentionCtx*>(arg);
    HostTest::set_mock_cpu_id(ctx->cpu_id);
    HAL::get_cpu().enable_interrupts();
    for (uint32_t i = 0U; i < kIterationsPerThread; ++i) {
        {
            const Kernel::Sync::IrqSpinLockGuard guard(*ctx->lock);
            if (HAL::get_cpu().interrupts_enabled()) {
                ctx->irq_restored_ok = false;
            }
            ++(*ctx->shared_counter);
        }
        if (!HAL::get_cpu().interrupts_enabled()) {
            ctx->irq_restored_ok = false;
        }
    }
    return nullptr;
}

struct PerCpuWorkerCtx {
    uint64_t expected_mpidr{0ULL};
    uintptr_t expected_kstack{0U};
    uint32_t cpu_id{0U};
    bool passed{false};
};

void* per_cpu_isolation_worker(void* arg) {
    auto* const ctx = static_cast<PerCpuWorkerCtx*>(arg);
    HostTest::set_mock_cpu_id(ctx->cpu_id);
    Kernel::Core::PerCpu* const slot = Kernel::Core::PerCpu::by_id(ctx->cpu_id);
    if (slot == nullptr) {
        return nullptr;
    }
    Kernel::Core::PerCpu::bind_current(slot);

    auto& cur = Kernel::Core::PerCpu::current();
    cur.enter_irq();
    cur.preempt_disable();

    const bool ok = (&cur == slot) && (cur.cpu_id() == ctx->cpu_id) &&
                    (Kernel::Core::PerCpu::current_cpu_id() == ctx->cpu_id) &&
                    (cur.mpidr() == ctx->expected_mpidr) &&
                    (cur.kernel_stack_top() == ctx->expected_kstack) && cur.in_irq() &&
                    (cur.irq_depth() == 1U) && (cur.preempt_depth() == 1U);

    cur.preempt_enable();
    cur.exit_irq();

    ctx->passed = ok && !cur.in_irq() && (cur.preempt_depth() == 0U);
    Kernel::Core::PerCpu::bind_current(nullptr);
    return nullptr;
}

} // namespace

TEST_CASE("SpinLock basic lock, try_lock, unlock, and RAII guard", "[smp][sync]") {
    HostTest::reset_host_hal();
    Kernel::Sync::SpinLock lock{};

    CHECK_FALSE(lock.is_locked());
    CHECK(lock.try_lock());
    CHECK(lock.is_locked());
    CHECK_FALSE(lock.try_lock());
    lock.unlock();
    CHECK_FALSE(lock.is_locked());

    {
        const Kernel::Sync::SpinLockGuard guard(lock);
        CHECK(lock.is_locked());
        CHECK_FALSE(lock.try_lock());
    }
    CHECK_FALSE(lock.is_locked());
}

TEST_CASE("IrqSpinLock masks IRQs while held and restores exact prior state", "[smp][sync]") {
    HostTest::reset_host_hal();
    Kernel::Sync::IrqSpinLock lock{};

    // Case 1: IRQs initially enabled -> masked inside guard, re-enabled on exit
    HAL::get_cpu().enable_interrupts();
    REQUIRE(HAL::get_cpu().interrupts_enabled());
    {
        const Kernel::Sync::IrqSpinLockGuard guard(lock);
        CHECK(lock.is_locked());
        CHECK_FALSE(HAL::get_cpu().interrupts_enabled());
    }
    CHECK_FALSE(lock.is_locked());
    CHECK(HAL::get_cpu().interrupts_enabled());

    // Case 2: IRQs initially disabled -> remain disabled on exit
    HAL::get_cpu().disable_interrupts();
    REQUIRE_FALSE(HAL::get_cpu().interrupts_enabled());
    {
        const Kernel::Sync::IrqSpinLockGuard guard(lock);
        CHECK(lock.is_locked());
        CHECK_FALSE(HAL::get_cpu().interrupts_enabled());
    }
    CHECK_FALSE(lock.is_locked());
    CHECK_FALSE(HAL::get_cpu().interrupts_enabled());

    // Case 3: try_lock_irqsave restores IRQs on failure
    HAL::get_cpu().enable_interrupts();
    bool saved_irq = false;
    REQUIRE(lock.try_lock_irqsave(saved_irq));
    CHECK(saved_irq);
    CHECK_FALSE(HAL::get_cpu().interrupts_enabled());

    bool nested_saved = false;
    CHECK_FALSE(lock.try_lock_irqsave(nested_saved));
    CHECK_FALSE(HAL::get_cpu().interrupts_enabled());

    lock.unlock_irqrestore(saved_irq);
    CHECK(HAL::get_cpu().interrupts_enabled());
}

TEST_CASE("SpinLock and IrqSpinLock enforce mutual exclusion across 4 threads", "[smp][sync]") {
    HostTest::reset_host_hal();

    SECTION("SpinLock multi-threaded contention") {
        Kernel::Sync::SpinLock lock{};
        uint64_t counter = 0ULL;
        pthread_t threads[kNumWorkerThreads]{};
        SpinContentionCtx ctxs[kNumWorkerThreads]{};

        for (uint32_t i = 0U; i < kNumWorkerThreads; ++i) {
            ctxs[i] = SpinContentionCtx{.lock = &lock, .shared_counter = &counter, .cpu_id = i};
            REQUIRE(pthread_create(&threads[i], nullptr, spin_contention_worker, &ctxs[i]) == 0);
        }
        for (uint32_t i = 0U; i < kNumWorkerThreads; ++i) {
            REQUIRE(pthread_join(threads[i], nullptr) == 0);
        }
        CHECK(counter == static_cast<uint64_t>(kNumWorkerThreads) * kIterationsPerThread);
        CHECK_FALSE(lock.is_locked());
    }

    SECTION("IrqSpinLock multi-threaded contention with per-CPU IRQ restore") {
        Kernel::Sync::IrqSpinLock lock{};
        uint64_t counter = 0ULL;
        pthread_t threads[kNumWorkerThreads]{};
        IrqSpinContentionCtx ctxs[kNumWorkerThreads]{};

        for (uint32_t i = 0U; i < kNumWorkerThreads; ++i) {
            ctxs[i] = IrqSpinContentionCtx{
                .lock = &lock, .shared_counter = &counter, .cpu_id = i, .irq_restored_ok = true};
            REQUIRE(pthread_create(&threads[i], nullptr, irq_spin_contention_worker, &ctxs[i]) ==
                    0);
        }
        for (uint32_t i = 0U; i < kNumWorkerThreads; ++i) {
            REQUIRE(pthread_join(threads[i], nullptr) == 0);
            CHECK(ctxs[i].irq_restored_ok);
        }
        CHECK(counter == static_cast<uint64_t>(kNumWorkerThreads) * kIterationsPerThread);
        CHECK_FALSE(lock.is_locked());
    }
}

TEST_CASE("PerCpu manages BSP, secondary cores, thread-local isolation, and IPIs",
          "[smp][percpu]") {
    HostTest::reset_host_hal();
    Kernel::Core::PerCpu::reset_for_test();

    Kernel::Core::PerCpu::init_bsp(0x80000000ULL);
    CHECK(Kernel::Core::PerCpu::online_count() == 1U);
    CHECK(Kernel::Core::PerCpu::current_cpu_id() == 0U);
    CHECK(Kernel::Core::PerCpu::current().mpidr() == 0x80000000ULL);
    CHECK(Kernel::Core::PerCpu::current().is_online());

    // Invalid secondary indices rejected
    CHECK(Kernel::Core::PerCpu::init_secondary(0U, 0x1ULL, 0x1000U) == nullptr);
    CHECK(Kernel::Core::PerCpu::init_secondary(Kernel::Core::MAX_CPUS, 0x1ULL, 0x1000U) == nullptr);
    CHECK(Kernel::Core::PerCpu::by_id(Kernel::Core::MAX_CPUS) == nullptr);

    // Initialize 3 secondary CPUs (total 4 online)
    for (uint32_t i = 1U; i < kNumWorkerThreads; ++i) {
        auto* const sec =
            Kernel::Core::PerCpu::init_secondary(i, 0x80000000ULL | i, 0xFFFF000010000000ULL + i);
        REQUIRE(sec != nullptr);
        CHECK(sec->cpu_id() == i);
        CHECK(sec->is_online());
    }
    CHECK(Kernel::Core::PerCpu::online_count() == kNumWorkerThreads);

    // Verify independent PerCpu binding across 4 concurrent threads
    pthread_t threads[kNumWorkerThreads]{};
    PerCpuWorkerCtx ctxs[kNumWorkerThreads]{};
    for (uint32_t i = 0U; i < kNumWorkerThreads; ++i) {
        ctxs[i] = PerCpuWorkerCtx{
            .expected_mpidr = 0x80000000ULL | i,
            .expected_kstack = (i == 0U) ? 0U : (0xFFFF000010000000ULL + i),
            .cpu_id = i,
            .passed = false,
        };
        REQUIRE(pthread_create(&threads[i], nullptr, per_cpu_isolation_worker, &ctxs[i]) == 0);
    }
    for (uint32_t i = 0U; i < kNumWorkerThreads; ++i) {
        REQUIRE(pthread_join(threads[i], nullptr) == 0);
        CHECK(ctxs[i].passed);
    }

    // Verify HAL IPI dispatch telemetry
    HAL::get_cpu().send_ipi(0b1110U, HAL::IpiVector::Reschedule);
    const auto stats = HostTest::get_mock_stats();
    CHECK(stats.ipis_sent == 1U);
    CHECK(stats.last_ipi_mask == 0b1110U);
    CHECK(stats.last_ipi_vector == static_cast<uint8_t>(HAL::IpiVector::Reschedule));

    Kernel::Core::PerCpu::reset_for_test();
}

TEST_CASE("Sleeping Mutex basic lock, try_lock, and MutexGuard semantics", "[smp][sync][mutex]") {
    Kernel::Sync::Mutex mutex;
    CHECK_FALSE(mutex.is_locked());
    CHECK(mutex.try_lock());
    CHECK(mutex.is_locked());
    CHECK_FALSE(mutex.try_lock());
    mutex.unlock();
    CHECK_FALSE(mutex.is_locked());

    {
        const Kernel::Sync::MutexGuard guard(mutex);
        CHECK(mutex.is_locked());
        CHECK_FALSE(mutex.try_lock());
    }
    CHECK_FALSE(mutex.is_locked());
    CHECK(mutex.try_lock());
    mutex.unlock();
    CHECK_FALSE(mutex.is_locked());
}
