# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

# Populate assembly and C++ sources specific to this target architecture
ARCH_CORE_ASM := arch/$(ARCH)/boot.s \
                 arch/$(ARCH)/user_test.s

ARCH_CORE_CXX := arch/$(ARCH)/uart_console.cpp \
                 arch/$(ARCH)/mmu_aarch64.cpp \
                 arch/$(ARCH)/trap_aarch64.cpp \
                 arch/$(ARCH)/arch_test.cpp \
                 kernel/hal/targets/qemu_virt/timer.cpp

ALL_ARCH_CXX := $(ARCH_CORE_CXX)

SRCS_ASM += $(ARCH_CORE_ASM)
SRCS_CXX += $(ARCH_CORE_CXX)
CXXFLAGS += -mcpu=cortex-a53 -mno-outline-atomics -mgeneral-regs-only