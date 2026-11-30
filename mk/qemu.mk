# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

QEMU      ?= qemu-system-aarch64
QEMUFLAGS := -M virt \
             -cpu cortex-a57 \
             -m 256M \
             -nographic \
             -kernel $(BUILD_DIR)/$(TARGET) \
             -initrd $(INITRD) \
             -global virtio-mmio.force-legacy=false \
             -drive file=disk.img,format=raw,if=none,id=hd0 \
             -device virtio-blk-device,drive=hd0
GDB       ?= gdb-multiarch

DISK_IMG     ?= disk.img
DISK_SIZE_MB ?= 4

.PHONY: disk run debug gdb

$(DISK_IMG):
	dd if=/dev/zero of=$@ bs=1M count=$(DISK_SIZE_MB)
	mkfs.ext2 -F -q -b 1024 $@

disk: $(DISK_IMG)

run: $(BUILD_DIR)/$(TARGET) $(INITRD) $(DISK_IMG)
	$(QEMU) $(QEMUFLAGS)

debug: $(BUILD_DIR)/$(TARGET) $(INITRD)
	@echo "Starting QEMU in debug mode. Connect with: make gdb"
	$(QEMU) $(QEMUFLAGS) -s -S

gdb: $(BUILD_DIR)/kernel.elf
	$(GDB) $(BUILD_DIR)/kernel.elf -ex "target remote localhost:1234" -ex "layout split"