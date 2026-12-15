<!-- SPDX-License-Identifier: GPL-3.0-only -->
<!-- Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com> -->

# 15. Browser Process, Threading & Sandbox/Syscall Gap Audit (Issue #481)

## 1. Test Environment
- **Disk image builder:** `scripts/setup_debian_chromium_disk.sh` (`make setup-debian-chromium-disk`) resolves transitive `Depends` + `Pre-Depends` for Debian Bookworm `arm64` `chromium` (249 packages) and builds a `1280 MiB` `ext4` image (`build/debian-chromium.img`).
- **QEMU launch target:** `make run-debian-chromium` boots `build/kernel.bin` with `initrds/debian-bash.cpio`, `build/debian-chromium.img`, and `QEMU_MEM=1024M`.
- **In-guest chroot setup:**
  ```sh
  mkdir -p /mnt/disk
  mount -t ext4 /dev/vda /mnt/disk
  mount -t devfs devfs /mnt/disk/dev
  mount -t procfs proc /mnt/disk/proc
  /mnt/disk/usr/sbin/chroot /mnt/disk /bin/bash
  export PATH=/usr/sbin:/usr/bin:/sbin:/bin
  ```

## 2. Kernel Fixes Implemented in #481
1. **High-VA PIE Load Bias (`kernel/loader/elf_loader.cpp`, `kernel/syscalls/MemorySyscalls.cpp`):**
   - `arch/aarch64-linux-gnu/mmu_aarch64.cpp` reserves `0x09000000..0x091FFFFF` (`UART_L2_IDX`) out of user VA space.
   - `/usr/lib/chromium/chromium` is a 253 MiB `ET_DYN` PIE spanning `0x00000000..0x0FF831E8`, so loading at `PIE_DEFAULT_LOAD_BIAS = 0x00400000` crossed `0x09000000` and failed `load_elf()` with `PageMappingFailed` (`err=4`, `ENOEXEC`).
   - Added `PIE_HIGH_LOAD_BIAS = 0x80000000` in `load_elf()` for large PIEs that would cross `0x09000000`, and updated `sys_brk()` to allow `brk_ceiling = 0xF0000000` when `brk_start() >= 0x80000000`.
2. **VMA Table Capacity (`kernel/mm/AddressSpace.hpp`, `kernel/mm/AddressSpace.cpp`):**
   - Raised `AddressSpace::MAX_VMAS` from `256U` to `1024U` (`kVmaTablePages = 16U`).
   - Resolved `ld-linux-aarch64.so.1` failure `libblkid.so.1: failed to map segment from shared object` caused by Chromium's ~100+ shared libraries exhausting 256 VMAs.
3. **Per-Segment I-Cache Invalidation (`kernel/loader/elf_loader.cpp`):**
   - Moved `HAL::get_cpu().invalidate_icache()` out of the per-4 KiB-page loop to run once per executable `PT_LOAD` segment.

## 3. Observed Chromium Startup & Syscall Audit
Running `/usr/lib/chromium/chromium --version` inside the chroot:
- **ELF + Dynamic Linker:** `sys_execve` read `264,637,264` bytes (`load_ok err=0`), loaded `ld-linux-aarch64.so.1` at `0x90000000`, and resolved all shared libraries without dynamic-linker errors.
- **Early Runtime Syscalls Observed (`pid=13`):**
  - `214` (`brk`), `48` (`faccessat`), `96` (`set_tid_address`), `99` (`set_robust_list`), `293` (`rseq`), `261` (`prlimit64`), `278` (`getrandom` x 6).
- **Termination Point:** Process exited with `VER_RC=133` (`SIGTRAP`, `EL0 BRK #0` with `ESR=0xF2000000` at `ELR=0x8853AD34`, early allocator/runtime init).

## 4. Remaining Kernel ABI & Runtime Gaps (for #482 / #483 / #484)
- **Physical RAM > 1 GiB (`-m 2048M`):** `boot lazy_mm` passes 9/9 at `-m 512M` and `-m 1024M`, but panics at `-m 2048M` (`[PANIC] Invalid or double kfree()`).
- **`prctl` & Sandbox/Seccomp:**
  - `sys_prctl` (`kernel/syscalls/ProcessControlSyscalls.cpp`) currently implements `PR_{SET,GET}_NAME`, `PR_{SET,GET}_PDEATHSIG`, `PR_{SET,GET}_DUMPABLE`, and `PR_{SET,GET}_NO_NEW_PRIVS`.
  - Missing for Chromium sandbox / PartitionAlloc / zygote: `PR_SET_SECCOMP`, `PR_SET_VMA` (`PR_SET_VMA_ANON_NAME`), `PR_CAPBSET_READ`/`PR_CAPBSET_DROP`, `SYS_SECCOMP`, and user/PID/network namespace flags in `clone`/`clone3` (`--no-sandbox` is required).
- **`/proc` & `/sys` Coverage:**
  - `procfs` (`kernel/fs/procfs/procfs.cpp`) provides `/proc/{self,meminfo,cpuinfo,uptime,mounts,cmdline,version,stat,net_dev}` and `/proc/<pid>/{exe,fd,maps,stat,status,cmdline,environ,auxv}`.
  - Missing for Chromium process/OOM/sandbox probes: `/proc/<pid>/oom_score_adj`, `/proc/<pid>/task`, `/proc/<pid>/setgroups`, `/proc/<pid>/uid_map`, `/proc/<pid>/gid_map`, and `/proc/sys/kernel/*`.
  - `sysfs` (`kernel/fs/sysfs/sysfs.cpp`) only exposes minimal block entries; DRM/PCI/CPU topology nodes (`/sys/class/drm`, `/sys/devices/system/cpu`) are not yet populated.
- **Large Binary `execve` Throughput:** `vfs_exec_binary_reader()` reads the entire 264 MB binary synchronously in 4 KiB `ext2_read` blocks (~4 minutes in QEMU TCG). Demand-paged `PT_LOAD` mapping or multi-block `virtio-blk` reads will be needed for practical multi-process Chromium launches.
