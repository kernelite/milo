// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "boot/fdt.hpp"
#include "core/log.hpp"
#include "fs/Vfs.hpp"
#include "fs/cpio.hpp"
#include "hal/console.hpp"
#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "hal/platform.hpp"
#include "loader/elf64.hpp"
#include "loader/elf_loader.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "process/stack_builder.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

extern Kernel::Boot::InitrdLocation g_initrd_loc;

namespace {

constexpr const char* kShellTag = "shell";
constexpr size_t INPUT_BUFFER_SIZE = 128U;

bool streq(const char* str1, const char* str2) noexcept {
    if (str1 == nullptr || str2 == nullptr) {
        return str1 == str2;
    }

    while (*str1 != '\0' && (*str1 == *str2)) {
        str1++;
        str2++;
    }
    return *str1 == *str2;
}

bool str_starts_with(const char* str, const char* prefix) noexcept {
    if (str == nullptr || prefix == nullptr) {
        return false;
    }
    while (*prefix != '\0') {
        if (*str != *prefix) {
            return false;
        }
        str++;
        prefix++;
    }
    return true;
}

void print_raw(const char* str) noexcept;

void console_dump_writer(const char* data, size_t len, void* /*ctx*/) noexcept {
    if (data != nullptr && len > 0U) {
        HAL::get_console().write(data, len);
    }
}

bool parse_u64(const char* str, size_t& out) noexcept {
    if (str == nullptr || str[0] == '\0') {
        return false;
    }
    size_t val = 0U;
    for (size_t i = 0U; str[i] != '\0'; i++) {
        if (str[i] < '0' || str[i] > '9') {
            return false;
        }
        val = (val * 10U) + static_cast<size_t>(str[i] - '0');
    }
    out = val;
    return true;
}

bool parse_log_level(const char* str, Kernel::Log::Level& out) noexcept {
    if (streq(str, "trace")) {
        out = Kernel::Log::Level::Trace;
        return true;
    }
    if (streq(str, "debug")) {
        out = Kernel::Log::Level::Debug;
        return true;
    }
    if (streq(str, "info")) {
        out = Kernel::Log::Level::Info;
        return true;
    }
    if (streq(str, "warn")) {
        out = Kernel::Log::Level::Warn;
        return true;
    }
    if (streq(str, "error") || streq(str, "err")) {
        out = Kernel::Log::Level::Error;
        return true;
    }
    return false;
}

void cmd_logs(const char* args) noexcept {
    bool jsonl = false;
    size_t tail_count = 0U;
    Kernel::Log::Level min_level = Kernel::Log::Level::Trace;

    char copy[INPUT_BUFFER_SIZE]{};
    if (args != nullptr) {
        size_t i = 0U;
        while (args[i] != '\0' && i + 1U < sizeof(copy)) {
            copy[i] = args[i];
            i++;
        }
        copy[i] = '\0';
    }

    size_t pos = 0U;
    while (copy[pos] != '\0') {
        while (copy[pos] == ' ') {
            pos++;
        }
        if (copy[pos] == '\0') {
            break;
        }
        const char* tok = &copy[pos];
        while (copy[pos] != '\0' && copy[pos] != ' ') {
            pos++;
        }
        if (copy[pos] == ' ') {
            copy[pos++] = '\0';
        }

        if (streq(tok, "--json") || streq(tok, "-j")) {
            jsonl = true;
        } else if (streq(tok, "--clear")) {
            Kernel::Log::clear_ring();
            print_raw("Kernel log buffer cleared.\r\n");
            return;
        } else if (streq(tok, "--tail") || streq(tok, "-n")) {
            while (copy[pos] == ' ') {
                pos++;
            }
            const char* num_tok = &copy[pos];
            while (copy[pos] != '\0' && copy[pos] != ' ') {
                pos++;
            }
            if (copy[pos] == ' ') {
                copy[pos++] = '\0';
            }
            if (!parse_u64(num_tok, tail_count)) {
                print_raw("Usage: logs [--json] [--tail N] [--level trace|debug|info|warn|error] "
                          "[--clear]\r\n");
                return;
            }
        } else if (streq(tok, "--level") || streq(tok, "-l")) {
            while (copy[pos] == ' ') {
                pos++;
            }
            const char* lvl_tok = &copy[pos];
            while (copy[pos] != '\0' && copy[pos] != ' ') {
                pos++;
            }
            if (copy[pos] == ' ') {
                copy[pos++] = '\0';
            }
            if (!parse_log_level(lvl_tok, min_level)) {
                print_raw("Invalid level. Use: trace, debug, info, warn, error.\r\n");
                return;
            }
        } else {
            print_raw("Usage: logs [--json] [--tail N] [--level trace|debug|info|warn|error] "
                      "[--clear]\r\n");
            return;
        }
    }

    const size_t emitted =
        jsonl ? Kernel::Log::dump_jsonl(console_dump_writer, nullptr, min_level, tail_count)
              : Kernel::Log::dump_text(console_dump_writer, nullptr, min_level, tail_count);
    if (emitted == 0U) {
        print_raw("(no matching log entries)\r\n");
    }
}

void run_all_tests() noexcept {
    using namespace Kernel::Shell::Tests;
    cmd_test_cpu();
    cmd_test_ddk();
    cmd_test_mmu();
    cmd_test_el0();
    cmd_test_cpp();
    cmd_test_svc_trap();
    cmd_test_data_abort();
    cmd_test_pfa();
    cmd_test_ro();
    cmd_test_nx();
    cmd_test_sys();
    cmd_test_cpio();
    cmd_test_elf();
    cmd_test_elf_interp();
    cmd_test_dyn_exec();
    cmd_test_vmm();
    cmd_test_vma_mmap();
    cmd_test_file_vma();
    cmd_test_page_cache();
    cmd_test_loader_pipeline();
    cmd_test_user_isolation();
    cmd_test_user_echo();
    cmd_test_uxn_fault();
    cmd_test_syscall();
    cmd_test_user_mm();
    cmd_test_proc_exit();
    cmd_test_fork_exec();
    cmd_test_musl();
    cmd_test_sched();
    cmd_test_heap();
    cmd_test_dynamic_io();
    cmd_test_stack_and_abi();
    cmd_test_distro_abi();
    run_lazy_memory_acceptance_suite();
    cmd_test_virtio();
    cmd_test_gpu();
    cmd_test_fb();
    cmd_test_input(false);
    cmd_test_net();
    cmd_test_ipc();
    cmd_test_shm();
    cmd_test_dev();
    cmd_test_svc_mgr();
    cmd_test_sys_route();
    cmd_test_af_unix();
    cmd_test_unix_socket();
    cmd_test_wayland();
    // Quiesce timer PPI and return to deterministic masked boot context before block IRQ test
    HAL::Platform::disable_timer_irq();
    HAL::get_cpu().disable_interrupts();
    Kernel::Process::Process::set_current(nullptr);
    cmd_test_blk();
}

bool strip_verbose_suffix(const char* src, char* dst, size_t dst_cap) noexcept {
    if (src == nullptr || dst == nullptr || dst_cap == 0U) {
        return false;
    }
    size_t len = 0U;
    while (src[len] != '\0') {
        len++;
    }
    size_t copy_len = len;
    bool verbose = false;

    static constexpr const char kShortFlag[] = " -v";
    static constexpr const char kLongFlag[] = " --verbose";
    const size_t short_len = sizeof(kShortFlag) - 1U;
    const size_t long_len = sizeof(kLongFlag) - 1U;

    if (len >= long_len && streq(src + len - long_len, kLongFlag)) {
        copy_len = len - long_len;
        verbose = true;
    } else if (len >= short_len && streq(src + len - short_len, kShortFlag)) {
        copy_len = len - short_len;
        verbose = true;
    }

    if (copy_len >= dst_cap) {
        copy_len = dst_cap - 1U;
    }
    if (copy_len > 0U) {
        std::memcpy(dst, src, copy_len);
    }
    dst[copy_len] = '\0';
    return verbose;
}

void print_raw(const char* str) noexcept {
    if (str == nullptr) {
        return;
    }
    size_t len = 0U;
    while (str[len] != '\0') {
        len++;
    }
    HAL::get_console().write(str, len);
}

void launch_initrd_shell(const char* bin_path, const char* argv0, const char* shell_env,
                         const char* ps1_env) noexcept {
    if (!g_initrd_loc.valid || g_initrd_loc.start_paddr == 0U || g_initrd_loc.size == 0U) {
        Kernel::Log::error(kShellTag, "No valid initrd loaded.");
        return;
    }

    Kernel::FS::CpioEntry entry{};
    const Kernel::FS::CpioStatus cpio_st = Kernel::FS::cpio_lookup(
        reinterpret_cast<const void*>(Kernel::MM::phys_to_virt(g_initrd_loc.start_paddr)),
        g_initrd_loc.size, bin_path, entry);
    if (cpio_st != Kernel::FS::CpioStatus::Success || !entry.is_regular_file) {
        Kernel::Log::error(kShellTag, "{} not found in rootfs.cpio.", bin_path);
        return;
    }

    const auto parsed_main = Kernel::Loader::Elf64View::parse(entry.data, entry.size);
    if (!parsed_main) {
        Kernel::Log::error(kShellTag, "Invalid ELF64 image for {}.", bin_path);
        return;
    }

    char pt_interp_path[Kernel::Process::MAX_PATH_LEN]{};
    const bool has_pt_interp =
        parsed_main.value().extract_interpreter_path(pt_interp_path, sizeof(pt_interp_path));

    auto load_res = Kernel::Loader::load_elf(entry.data, entry.size);
    if (!load_res.is_ok()) {
        Kernel::Log::error(kShellTag, "Failed to load ELF64 image for {}.", bin_path);
        return;
    }

    uintptr_t at_base = 0U;
    uintptr_t initial_pc = load_res->entry_point;
    const uintptr_t min_base_hint =
        (load_res->max_vaddr != 0U) ? load_res->max_vaddr : HAL::get_platform_info().user_brk_base;

    if (has_pt_interp) {
        Kernel::FS::File* interp_file = nullptr;
        const int32_t orc = Kernel::FS::vfs_open(Kernel::FS::StringView(pt_interp_path),
                                                 Kernel::FS::kOpenReadOnly, 0U, &interp_file);
        if (orc != Kernel::FS::kOk || interp_file == nullptr ||
            interp_file->get_inode() == nullptr || !interp_file->get_inode()->is_reg() ||
            interp_file->get_inode()->get_size() == 0U) {
            if (interp_file != nullptr) {
                (void)Kernel::FS::vfs_close(interp_file);
            }
            load_res->address_space.destroy();
            Kernel::Log::error(kShellTag, "Failed to open PT_INTERP '{}' for {}.", pt_interp_path,
                               bin_path);
            return;
        }

        const size_t page_size = HAL::get_platform_info().page_size;
        const auto interp_size = static_cast<size_t>(interp_file->get_inode()->get_size());
        const size_t interp_pages = (interp_size + page_size - 1U) / page_size;
        const uintptr_t interp_paddr = Kernel::MM::alloc_frames(interp_pages);
        if (interp_paddr == 0U) {
            (void)Kernel::FS::vfs_close(interp_file);
            load_res->address_space.destroy();
            Kernel::Log::error(kShellTag, "OOM reading PT_INTERP '{}' for {}.", pt_interp_path,
                               bin_path);
            return;
        }

        auto* const interp_kva = reinterpret_cast<uint8_t*>(Kernel::MM::phys_to_virt(interp_paddr));
        size_t total_read = 0U;
        while (total_read < interp_size) {
            const int64_t r = Kernel::FS::vfs_read(interp_file, interp_kva + total_read,
                                                   interp_size - total_read);
            if (r <= 0) {
                break;
            }
            total_read += static_cast<size_t>(r);
        }
        (void)Kernel::FS::vfs_close(interp_file);

        if (total_read != interp_size) {
            Kernel::MM::free_frames(interp_paddr, interp_pages);
            load_res->address_space.destroy();
            Kernel::Log::error(kShellTag, "Short read on PT_INTERP '{}' for {}.", pt_interp_path,
                               bin_path);
            return;
        }

        auto interp_res = Kernel::Loader::load_elf_interpreter(
            interp_kva, interp_size, load_res->address_space, min_base_hint);
        Kernel::MM::free_frames(interp_paddr, interp_pages);
        if (!interp_res.is_ok()) {
            load_res->address_space.destroy();
            Kernel::Log::error(kShellTag, "Failed to load PT_INTERP '{}' for {}.", pt_interp_path,
                               bin_path);
            return;
        }

        at_base = interp_res->base_addr;
        initial_pc = interp_res->entry_point;
    }

    auto* const proc = Kernel::Process::Process::create(0U);
    if (proc == nullptr) {
        load_res->address_space.destroy();
        Kernel::Log::error(kShellTag, "Failed to allocate PCB.");
        return;
    }

    proc->set_exe_path(bin_path);

    Kernel::Loader::Elf64_auxv_t auxv[Kernel::Process::INTERP_AUXV_COUNT]{};
    const size_t auxv_count = Kernel::Process::populate_standard_auxv(
        *load_res, auxv, Kernel::Process::INTERP_AUXV_COUNT, at_base);

    proc->attach_elf(static_cast<Kernel::Loader::LoadedElf&&>(*load_res));

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(proc->address_space());
    if (!stack_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        Kernel::Log::error(kShellTag, "Failed to allocate user stack.");
        return;
    }
    proc->set_user_stack(stack_res.value());

    const char* const argv[] = {argv0, nullptr};
    const char* const envp[] = {"PATH=/bin:/usr/bin",
                                "HOME=/",
                                "TERM=vt100",
                                "TMPDIR=/tmp",
                                "XDG_RUNTIME_DIR=/run/user/0",
                                "HISTFILE=/tmp/.bash_history",
                                shell_env,
                                ps1_env,
                                nullptr};
    if (!Kernel::Process::UserStackBuilder::build_abi_layout(proc->user_stack(), 1, argv, envp,
                                                             auxv, auxv_count)
             .is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        Kernel::Log::error(kShellTag, "Failed to build System V ABI stack.");
        return;
    }

    Kernel::Process::init_user_cpu_context(proc->context(), initial_pc,
                                           proc->user_stack().final_sp_el0, 0ULL, 0ULL);

    const uint32_t prev_fg_pgid = Kernel::Process::get_foreground_pgid();
    Kernel::Process::set_foreground_pgid(proc->pgid());

    Kernel::Log::info(kShellTag, "Launching interactive {}...", bin_path);
    const int64_t exit_status = proc->execute();

    Kernel::Process::set_foreground_pgid(prev_fg_pgid);
    Kernel::Process::Process::destroy(*proc);

    Kernel::Log::info(kShellTag, "{} exited with status {}", argv0, exit_status);
}

void cmd_bash() noexcept {
    launch_initrd_shell("/bin/bash", "/bin/bash", "SHELL=/bin/bash", "PS1=milo-bash\\$ ");
}

void cmd_ls_initrd() noexcept {
    if (!g_initrd_loc.valid || g_initrd_loc.start_paddr == 0U || g_initrd_loc.size == 0U) {
        Kernel::Log::error(kShellTag, "No valid initrd loaded in physical memory.");
        return;
    }

    const Kernel::FS::CpioArchive archive(reinterpret_cast<const void*>(g_initrd_loc.start_paddr),
                                          g_initrd_loc.size);
    if (!archive.is_valid()) {
        Kernel::Log::error(kShellTag, "Invalid CPIO archive signature.");
        return;
    }

    Kernel::Log::info(kShellTag, "Initrd CPIO Archive Listing (mode, size, name):");

    size_t entry_count = 0U;
    const Kernel::FS::CpioStatus status = archive.for_each([&](const Kernel::FS::CpioEntry& entry) {
        Kernel::Log::info(kShellTag, "  mode={:x} size={} path={}{}", Kernel::Log::hex(entry.mode),
                          entry.size, entry.name, entry.is_directory ? "/" : "");
        entry_count++;
    });

    if (status != Kernel::FS::CpioStatus::Success) {
        Kernel::Log::error(kShellTag, "Traversal failed: {}", Kernel::FS::cpio_status_str(status));
    } else {
        Kernel::Log::info(kShellTag, "Total entries: {}", entry_count);
    }
}

void cmd_cat_initrd(const char* path) noexcept {
    while (path != nullptr && *path == ' ') {
        path++;
    }
    if (path == nullptr || *path == '\0') {
        print_raw("Usage: cat initrd <path>\r\n");
        return;
    }

    if (!g_initrd_loc.valid || g_initrd_loc.start_paddr == 0U || g_initrd_loc.size == 0U) {
        Kernel::Log::error(kShellTag, "No valid initrd loaded in physical memory.");
        return;
    }

    Kernel::FS::CpioEntry entry{};
    const Kernel::FS::CpioStatus status = Kernel::FS::cpio_lookup(
        reinterpret_cast<const void*>(g_initrd_loc.start_paddr), g_initrd_loc.size, path, entry);

    if (status == Kernel::FS::CpioStatus::Success) {
        Kernel::Log::info(kShellTag, "Located '{}' ({} bytes):", path, entry.size);

        if (entry.size > 0U && entry.data != nullptr) {
            HAL::get_console().write(reinterpret_cast<const char*>(entry.data), entry.size);
            const char last_byte = static_cast<char>(entry.data[entry.size - 1U]);
            if (last_byte != '\n' && last_byte != '\r') {
                print_raw("\r\n");
            }
        }
    } else if (status == Kernel::FS::CpioStatus::FileNotFound) {
        Kernel::Log::error(kShellTag, "File not found: '{}'", path);
    } else {
        Kernel::Log::error(kShellTag, "Lookup failed with status: {}",
                           Kernel::FS::cpio_status_str(status));
    }
}

void cmd_elf_initrd(const char* path) noexcept {
    while (path != nullptr && *path == ' ') {
        path++;
    }
    if (path == nullptr || *path == '\0') {
        print_raw("Usage: elf initrd <path>\r\n");
        return;
    }

    if (!g_initrd_loc.valid || g_initrd_loc.start_paddr == 0U || g_initrd_loc.size == 0U) {
        Kernel::Log::error(kShellTag, "No valid initrd loaded in physical memory.");
        return;
    }

    Kernel::FS::CpioEntry entry{};
    const Kernel::FS::CpioStatus cpio_st = Kernel::FS::cpio_lookup(
        reinterpret_cast<const void*>(g_initrd_loc.start_paddr), g_initrd_loc.size, path, entry);

    if (cpio_st != Kernel::FS::CpioStatus::Success) {
        Kernel::Log::error(kShellTag, "Failed to locate '{}' in initrd: {}", path,
                           Kernel::FS::cpio_status_str(cpio_st));
        return;
    }

    auto parse_res = Kernel::Loader::Elf64View::parse(entry.data, entry.size);
    if (!parse_res) {
        Kernel::Log::error(kShellTag, "ELF validation failed: {}",
                           Kernel::Loader::elf_status_str(parse_res.error()));
        return;
    }

    const auto& elf = parse_res.value();
    Kernel::Log::info(kShellTag, "ELF64 type={} entry={:x} phdrs={} load_segs={}",
                      elf.is_executable() ? "ET_EXEC" : "ET_DYN",
                      Kernel::Log::hex(elf.entry_point()), elf.segment_count(),
                      elf.load_segment_count());

    elf.for_each_segment([](const Kernel::Loader::Elf64Segment& seg) noexcept {
        Kernel::Log::info(kShellTag, "  seg type={:x} vaddr={:x} filesz={:x} memsz={:x} bss={:x}",
                          Kernel::Log::hex(seg.type), Kernel::Log::hex(seg.vaddr),
                          Kernel::Log::hex(seg.filesz), Kernel::Log::hex(seg.memsz),
                          Kernel::Log::hex(seg.bss_size()));
    });
}

void cmd_info() noexcept {
    const uint8_t el_reg = HAL::get_cpu().current_el();
    const auto mmu_st = HAL::get_mmu().status();
    Kernel::Log::info(kShellTag,
                      "EL={} mmu={} dcache={} icache={} sctlr={:x} pfa_free={} pfa_alloc={}",
                      static_cast<unsigned int>(el_reg), mmu_st.mmu_enabled, mmu_st.dcache_enabled,
                      mmu_st.icache_enabled, Kernel::Log::hex(mmu_st.raw_control_reg),
                      Kernel::MM::pfa_free_pages_count(), Kernel::MM::pfa_allocated_pages_count());
}

void cmd_sh() noexcept {
    if (g_initrd_loc.valid && g_initrd_loc.start_paddr != 0U && g_initrd_loc.size > 0U) {
        Kernel::FS::CpioEntry bash_entry{};
        if (Kernel::FS::cpio_lookup(
                reinterpret_cast<const void*>(Kernel::MM::phys_to_virt(g_initrd_loc.start_paddr)),
                g_initrd_loc.size, "/bin/bash", bash_entry) == Kernel::FS::CpioStatus::Success &&
            bash_entry.is_regular_file) {
            launch_initrd_shell("/bin/bash", "/bin/sh", "SHELL=/bin/sh", "PS1=milo-sh\\$ ");
            return;
        }
    }
    launch_initrd_shell("/bin/busybox", "/bin/sh", "SHELL=/bin/sh", "PS1=milo-sh$ ");
}

void print_help() noexcept {
    print_raw(
        "\r\nAvailable Commands:\r\n"
        "  help               - Display this menu\r\n"
        "  info               - Display system hardware & Exception Level\r\n"
        "  ls initrd          - List all files and metadata in RAMDisk\r\n"
        "  cat initrd <p>     - Display contents of file <p> from RAMDisk\r\n"
        "  elf initrd <p>     - Parse and inspect ELF binary <p> from RAMDisk\r\n"
        "  clear              - Clear VT100 terminal screen\r\n"
        "  test cpu           - Test CPU HAL interrupt enable/disable masking\r\n"
        "  test mmu           - Read SCTLR_EL1 to verify MMU and Caches\r\n"
        "  test el0           - Test EL0 user space switch and SVC trap return\r\n"
        "  test cpp           - Verify .bss zeroing and C++ vtable dynamic dispatch\r\n"
        "  test svc           - Execute SVC #0 trap and verify handler routing\r\n"
        "  test abort         - Dereference unmapped pointer to test Data Abort trap\r\n"
        "  test pfa           - Execute Page Frame Allocator tests\r\n"
        "  test ro            - Test Read-Only protection write fault\r\n"
        "  test nx            - Test Execute-Never protection execution fault\r\n"
        "  test sys           - Test EL0 system register trap\r\n"
        "  test cpio          - Run Read-Only CPIO driver verification suite\r\n"
        "  test elf           - Run ELF64 In-Memory Parser verification suite\r\n"
        "  test elf_interp    - Run PT_INTERP parser, interpreter load & AT_BASE suite\r\n"
        "  test dyn_exec      - Run dynamic C binary, ld.so/libc.so & shared RO frame test\r\n"
        "  test vmm           - Test AddressSpace lifecycle and page mappings\r\n"
        "  test vma_mmap      - Test VMA file-backed mmap/munmap/mprotect & Inode refs\r\n"
        "  test file_vma      - Test file-backed VMA PageCache faulting & MAP_PRIVATE CoW\r\n"
        "  test page_cache    - Test PageCache hit/miss, PFA refcounts & truncate/reset\r\n"
        "  test loader        - Test ELF segment loading and OOM rollback\r\n"
        "  test user          - Instantiate EL0 process and verify syscall exit\r\n"
        "  test fork_exec     - Test fork, execve and wait4\r\n"
        "  test heap          - Test kernel slab/compound heap & C++ new/delete ABI\r\n"
        "  test dynamic_io    - Test dynamic FD growth, heap pipes & 500+ FD ppoll\r\n"
        "  test sched         - Test O(1) task scheduler\r\n"
        "  test stack_abi     - Run user stack allocation & System V ABI construction tests\r\n"
        "  test user_echo     - Run EL0 user space echo test (x0=argc, x1=argv)\r\n"
        "  test uxn_fault     - Run user stack execute-never (UXN) fault test\r\n"
        "  test syscall       - Test PCB lifecycle, user copy validation & syscall ABI\r\n"
        "  test tty_echo      - Run interactive EL0 TTY read/write echo test\r\n"
        "  test user_mm       - Test user heap (sys_brk) & anonymous sys_mmap/sys_munmap\r\n"
        "  test proc_exit     - Test process PID & exit functions\r\n"
        "  test musl          - Test MUSL\r\n"
        "  test refcount      - Run 1,000,000 parallel PFA refcount stress test\r\n"
        "  test cow           - Run EL0 Copy-on-Write isolation verification suite\r\n"
        "  test demand_paging - Run EL0 1 GiB demand-zero capacity verification suite\r\n"
        "  test lazy_mm       - Run full lazy memory acceptance & zero-leak suite\r\n"
        "  test virtio        - Test VirtIO-MMIO bus slot discovery & device binding\r\n"
        "  test gpu           - Test VirtIO-GPU scanout & dirty rectangle flush\r\n"
        "  test fb            - Test /dev/fb0 ioctls, MAP_SHARED mmap & EL0 /bin/fb_test\r\n"
        "  test input         - Test VirtIO-Input devices & /dev/input/eventX queue\r\n"
        "  test net           - Test VirtIO-MMIO Ethernet NIC MAC, RX/TX rings & stats\r\n"
        "  test blk           - Test Virtio-MMIO block device async I/O & IRQ wakeup\r\n"
        "  test ipc           - Test core IPC Endpoint blocking call/reply, timeouts & teardown\r\n"
        "  test shm           - Test cross-AS shared memory regions & lock-free SPSC ring\r\n"
        "  test dev           - Test controlled IRQ, MMIO & device endpoint delegation\r\n"
        "  test svc_mgr       - Test userspace server startup & optional-module fallbacks\r\n"
        "  test sys_route     - Test Ring-0 vs. userspace server syscall & proxy FD routing\r\n"
        "  test af_unix       - Test AF_UNIX sockets, VFS S_IFSOCK mknod, stream/dgram & poll\r\n"
        "  test unix_sock     - Test EL0 AF_UNIX socket syscalls & echo server/client\r\n"
        "  test wayland       - Test Wayland compositor + wl_shm client on /dev/fb0 & evdev\r\n"
        "  test ddk           - Test modular DDK DummyDriver & KernelPlatformServices\r\n"
        "  test all [-v]      - Run entire verification test suite (-v for verbose)\r\n"
        "  logs [flags]       - Dump captured kernel logs (--json, --tail N, --level L, "
        "--clear)\r\n"
        "  dmesg [flags]      - Alias for 'logs'\r\n"
        "  bash               - Run interactive GNU bash shell\r\n"
        "  sh                 - Run interactive POSIX shell (/bin/bash or BusyBox)\r\n"
        "  halt               - Put CPU into low-power WFI state\r\n");
}

struct TestSuiteEntry {
    const char* name;
    void (*fn)() noexcept;
};

void run_input_test_default() noexcept {
    Kernel::Shell::Tests::cmd_test_input(false);
}

bool dispatch_test_suite(const char* buf, bool verbose) noexcept {
    using namespace Kernel::Shell::Tests;
    static constexpr TestSuiteEntry kSuites[] = {
        {"test cpu", cmd_test_cpu},
        {"test mmu", cmd_test_mmu},
        {"test el0", cmd_test_el0},
        {"test cpp", cmd_test_cpp},
        {"test svc", cmd_test_svc_trap},
        {"test abort", cmd_test_data_abort},
        {"test pfa", cmd_test_pfa},
        {"test ro", cmd_test_ro},
        {"test nx", cmd_test_nx},
        {"test sys", cmd_test_sys},
        {"test cpio", cmd_test_cpio},
        {"test elf", cmd_test_elf},
        {"test elf_interp", cmd_test_elf_interp},
        {"test dyn_exec", cmd_test_dyn_exec},
        {"test vmm", cmd_test_vmm},
        {"test vma_mmap", cmd_test_vma_mmap},
        {"test file_vma", cmd_test_file_vma},
        {"test page_cache", cmd_test_page_cache},
        {"test loader", cmd_test_loader_pipeline},
        {"test user", cmd_test_user_isolation},
        {"test user_echo", cmd_test_user_echo},
        {"test uxn_fault", cmd_test_uxn_fault},
        {"test syscall", cmd_test_syscall},
        {"test user_mm", cmd_test_user_mm},
        {"test proc_exit", cmd_test_proc_exit},
        {"test fork_exec", cmd_test_fork_exec},
        {"test musl", cmd_test_musl},
        {"test sched", cmd_test_sched},
        {"test heap", cmd_test_heap},
        {"test dynamic_io", cmd_test_dynamic_io},
        {"test refcount", cmd_test_concurrent_refcount},
        {"test cow", cmd_test_cow_isolation},
        {"test demand_paging", cmd_test_demand_paging},
        {"test lazy_mm", run_lazy_memory_acceptance_suite},
        {"test virtio", cmd_test_virtio},
        {"test gpu", cmd_test_gpu},
        {"test fb", cmd_test_fb},
        {"test input", run_input_test_default},
        {"test net", cmd_test_net},
        {"test ipc", cmd_test_ipc},
        {"test shm", cmd_test_shm},
        {"test dev", cmd_test_dev},
        {"test svc_mgr", cmd_test_svc_mgr},
        {"test sys_route", cmd_test_sys_route},
        {"test af_unix", cmd_test_af_unix},
        {"test unix_sock", cmd_test_unix_socket},
        {"test wayland", cmd_test_wayland},
        {"test blk", cmd_test_blk},
        {"test stack_abi", cmd_test_stack_and_abi},
        {"test distro_abi", cmd_test_distro_abi},
        {"test ddk", cmd_test_ddk},
    };

    for (const auto& entry : kSuites) {
        if (streq(buf, entry.name)) {
            TestSession session(verbose, entry.name);
            entry.fn();
            session.finish();
            return true;
        }
    }
    return false;
}

void dispatch_command(const char* raw_buf) noexcept {
    using namespace Kernel::Shell::Tests;

    char cmd_buf[INPUT_BUFFER_SIZE]{};
    const bool verbose = strip_verbose_suffix(raw_buf, cmd_buf, sizeof(cmd_buf));
    const char* const buf = cmd_buf;

    if (streq(buf, "info")) {
        cmd_info();
    } else if (streq(buf, "ls initrd")) {
        cmd_ls_initrd();
    } else if (str_starts_with(buf, "cat initrd ")) {
        cmd_cat_initrd(buf + 11);
    } else if (streq(buf, "cat initrd")) {
        cmd_cat_initrd("");
    } else if (str_starts_with(buf, "elf initrd ")) {
        cmd_elf_initrd(buf + 11);
    } else if (streq(buf, "elf initrd")) {
        cmd_elf_initrd("");
    } else if (streq(buf, "test tty_echo")) {
        cmd_test_tty_echo();
    } else if (streq(buf, "test all")) {
        TestSession session(verbose, "test all");
        run_all_tests();
        session.finish();
    } else if (dispatch_test_suite(buf, verbose)) {
        // Handled by dispatch_test_suite
    } else if (streq(buf, "halt")) {
        Kernel::Log::info(kShellTag, "Halting CPU. Use QEMU 'Ctrl-A X' to exit.");
        HAL::get_cpu().disable_interrupts();
        HAL::Platform::disable_periodic_timer();
        HAL::Platform::disable_timer_irq();
        while (true) {
            HAL::get_cpu().halt();
        }
    } else if (streq(buf, "bash")) {
        cmd_bash();
    } else if (streq(buf, "sh")) {
        cmd_sh();
    } else if (streq(buf, "clear")) {
        print_raw("\033[2J\033[H");
    } else if (streq(buf, "logs") || streq(buf, "dmesg")) {
        cmd_logs("");
    } else if (str_starts_with(buf, "logs ")) {
        cmd_logs(buf + 5);
    } else if (str_starts_with(buf, "dmesg ")) {
        cmd_logs(buf + 6);
    } else if (streq(buf, "help")) {
        print_help();
    } else if (buf[0] != '\0') {
        Kernel::Log::warn(kShellTag, "Unknown command: '{}'. Type 'help' for available commands.",
                          buf);
    }
}

} // namespace

namespace Kernel {
namespace Shell {

void run() noexcept {
    char input_buf[INPUT_BUFFER_SIZE];
    size_t buf_pos = 0U;

    {
        Tests::TestSession boot_suite(false, "boot lazy_mm");
        Tests::run_lazy_memory_acceptance_suite();
        boot_suite.finish();
    }
    Kernel::Log::set_level(Kernel::Log::Level::Info);

    print_raw("\r\n=============================================\r\n"
              "       milo OS Kernel Shell Ready            \r\n"
              "=============================================\r\n"
              "milo> ");

    while (true) {
        const char chr = static_cast<char>(HAL::get_console().getc());

        if (chr == '\r' || chr == '\n') {
            print_raw("\r\n");
            input_buf[buf_pos] = '\0';
            dispatch_command(input_buf);
            buf_pos = 0U;
            print_raw("milo> ");
        } else if (chr == '\b' || chr == 127) {
            if (buf_pos > 0U) {
                buf_pos--;
                print_raw("\b \b");
            }
        } else if (buf_pos < INPUT_BUFFER_SIZE - 1U) {
            input_buf[buf_pos++] = chr;
            HAL::get_console().putc(chr);
        }
    }
}

} // namespace Shell
} // namespace Kernel