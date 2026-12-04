# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

# Portable kernel subsystems shared between the AArch64 kernel and host unit tests
KERNEL_CORE_SRCS := \
    kernel/boot/fdt.cpp \
    kernel/core/log.cpp \
    kernel/ddk/KernelPlatformServices.cpp \
    kernel/drivers/firmware/fw_cfg.cpp \
    kernel/drivers/irq/gicv2.cpp \
    kernel/drivers/uart/pl011.cpp \
    kernel/drivers/video/framebuffer.cpp \
    kernel/drivers/video/ramfb.cpp \
    kernel/drivers/virtio/SplitVirtqueue.cpp \
    kernel/drivers/virtio/VirtioMmioBus.cpp \
    kernel/drivers/virtio/VirtioMmioTransport.cpp \
    kernel/drivers/virtio/virtio_blk.cpp \
    kernel/drivers/virtio/virtio_gpu.cpp \
    kernel/drivers/virtio/virtio_input.cpp \
    kernel/drivers/virtio/virtio_net.cpp \
    kernel/fs/PageCache.cpp \
    kernel/fs/Vfs.cpp \
    kernel/fs/cpio.cpp \
    kernel/fs/devfs/devfs.cpp \
    kernel/fs/ext2/ext2.cpp \
    kernel/fs/rootfs/rootfs.cpp \
    kernel/fs/tmpfs/tmpfs.cpp \
    kernel/input/InputQueue.cpp \
    kernel/ipc/EventLoop.cpp \
    kernel/ipc/Pipe.cpp \
    kernel/loader/elf64.cpp \
    kernel/loader/elf_loader.cpp \
    kernel/mm/AddressSpace.cpp \
    kernel/mm/heap.cpp \
    kernel/mm/pfa.cpp \
    kernel/net/af_unix.cpp \
    kernel/process/FdTable.cpp \
    kernel/process/Process.cpp \
    kernel/process/Signal.cpp \
    kernel/process/resource.cpp \
    kernel/process/scheduler.cpp \
    kernel/process/stack_builder.cpp \
    kernel/process/wait_queue.cpp \
    kernel/sync/Futex.cpp \
    kernel/syscalls/EventSyscalls.cpp \
    kernel/syscalls/FileSyscalls.cpp \
    kernel/syscalls/MemorySyscalls.cpp \
    kernel/syscalls/SocketSyscalls.cpp \
    kernel/syscalls/SyscallHelpers.cpp

# Bare-metal / target-only kernel sources
KERNEL_TARGET_SRCS := \
    arch/$(ARCH)/cpu.cpp \
    kernel/hal/targets/qemu_virt/platform_block.cpp \
    kernel/hal/targets/qemu_virt/platform_board.cpp \
    kernel/hal/targets/qemu_virt/platform_gpu.cpp \
    kernel/hal/targets/qemu_virt/platform_input.cpp \
    kernel/hal/targets/qemu_virt/platform_net.cpp \
    kernel/main.cpp \
    kernel/runtime/cxx_abi.cpp \
    kernel/shell/shell.cpp \
    kernel/syscalls/ProcessSyscalls.cpp \
    kernel/syscalls/SignalSyscalls.cpp \
    kernel/syscalls/SyscallDispatcher.cpp \
    kernel/syscalls/TimeSyscalls.cpp

# Auto-discovered in-kernel shell test suites
KERNEL_SHELL_TEST_SRCS := $(sort $(wildcard kernel/shell/tests/*.cpp))

SRCS_CXX += $(KERNEL_CORE_SRCS) \
            $(KERNEL_TARGET_SRCS) \
            $(KERNEL_SHELL_TEST_SRCS)
