# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

# Optional in-tree subsystem toggles (default 1 for full QEMU + test parity; set 0 for minimal Ring-0 builds)
ENABLE_KERNEL_SHELL ?= 1
ENABLE_IN_TREE_BOOT ?= 1
ENABLE_VFS          ?= 1
ENABLE_AF_UNIX      ?= 1
ENABLE_EXT2         ?= 1
ENABLE_VIRTIO_NET   ?= 1
ENABLE_VIRTIO_BLK   ?= 1
ENABLE_VIRTIO_GPU   ?= 1
ENABLE_VIRTIO_INPUT ?= 1

ifneq ($(filter 1,$(ENABLE_VIRTIO_NET) $(ENABLE_VIRTIO_BLK) $(ENABLE_VIRTIO_GPU) $(ENABLE_VIRTIO_INPUT)),)
ENABLE_VIRTIO_BUS := 1
else
ENABLE_VIRTIO_BUS := 0
endif

CXXFLAGS += -DMILO_ENABLE_KERNEL_SHELL=$(ENABLE_KERNEL_SHELL) \
            -DMILO_ENABLE_IN_TREE_BOOT=$(ENABLE_IN_TREE_BOOT) \
            -DMILO_ENABLE_VFS=$(ENABLE_VFS) \
            -DMILO_ENABLE_AF_UNIX=$(ENABLE_AF_UNIX) \
            -DMILO_ENABLE_EXT2=$(ENABLE_EXT2) \
            -DMILO_ENABLE_VIRTIO_NET=$(ENABLE_VIRTIO_NET) \
            -DMILO_ENABLE_VIRTIO_BLK=$(ENABLE_VIRTIO_BLK) \
            -DMILO_ENABLE_VIRTIO_GPU=$(ENABLE_VIRTIO_GPU) \
            -DMILO_ENABLE_VIRTIO_INPUT=$(ENABLE_VIRTIO_INPUT) \
            -DMILO_ENABLE_VIRTIO_BUS=$(ENABLE_VIRTIO_BUS)

# 1. Ring-0 microkernel core (portable primitives shared with HOST_TEST)
KERNEL_RING0_CORE_SRCS := \
    kernel/boot/fdt.cpp \
    kernel/boot/initrd_cpio.cpp \
    kernel/core/PerCpu.cpp \
    kernel/core/log.cpp \
    kernel/core/subsystems.cpp \
    kernel/ddk/KernelPlatformServices.cpp \
    kernel/drivers/irq/gicv2.cpp \
    kernel/drivers/uart/pl011.cpp \
    kernel/ipc/DeviceGrant.cpp \
    kernel/ipc/Endpoint.cpp \
    kernel/ipc/EventLoop.cpp \
    kernel/ipc/Inotify.cpp \
    kernel/ipc/Pipe.cpp \
    kernel/ipc/ServiceRegistry.cpp \
    kernel/ipc/ShmRegion.cpp \
    kernel/loader/elf64.cpp \
    kernel/loader/elf_loader.cpp \
    kernel/mm/AddressSpace.cpp \
    kernel/mm/heap.cpp \
    kernel/mm/pfa.cpp \
    kernel/process/FdTable.cpp \
    kernel/process/Process.cpp \
    kernel/process/Signal.cpp \
    kernel/process/resource.cpp \
    kernel/process/scheduler.cpp \
    kernel/process/stack_builder.cpp \
    kernel/process/wait_queue.cpp \
    kernel/sync/Futex.cpp \
    kernel/syscalls/DeviceSyscalls.cpp \
    kernel/syscalls/EventSyscalls.cpp \
    kernel/syscalls/FdSyscalls.cpp \
    kernel/syscalls/IpcSyscalls.cpp \
    kernel/syscalls/MemorySyscalls.cpp \
    kernel/syscalls/PosixTimerSyscalls.cpp \
    kernel/syscalls/ProcessControlSyscalls.cpp \
    kernel/syscalls/ServiceSyscalls.cpp \
    kernel/syscalls/ShmSyscalls.cpp \
    kernel/syscalls/SignalSyscalls.cpp \
    kernel/syscalls/SyscallHelpers.cpp \
    kernel/syscalls/SyscallRouter.cpp

# 2. Ring-0 target-only kernel sources
KERNEL_RING0_TARGET_SRCS := \
    arch/$(ARCH)/cpu.cpp \
    kernel/hal/targets/qemu_virt/platform_board.cpp \
    kernel/main.cpp \
    kernel/runtime/cxx_abi.cpp \
    kernel/syscalls/ProcessSyscalls.cpp \
    kernel/syscalls/SyscallDispatcher.cpp \
    kernel/syscalls/TimeSyscalls.cpp

# 3. Transitional in-tree subsystems (classified for EL0 extraction in docs/10-microkernel-boundary-audit.md)
KERNEL_MOD_FS_SRCS := \
    kernel/fs/PageCache.cpp \
    kernel/fs/Vfs.cpp \
    kernel/fs/cpio.cpp \
    kernel/fs/devfs/devfs.cpp \
    kernel/fs/procfs/procfs.cpp \
    kernel/fs/rootfs/rootfs.cpp \
    kernel/fs/sysfs/sysfs.cpp \
    kernel/fs/tmpfs/tmpfs.cpp \
    kernel/fs/vfat/vfat.cpp \
    kernel/syscalls/FileSyscalls.cpp

KERNEL_MOD_SOCKET_SRCS := \
    kernel/net/InetSocket.cpp \
    kernel/net/Ipv4Stack.cpp \
    kernel/net/NetlinkSocket.cpp \
    kernel/net/af_unix.cpp \
    kernel/syscalls/SocketSyscalls.cpp

KERNEL_MOD_EXT2_SRCS := \
    kernel/fs/ext2/ext2.cpp

KERNEL_MOD_VIRTIO_BUS_SRCS := \
    kernel/drivers/virtio/SplitVirtqueue.cpp \
    kernel/drivers/virtio/VirtioMmioBus.cpp \
    kernel/drivers/virtio/VirtioMmioTransport.cpp

KERNEL_MOD_NET_CORE_SRCS   := kernel/drivers/virtio/virtio_net.cpp
KERNEL_MOD_NET_TARGET_SRCS := kernel/hal/targets/qemu_virt/platform_net.cpp

KERNEL_MOD_BLK_CORE_SRCS   := kernel/drivers/virtio/virtio_blk.cpp
KERNEL_MOD_BLK_TARGET_SRCS := kernel/hal/targets/qemu_virt/platform_block.cpp

KERNEL_MOD_GPU_CORE_SRCS := \
    kernel/drivers/firmware/fw_cfg.cpp \
    kernel/drivers/video/framebuffer.cpp \
    kernel/drivers/video/ramfb.cpp \
    kernel/drivers/virtio/virtio_gpu.cpp
KERNEL_MOD_GPU_TARGET_SRCS := kernel/hal/targets/qemu_virt/platform_gpu.cpp

KERNEL_MOD_INPUT_CORE_SRCS := \
    kernel/input/InputQueue.cpp \
    kernel/drivers/virtio/virtio_input.cpp
KERNEL_MOD_INPUT_TARGET_SRCS := kernel/hal/targets/qemu_virt/platform_input.cpp

# 4. Optional in-kernel interactive diagnostics shell and on-target test suites
KERNEL_SHELL_SRCS      := kernel/shell/shell.cpp
KERNEL_SHELL_TEST_SRCS := $(sort $(wildcard kernel/shell/tests/*.cpp))

# All portable kernel sources (always mirrored into HOST_TEST for full unit-test coverage)
KERNEL_IN_TREE_MOD_CORE_SRCS := \
    $(KERNEL_MOD_FS_SRCS) \
    $(KERNEL_MOD_SOCKET_SRCS) \
    $(KERNEL_MOD_EXT2_SRCS) \
    $(KERNEL_MOD_VIRTIO_BUS_SRCS) \
    $(KERNEL_MOD_NET_CORE_SRCS) \
    $(KERNEL_MOD_BLK_CORE_SRCS) \
    $(KERNEL_MOD_GPU_CORE_SRCS) \
    $(KERNEL_MOD_INPUT_CORE_SRCS)

KERNEL_MOD_IN_TREE_BOOT_TARGET_SRCS := kernel/hal/targets/qemu_virt/in_tree_subsystems.cpp

KERNEL_IN_TREE_MOD_TARGET_SRCS := \
    $(KERNEL_MOD_IN_TREE_BOOT_TARGET_SRCS) \
    $(KERNEL_MOD_BLK_TARGET_SRCS) \
    $(KERNEL_MOD_GPU_TARGET_SRCS) \
    $(KERNEL_MOD_INPUT_TARGET_SRCS) \
    $(KERNEL_MOD_NET_TARGET_SRCS)

KERNEL_CORE_SRCS := $(KERNEL_RING0_CORE_SRCS) $(KERNEL_IN_TREE_MOD_CORE_SRCS)

# Complete list of kernel C++ sources (used by format-check and compile_commands.json regardless of toggles)
ALL_KERNEL_CXX_SRCS := \
    $(KERNEL_CORE_SRCS) \
    $(KERNEL_RING0_TARGET_SRCS) \
    $(KERNEL_IN_TREE_MOD_TARGET_SRCS) \
    $(KERNEL_SHELL_SRCS) \
    $(KERNEL_SHELL_TEST_SRCS)

# Active kernel target sources filtered by build toggles
KERNEL_ACTIVE_CXX_SRCS := \
    $(KERNEL_RING0_CORE_SRCS) \
    $(KERNEL_RING0_TARGET_SRCS)

ifeq ($(ENABLE_VFS),1)
KERNEL_ACTIVE_CXX_SRCS += $(KERNEL_MOD_FS_SRCS)
endif

ifeq ($(ENABLE_IN_TREE_BOOT),1)
KERNEL_ACTIVE_CXX_SRCS += $(KERNEL_MOD_IN_TREE_BOOT_TARGET_SRCS)
endif
ifeq ($(ENABLE_AF_UNIX),1)
KERNEL_ACTIVE_CXX_SRCS += $(KERNEL_MOD_SOCKET_SRCS)
endif

ifeq ($(ENABLE_EXT2),1)
KERNEL_ACTIVE_CXX_SRCS += $(KERNEL_MOD_EXT2_SRCS)
endif
ifeq ($(ENABLE_VIRTIO_BUS),1)
KERNEL_ACTIVE_CXX_SRCS += $(KERNEL_MOD_VIRTIO_BUS_SRCS)
endif
ifeq ($(ENABLE_VIRTIO_NET),1)
KERNEL_ACTIVE_CXX_SRCS += $(KERNEL_MOD_NET_CORE_SRCS) $(KERNEL_MOD_NET_TARGET_SRCS)
endif
ifeq ($(ENABLE_VIRTIO_BLK),1)
KERNEL_ACTIVE_CXX_SRCS += $(KERNEL_MOD_BLK_CORE_SRCS) $(KERNEL_MOD_BLK_TARGET_SRCS)
endif
ifeq ($(ENABLE_VIRTIO_GPU),1)
KERNEL_ACTIVE_CXX_SRCS += $(KERNEL_MOD_GPU_CORE_SRCS) $(KERNEL_MOD_GPU_TARGET_SRCS)
endif
ifeq ($(ENABLE_VIRTIO_INPUT),1)
KERNEL_ACTIVE_CXX_SRCS += $(KERNEL_MOD_INPUT_CORE_SRCS) $(KERNEL_MOD_INPUT_TARGET_SRCS)
endif
ifeq ($(ENABLE_KERNEL_SHELL),1)
KERNEL_ACTIVE_CXX_SRCS += $(KERNEL_SHELL_SRCS) $(KERNEL_SHELL_TEST_SRCS)
endif

SRCS_CXX += $(KERNEL_ACTIVE_CXX_SRCS)
