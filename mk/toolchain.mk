# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

ARCH ?= aarch64-linux-gnu
TARGET := kernel.bin
NPROC ?= $(shell nproc 2>/dev/null || echo 4)

# Toolchain targeting bare-metal
PREFIX  := $(ARCH)-
CXX     := $(PREFIX)g++
AS      := $(PREFIX)as
LD      := $(PREFIX)ld
OBJCOPY := $(PREFIX)objcopy

BUILD_DIR          := build
REPORTS_DIR        := $(BUILD_DIR)/reports
INITRDS_DIR        := initrds
BUSYBOX_ROOTFS_DIR := $(BUILD_DIR)/rootfs-busybox
BASH_ROOTFS_DIR    := $(BUILD_DIR)/rootfs-bash
BUSYBOX_CPIO       := $(INITRDS_DIR)/busybox.cpio
BASH_CPIO          := $(INITRDS_DIR)/bash.cpio
INITRD             ?= $(BUSYBOX_CPIO)

# Freestanding C++ flags
CXXFLAGS := -std=c++20 -ffreestanding -fsized-deallocation -O2 -Wall -Wextra -fno-use-cxa-atexit \
            -Werror -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Wnull-dereference \
            -fno-exceptions -fno-rtti -fno-threadsafe-statics -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -MMD -MP -g
ASFLAGS  := -g
LDFLAGS  := -nostdlib -T arch/$(ARCH)/linker.ld

# Host unit testing toolchain
HOST_CXX       ?= g++
HOST_BUILD_DIR := $(BUILD_DIR)/host-tests
HOST_COV_DIR   := $(BUILD_DIR)/host-coverage

HOST_CXXFLAGS := -std=c++20 -O1 -g -Wall -Wextra -Werror -Wpedantic \
                 -fno-exceptions -fno-rtti -DHOST_TEST -DSNITCH_WITH_EXCEPTIONS=0 \
                 -Wshadow -Wconversion -Wsign-conversion -Wnull-dereference \
                 -fsanitize=address,undefined -fno-omit-frame-pointer -MMD -MP
HOST_LDFLAGS  := -fsanitize=address,undefined -L/usr/local/lib -lsnitch
HOST_INCLUDES := -Ikernel -Iarch/$(ARCH) -Itests/host

HOST_COV_CXXFLAGS := -std=c++20 -O0 -g --coverage -Wall -Wextra -Werror -Wpedantic \
                     -Wshadow -Wconversion -Wsign-conversion -Wnull-dereference \
                     -fno-exceptions -fno-rtti -DHOST_TEST -DSNITCH_WITH_EXCEPTIONS=0 -MMD -MP
HOST_COV_LDFLAGS  := --coverage -L/usr/local/lib -lsnitch