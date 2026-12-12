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

BUILD_DIR          ?= build
REPORTS_DIR        := $(BUILD_DIR)/reports
MODULES_DIR        := $(BUILD_DIR)/modules
INITRDS_DIR        := initrds
BUSYBOX_ROOTFS_DIR     := $(BUILD_DIR)/rootfs-busybox
BASH_ROOTFS_DIR        := $(BUILD_DIR)/rootfs-bash
DEBIAN_BASH_ROOTFS_DIR    := $(BUILD_DIR)/rootfs-debian-bash
DEBIAN_BASH_DEBS_DIR      := $(BUILD_DIR)/debian-bash-debs
DEBIAN_WAYLAND_ROOTFS_DIR := $(BUILD_DIR)/rootfs-debian-wayland
BUSYBOX_CPIO              := $(INITRDS_DIR)/busybox.cpio
BASH_CPIO                 := $(INITRDS_DIR)/bash.cpio
DEBIAN_BASH_CPIO          := $(INITRDS_DIR)/debian-bash.cpio
DEBIAN_WAYLAND_CPIO       := $(INITRDS_DIR)/debian-wayland.cpio
INITRD                 ?= $(BUSYBOX_CPIO)

# Freestanding C++ flags
CXXFLAGS := -std=c++20 -ffreestanding -fsized-deallocation -O2 -Wall -Wextra -fno-use-cxa-atexit \
			-Werror -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Wnull-dereference \
            -fno-exceptions -fno-rtti -fno-threadsafe-statics -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -MMD -MP -g
ASFLAGS  := -g
LDFLAGS  := -nostdlib -T arch/$(ARCH)/linker.ld

# Source lists appended by arch.mk and kernel.mk
SRCS_CXX :=
SRCS_ASM :=
SRCS_C   := user/hello_musl.c user/hello_dyn.c user/fb_test.c user/evdev_smoke.c \
            user/unix_echo_server.c user/unix_echo_client.c user/unix_sock_smoke.c \
            user/test_milo.c user/stress_milo.c user/wl_compositor.c user/wl_client.c

# Include architecture, core modules, and modular DDK drivers
MILO_DDK_DIR := .
include arch/$(ARCH)/arch.mk
include kernel/kernel.mk
include drivers/ddk.mk

DRIVER_SRCS := drivers/dummy/DummyDriver.cpp
DRIVER_OBJS := $(patsubst %.cpp, $(BUILD_DIR)/%.o, $(DRIVER_SRCS))
DRIVER_DEPS := $(DRIVER_OBJS:.o=.d)

# Link in-tree DummyDriver into kernel.elf only when the in-kernel DDK shell test is enabled.
KERNEL_LINK_DRIVER_OBJS := $(if $(filter 1,$(ENABLE_KERNEL_SHELL)),$(DRIVER_OBJS),)
ALL_CXX_SRCS := $(ALL_ARCH_CXX) $(ALL_KERNEL_CXX_SRCS)

# Map sources to build output objects
OBJS := $(patsubst %.cpp, $(BUILD_DIR)/%.o, $(SRCS_CXX)) \
        $(patsubst %.s, $(BUILD_DIR)/%.o, $(SRCS_ASM))
DEPS := $(OBJS:.o=.d) $(KERNEL_LINK_DRIVER_OBJS:.o=.d)

# --- Host Unit Testing Toolchain (snitch & gcovr pre-installed in devcontainer) ---
HOST_CXX       ?= g++
HOST_BUILD_DIR := $(BUILD_DIR)/host-tests
HOST_COV_DIR   := $(BUILD_DIR)/host-coverage

HOST_COMMON_CXXFLAGS := -std=c++20 -g -Wall -Wextra -Werror -Wpedantic \
                        -Wshadow -Wconversion -Wsign-conversion -Wnull-dereference \
                        -fno-exceptions -fno-rtti -DHOST_TEST -DSNITCH_WITH_EXCEPTIONS=0 \
                        -MMD -MP
HOST_COMMON_LDFLAGS  := -L/usr/local/lib -lsnitch

HOST_CXXFLAGS := $(HOST_COMMON_CXXFLAGS) -O1 -fsanitize=address,undefined -fno-omit-frame-pointer
HOST_LDFLAGS  := -fsanitize=address,undefined $(HOST_COMMON_LDFLAGS)
HOST_INCLUDES := -Iinclude -Ikernel -Iarch/$(ARCH) -Itests/host

HOST_COV_CXXFLAGS := $(HOST_COMMON_CXXFLAGS) -O0 --coverage
HOST_COV_LDFLAGS  := --coverage $(HOST_COMMON_LDFLAGS)

HOST_TEST_CASE_SRCS := $(sort $(wildcard tests/host/*.cpp) $(wildcard tests/host/mocks/*.cpp))
HOST_ONLY_TEST_SRCS := $(HOST_TEST_CASE_SRCS) $(DRIVER_SRCS)
HOST_KERNEL_SRCS    := $(KERNEL_CORE_SRCS)

HOST_TEST_SRCS      := $(HOST_ONLY_TEST_SRCS) $(HOST_KERNEL_SRCS)
HOST_ONLY_TEST_OBJS := $(patsubst %.cpp, $(HOST_BUILD_DIR)/%.o, $(HOST_ONLY_TEST_SRCS))
HOST_TEST_OBJS      := $(patsubst %.cpp, $(HOST_BUILD_DIR)/%.o, $(HOST_TEST_SRCS))
HOST_TEST_DEPS      := $(HOST_TEST_OBJS:.o=.d)
HOST_TEST_BIN       := $(HOST_BUILD_DIR)/kernel_host_tests

HOST_COV_OBJS := $(patsubst %.cpp, $(HOST_COV_DIR)/%.o, $(HOST_TEST_SRCS))
HOST_COV_DEPS := $(HOST_COV_OBJS:.o=.d)
HOST_COV_BIN  := $(HOST_COV_DIR)/kernel_host_coverage

.PHONY: all kernel kernel-minimal kernel-slim-desktop verify-qemu verify-wayland-abi check modules servers userspace clean distclean clean-tests run run-vnc debug gdb lint format format-check lint-report license-check quality \
        test-host test-host-slice test-scripts compile_commands.json ai-dump setup-musl setup-busybox setup-bash setup-debian-bash setup-debian-wayland setup-hooks loc export-ddk

all: kernel $(INITRD)

kernel: $(BUILD_DIR)/$(TARGET)

kernel-minimal:
	@$(MAKE) BUILD_DIR=$(BUILD_DIR)/minimal \
		ENABLE_KERNEL_SHELL=0 ENABLE_IN_TREE_BOOT=0 \
		ENABLE_VFS=0 ENABLE_AF_UNIX=0 ENABLE_EXT2=0 \
		ENABLE_VIRTIO_NET=0 ENABLE_VIRTIO_BLK=0 \
		ENABLE_VIRTIO_GPU=0 ENABLE_VIRTIO_INPUT=0 \
		kernel
	@echo "[KERNEL-MINIMAL] Built slimmed Ring-0 image: $(BUILD_DIR)/minimal/$(TARGET)"

kernel-slim-desktop:
	@$(MAKE) BUILD_DIR=$(BUILD_DIR)/slim-desktop \
		ENABLE_EXT2=0 ENABLE_VIRTIO_NET=0 ENABLE_VIRTIO_BLK=0 \
		kernel
	@echo "[KERNEL-SLIM] Built slimmed desktop image: $(BUILD_DIR)/slim-desktop/$(TARGET)"

verify-qemu: all kernel-minimal kernel-slim-desktop $(DEBIAN_BASH_CPIO)
	@python3 scripts/verify_qemu_microkernel.py --qemu "$(QEMU)"

verify-wayland-abi: kernel $(DEBIAN_WAYLAND_CPIO)
	@python3 scripts/verify_wayland_abi.py --qemu "$(QEMU)"

check: quality verify-qemu verify-wayland-abi

modules: export-ddk
	@$(MAKE) -C drivers/dummy \
		MILO_DDK_DIR="$(CURDIR)/$(DDK_EXPORT_DIR)" \
		BUILD_DIR="$(CURDIR)/$(MODULES_DIR)/dummy" all
	@echo "[MODULES] Built standalone DDK module archives in $(MODULES_DIR)/"

DDK_EXPORT_DIR := $(BUILD_DIR)/ddk
export-ddk:
	@rm -rf $(DDK_EXPORT_DIR)
	@mkdir -p $(DDK_EXPORT_DIR)/include/ddk
	@cp -r include/ddk/. $(DDK_EXPORT_DIR)/include/ddk/
	@cp drivers/ddk.mk $(DDK_EXPORT_DIR)/ddk.mk
	@echo "[DDK] Exported standalone SDK to $(DDK_EXPORT_DIR)/"

arch/memory_config.hpp: arch/$(ARCH)/memory_config.hpp
	@mkdir -p arch
	cp $< $@

# Link as ELF executable first
$(BUILD_DIR)/kernel.elf: $(OBJS) $(KERNEL_LINK_DRIVER_OBJS)
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) -o $@ $^

# Extract flat binary image with objcopy for QEMU Linux bootloader
$(BUILD_DIR)/$(TARGET): $(BUILD_DIR)/kernel.elf
	$(OBJCOPY) -O binary $< $@

# Modular DDK drivers compile strictly with -I$(MILO_DDK_DIR)/include (no -Ikernel or -Iarch)
$(BUILD_DIR)/drivers/%.o: drivers/%.cpp
	@mkdir -p $(dir $@)
	$(DDK_CXX) $(DDK_CXXFLAGS) -c $< -o $@

$(BUILD_DIR)/%.o: %.cpp arch/memory_config.hpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -Iinclude -Ikernel -Iarch/$(ARCH) -c $< -o $@

$(BUILD_DIR)/%.o: %.s
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) $< -o $@

# --- Host Unit Tests (snitch) & Coverage (gcov) ---
# Arguments are variable names to avoid splitting flag lists that contain commas.
define define_host_variant
$($(1))/%.o: %.cpp arch/memory_config.hpp
	@mkdir -p $$(dir $$@)
	$$(HOST_CXX) $$($(4)) $$(HOST_INCLUDES) -c $$< -o $$@

$($(2)): $($(3))
	@mkdir -p $$(dir $$@)
	$$(HOST_CXX) $$^ $$($(5)) -o $$@
endef

$(eval $(call define_host_variant,HOST_BUILD_DIR,HOST_TEST_BIN,HOST_TEST_OBJS,HOST_CXXFLAGS,HOST_LDFLAGS))
$(eval $(call define_host_variant,HOST_COV_DIR,HOST_COV_BIN,HOST_COV_OBJS,HOST_COV_CXXFLAGS,HOST_COV_LDFLAGS))

HOST_TEST_FILTER ?=

# --- Unified Test Execution & Reporting ---
test-host: $(HOST_TEST_BIN) $(HOST_COV_BIN)
	@mkdir -p $(REPORTS_DIR)
	@echo "[TEST-HOST] Running ASan/UBSan test suite..."
	./$(HOST_TEST_BIN) $(if $(HOST_TEST_FILTER),"$(HOST_TEST_FILTER)",)
	@echo "[COVERAGE] Capturing gcov traces and XML test report..."
	@find $(HOST_COV_DIR) -name '*.gcda' -delete
	./$(HOST_COV_BIN) -r xml -o $(REPORTS_DIR)/test_report.xml
	@echo "[GCOVR] Generating terminal summary, HTML dashboard, and CI XML artifacts..."
	gcovr -j $(NPROC) -r . --object-directory $(HOST_COV_DIR) --filter 'kernel/' \
		--txt \
		--html-details $(REPORTS_DIR)/coverage_report.html \
		--cobertura $(REPORTS_DIR)/cobertura.xml \
		--jacoco $(REPORTS_DIR)/jacoco.xml
	@echo "Test and coverage reports generated in $(REPORTS_DIR)/"

# Run a focused host test slice by subsystem name (e.g. `make test-host-slice SUBSYSTEM=fs`)
test-host-slice: $(HOST_TEST_BIN)
	@filter="$(HOST_TEST_FILTER)"; \
	if [ -z "$$filter" ]; then \
		case "$(SUBSYSTEM)" in \
			fs) filter="*[fs]*" ;; \
			ipc) filter="*[ipc]*" ;; \
			net) filter="*[net]*" ;; \
			mm) filter="*[mm]*" ;; \
			process) filter="*[process]*" ;; \
			syscalls) filter="*[syscalls]*" ;; \
			drivers) filter="*[virtio]*" ;; \
			"") echo "Usage: make test-host-slice SUBSYSTEM=<fs|ipc|net|mm|process|syscalls|drivers> (or HOST_TEST_FILTER=...)"; exit 1 ;; \
			*) filter="*[$(SUBSYSTEM)]*" ;; \
		esac; \
	fi; \
	echo "[TEST-HOST-SLICE] Running $$filter..."; \
	./$(HOST_TEST_BIN) "$$filter"

clean-tests:
	rm -rf $(HOST_BUILD_DIR) $(HOST_COV_DIR)

MUSL_CC       ?= $(shell command -v aarch64-linux-musl-gcc 2>/dev/null || echo /opt/aarch64-musl/bin/musl-gcc)
HAS_MUSL_CC   := $(wildcard $(MUSL_CC))
MUSL_SYSROOT  := /opt/aarch64-musl
MUSL_USER_BIN := $(if $(HAS_MUSL_CC),$(BUILD_DIR)/user/hello_musl)
DYN_USER_BIN  := $(if $(HAS_MUSL_CC),$(BUILD_DIR)/user/hello_dyn)
FB_USER_BIN   := $(if $(HAS_MUSL_CC),$(BUILD_DIR)/user/fb_test)
EVDEV_USER_BIN := $(if $(HAS_MUSL_CC),$(BUILD_DIR)/user/evdev_smoke)
UNIX_SRV_BIN  := $(if $(HAS_MUSL_CC),$(BUILD_DIR)/user/unix_echo_server)
UNIX_CLI_BIN  := $(if $(HAS_MUSL_CC),$(BUILD_DIR)/user/unix_echo_client)
UNIX_SMOKE_BIN := $(if $(HAS_MUSL_CC),$(BUILD_DIR)/user/unix_sock_smoke)
TEST_MILO_USER_BIN := $(if $(HAS_MUSL_CC),$(BUILD_DIR)/user/test_milo)
STRESS_MILO_USER_BIN := $(if $(HAS_MUSL_CC),$(BUILD_DIR)/user/stress_milo)
WL_COMPOSITOR_BIN  := $(if $(HAS_MUSL_CC),$(BUILD_DIR)/user/wl_compositor)
WL_CLIENT_BIN      := $(if $(HAS_MUSL_CC),$(BUILD_DIR)/user/wl_client)
ROOT_VFS_SRV_BIN   := $(if $(HAS_MUSL_CC),$(BUILD_DIR)/user/root_vfs_server)
NET_TCPIP_SRV_BIN  := $(if $(HAS_MUSL_CC),$(BUILD_DIR)/user/net_tcpip_server)
USERSPACE_SERVER_BINS := $(UNIX_SRV_BIN) $(WL_COMPOSITOR_BIN) $(ROOT_VFS_SRV_BIN) $(NET_TCPIP_SRV_BIN)
USERSPACE_APP_BINS    := $(BUILD_DIR)/user/hello $(MUSL_USER_BIN) $(DYN_USER_BIN) \
                         $(FB_USER_BIN) $(EVDEV_USER_BIN) $(UNIX_CLI_BIN) \
                         $(UNIX_SMOKE_BIN) $(TEST_MILO_USER_BIN) $(STRESS_MILO_USER_BIN) $(WL_CLIENT_BIN)
MUSL_LDSO_LIB := $(wildcard $(MUSL_SYSROOT)/lib/libc.so)
LINUX_VER := 6.6.63

servers: $(USERSPACE_SERVER_BINS)
	@echo "[SERVERS] Built EL0 userspace server binaries."

userspace: servers $(USERSPACE_APP_BINS)
	@echo "[USERSPACE] Built EL0 server and application binaries."

setup-musl:
	@curl -fL https://musl.libc.org/releases/musl-1.2.5.tar.gz | tar -xz -C /tmp
	@cd /tmp/musl-1.2.5 && CC=$(PREFIX)gcc CROSS_COMPILE=$(PREFIX) ./configure --prefix=/opt/aarch64-musl --target=aarch64-linux-gnu && $(MAKE) -j$$(nproc) && sudo $(MAKE) install
	@curl -fL https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-$(LINUX_VER).tar.xz | tar -xJ -C /tmp
	@cd /tmp/linux-$(LINUX_VER) && sudo $(MAKE) ARCH=arm64 INSTALL_HDR_PATH=/opt/aarch64-musl headers_install
	@sudo ln -sf /opt/aarch64-musl/bin/musl-gcc /usr/local/bin/aarch64-linux-musl-gcc
	@for tool in ar ld nm objcopy objdump ranlib strip; do \
		sudo ln -sf /usr/bin/$(PREFIX)$$tool /usr/local/bin/aarch64-linux-musl-$$tool; \
	done
	sudo rm -rf /tmp/musl-1.2.5 /tmp/linux-$(LINUX_VER)

# Base EL0 payloads compiled once into $(BUILD_DIR)/user/
$(BUILD_DIR)/user/hello: user/hello.s
	@mkdir -p $(dir $@)
	$(AS) $(ASFLAGS) $< -o $(BUILD_DIR)/user/hello.o
	$(LD) -nostdlib -z max-page-size=0x1000 -e _start -Ttext=0x00400000 -o $@ $(BUILD_DIR)/user/hello.o

$(BUILD_DIR)/user/hello_dyn: user/hello_dyn.c
	@mkdir -p $(dir $@)
	$(MUSL_CC) -O2 -Wall -Wextra -Wl,-dynamic-linker,/lib/ld-musl-aarch64.so.1 $< -o $@ || true

$(BUILD_DIR)/user/hello_musl: user/hello_musl.c
	@mkdir -p $(dir $@)
	$(MUSL_CC) -static -O2 -Wall -Wextra $< -o $@

$(BUILD_DIR)/user/fb_test: user/fb_test.c
	@mkdir -p $(dir $@)
	$(MUSL_CC) -static -O2 -Wall -Wextra $< -o $@

$(BUILD_DIR)/user/evdev_smoke: user/evdev_smoke.c
	@mkdir -p $(dir $@)
	$(MUSL_CC) -static -O2 -Wall -Wextra $< -o $@

$(BUILD_DIR)/user/unix_echo_server: user/unix_echo_server.c
	@mkdir -p $(dir $@)
	$(MUSL_CC) -static -O2 -Wall -Wextra $< -o $@

$(BUILD_DIR)/user/unix_echo_client: user/unix_echo_client.c
	@mkdir -p $(dir $@)
	$(MUSL_CC) -static -O2 -Wall -Wextra $< -o $@

$(BUILD_DIR)/user/unix_sock_smoke: user/unix_sock_smoke.c
	@mkdir -p $(dir $@)
	$(MUSL_CC) -static -O2 -Wall -Wextra $< -o $@

$(BUILD_DIR)/user/test_milo: user/test_milo.c
	@mkdir -p $(dir $@)
	$(MUSL_CC) -static -O2 -Wall -Wextra $< -o $@

$(BUILD_DIR)/user/stress_milo: user/stress_milo.c
	@mkdir -p $(dir $@)
	$(MUSL_CC) -static -O2 -Wall -Wextra -Werror $< -o $@

$(BUILD_DIR)/user/wl_compositor: user/wl_compositor.c user/wl_proto.h
	@mkdir -p $(dir $@)
	$(MUSL_CC) -static -O2 -Wall -Wextra -Werror $< -o $@

$(BUILD_DIR)/user/wl_client: user/wl_client.c user/wl_proto.h
	@mkdir -p $(dir $@)
	$(MUSL_CC) -static -O2 -Wall -Wextra -Werror -pthread $< -o $@

$(BUILD_DIR)/user/root_vfs_server: user/root_vfs_server.c
	@mkdir -p $(dir $@)
	$(MUSL_CC) -static -O2 -Wall -Wextra -Werror $< -o $@

$(BUILD_DIR)/user/net_tcpip_server: user/net_tcpip_server.c
	@mkdir -p $(dir $@)
	$(MUSL_CC) -static -O2 -Wall -Wextra -Werror $< -o $@

# --- BusyBox Initrd (initrds/busybox.cpio) ---
BUSYBOX_VER := 1.36.1
BUSYBOX_BIN := $(BUILD_DIR)/busybox-$(BUSYBOX_VER)/busybox

$(BUSYBOX_BIN):
	@mkdir -p $(BUILD_DIR)
	@if [ ! -d "$(BUILD_DIR)/busybox-$(BUSYBOX_VER)" ]; then \
		curl -fL https://busybox.net/downloads/busybox-$(BUSYBOX_VER).tar.bz2 | tar -xj -C $(BUILD_DIR); \
	fi
	@cd $(BUILD_DIR)/busybox-$(BUSYBOX_VER) && \
		$(MAKE) defconfig && \
		sed -i 's/# CONFIG_STATIC is not set/CONFIG_STATIC=y/' .config && \
		sed -i 's/CONFIG_TC=y/# CONFIG_TC is not set/' .config && \
		$(MAKE) -j$$(nproc) CROSS_COMPILE=aarch64-linux-musl- CC="$(MUSL_CC)"

$(BUSYBOX_CPIO): $(BUILD_DIR)/user/hello $(MUSL_USER_BIN) $(DYN_USER_BIN) $(FB_USER_BIN) $(EVDEV_USER_BIN) $(UNIX_SRV_BIN) $(UNIX_CLI_BIN) $(UNIX_SMOKE_BIN) $(TEST_MILO_USER_BIN) $(STRESS_MILO_USER_BIN) $(WL_COMPOSITOR_BIN) $(WL_CLIENT_BIN) $(ROOT_VFS_SRV_BIN) $(NET_TCPIP_SRV_BIN) $(wildcard $(BUSYBOX_BIN))
	@rm -rf $(BUSYBOX_ROOTFS_DIR)
	@mkdir -p $(INITRDS_DIR) $(BUSYBOX_ROOTFS_DIR)/bin $(BUSYBOX_ROOTFS_DIR)/lib $(BUSYBOX_ROOTFS_DIR)/dev $(BUSYBOX_ROOTFS_DIR)/proc $(BUSYBOX_ROOTFS_DIR)/sys $(BUSYBOX_ROOTFS_DIR)/tmp
	@echo "milo-initrd-v1" > $(BUSYBOX_ROOTFS_DIR)/init.txt
	@install -m 0755 $(BUILD_DIR)/user/hello $(BUSYBOX_ROOTFS_DIR)/bin/hello
	@if [ -f "$(BUILD_DIR)/user/hello_musl" ]; then \
		install -m 0755 $(BUILD_DIR)/user/hello_musl $(BUSYBOX_ROOTFS_DIR)/bin/hello_musl; \
	fi
	@if [ -f "$(BUILD_DIR)/user/hello_dyn" ]; then \
		install -m 0755 $(BUILD_DIR)/user/hello_dyn $(BUSYBOX_ROOTFS_DIR)/bin/hello_dyn; \
	fi
	@if [ -f "$(BUILD_DIR)/user/fb_test" ]; then \
		install -m 0755 $(BUILD_DIR)/user/fb_test $(BUSYBOX_ROOTFS_DIR)/bin/fb_test; \
	fi
	@if [ -f "$(BUILD_DIR)/user/evdev_smoke" ]; then \
		install -m 0755 $(BUILD_DIR)/user/evdev_smoke $(BUSYBOX_ROOTFS_DIR)/bin/evdev_smoke; \
	fi
	@if [ -f "$(BUILD_DIR)/user/unix_echo_server" ]; then \
		install -m 0755 $(BUILD_DIR)/user/unix_echo_server $(BUSYBOX_ROOTFS_DIR)/bin/unix_echo_server; \
	fi
	@if [ -f "$(BUILD_DIR)/user/unix_echo_client" ]; then \
		install -m 0755 $(BUILD_DIR)/user/unix_echo_client $(BUSYBOX_ROOTFS_DIR)/bin/unix_echo_client; \
	fi
	@if [ -f "$(BUILD_DIR)/user/unix_sock_smoke" ]; then \
		install -m 0755 $(BUILD_DIR)/user/unix_sock_smoke $(BUSYBOX_ROOTFS_DIR)/bin/unix_sock_smoke; \
	fi
	@if [ -f "$(BUILD_DIR)/user/test_milo" ]; then \
		install -m 0755 $(BUILD_DIR)/user/test_milo $(BUSYBOX_ROOTFS_DIR)/bin/test_milo; \
	fi
	@if [ -f "$(BUILD_DIR)/user/stress_milo" ]; then \
		install -m 0755 $(BUILD_DIR)/user/stress_milo $(BUSYBOX_ROOTFS_DIR)/bin/stress_milo; \
	fi
	@if [ -f "$(BUILD_DIR)/user/wl_compositor" ]; then \
		install -m 0755 $(BUILD_DIR)/user/wl_compositor $(BUSYBOX_ROOTFS_DIR)/bin/wl_compositor; \
	fi
	@if [ -f "$(BUILD_DIR)/user/wl_client" ]; then \
		install -m 0755 $(BUILD_DIR)/user/wl_client $(BUSYBOX_ROOTFS_DIR)/bin/wl_client; \
	fi
	@if [ -f "$(BUILD_DIR)/user/root_vfs_server" ]; then \
		install -m 0755 $(BUILD_DIR)/user/root_vfs_server $(BUSYBOX_ROOTFS_DIR)/bin/root_vfs_server; \
	fi
	@if [ -f "$(BUILD_DIR)/user/net_tcpip_server" ]; then \
		install -m 0755 $(BUILD_DIR)/user/net_tcpip_server $(BUSYBOX_ROOTFS_DIR)/bin/net_tcpip_server; \
	fi
	@if [ -f "$(MUSL_SYSROOT)/lib/libc.so" ]; then \
		install -m 0755 $(MUSL_SYSROOT)/lib/libc.so $(BUSYBOX_ROOTFS_DIR)/lib/libc.so && \
		ln -sf libc.so $(BUSYBOX_ROOTFS_DIR)/lib/ld-musl-aarch64.so.1 && \
		ln -sf ld-musl-aarch64.so.1 $(BUSYBOX_ROOTFS_DIR)/lib/ld.so; \
	fi
	@if [ -f "$(BUSYBOX_BIN)" ]; then \
		install -m 0755 $(BUSYBOX_BIN) $(BUSYBOX_ROOTFS_DIR)/bin/busybox && \
		ln -sf busybox $(BUSYBOX_ROOTFS_DIR)/bin/sh && \
		for app in ls cat echo pwd ps uname grep wc head tail mkdir rmdir rm cp mv touch free sleep true false; do \
			ln -sf busybox $(BUSYBOX_ROOTFS_DIR)/bin/$$app; \
		done; \
	fi
	@cd $(BUSYBOX_ROOTFS_DIR) && find . | cpio -o -H newc > ../../$(BUSYBOX_CPIO) 2>/dev/null

setup-busybox: $(BUSYBOX_BIN)
	@$(MAKE) $(BUSYBOX_CPIO)

# --- GNU Bash Initrd (initrds/bash.cpio) ---
BASH_VER := 5.2.37
BASH_DIR := $(BUILD_DIR)/bash-$(BASH_VER)
BASH_BIN := $(BASH_DIR)/bash

$(BASH_BIN):
	@mkdir -p $(BUILD_DIR)
	@if [ ! -d "$(BASH_DIR)" ]; then \
		curl -fL https://ftp.gnu.org/gnu/bash/bash-$(BASH_VER).tar.gz | tar -xz -C $(BUILD_DIR); \
	fi
	@cd $(BASH_DIR) && \
		CC="$(MUSL_CC)" \
		CFLAGS="-Os -static" \
		LDFLAGS="-static" \
		./configure \
			--host=aarch64-linux-musl \
			--enable-static-link \
			--without-bash-malloc \
			--disable-nls \
			--enable-readline \
			--enable-job-control \
			--enable-process-substitution && \
		$(MAKE) -j$$(nproc) && \
		aarch64-linux-musl-strip bash

$(BASH_CPIO): $(BUILD_DIR)/user/hello $(MUSL_USER_BIN) $(DYN_USER_BIN) $(FB_USER_BIN) $(EVDEV_USER_BIN) $(UNIX_SRV_BIN) $(UNIX_CLI_BIN) $(UNIX_SMOKE_BIN) $(TEST_MILO_USER_BIN) $(STRESS_MILO_USER_BIN) $(WL_COMPOSITOR_BIN) $(WL_CLIENT_BIN) $(ROOT_VFS_SRV_BIN) $(NET_TCPIP_SRV_BIN) $(BASH_BIN)
	@rm -rf $(BASH_ROOTFS_DIR)
	@mkdir -p $(INITRDS_DIR) $(BASH_ROOTFS_DIR)/bin $(BASH_ROOTFS_DIR)/lib $(BASH_ROOTFS_DIR)/dev $(BASH_ROOTFS_DIR)/proc $(BASH_ROOTFS_DIR)/sys $(BASH_ROOTFS_DIR)/tmp
	@echo "milo-initrd-v1" > $(BASH_ROOTFS_DIR)/init.txt
	@install -m 0755 $(BUILD_DIR)/user/hello $(BASH_ROOTFS_DIR)/bin/hello
	@if [ -f "$(BUILD_DIR)/user/hello_musl" ]; then \
		install -m 0755 $(BUILD_DIR)/user/hello_musl $(BASH_ROOTFS_DIR)/bin/hello_musl; \
	fi
	@if [ -f "$(BUILD_DIR)/user/hello_dyn" ]; then \
		install -m 0755 $(BUILD_DIR)/user/hello_dyn $(BASH_ROOTFS_DIR)/bin/hello_dyn; \
	fi
	@if [ -f "$(BUILD_DIR)/user/fb_test" ]; then \
		install -m 0755 $(BUILD_DIR)/user/fb_test $(BASH_ROOTFS_DIR)/bin/fb_test; \
	fi
	@if [ -f "$(BUILD_DIR)/user/evdev_smoke" ]; then \
		install -m 0755 $(BUILD_DIR)/user/evdev_smoke $(BASH_ROOTFS_DIR)/bin/evdev_smoke; \
	fi
	@if [ -f "$(BUILD_DIR)/user/unix_echo_server" ]; then \
		install -m 0755 $(BUILD_DIR)/user/unix_echo_server $(BASH_ROOTFS_DIR)/bin/unix_echo_server; \
	fi
	@if [ -f "$(BUILD_DIR)/user/unix_echo_client" ]; then \
		install -m 0755 $(BUILD_DIR)/user/unix_echo_client $(BASH_ROOTFS_DIR)/bin/unix_echo_client; \
	fi
	@if [ -f "$(BUILD_DIR)/user/unix_sock_smoke" ]; then \
		install -m 0755 $(BUILD_DIR)/user/unix_sock_smoke $(BASH_ROOTFS_DIR)/bin/unix_sock_smoke; \
	fi
	@if [ -f "$(BUILD_DIR)/user/test_milo" ]; then \
		install -m 0755 $(BUILD_DIR)/user/test_milo $(BASH_ROOTFS_DIR)/bin/test_milo; \
	fi
	@if [ -f "$(BUILD_DIR)/user/stress_milo" ]; then \
		install -m 0755 $(BUILD_DIR)/user/stress_milo $(BASH_ROOTFS_DIR)/bin/stress_milo; \
	fi
	@if [ -f "$(BUILD_DIR)/user/wl_compositor" ]; then \
		install -m 0755 $(BUILD_DIR)/user/wl_compositor $(BASH_ROOTFS_DIR)/bin/wl_compositor; \
	fi
	@if [ -f "$(BUILD_DIR)/user/wl_client" ]; then \
		install -m 0755 $(BUILD_DIR)/user/wl_client $(BASH_ROOTFS_DIR)/bin/wl_client; \
	fi
	@if [ -f "$(BUILD_DIR)/user/root_vfs_server" ]; then \
		install -m 0755 $(BUILD_DIR)/user/root_vfs_server $(BASH_ROOTFS_DIR)/bin/root_vfs_server; \
	fi
	@if [ -f "$(BUILD_DIR)/user/net_tcpip_server" ]; then \
		install -m 0755 $(BUILD_DIR)/user/net_tcpip_server $(BASH_ROOTFS_DIR)/bin/net_tcpip_server; \
	fi
	@if [ -f "$(MUSL_SYSROOT)/lib/libc.so" ]; then \
		install -m 0755 $(MUSL_SYSROOT)/lib/libc.so $(BASH_ROOTFS_DIR)/lib/libc.so && \
		ln -sf libc.so $(BASH_ROOTFS_DIR)/lib/ld-musl-aarch64.so.1 && \
		ln -sf ld-musl-aarch64.so.1 $(BASH_ROOTFS_DIR)/lib/ld.so; \
	fi
	@install -m 0755 $(BASH_BIN) $(BASH_ROOTFS_DIR)/bin/bash
	@ln -sf bash $(BASH_ROOTFS_DIR)/bin/sh
	@cd $(BASH_ROOTFS_DIR) && find . | cpio -o -H newc > ../../$(BASH_CPIO) 2>/dev/null
setup-bash: $(BASH_CPIO)

# --- Precompiled Debian arm64 GNU Bash Initrd (initrds/debian-bash.cpio) ---
$(DEBIAN_BASH_CPIO): $(BUILD_DIR)/user/hello $(MUSL_USER_BIN) $(DYN_USER_BIN) $(FB_USER_BIN) $(EVDEV_USER_BIN) $(UNIX_SRV_BIN) $(UNIX_CLI_BIN) $(UNIX_SMOKE_BIN) $(TEST_MILO_USER_BIN) $(STRESS_MILO_USER_BIN) $(WL_COMPOSITOR_BIN) $(WL_CLIENT_BIN) scripts/setup_debian_bash.sh scripts/setup_debian_coreutils.sh
	@rm -rf $(DEBIAN_BASH_ROOTFS_DIR)
	@mkdir -p $(INITRDS_DIR) $(DEBIAN_BASH_ROOTFS_DIR)/bin $(DEBIAN_BASH_ROOTFS_DIR)/lib $(DEBIAN_BASH_ROOTFS_DIR)/dev $(DEBIAN_BASH_ROOTFS_DIR)/proc $(DEBIAN_BASH_ROOTFS_DIR)/sys $(DEBIAN_BASH_ROOTFS_DIR)/tmp
	@echo "milo-initrd-v1" > $(DEBIAN_BASH_ROOTFS_DIR)/init.txt
	@install -m 0755 $(BUILD_DIR)/user/hello $(DEBIAN_BASH_ROOTFS_DIR)/bin/hello
	@for bin in hello_musl hello_dyn fb_test evdev_smoke unix_echo_server unix_echo_client unix_sock_smoke test_milo stress_milo wl_compositor wl_client; do \
		if [ -f "$(BUILD_DIR)/user/$$bin" ]; then \
			install -m 0755 "$(BUILD_DIR)/user/$$bin" "$(DEBIAN_BASH_ROOTFS_DIR)/bin/$$bin"; \
		fi; \
	done
	@if [ -f "$(MUSL_SYSROOT)/lib/libc.so" ]; then \
		install -m 0755 $(MUSL_SYSROOT)/lib/libc.so $(DEBIAN_BASH_ROOTFS_DIR)/lib/libc.so && \
		ln -sf libc.so $(DEBIAN_BASH_ROOTFS_DIR)/lib/ld-musl-aarch64.so.1 && \
		ln -sf ld-musl-aarch64.so.1 $(DEBIAN_BASH_ROOTFS_DIR)/lib/ld.so; \
	fi
	@bash scripts/setup_debian_bash.sh $(DEBIAN_BASH_DEBS_DIR) $(DEBIAN_BASH_ROOTFS_DIR)
	@cd $(DEBIAN_BASH_ROOTFS_DIR) && find . | cpio -o -H newc > ../../$(DEBIAN_BASH_CPIO) 2>/dev/null

setup-debian-bash: $(DEBIAN_BASH_CPIO)

# --- Precompiled Debian arm64 Wayland Clients Initrd (initrds/debian-wayland.cpio) ---
$(DEBIAN_WAYLAND_CPIO): $(BUILD_DIR)/user/hello $(MUSL_USER_BIN) $(DYN_USER_BIN) $(FB_USER_BIN) $(EVDEV_USER_BIN) $(UNIX_SRV_BIN) $(UNIX_CLI_BIN) $(UNIX_SMOKE_BIN) $(TEST_MILO_USER_BIN) $(STRESS_MILO_USER_BIN) $(WL_COMPOSITOR_BIN) $(WL_CLIENT_BIN) scripts/setup_debian_bash.sh scripts/setup_debian_wayland.sh | $(DEBIAN_BASH_CPIO)
	@rm -rf $(DEBIAN_WAYLAND_ROOTFS_DIR)
	@mkdir -p $(INITRDS_DIR) $(DEBIAN_WAYLAND_ROOTFS_DIR)/bin $(DEBIAN_WAYLAND_ROOTFS_DIR)/lib $(DEBIAN_WAYLAND_ROOTFS_DIR)/dev $(DEBIAN_WAYLAND_ROOTFS_DIR)/proc $(DEBIAN_WAYLAND_ROOTFS_DIR)/sys $(DEBIAN_WAYLAND_ROOTFS_DIR)/tmp
	@echo "milo-initrd-v1" > $(DEBIAN_WAYLAND_ROOTFS_DIR)/init.txt
	@install -m 0755 $(BUILD_DIR)/user/hello $(DEBIAN_WAYLAND_ROOTFS_DIR)/bin/hello
	@for bin in hello_musl hello_dyn fb_test evdev_smoke unix_echo_server unix_echo_client unix_sock_smoke test_milo stress_milo wl_compositor wl_client; do \
		if [ -f "$(BUILD_DIR)/user/$$bin" ]; then \
			install -m 0755 "$(BUILD_DIR)/user/$$bin" "$(DEBIAN_WAYLAND_ROOTFS_DIR)/bin/$$bin"; \
		fi; \
	done
	@if [ -f "$(MUSL_SYSROOT)/lib/libc.so" ]; then \
		install -m 0755 $(MUSL_SYSROOT)/lib/libc.so $(DEBIAN_WAYLAND_ROOTFS_DIR)/lib/libc.so && \
		ln -sf libc.so $(DEBIAN_WAYLAND_ROOTFS_DIR)/lib/ld-musl-aarch64.so.1 && \
		ln -sf ld-musl-aarch64.so.1 $(DEBIAN_WAYLAND_ROOTFS_DIR)/lib/ld.so; \
	fi
	@bash scripts/setup_debian_wayland.sh $(DEBIAN_BASH_DEBS_DIR) $(DEBIAN_WAYLAND_ROOTFS_DIR)
	@cd $(DEBIAN_WAYLAND_ROOTFS_DIR) && find . | cpio -o -H newc > ../../$(DEBIAN_WAYLAND_CPIO) 2>/dev/null

setup-debian-wayland: $(DEBIAN_WAYLAND_CPIO)

-include $(DEPS)
-include $(HOST_TEST_DEPS)
-include $(HOST_COV_DEPS)

clean:
	rm -rf $(BUILD_DIR)/kernel $(BUILD_DIR)/arch $(BUILD_DIR)/drivers $(BUILD_DIR)/minimal $(BUILD_DIR)/slim-desktop \
	       $(MODULES_DIR) $(DDK_EXPORT_DIR) \
	       $(BUILD_DIR)/$(TARGET) $(BUILD_DIR)/kernel.elf \
	       $(HOST_BUILD_DIR) $(HOST_COV_DIR) $(REPORTS_DIR) \
	       $(BUSYBOX_ROOTFS_DIR) $(BASH_ROOTFS_DIR) $(DEBIAN_BASH_ROOTFS_DIR) arch/memory_config.hpp

distclean:
	rm -rf $(BUILD_DIR) arch/memory_config.hpp compile_commands.json $(DISK_IMG) \
	       dump-for-ai-*.txt dump-index.txt initrds/bash.cpio initrds/busybox.cpio initrds/debian-bash.cpio initrds/debian-wayland.cpio

# QEMU Executable & Flags
QEMU             ?= qemu-system-aarch64
QEMU_VNC_DISPLAY ?= 0.0.0.0:0
QEMU_COMMON_FLAGS := -M virt \
                     -cpu cortex-a57 \
                     -m 256M \
                     -kernel $(BUILD_DIR)/$(TARGET) \
                     -initrd $(INITRD) \
                     -global virtio-mmio.force-legacy=false \
                     -drive file=disk.img,format=raw,if=none,id=hd0 \
                     -device virtio-blk-device,drive=hd0 \
                     -netdev user,id=net0 \
                     -device virtio-net-device,netdev=net0 \
                     -device virtio-gpu-device \
                     -device virtio-keyboard-device \
                     -device virtio-tablet-device
QEMUFLAGS      := $(QEMU_COMMON_FLAGS) -nographic
QEMU_VNC_FLAGS := $(QEMU_COMMON_FLAGS) -vnc $(QEMU_VNC_DISPLAY) -serial mon:stdio
GDB       ?= gdb-multiarch

DISK_IMG ?= disk.img
DISK_SIZE_MB ?= 4

$(DISK_IMG):
	dd if=/dev/zero of=$@ bs=1M count=$(DISK_SIZE_MB)
	mkfs.ext2 -F -q -b 1024 $@

.PHONY: disk
disk: $(DISK_IMG)

run: $(BUILD_DIR)/$(TARGET) $(INITRD) $(DISK_IMG)
	$(QEMU) $(QEMUFLAGS)

run-vnc: $(BUILD_DIR)/$(TARGET) $(INITRD) $(DISK_IMG)
	@echo "Starting QEMU with VNC on $(QEMU_VNC_DISPLAY) (connect VNC viewer to localhost:5900; press Ctrl-A X to exit)"
	$(QEMU) $(QEMU_VNC_FLAGS)

debug: $(BUILD_DIR)/$(TARGET) $(INITRD)
	@echo "Starting QEMU in debug mode. Connect with: make gdb"
	$(QEMU) $(QEMUFLAGS) -s -S

# Attach GDB using the ELF symbol file
gdb: $(BUILD_DIR)/kernel.elf
	$(GDB) $(BUILD_DIR)/kernel.elf -ex "target remote localhost:1234" -ex "layout split"

# Find all project source/header files for formatting/linting targets
HDRS := $(shell find include kernel arch tests drivers user -name '*.hpp' -o -name '*.h' 2>/dev/null)
TEST_FORMAT_SRCS := $(HOST_TEST_CASE_SRCS)

# --- Compilation Database Generation (incremental, without clean rebuilds) ---
compile_commands.json: Makefile kernel/kernel.mk arch/$(ARCH)/arch.mk arch/memory_config.hpp scripts/generate_compile_commands.py tests/host tests/host/mocks kernel/shell/tests
	@echo "[COMPILE-DB] Updating compile_commands.json..."
	@python3 scripts/generate_compile_commands.py \
		--cxx "$(CXX)" \
		--cxxflags "$(CXXFLAGS)" \
		--kernel-includes "-Iinclude -Ikernel -Iarch/$(ARCH)" \
		--build-dir "$(BUILD_DIR)" \
		--kernel-srcs $(ALL_CXX_SRCS) \
		--host-cxx "$(HOST_CXX)" \
		--host-cxxflags "$(HOST_CXXFLAGS)" \
		--host-includes "$(HOST_INCLUDES)" \
		--host-build-dir "$(HOST_BUILD_DIR)" \
		--host-srcs $(HOST_ONLY_TEST_SRCS) \
		--output $@

# --- Code Quality Targets ---
lint: compile_commands.json
	@echo "[LINT] Running clang-tidy on C++ sources..."
	@python3 scripts/generate_quality_report.py -j $(NPROC)

format:
	@echo "[FORMAT] Formatting sources with clang-format..."
	clang-format -i $(ALL_CXX_SRCS) $(DRIVER_SRCS) $(TEST_FORMAT_SRCS) $(SRCS_C) $(HDRS)

format-check:
	@echo "[FORMAT-CHECK] Checking source formatting..."
	clang-format --dry-run --Werror $(ALL_CXX_SRCS) $(DRIVER_SRCS) $(TEST_FORMAT_SRCS) $(SRCS_C) $(HDRS)

lint-report: compile_commands.json
	@python3 scripts/generate_quality_report.py -j $(NPROC) $(LINT_REPORT_FLAGS) $(LINT_FILES)

license-check:
	@echo "[LICENSE-CHECK] Verifying SPDX and copyright headers..."
	@python3 scripts/check_license_headers.py --check

test-scripts:
	@echo "[TEST-SCRIPTS] Running Python script unit tests..."
	@python3 -m unittest discover -s scripts -p "test_*.py" -v

quality:
	@$(MAKE) $(if $(findstring -j,$(MAKEFLAGS)),,-j$(NPROC)) format-check license-check test-scripts
	@$(MAKE) $(if $(findstring -j,$(MAKEFLAGS)),,-j$(NPROC)) test-host
	@$(MAKE) lint-report LINT_REPORT_FLAGS="--skip-format $(LINT_REPORT_FLAGS)" LINT_FILES="$(LINT_FILES)"

setup-hooks:
	git config core.hooksPath .githooks
	chmod +x .githooks/pre_commit
	@echo "[HOOKS] Configured git core.hooksPath -> .githooks"

commit:
	@if ! git rev-parse --is-inside-work-tree >/dev/null 2>&1; then \
		echo "❌ [COMMIT] Not inside a git working tree." >&2; \
		exit 1; \
	fi
	@git_dir="$$(git rev-parse --git-dir)"; \
	if [ "$${ALLOW_EMPTY:-0}" != "1" ] && \
	   [ ! -f "$${git_dir}/MERGE_HEAD" ] && \
	   [ ! -f "$${git_dir}/CHERRY_PICK_HEAD" ] && \
	   [ ! -f "$${git_dir}/REVERT_HEAD" ]; then \
		if git rev-parse --verify HEAD >/dev/null 2>&1; then \
			if git diff --cached --quiet; then \
				echo "❌ [COMMIT] No staged changes to commit. Stage files with 'git add' first (or pass ALLOW_EMPTY=1)." >&2; \
				exit 1; \
			fi; \
		elif [ -z "$$(git diff --cached --name-only)" ]; then \
			echo "❌ [COMMIT] No staged changes to commit. Stage files with 'git add' first (or pass ALLOW_EMPTY=1)." >&2; \
			exit 1; \
		fi; \
	fi
	@$(MAKE) quality
	MILO_MAKE_COMMIT=1 git commit $(if $(filter 1,$(ALLOW_EMPTY)),--allow-empty,)

ai-dump:
	@python3 scripts/ai_dump.py $(foreach s,$(SUBSYSTEM),--subsystem $(s)) $(AI_DUMP_PATHS)

loc:
	@python3 scripts/count_loc.py

stress-vm: all
	@bash scripts/stress_harness.sh --stage vm

stress-build: all
	@bash scripts/stress_harness.sh --stage build

stress-soak: all
	@bash scripts/stress_harness.sh --stage soak --iterations 3