# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

# Populate assembly and C++ sources specific to this target architecture
ENABLE_KERNEL_SHELL ?= 1

ARCH_CORE_ASM := arch/$(ARCH)/boot.s
ARCH_TEST_ASM := arch/$(ARCH)/user_test.s

ARCH_CORE_CXX := arch/$(ARCH)/uart_console.cpp \
                 arch/$(ARCH)/mmu_aarch64.cpp \
                 arch/$(ARCH)/trap_aarch64.cpp \
                 kernel/hal/targets/qemu_virt/timer.cpp
ARCH_TEST_CXX := arch/$(ARCH)/arch_test.cpp

ALL_ARCH_CXX := $(ARCH_CORE_CXX) $(ARCH_TEST_CXX)

SRCS_ASM += $(ARCH_CORE_ASM)
SRCS_CXX += $(ARCH_CORE_CXX)
ifeq ($(ENABLE_KERNEL_SHELL),1)
SRCS_ASM += $(ARCH_TEST_ASM)
SRCS_CXX += $(ARCH_TEST_CXX)
endif
CXXFLAGS += -mcpu=cortex-a53 -mno-outline-atomics -mgeneral-regs-only