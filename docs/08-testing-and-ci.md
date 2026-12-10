<!--
  SPDX-License-Identifier: GPL-3.0-only
  Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>
-->

# 08 — Testing and CI

**Milo** verifies its freestanding C++20 subsystems across two complementary environments: a **host-native `snitch` unit test and coverage harness** (`HOST_TEST` under ASan, UBSan, and `gcovr`) and **on-target AArch64 QEMU `virt` tests** driven by the interactive `milo>` kernel shell and initrd user-space binaries. Automated checks are orchestrated locally by `Makefile` and `scripts/*.py` and in GitHub Actions under `.github/workflows/`.

## Host Unit Testing & Coverage (`tests/host/`, `Makefile`)

Host unit tests execute hardware-independent kernel code directly on the host using `g++` (C++20) and `snitch` (`-lsnitch`), avoiding target assembly and linking against deterministic HAL mocks (`tests/host/mocks/host_hal.{hpp,cpp}`).

### Build & Execution Targets (`Makefile`)

* **Sanitizer Test Build (`$(HOST_TEST_BIN)`):** Compiles `HOST_ONLY_TEST_SRCS` and `HOST_KERNEL_SRCS` into `build/host-tests/kernel_host_tests` with `-std=c++20 -O1 -g -Wall -Wextra -Werror -Wpedantic -fno-exceptions -fno-rtti -DHOST_TEST -DSNITCH_WITH_EXCEPTIONS=0 -Wshadow -Wconversion -Wsign-conversion -Wnull-dereference -fsanitize=address,undefined -fno-omit-frame-pointer -MMD -MP`.
* **Coverage Test Build (`$(HOST_COV_BIN)`):** Compiles the same sources into `build/host-coverage/kernel_host_coverage` with `-O0 -g --coverage` (and without ASan/UBSan flags) so `gcov` counters can be collected cleanly.
* **`make test-host` Pipeline:**
  1. Runs `./build/host-tests/kernel_host_tests` under ASan and UBSan.
  2. Clears any prior `*.gcda` files in `build/host-coverage/`, runs `./build/host-coverage/kernel_host_coverage -r xml -o build/reports/test_report.xml`, and runs `gcovr -j $(NPROC) -r . --object-directory build/host-coverage --filter 'kernel/'` to emit terminal output plus `build/reports/coverage_report.html`, `build/reports/cobertura.xml`, and `build/reports/jacoco.xml`.
* **`make clean-tests`:** Removes `build/host-tests` and `build/host-coverage`.

### Host Test Suites & HAL Mocks (`tests/host/`)

* **HAL & Memory Mock (`tests/host/mocks/host_hal.{hpp,cpp}`):** Provides a `16 MiB` simulated physical RAM arena (`HostTest::SIM_RAM_BASE = 0x40000000ULL`, `HostTest::SIM_RAM_SIZE = 16 MiB`, `HostTest::SIM_PAGE_SIZE = 4096U`), mock `Console` (`HostTest::get_captured_console_output()`), mock `CpuControl`, mock `MemoryControl`, mock `AddressSpaceBackend` (supporting roots, cloning, `PageFlags::Shared`, CoW, and failure injection via `HostTest::set_fail_create_root` and `HostTest::set_fail_map_after`), and `HostTest::reset_host_hal()`.
* **Auto-Discovered Test Suites (`HOST_ONLY_TEST_SRCS` in `Makefile`):** Automatically discovers all `tests/host/*.cpp` and `tests/host/mocks/*.cpp` files (plus `DRIVER_SRCS`), covering `af_unix`, `cpio_duration`, `ddk_dummy`, `ddk_kernel_services`, `distro_abi`, `elf_interp`, `evdev`, `ext2`, `fb0_devfs`, `fdt`, `file_syscalls`, `fw_cfg`, `gicv2`, `log`, `page_cache`, `pfa`, `pl011_uart`, `process_subsystem`, `ramfb`, `rootfs`, `socket_syscall`, `stack_builder`, `syscall_helpers`, `tmpfs`, `vfs`, `virtio_blk`, `virtio_bus`, `virtio_gpu`, `virtio_input`, `virtio_net`, `virtio_ring`, and `vma`. `HOST_KERNEL_SRCS` is derived directly from `KERNEL_CORE_SRCS` in `kernel/kernel.mk`.
* **Host-Specific `.clang-tidy` (`tests/host/.clang-tidy`):** Configures `clang-tidy` rules for `tests/host/.*` with `-fno-exceptions -fno-rtti -std=c++20`.

## Quality Gates & Static Analysis (`Makefile`, `scripts/`)

`make quality` runs four verification stages in sequence:

1. **`format-check`:** Runs `clang-format --dry-run --Werror` across C/C++ sources, user C sources, and headers (`make format` formats them in place).
2. **`license-check`:** Runs `python3 scripts/check_license_headers.py --check` to verify SPDX (`GPL-3.0-only`) and copyright headers across tracked comment-capable files.
3. **`lint-report`:** Depends on `compile_commands.json` (generated incrementally via `scripts/generate_compile_commands.py` from `SRCS_CXX` and `HOST_ONLY_TEST_SRCS`) and runs `python3 scripts/generate_quality_report.py -j $(NPROC)`, which invokes parallel `clang-tidy` workers (filtering out `_text`/`__bss` reserved-identifier noise) and writes `build/reports/quality_report.md` and `build/reports/quality_report.html`.
4. **`test-host`:** Executes the `snitch` ASan/UBSan suite and `gcovr` coverage pass.

Commit hygiene is enforced by `.githooks/pre-commit`: direct `git commit` calls exit with an error unless `MILO_MAKE_COMMIT=1` is set, so commits go through `make commit` (which runs `quality` before `git commit`).

## On-Target QEMU & EL0 Verification (`kernel/shell/`, `user/`, `Makefile`)

### Interactive Kernel Shell (`milo>`) (`kernel/shell/shell.cpp`, `kernel/shell/tests/`)

Booting with `make run` starts `kmain` and enters `Kernel::Shell::run()`, which runs `Tests::run_lazy_memory_acceptance_suite()` (`test_lazy_mm_suite.cpp`) and then reads commands over the console (`milo>`):

* **Inspection & Shell Commands:** `help`, `info`, `ls initrd`, `cat initrd <p>`, `elf initrd <p>`, `clear`, `sh`, `bash`, `halt`.
* **Targeted & Full Test Commands:** Subsystem `test <name>` commands (`test cpu`, `test mmu`, `test el0`, `test cpp`, `test svc`, `test abort`, `test pfa`, `test ro`, `test nx`, `test sys`, `test cpio`, `test elf`, `test elf_interp`, `test dyn_exec`, `test vmm`, `test vma_mmap`, `test file_vma`, `test page_cache`, `test loader`, `test user`, `test user_echo`, `test uxn_fault`, `test syscall`, `test tty_echo`, `test user_mm`, `test proc_exit`, `test fork_exec`, `test musl`, `test sched`, `test heap`, `test dynamic_io`, `test refcount`, `test cow`, `test demand_paging`, `test lazy_mm`, `test virtio`, `test gpu`, `test fb`, `test input`, `test net`, `test ipc`, `test shm`, `test dev`, `test svc_mgr`, `test sys_route`, `test af_unix`, `test unix_sock`, `test wayland`, `test distro_abi`, `test ddk`, `test blk`, `test stack_abi`) and `test all`.
* **Automated Multi-Profile QEMU Verification (`make verify-qemu`):** Builds `all`, `kernel-minimal`, and `kernel-slim-desktop`, then invokes `scripts/verify_qemu_microkernel.py` over a PTY to verify:
  1. `minimal` & `minimal-el0`: `build/minimal/kernel.bin` (340 KiB, `ENABLE_VFS=0`, zero `kernel/fs/` objects) reaches `[milo] Minimal Ring-0 kernel ready (no interactive shell registered).`, and with `-initrd initrds/busybox.cpio` bootstraps `/bin/root_vfs_server` in EL0 (`[root_vfs_server] Ready in EL0`).
  2. `slim-desktop`: `build/slim-desktop/kernel.bin` (`ENABLE_EXT2=0 ENABLE_VIRTIO_NET=0 ENABLE_VIRTIO_BLK=0`, no block/net devices attached) runs interactive Debian arm64 GNU `/bin/bash`, `/bin/hello_dyn`, `test dyn_exec`, `test wayland`, `test svc_mgr`, and `test sys_route`.
  3. `debian-bash`: `build/kernel.bin` with `initrds/debian-bash.cpio` runs GNU `/bin/bash`, `/bin/hello_dyn`, `test dyn_exec`, `test wayland`, and `test distro_abi`.
  4. `full-suite`: `build/kernel.bin` with `initrds/busybox.cpio` runs `test all` with zero failures.
* **Note on `test all` Timer Handling:** In `kernel/shell/shell.cpp`, `test all` disables the timer IRQ (`HAL::Platform::disable_timer_irq()`), disables CPU interrupts, clears the current process (`Kernel::Process::Process::set_current(nullptr)`), and runs `cmd_test_blk()` last so block IRQ/completion assertions execute in a deterministic state.

### EL0 User-Space Programs & Initrd Images (`user/`, `Makefile`)

`Makefile` builds EL0 programs (`user/hello.s`, `user/hello_musl.c`, `user/hello_dyn.c`, `user/fb_test.c`, `user/evdev_smoke.c`, `user/unix_echo_server.c`, `user/unix_echo_client.c`, `user/unix_sock_smoke.c`, `user/test_milo.c`) when `aarch64-linux-musl-gcc` is available and packages them into CPIO `newc` archives (`initrds/busybox.cpio` via `make setup-busybox`, or `initrds/bash.cpio` via `make setup-bash`). Inside `milo-sh` or `milo-bash`, `/bin/test_milo` runs non-interactive EL0 end-to-end checks (`-q`/`--quiet` for summary-only output).

## GitHub Actions Workflows (`.github/workflows/`)

* **`.github/workflows/ci.yml` (`CI`):** Triggers on `push` to `main` and on `pull_request`:
  * `build-and-quality`: Runs inside container `ghcr.io/${{ github.repository_owner }}/milo-ci:latest` (`--user root`), checks out the repository, runs `make -j$(nproc) all`, `make -j$(nproc) kernel-minimal modules servers`, runs `make -j$(nproc) quality` (incremental `clang-tidy` on PRs), and uploads `build/reports/cobertura.xml` as artifact `coverage-cobertura` (skipping fork PRs).
  * `verify-qemu`: Runs in parallel inside `milo-ci:latest` (`timeout-minutes: 15`), executing `make -j"$(nproc)" verify-qemu verify-wayland-abi` (`scripts/verify_qemu_microkernel.py` and `scripts/verify_wayland_abi.py`) across `minimal`, `minimal-el0`, `slim-desktop`, `debian-bash`, `full-suite` (`test all`), and Debian Wayland clients.
  * `upload-coverage`: Depends on `build-and-quality` (skipping fork PRs), marks the workspace safe in `git`, downloads `build/reports/cobertura.xml`, and uploads coverage to Coveralls (`coverallsapp/github-action@v2`) and Qlty (`qltysh/qlty-action/coverage@v2.8.0`).
* **Local Aggregate Check (`make check`):** Runs `make quality`, `make verify-qemu`, and `make verify-wayland-abi`, while `make quality` and `make commit` remain host-only and fast.
* **`.github/workflows/ci-image.yml` (`Build CI Image`):** Triggers on `push` to `main` or `pull_request` when `.devcontainer/**`, `Dockerfile`, or `.github/workflows/ci-image.yml` changes (plus `workflow_dispatch`), builds `ghcr.io/${{ github.repository_owner }}/milo-ci:latest` and `:sha` with Docker Buildx and GHA cache, and pushes tags on non-PR events.