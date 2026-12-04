# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

# Reusable DDK build rules for both in-tree (drivers/) and out-of-tree modules.
# Strict boundary: only -I$(MILO_DDK_DIR)/include is exposed; never -Ikernel or -Iarch.

MILO_DDK_DIR ?= .
DDK_ARCH     ?= aarch64-linux-gnu
DDK_CXX      ?= $(DDK_ARCH)-g++
DDK_AR       ?= $(DDK_ARCH)-ar

DDK_CXXFLAGS := -std=c++20 -ffreestanding -fsized-deallocation -O2 -Wall -Wextra \
                -fno-use-cxa-atexit -Werror -Wpedantic -Wshadow -Wconversion \
                -Wsign-conversion -Wnull-dereference -fno-exceptions -fno-rtti \
                -fno-threadsafe-statics -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 \
                -mcpu=cortex-a53 -mno-outline-atomics -mgeneral-regs-only -MMD -MP -g \
                -I$(MILO_DDK_DIR)/include
