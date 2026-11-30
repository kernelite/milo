# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

# Per-module source and object lists (single non-recursive Make graph)
MOD_MM_SRCS := \
    kernel/mm/pfa.cpp \
    kernel/mm/heap.cpp \
    kernel/mm/AddressSpace.cpp

MOD_FS_SRCS := \
    kernel/fs/cpio.cpp \
    kernel/fs/PageCache.cpp \
    kernel/fs/ext2/ext2.cpp \
    kernel/fs/Vfs.cpp \
    kernel/fs/rootfs/rootfs.cpp \
    kernel/fs/devfs/devfs.cpp \
    kernel/fs/tmpfs/tmpfs.cpp

MOD_PROC_SRCS := \
    kernel/process/FdTable.cpp \
    kernel/process/Signal.cpp \
    kernel/process/Process.cpp \
    kernel/process/resource.cpp \
    kernel/process/scheduler.cpp \
    kernel/process/stack_builder.cpp \
    kernel/process/wait_queue.cpp

MOD_LOADER_SRCS := \
    kernel/loader/elf64.cpp \
    kernel/loader/elf_loader.cpp

MOD_DRIVERS_SRCS := \
    kernel/drivers/irq/gicv2.cpp \
    kernel/drivers/virtio/SplitVirtqueue.cpp \
    kernel/drivers/virtio/VirtioMmioTransport.cpp \
    kernel/drivers/virtio/virtio_blk.cpp

MOD_IPC_SYSCALL_SRCS := \
    kernel/core/log.cpp \
    kernel/boot/fdt.cpp \
    kernel/ipc/Pipe.cpp \
    kernel/syscalls/MemorySyscalls.cpp \
    kernel/syscalls/SyscallHelpers.cpp

HOST_ONLY_TEST_SRCS := \
    tests/host/mocks/host_hal.cpp \
    tests/host/page_cache_test.cpp \
    tests/host/vma_test.cpp \
    tests/host/ext2_test.cpp \
    tests/host/pfa_test.cpp \
    tests/host/vfs_test.cpp \
    tests/host/rootfs_test.cpp \
    tests/host/tmpfs_test.cpp \
    tests/host/stack_builder_test.cpp \
    tests/host/elf_interp_test.cpp \
    tests/host/fdt_test.cpp \
    tests/host/virtio_ring_test.cpp

HOST_KERNEL_SRCS := \
    $(MOD_MM_SRCS) \
    $(MOD_FS_SRCS) \
    $(MOD_PROC_SRCS) \
    $(MOD_LOADER_SRCS) \
    $(MOD_DRIVERS_SRCS) \
    $(MOD_IPC_SYSCALL_SRCS)

HOST_TEST_SRCS := $(HOST_ONLY_TEST_SRCS) $(HOST_KERNEL_SRCS)

MOD_MM_OBJS          := $(patsubst %.cpp, $(BUILD_DIR)/%.o, $(MOD_MM_SRCS))
MOD_FS_OBJS          := $(patsubst %.cpp, $(BUILD_DIR)/%.o, $(MOD_FS_SRCS))
MOD_PROC_OBJS        := $(patsubst %.cpp, $(BUILD_DIR)/%.o, $(MOD_PROC_SRCS))
MOD_LOADER_OBJS      := $(patsubst %.cpp, $(BUILD_DIR)/%.o, $(MOD_LOADER_SRCS))
MOD_DRIVERS_OBJS     := $(patsubst %.cpp, $(BUILD_DIR)/%.o, $(MOD_DRIVERS_SRCS))
MOD_IPC_SYSCALL_OBJS := $(patsubst %.cpp, $(BUILD_DIR)/%.o, $(MOD_IPC_SYSCALL_SRCS))

HOST_ONLY_TEST_OBJS := $(patsubst %.cpp, $(HOST_BUILD_DIR)/%.o, $(HOST_ONLY_TEST_SRCS))
HOST_TEST_OBJS      := $(patsubst %.cpp, $(HOST_BUILD_DIR)/%.o, $(HOST_TEST_SRCS))
HOST_TEST_DEPS      := $(HOST_TEST_OBJS:.o=.d)
HOST_TEST_BIN       := $(HOST_BUILD_DIR)/kernel_host_tests

HOST_COV_OBJS := $(patsubst %.cpp, $(HOST_COV_DIR)/%.o, $(HOST_TEST_SRCS))
HOST_COV_DEPS := $(HOST_COV_OBJS:.o=.d)
HOST_COV_BIN  := $(HOST_COV_DIR)/kernel_host_coverage

SRCS_CXX :=
SRCS_ASM :=
SRCS_C   := user/hello_musl.c user/hello_dyn.c

include arch/$(ARCH)/arch.mk
include kernel/kernel.mk

OBJS := $(patsubst %.cpp, $(BUILD_DIR)/%.o, $(SRCS_CXX)) \
        $(patsubst %.s, $(BUILD_DIR)/%.o, $(SRCS_ASM))
DEPS := $(OBJS:.o=.d)