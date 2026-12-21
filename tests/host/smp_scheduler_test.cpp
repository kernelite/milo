// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "boot/fdt.hpp"
#include "core/PerCpu.hpp"
#include "fs/File.hpp"
#include "fs/Vfs.hpp"
#include "fs/procfs/procfs.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "fs/sysfs/sysfs.hpp"
#include "fs/tmpfs/tmpfs.hpp"
#include "hal/cpu.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "syscalls/SyscallInternal.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <pthread.h>
#include <snitch/snitch.hpp>

namespace {

constexpr uint32_t kCpus = 4U;

void init_smp_sched_env() noexcept {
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
    Kernel::Core::PerCpu::init_bsp(0x80000000ULL);
    for (uint32_t cpu = 1U; cpu < kCpus; ++cpu) {
        (void)Kernel::Core::PerCpu::init_secondary(cpu, 0x80000000ULL + cpu, 0U);
    }
    Kernel::Scheduler::init();
}

struct PerCpuCurrentCtx {
    Kernel::Process::Process* proc{nullptr};
    uint32_t cpu_id{0U};
    bool ok{false};
};

void* per_cpu_current_worker(void* arg) {
    auto* const ctx = static_cast<PerCpuCurrentCtx*>(arg);
    HostTest::set_mock_cpu_id(ctx->cpu_id);
    Kernel::Core::PerCpu::bind_current(Kernel::Core::PerCpu::by_id(ctx->cpu_id));
    Kernel::Process::Process::set_current(ctx->proc);
    bool consistent = true;
    for (uint32_t i = 0U; i < 500U; ++i) {
        if (Kernel::Process::Process::current() != ctx->proc) {
            consistent = false;
            break;
        }
        HAL::get_cpu().cpu_relax();
    }
    ctx->ok = consistent;
    Kernel::Process::Process::set_current(nullptr);
    return nullptr;
}

struct SchedContentionCtx {
    std::atomic<uint32_t>* completed{nullptr};
    uint32_t cpu_id{0U};
    bool ok{true};
};

void* sched_contention_worker(void* arg) {
    auto* const ctx = static_cast<SchedContentionCtx*>(arg);
    HostTest::set_mock_cpu_id(ctx->cpu_id);
    Kernel::Core::PerCpu::bind_current(Kernel::Core::PerCpu::by_id(ctx->cpu_id));

    for (uint32_t i = 0U; i < 50U; ++i) {
        Kernel::Process::Process* const proc = Kernel::Process::Process::create(0U);
        if (proc == nullptr) {
            ctx->ok = false;
            break;
        }
        proc->set_kctx_initialized(true);
        Kernel::Scheduler::enqueue(proc);

        auto& cpu = HAL::get_cpu();
        const bool prev_irq = cpu.interrupts_enabled();
        cpu.disable_interrupts();
        Kernel::Scheduler::schedule();
        Kernel::Process::Process* const cur = Kernel::Process::Process::current();
        if (cur != nullptr) {
            cur->set_state(Kernel::Process::ProcessState::Zombie);
            Kernel::Scheduler::schedule();
        }
        if (prev_irq) {
            cpu.enable_interrupts();
        }
        Kernel::Process::Process::destroy(*proc);
        ctx->completed->fetch_add(1U, std::memory_order_relaxed);
    }
    return nullptr;
}

} // namespace

TEST_CASE("SMP scheduler, PerCpu::current, reschedule IPI, and procfs/affinity scale to 4 CPUs",
          "[smp][scheduler]") {
    init_smp_sched_env();

    SECTION("PerCpu Process::current() is isolated across 4 concurrent CPUs") {
        Kernel::Process::Process* procs[kCpus]{};
        PerCpuCurrentCtx ctxs[kCpus]{};
        pthread_t threads[kCpus]{};

        for (uint32_t i = 0U; i < kCpus; ++i) {
            procs[i] = Kernel::Process::Process::create(0U);
            REQUIRE(procs[i] != nullptr);
            ctxs[i] = PerCpuCurrentCtx{.proc = procs[i], .cpu_id = i, .ok = false};
        }
        for (uint32_t i = 0U; i < kCpus; ++i) {
            REQUIRE(pthread_create(&threads[i], nullptr, per_cpu_current_worker, &ctxs[i]) == 0);
        }
        for (uint32_t i = 0U; i < kCpus; ++i) {
            REQUIRE(pthread_join(threads[i], nullptr) == 0);
            CHECK(ctxs[i].ok);
            Kernel::Process::Process::destroy(*procs[i]);
        }
    }

    SECTION("Scheduler::enqueue sends reschedule IPI when a secondary CPU is idle") {
        HostTest::set_mock_cpu_id(0U);
        Kernel::Core::PerCpu::bind_current(Kernel::Core::PerCpu::by_id(0U));
        Kernel::Core::PerCpu::by_id(2U)->set_idle(true);

        const size_t ipis_before = HostTest::get_mock_stats().ipis_sent;
        Kernel::Process::Process* const proc = Kernel::Process::Process::create(0U);
        REQUIRE(proc != nullptr);
        Kernel::Scheduler::enqueue(proc);
        CHECK(HostTest::get_mock_stats().ipis_sent > ipis_before);

        Kernel::Scheduler::remove(proc);
        Kernel::Core::PerCpu::by_id(2U)->set_idle(false);
        Kernel::Process::Process::destroy(*proc);
    }

    SECTION("4-thread concurrent enqueue/schedule/destroy under ASan/UBSan") {
        pthread_t threads[kCpus]{};
        SchedContentionCtx ctxs[kCpus]{};
        std::atomic<uint32_t> completed{0U};

        for (uint32_t i = 0U; i < kCpus; ++i) {
            ctxs[i] = SchedContentionCtx{.completed = &completed, .cpu_id = i, .ok = true};
            REQUIRE(pthread_create(&threads[i], nullptr, sched_contention_worker, &ctxs[i]) == 0);
        }
        for (uint32_t i = 0U; i < kCpus; ++i) {
            REQUIRE(pthread_join(threads[i], nullptr) == 0);
            CHECK(ctxs[i].ok);
        }
        CHECK(completed.load(std::memory_order_relaxed) == kCpus * 50U);
    }

    SECTION("/proc/cpuinfo, /proc/stat, and sys_sched_getaffinity reflect 4 online CPUs") {
        HostTest::set_mock_cpu_id(0U);
        Kernel::Core::PerCpu::bind_current(Kernel::Core::PerCpu::by_id(0U));
        Kernel::Core::PerCpu::by_id(1U)->inc_timer_ticks();

        Kernel::FS::vfs_reset();
        Kernel::FS::rootfs_reset();
        Kernel::FS::tmpfs_reset();
        Kernel::FS::Superblock* root_sb = nullptr;
        REQUIRE(Kernel::FS::tmpfs_create_sb(&root_sb) == Kernel::FS::kOk);
        REQUIRE(root_sb != nullptr);
        REQUIRE(Kernel::FS::vfs_mount("/", root_sb) == Kernel::FS::kOk);
        REQUIRE(Kernel::FS::vfs_mkdir("/proc", 0555U) == Kernel::FS::kOk);
        REQUIRE(Kernel::FS::vfs_mkdir("/sys", 0555U) == Kernel::FS::kOk);
        REQUIRE(Kernel::FS::vfs_mkdir("/tmp", 0777U) == Kernel::FS::kOk);
        REQUIRE(Kernel::FS::tmpfs_init_and_mount() == Kernel::FS::kOk);
        REQUIRE(Kernel::FS::procfs_init_and_mount() == Kernel::FS::kOk);
        REQUIRE(Kernel::FS::sysfs_init_and_mount() == Kernel::FS::kOk);

        auto* const proc = Kernel::Process::Process::create(0U);
        REQUIRE(proc != nullptr);
        auto as_res = Kernel::MM::AddressSpace::create();
        REQUIRE(as_res.is_ok());
        proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
        const uintptr_t pa = Kernel::MM::alloc_frame();
        REQUIRE(pa != 0U);
        constexpr uintptr_t kMaskVa = 0x20000000ULL;
        REQUIRE(proc->address_space().map_user_page(
            kMaskVa, pa, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));
        Kernel::Process::Process::set_current(proc);

        const int64_t rc = Kernel::Syscalls::sys_sched_getaffinity(0, sizeof(uint64_t), kMaskVa);
        REQUIRE(rc == static_cast<int64_t>(sizeof(uint64_t)));
        uint64_t mask = 0ULL;
        REQUIRE(Kernel::MM::copy_from_user(proc->address_space(), &mask, kMaskVa, sizeof(mask)) ==
                0);
        CHECK(mask == 0xFULL);

        char buf[2048]{};
        Kernel::FS::File* f = nullptr;
        REQUIRE(Kernel::FS::vfs_open("/proc/cpuinfo", Kernel::FS::kOpenReadOnly, 0U, &f) ==
                Kernel::FS::kOk);
        const int64_t cpuinfo_n = Kernel::FS::vfs_read(f, buf, sizeof(buf) - 1U);
        REQUIRE(cpuinfo_n > 0);
        buf[cpuinfo_n] = '\0';
        f->release();
        CHECK(std::strstr(buf, "processor\t: 0") != nullptr);
        CHECK(std::strstr(buf, "processor\t: 3") != nullptr);

        REQUIRE(Kernel::FS::vfs_open("/proc/stat", Kernel::FS::kOpenReadOnly, 0U, &f) ==
                Kernel::FS::kOk);
        const int64_t stat_n = Kernel::FS::vfs_read(f, buf, sizeof(buf) - 1U);
        REQUIRE(stat_n > 0);
        buf[stat_n] = '\0';
        f->release();
        CHECK(std::strstr(buf, "cpu0 ") != nullptr);
        CHECK(std::strstr(buf, "cpu3 ") != nullptr);

        Kernel::Process::Process::set_current(nullptr);
        Kernel::Process::Process::destroy(*proc);
    }

    Kernel::Core::PerCpu::reset_for_test();
}
