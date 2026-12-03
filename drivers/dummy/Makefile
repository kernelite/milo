# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

# Standalone out-of-tree Makefile for drivers/dummy/.
# Usage: make MILO_DDK_DIR=/path/to/build/ddk

MILO_DDK_DIR ?= ../..
include $(MILO_DDK_DIR)/ddk.mk

BUILD_DIR ?= build
OBJS      := $(BUILD_DIR)/DummyDriver.o
ARCHIVE   := $(BUILD_DIR)/libdummy_driver.a
DEPS      := $(OBJS:.o=.d)

.PHONY: all clean

all: $(ARCHIVE)

$(ARCHIVE): $(OBJS)
	@mkdir -p $(dir $@)
	$(DDK_AR) rcs $@ $^

$(BUILD_DIR)/%.o: %.cpp
	@mkdir -p $(dir $@)
	$(DDK_CXX) $(DDK_CXXFLAGS) -c $< -o $@

clean:
	rm -rf $(BUILD_DIR)

-include $(DEPS)
