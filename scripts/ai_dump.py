#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

import argparse
import glob
import os
import sys

# ~100 KB per-attachment context extraction cap; 10 max attachments per prompt (1 index + 9 chunks)
MAX_CHUNK_SIZE = 90 * 1024  # 90 KB
MAX_CHUNKS = 9

DEFAULT_PATHS = [
    ".antigravity",
    ".devcontainer",
    ".githooks",
    ".github",
    "arch",
    "docs",
    "kernel",
    "scripts",
    "tests",
    "user",
    "Makefile",
]

SUBSYSTEM_SLICES: dict[str, list[str]] = {
    "arch": ["arch", "kernel/hal", "tests/host/fdt_test.cpp"],
    "boot": ["kernel/boot", "tests/host/fdt_test.cpp"],
    "core": ["kernel/core", "tests/host/log_test.cpp", "tests/host/subsystems_decoupling_test.cpp"],
    "ddk": ["include/ddk", "kernel/ddk", "drivers/dummy", "tests/host/ddk_dummy_test.cpp", "tests/host/ddk_kernel_services_test.cpp"],
    "drivers": ["kernel/drivers", "kernel/input", "drivers", "tests/host/virtio_blk_test.cpp", "tests/host/virtio_bus_test.cpp", "tests/host/virtio_gpu_test.cpp", "tests/host/virtio_input_test.cpp", "tests/host/virtio_net_test.cpp", "tests/host/virtio_ring_test.cpp", "tests/host/pl011_uart_test.cpp", "tests/host/gicv2_test.cpp", "tests/host/fw_cfg_test.cpp", "tests/host/ramfb_test.cpp", "tests/host/fb0_devfs_test.cpp", "tests/host/evdev_test.cpp"],
    "fs": ["kernel/fs", "kernel/uapi/fs.hpp", "tests/host/vfs_test.cpp", "tests/host/rootfs_test.cpp", "tests/host/tmpfs_test.cpp", "tests/host/procfs_sysfs_test.cpp", "tests/host/ext2_test.cpp", "tests/host/ext4_test.cpp", "tests/host/vfat_test.cpp", "tests/host/fs_abi_parity_test.cpp", "tests/host/mount_chroot_test.cpp", "tests/host/page_cache_test.cpp"],
    "ipc": ["kernel/ipc", "kernel/uapi/ipc.hpp", "kernel/uapi/shm.hpp", "kernel/uapi/event.hpp", "tests/host/ipc_endpoint_test.cpp", "tests/host/event_loop_p2_test.cpp", "tests/host/inotify_test.cpp", "tests/host/service_registry_test.cpp", "tests/host/shm_ring_test.cpp"],
    "loader": ["kernel/loader", "tests/host/elf_interp_test.cpp"],
    "mm": ["kernel/mm", "tests/host/pfa_test.cpp", "tests/host/vma_test.cpp", "tests/host/ptrace_vm_test.cpp"],
    "net": ["kernel/net", "kernel/uapi/socket.hpp", "tests/host/af_unix_test.cpp", "tests/host/inet_stack_test.cpp", "tests/host/netlink_test.cpp", "tests/host/socket_syscall_test.cpp"],
    "process": ["kernel/process", "tests/host/process_subsystem_test.cpp", "tests/host/process_ctrl_cred_test.cpp", "tests/host/signal_rt_test.cpp", "tests/host/stack_builder_test.cpp"],
    "shell": ["kernel/shell"],
    "sync": ["kernel/sync", "tests/host/futex_thread_test.cpp"],
    "syscalls": ["kernel/syscalls", "kernel/uapi", "tests/host/syscall_helpers_test.cpp", "tests/host/syscall_router_test.cpp", "tests/host/file_syscalls_test.cpp", "tests/host/enosys_boundary_test.cpp"],
    "user": ["user", "tests/host/distro_abi_test.cpp", "tests/host/wayland_abi_test.cpp"],
}

IGNORED_DIRS = {
    ".git",
    "__pycache__",
    "build",
    "initrds",
}

EXCLUDED_EXTS = (
    ".o",
    ".d",
    ".elf",
    ".bin",
    ".cpio",
    ".gz",
    ".tar",
    ".xz",
    ".bz2",
    ".img",
    ".pyc",
    ".a",
    ".so",
)


def is_excluded_file(file_path: str) -> bool:
    base = os.path.basename(file_path)
    if base == "dump-index.txt":
        return True
    if base.startswith("dump-for-ai-") and base.endswith(".txt"):
        return True
    return file_path.lower().endswith(EXCLUDED_EXTS)


def is_binary(file_path: str) -> bool:
    try:
        with open(file_path, "rb") as raw_file:
            sample = raw_file.read(8192)
        if b"\x00" in sample:
            return True
        sample.decode("utf-8")
        return False
    except (OSError, UnicodeDecodeError):
        return True


def normalize_rel_path(file_path: str) -> str:
    norm = os.path.normpath(file_path).replace("\\", "/")
    if norm.startswith("./"):
        return norm[2:]
    return norm


def gather_files(paths: list[str]) -> list[str]:
    gathered: list[str] = []
    seen: set[str] = set()

    for raw_path in paths:
        if not os.path.exists(raw_path) or os.path.islink(raw_path):
            continue

        if os.path.isfile(raw_path):
            rel = normalize_rel_path(raw_path)
            if rel not in seen and not is_excluded_file(rel):
                seen.add(rel)
                gathered.append(rel)
        elif os.path.isdir(raw_path):
            for root, dirs, files in os.walk(raw_path):
                dirs[:] = sorted(
                    d
                    for d in dirs
                    if d not in IGNORED_DIRS and not os.path.islink(os.path.join(root, d))
                )
                for name in sorted(files):
                    full_path = os.path.join(root, name)
                    if os.path.islink(full_path):
                        continue
                    rel = normalize_rel_path(full_path)
                    if rel not in seen and not is_excluded_file(rel):
                        seen.add(rel)
                        gathered.append(rel)

    valid: list[str] = []
    for fpath in gathered:
        try:
            if os.path.getsize(fpath) > 0 and not is_binary(fpath):
                valid.append(fpath)
        except OSError:
            continue
    return valid


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Generate chunked AI context dumps for the full repo or scoped subsystems."
    )
    parser.add_argument(
        "--subsystem",
        action="append",
        default=[],
        help="Subsystem slice to dump (repeatable, e.g. --subsystem fs --subsystem syscalls).",
    )
    parser.add_argument(
        "--list-subsystems",
        action="store_true",
        help="List available subsystem slices and exit.",
    )
    parser.add_argument(
        "--out-dir",
        default=".",
        help="Output directory for dump-index.txt and dump-for-ai-*.txt (default: .).",
    )
    parser.add_argument(
        "paths",
        nargs="*",
        help="Explicit file or directory paths to dump.",
    )
    return parser.parse_args(argv)


def resolve_target_paths(subsystems: list[str], explicit_paths: list[str]) -> list[str]:
    if not subsystems and not explicit_paths:
        return list(DEFAULT_PATHS)

    resolved: list[str] = []
    for name in subsystems:
        if name not in SUBSYSTEM_SLICES:
            available = ", ".join(sorted(SUBSYSTEM_SLICES))
            raise ValueError(f"Unknown subsystem '{name}'. Available: {available}")
        resolved.extend(SUBSYSTEM_SLICES[name])
    resolved.extend(explicit_paths)
    return resolved


def main(argv: list[str] | None = None) -> int:
    ns = parse_args(sys.argv[1:] if argv is None else argv)

    if ns.list_subsystems:
        for name in sorted(SUBSYSTEM_SLICES):
            print(f"{name}: {', '.join(SUBSYSTEM_SLICES[name])}")
        return 0

    try:
        target_paths = resolve_target_paths(ns.subsystem, ns.paths)
    except ValueError as exc:
        print(f"[AI-DUMP] Error: {exc}", file=sys.stderr)
        return 1

    os.makedirs(ns.out_dir, exist_ok=True)

    # Remove stale chunks from previous runs before scanning
    for old_chunk in glob.glob(os.path.join(ns.out_dir, "dump-for-ai-*.txt")):
        try:
            os.remove(old_chunk)
        except OSError:
            pass

    valid_files = gather_files(target_paths)

    index_rows: list[tuple[str, int, str]] = []
    chunk_count = 0

    if valid_files:
        chunk_count = 1
        current_chunk_size = 0
        current_file = open(
            os.path.join(ns.out_dir, f"dump-for-ai-{chunk_count}.txt"), "w", encoding="utf-8"
        )

        try:
            for path in valid_files:
                with open(path, "r", encoding="utf-8", errors="ignore") as infile:
                    content = infile.read()

                header = f"\n// {'=' * 74}\n// File: {path}\n// {'=' * 74}\n\n"
                entry = header + content
                entry_size = len(entry.encode("utf-8"))

                if current_chunk_size + entry_size > MAX_CHUNK_SIZE and current_chunk_size > 0:
                    current_file.close()
                    chunk_count += 1
                    current_file = open(
                        os.path.join(ns.out_dir, f"dump-for-ai-{chunk_count}.txt"),
                        "w",
                        encoding="utf-8",
                    )
                    current_chunk_size = 0

                chunk_name = f"dump-for-ai-{chunk_count}.txt"
                current_file.write(entry)
                current_chunk_size += entry_size
                index_rows.append((chunk_name, os.path.getsize(path), path))
        finally:
            if not current_file.closed:
                current_file.close()

    total_bytes = sum(size for _, size, _ in index_rows)
    with open(os.path.join(ns.out_dir, "dump-index.txt"), "w", encoding="utf-8") as index_file:
        index_file.write(
            f"Total files: {len(valid_files)} | Total source size: {total_bytes} bytes "
            f"| Chunks: {chunk_count} (max {MAX_CHUNK_SIZE // 1024} KB each)\n\n"
        )
        index_file.write(f"{'Chunk':<20} | {'Bytes':>8} | File Path\n")
        index_file.write("-" * 80 + "\n")
        for chunk_name, size, path in index_rows:
            index_file.write(f"{chunk_name:<20} | {size:>8} | {path}\n")

    print(
        f"[AI-DUMP] Generated dump-index.txt and {chunk_count} chunk(s) "
        f"({total_bytes / 1024:.1f} KB total)."
    )
    if chunk_count > MAX_CHUNKS:
        print(
            f"[AI-DUMP] Warning: Generated {chunk_count} chunks, exceeding the "
            f"{MAX_CHUNKS}-chunk single-prompt limit. Upload them across multiple prompts."
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())