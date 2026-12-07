// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

// ==========================================================================
// File: kernel/shell/tests/test_blk.cpp
// ==========================================================================

#include "core/log.hpp"
#include "drivers/block/block_device.hpp"
#include "hal/platform.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Kernel::Shell::Tests {

void cmd_test_blk() noexcept {
    Kernel::Log::info(kTestTag, "Running Virtio Block Device & Async IRQ Verification...");

#if !MILO_ENABLE_VIRTIO_BLK
    Kernel::Log::info(kTestTag,
                      "VirtIO-Blk disabled in this build (ENABLE_VIRTIO_BLK=0); skipping.");
#else
    Kernel::Drivers::Block::BlockDevice* const blk = HAL::Platform::primary_block_device();
    assert_test(blk != nullptr, "Primary block device discovered via HAL::Platform");
    if (blk == nullptr) {
        return;
    }

    const size_t sec_size = blk->sector_size();
    assert_test(sec_size == 512U && blk->sector_count() > 0ULL,
                "Block device geometry is valid (512-byte sectors, non-zero capacity)");
    if (sec_size != 512U || blk->sector_count() == 0ULL) {
        return;
    }

    alignas(16) uint8_t tx_buf[512]{};
    alignas(16) uint8_t rx_buf[512]{};
    for (size_t i = 0U; i < sizeof(tx_buf); ++i) {
        tx_buf[i] = static_cast<uint8_t>((i * 7U) ^ 0x3DU);
    }

    const auto* const cur = Kernel::Process::Process::current();
    const uint64_t ticks_before = Kernel::Scheduler::timer_ticks();
    const uint64_t sleeps_before = blk->sleep_count();
    const uint64_t irqs_before = blk->irq_completions();

    const int write_rc = blk->write_sectors(0ULL, 1U, tx_buf);
    assert_test(write_rc == 0, "Async write_sectors(LBA 0, 1 sector) returned 0 (VIRTIO_BLK_S_OK)");

    const int read_rc = blk->read_sectors(0ULL, 1U, rx_buf);
    assert_test(read_rc == 0, "Async read_sectors(LBA 0, 1 sector) returned 0 (VIRTIO_BLK_S_OK)");

    const uint64_t elapsed_ticks = Kernel::Scheduler::timer_ticks() - ticks_before;
    const uint64_t delta_sleeps = blk->sleep_count() - sleeps_before;
    const uint64_t delta_irqs = blk->irq_completions() - irqs_before;
    const bool data_match = (std::memcmp(tx_buf, rx_buf, sizeof(tx_buf)) == 0);

    assert_test(data_match, "DMA payload match: rx_buf == tx_buf");
    assert_test(delta_irqs == 2ULL, "GICv2 SPI handler completed both requests");

    if (cur != nullptr) {
        assert_test(delta_sleeps >= 2ULL,
                    "Requesting process slept on WaitQueue while I/O was in flight");
        assert_test(blk->last_woken_pid() == cur->pid(),
                    "GICv2 IRQ handler woke the exact waiting PID");
    } else {
        Kernel::Log::info(kTestTag,
                          "Running in boot context (current_process == nullptr); sleeps={} irqs={}",
                          delta_sleeps, delta_irqs);
    }

    if (data_match && write_rc == 0 && read_rc == 0) {
        Kernel::Log::info(kTestTag, "Async I/O successful. Elapsed scheduler ticks during I/O: {}",
                          elapsed_ticks);
    }
#endif
}

} // namespace Kernel::Shell::Tests