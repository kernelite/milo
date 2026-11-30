# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

HDRS             := $(shell find kernel arch tests -name '*.hpp' -o -name '*.h' 2>/dev/null)
TEST_FORMAT_SRCS := $(shell find tests -name '*.cpp' 2>/dev/null)

.PHONY: lint format format-check lint-report quality

compile_commands.json: Makefile mk/toolchain.mk mk/modules.mk arch/$(ARCH)/arch.mk kernel/kernel.mk arch/memory_config.hpp scripts/generate_compile_commands.py
	@echo "[COMPILE-DB] Updating compile_commands.json..."
	@python3 scripts/generate_compile_commands.py \
		--cxx "$(CXX)" \
		--cxxflags "$(CXXFLAGS)" \
		--kernel-includes "-Ikernel -Iarch/$(ARCH)" \
		--build-dir "$(BUILD_DIR)" \
		--kernel-srcs $(SRCS_CXX) \
		--host-cxx "$(HOST_CXX)" \
		--host-cxxflags "$(HOST_CXXFLAGS)" \
		--host-includes "$(HOST_INCLUDES)" \
		--host-build-dir "$(HOST_BUILD_DIR)" \
		--host-srcs $(HOST_ONLY_TEST_SRCS) \
		--output $@

lint: compile_commands.json
	@echo "[LINT] Running clang-tidy on C++ sources..."
	@python3 scripts/generate_quality_report.py -j $(NPROC)

format:
	@echo "[FORMAT] Formatting sources with clang-format..."
	clang-format -i $(SRCS_CXX) $(TEST_FORMAT_SRCS) $(SRCS_C) $(HDRS)

format-check:
	@echo "[FORMAT-CHECK] Checking source formatting..."
	clang-format --dry-run --Werror $(SRCS_CXX) $(TEST_FORMAT_SRCS) $(SRCS_C) $(HDRS)

lint-report: compile_commands.json
	@python3 scripts/generate_quality_report.py -j $(NPROC)

quality:
	@$(MAKE) $(if $(findstring -j,$(MAKEFLAGS)),,-j$(NPROC)) format-check lint-report test-host