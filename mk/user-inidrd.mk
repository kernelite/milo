# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

MUSL_CC       ?= $(shell command -v aarch64-linux-musl-gcc 2>/dev/null || echo /opt/aarch64-musl/bin/musl-gcc)
HAS_MUSL_CC   := $(wildcard $(MUSL_CC))
MUSL_SYSROOT  := /opt/aarch64-musl
MUSL_USER_BIN := $(if $(HAS_MUSL_CC),$(BUILD_DIR)/user/hello_musl)
DYN_USER_BIN  := $(if $(HAS_MUSL_CC),$(BUILD_DIR)/user/hello_dyn)
MUSL_LDSO_LIB := $(wildcard $(MUSL_SYSROOT)/lib/libc.so)
LINUX_VER     := 6.6.63

.PHONY: setup-musl setup-busybox setup-bash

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

$(BUILD_DIR)/user/hello_musl: user/hello_musl.c
	@mkdir -p $(dir $@)
	$(MUSL_CC) -static -O2 -Wall -Wextra $< -o $@

$(BUILD_DIR)/user/hello_dyn: user/hello_dyn.c
	@mkdir -p $(dir $@)
	$(MUSL_CC) -O2 -Wall -Wextra -Wl,-dynamic-linker,/lib/ld-musl-aarch64.so.1 $< -o $@ || true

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

$(BUSYBOX_CPIO): $(BUILD_DIR)/user/hello $(MUSL_USER_BIN) $(DYN_USER_BIN) $(wildcard $(BUSYBOX_BIN))
	@rm -rf $(BUSYBOX_ROOTFS_DIR)
	@mkdir -p $(INITRDS_DIR) $(BUSYBOX_ROOTFS_DIR)/bin $(BUSYBOX_ROOTFS_DIR)/lib $(BUSYBOX_ROOTFS_DIR)/dev $(BUSYBOX_ROOTFS_DIR)/proc $(BUSYBOX_ROOTFS_DIR)/tmp
	@echo "milo-initrd-v1" > $(BUSYBOX_ROOTFS_DIR)/init.txt
	@install -m 0755 $(BUILD_DIR)/user/hello $(BUSYBOX_ROOTFS_DIR)/bin/hello
	@if [ -f "$(BUILD_DIR)/user/hello_musl" ]; then \
		install -m 0755 $(BUILD_DIR)/user/hello_musl $(BUSYBOX_ROOTFS_DIR)/bin/hello_musl; \
	fi
	@if [ -f "$(BUILD_DIR)/user/hello_dyn" ]; then \
		install -m 0755 $(BUILD_DIR)/user/hello_dyn $(BUSYBOX_ROOTFS_DIR)/bin/hello_dyn; \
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

$(BASH_CPIO): $(BUILD_DIR)/user/hello $(MUSL_USER_BIN) $(DYN_USER_BIN) $(BASH_BIN)
	@rm -rf $(BASH_ROOTFS_DIR)
	@mkdir -p $(INITRDS_DIR) $(BASH_ROOTFS_DIR)/bin $(BASH_ROOTFS_DIR)/lib $(BASH_ROOTFS_DIR)/dev $(BASH_ROOTFS_DIR)/proc $(BASH_ROOTFS_DIR)/tmp
	@echo "milo-initrd-v1" > $(BASH_ROOTFS_DIR)/init.txt
	@install -m 0755 $(BUILD_DIR)/user/hello $(BASH_ROOTFS_DIR)/bin/hello
	@if [ -f "$(BUILD_DIR)/user/hello_musl" ]; then \
		install -m 0755 $(BUILD_DIR)/user/hello_musl $(BASH_ROOTFS_DIR)/bin/hello_musl; \
	fi
	@if [ -f "$(BUILD_DIR)/user/hello_dyn" ]; then \
		install -m 0755 $(BUILD_DIR)/user/hello_dyn $(BASH_ROOTFS_DIR)/bin/hello_dyn; \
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