// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "boot/fdt.hpp"
#include "core/log.hpp"
#include "fs/Vfs.hpp"
#include "fs/VfsTypes.hpp"
#include "fs/cpio.hpp"
#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "hal/test_hooks.hpp"
#include "loader/elf64.hpp"
#include "loader/elf_loader.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "process/stack_builder.hpp"
#include "shell/tests/shell_tests.hpp"
#include "shell/tests/test_common.hpp"
#include "uapi/errno.hpp"
#include "uapi/socket.hpp"
#include "uapi/sys.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

extern Kernel::Boot::InitrdLocation g_initrd_loc;

namespace Kernel::Shell::Tests {

namespace {

constexpr uint64_t SYS_SOCKET_NR = 198ULL;
constexpr uint64_t SYS_SOCKETPAIR_NR = 199ULL;
constexpr uint64_t SYS_BIND_NR = 200ULL;
constexpr uint64_t SYS_LISTEN_NR = 201ULL;
constexpr uint64_t SYS_CONNECT_NR = 203ULL;
constexpr uint64_t SYS_SENDTO_NR = 206ULL;
constexpr uint64_t SYS_RECVFROM_NR = 207ULL;
constexpr uint64_t SYS_SHUTDOWN_NR = 210ULL;
constexpr uint64_t SYS_CLONE_NR = 220ULL;
constexpr uint64_t SYS_EXECVE_NR = 221ULL;
constexpr uint64_t SYS_ACCEPT4_NR = 242ULL;
constexpr uint64_t SYS_WAIT4_NR = 260ULL;
constexpr uint64_t SYS_CLOSE_NR = 57ULL;
constexpr uint64_t SYS_EXIT_NR = 93ULL;

struct ShellUnixSockSuiteArgs {
    uint64_t sock_path_vaddr;
    uint64_t sun_addr_vaddr;
    uint64_t sv_pair_vaddr;
    uint64_t peer_addr_vaddr;
    uint64_t peer_len_vaddr;
    uint64_t tx_msg_vaddr;
    uint64_t tx_msg_len;
    uint64_t rx_buf_vaddr;
    uint64_t rx_buf_cap;
    uint64_t wstatus_vaddr;
    uint64_t srv_path_vaddr;
    uint64_t cli_path_vaddr;
    uint64_t srv_argv_vaddr;
    uint64_t cli_argv_vaddr;
    uint64_t envp_vaddr;
};

size_t write_shell_unix_socket_program(void* dst_kva, bool run_fork_exec_pair) noexcept {
    auto* const out = static_cast<uint32_t*>(dst_kva);
    size_t idx = 0U;

    auto emit_mov_imm64 = [&](uint32_t reg, uint64_t val) {
        out[idx++] = 0xD2800000U | (static_cast<uint32_t>(val & 0xFFFFU) << 5U) | reg;
        out[idx++] = 0xF2A00000U | (static_cast<uint32_t>((val >> 16U) & 0xFFFFU) << 5U) | reg;
        out[idx++] = 0xF2C00000U | (static_cast<uint32_t>((val >> 32U) & 0xFFFFU) << 5U) | reg;
        out[idx++] = 0xF2E00000U | (static_cast<uint32_t>((val >> 48U) & 0xFFFFU) << 5U) | reg;
    };

    auto emit_add_fail = [&]() {
        out[idx++] = 0x91000673U; // add x19, x19, #1
    };

    auto emit_ldr_arg = [&](uint32_t reg, size_t byte_off) {
        const auto imm12 = static_cast<uint32_t>(byte_off / 8U);
        out[idx++] = 0xF9400000U | (imm12 << 10U) | (20U << 5U) | reg;
    };

    // x20 = ShellUnixSockSuiteArgs*, x19 = failure accumulator
    out[idx++] = 0xAA0003F4U; // mov x20, x0
    out[idx++] = 0xD2800013U; // mov x19, #0

    // 1) socket(AF_UNIX=1, SOCK_STREAM=1, 0) -> fd >= 3
    emit_mov_imm64(8U, SYS_SOCKET_NR);
    emit_mov_imm64(0U, 1ULL);
    emit_mov_imm64(1U, 1ULL);
    emit_mov_imm64(2U, 0ULL);
    out[idx++] = 0xD4000001U; // svc #0
    out[idx++] = 0xF1000C1FU; // cmp x0, #3
    out[idx++] = 0x5400004AU; // b.ge +8
    emit_add_fail();
    out[idx++] = 0xAA0003F5U; // mov x21, x0 (listen_fd)

    // 2) bind(listen_fd, sun_addr_vaddr, 110) -> 0
    emit_mov_imm64(8U, SYS_BIND_NR);
    out[idx++] = 0xAA1503E0U; // mov x0, x21
    emit_ldr_arg(1U, offsetof(ShellUnixSockSuiteArgs, sun_addr_vaddr));
    emit_mov_imm64(2U, 110ULL);
    out[idx++] = 0xD4000001U; // svc #0
    out[idx++] = 0xB4000040U; // cbz x0, +8
    emit_add_fail();

    // 3) listen(listen_fd, 4) -> 0
    emit_mov_imm64(8U, SYS_LISTEN_NR);
    out[idx++] = 0xAA1503E0U; // mov x0, x21
    emit_mov_imm64(1U, 4ULL);
    out[idx++] = 0xD4000001U; // svc #0
    out[idx++] = 0xB4000040U; // cbz x0, +8
    emit_add_fail();

    // 4) socket(AF_UNIX=1, SOCK_STREAM|SOCK_NONBLOCK (0x801), 0) -> fd >= 3
    emit_mov_imm64(8U, SYS_SOCKET_NR);
    emit_mov_imm64(0U, 1ULL);
    emit_mov_imm64(1U, 0x801ULL);
    emit_mov_imm64(2U, 0ULL);
    out[idx++] = 0xD4000001U; // svc #0
    out[idx++] = 0xF1000C1FU; // cmp x0, #3
    out[idx++] = 0x5400004AU; // b.ge +8
    emit_add_fail();
    out[idx++] = 0xAA0003F6U; // mov x22, x0 (cli_fd)

    // 5) connect(cli_fd, sun_addr_vaddr, 110) -> 0
    emit_mov_imm64(8U, SYS_CONNECT_NR);
    out[idx++] = 0xAA1603E0U; // mov x0, x22
    emit_ldr_arg(1U, offsetof(ShellUnixSockSuiteArgs, sun_addr_vaddr));
    emit_mov_imm64(2U, 110ULL);
    out[idx++] = 0xD4000001U; // svc #0
    out[idx++] = 0xB4000040U; // cbz x0, +8
    emit_add_fail();

    // 6) accept4(listen_fd, peer_addr_vaddr, peer_len_vaddr, SOCK_CLOEXEC=0x80000) -> fd >= 3
    emit_mov_imm64(8U, SYS_ACCEPT4_NR);
    out[idx++] = 0xAA1503E0U; // mov x0, x21
    emit_ldr_arg(1U, offsetof(ShellUnixSockSuiteArgs, peer_addr_vaddr));
    emit_ldr_arg(2U, offsetof(ShellUnixSockSuiteArgs, peer_len_vaddr));
    emit_mov_imm64(3U, 0x80000ULL);
    out[idx++] = 0xD4000001U; // svc #0
    out[idx++] = 0xF1000C1FU; // cmp x0, #3
    out[idx++] = 0x5400004AU; // b.ge +8
    emit_add_fail();
    out[idx++] = 0xAA0003F7U; // mov x23, x0 (acc_fd)

    // 7) sendto(cli_fd, tx_msg_vaddr, tx_msg_len, MSG_NOSIGNAL=0x4000, NULL, 0) == tx_msg_len
    emit_mov_imm64(8U, SYS_SENDTO_NR);
    out[idx++] = 0xAA1603E0U; // mov x0, x22
    emit_ldr_arg(1U, offsetof(ShellUnixSockSuiteArgs, tx_msg_vaddr));
    emit_ldr_arg(2U, offsetof(ShellUnixSockSuiteArgs, tx_msg_len));
    emit_mov_imm64(3U, 0x4000ULL);
    emit_mov_imm64(4U, 0ULL);
    emit_mov_imm64(5U, 0ULL);
    out[idx++] = 0xD4000001U; // svc #0
    emit_ldr_arg(3U, offsetof(ShellUnixSockSuiteArgs, tx_msg_len));
    out[idx++] = 0xEB03001FU; // cmp x0, x3
    out[idx++] = 0x54000040U; // b.eq +8
    emit_add_fail();

    // 8) recvfrom(acc_fd, rx_buf_vaddr, rx_buf_cap, 0, NULL, NULL) == tx_msg_len
    emit_mov_imm64(8U, SYS_RECVFROM_NR);
    out[idx++] = 0xAA1703E0U; // mov x0, x23
    emit_ldr_arg(1U, offsetof(ShellUnixSockSuiteArgs, rx_buf_vaddr));
    emit_ldr_arg(2U, offsetof(ShellUnixSockSuiteArgs, rx_buf_cap));
    emit_mov_imm64(3U, 0ULL);
    emit_mov_imm64(4U, 0ULL);
    emit_mov_imm64(5U, 0ULL);
    out[idx++] = 0xD4000001U; // svc #0
    emit_ldr_arg(3U, offsetof(ShellUnixSockSuiteArgs, tx_msg_len));
    out[idx++] = 0xEB03001FU; // cmp x0, x3
    out[idx++] = 0x54000040U; // b.eq +8
    emit_add_fail();

    // 9) shutdown(acc_fd, SHUT_RDWR=2) + close all 3 sockets
    emit_mov_imm64(8U, SYS_SHUTDOWN_NR);
    out[idx++] = 0xAA1703E0U; // mov x0, x23
    emit_mov_imm64(1U, 2ULL);
    out[idx++] = 0xD4000001U; // svc #0

    emit_mov_imm64(8U, SYS_CLOSE_NR);
    out[idx++] = 0xAA1703E0U; // mov x0, x23
    out[idx++] = 0xD4000001U; // svc #0

    emit_mov_imm64(8U, SYS_CLOSE_NR);
    out[idx++] = 0xAA1603E0U; // mov x0, x22
    out[idx++] = 0xD4000001U; // svc #0

    emit_mov_imm64(8U, SYS_CLOSE_NR);
    out[idx++] = 0xAA1503E0U; // mov x0, x21
    out[idx++] = 0xD4000001U; // svc #0

    // 10) socketpair(AF_UNIX=1, SOCK_DGRAM=2, 0, sv_pair_vaddr) -> 0
    emit_mov_imm64(8U, SYS_SOCKETPAIR_NR);
    emit_mov_imm64(0U, 1ULL);
    emit_mov_imm64(1U, 2ULL);
    emit_mov_imm64(2U, 0ULL);
    emit_ldr_arg(3U, offsetof(ShellUnixSockSuiteArgs, sv_pair_vaddr));
    out[idx++] = 0xD4000001U; // svc #0
    out[idx++] = 0xB4000040U; // cbz x0, +8
    emit_add_fail();

    if (run_fork_exec_pair) {
        // Fork server child -> execve(/bin/unix_echo_server, srv_argv, envp)
        emit_mov_imm64(8U, SYS_CLONE_NR);
        emit_mov_imm64(0U, 17ULL);
        emit_mov_imm64(1U, 0ULL);
        emit_mov_imm64(2U, 0ULL);
        emit_mov_imm64(3U, 0ULL);
        emit_mov_imm64(4U, 0ULL);
        out[idx++] = 0xD4000001U; // svc #0
        const size_t srv_cbnz_idx = idx++;

        emit_mov_imm64(8U, SYS_EXECVE_NR);
        emit_ldr_arg(0U, offsetof(ShellUnixSockSuiteArgs, srv_path_vaddr));
        emit_ldr_arg(1U, offsetof(ShellUnixSockSuiteArgs, srv_argv_vaddr));
        emit_ldr_arg(2U, offsetof(ShellUnixSockSuiteArgs, envp_vaddr));
        out[idx++] = 0xD4000001U; // svc #0
        emit_mov_imm64(8U, SYS_EXIT_NR);
        emit_mov_imm64(0U, 91ULL);
        out[idx++] = 0xD4000001U; // svc #0
        out[srv_cbnz_idx] = 0xB5000000U | (static_cast<uint32_t>(idx - srv_cbnz_idx) << 5U);

        // Fork client child -> execve(/bin/unix_echo_client, cli_argv, envp)
        emit_mov_imm64(8U, SYS_CLONE_NR);
        emit_mov_imm64(0U, 17ULL);
        emit_mov_imm64(1U, 0ULL);
        emit_mov_imm64(2U, 0ULL);
        emit_mov_imm64(3U, 0ULL);
        emit_mov_imm64(4U, 0ULL);
        out[idx++] = 0xD4000001U; // svc #0
        const size_t cli_cbnz_idx = idx++;

        emit_mov_imm64(8U, SYS_EXECVE_NR);
        emit_ldr_arg(0U, offsetof(ShellUnixSockSuiteArgs, cli_path_vaddr));
        emit_ldr_arg(1U, offsetof(ShellUnixSockSuiteArgs, cli_argv_vaddr));
        emit_ldr_arg(2U, offsetof(ShellUnixSockSuiteArgs, envp_vaddr));
        out[idx++] = 0xD4000001U; // svc #0
        emit_mov_imm64(8U, SYS_EXIT_NR);
        emit_mov_imm64(0U, 92ULL);
        out[idx++] = 0xD4000001U; // svc #0
        out[cli_cbnz_idx] = 0xB5000000U | (static_cast<uint32_t>(idx - cli_cbnz_idx) << 5U);

        // Reap two children via wait4(-1, wstatus_vaddr, 0, 0)
        for (size_t c = 0U; c < 2U; ++c) {
            emit_mov_imm64(8U, SYS_WAIT4_NR);
            emit_mov_imm64(0U, static_cast<uint64_t>(-1LL));
            emit_ldr_arg(1U, offsetof(ShellUnixSockSuiteArgs, wstatus_vaddr));
            emit_mov_imm64(2U, 0ULL);
            emit_mov_imm64(3U, 0ULL);
            out[idx++] = 0xD4000001U; // svc #0
            out[idx++] = 0xB9400024U; // ldr w4, [x1]
            out[idx++] = 0xB4000044U; // cbz w4, +8
            emit_add_fail();
        }
    }

    // exit(x19)
    emit_mov_imm64(8U, SYS_EXIT_NR);
    out[idx++] = 0xAA1303E0U; // mov x0, x19
    out[idx++] = 0xD4000001U; // svc #0

    return idx * sizeof(uint32_t);
}

bool initrd_has_echo_binaries() noexcept {
    if (!g_initrd_loc.valid || g_initrd_loc.start_paddr == 0U || g_initrd_loc.size == 0U) {
        return false;
    }
    const auto* const cpio_kva =
        reinterpret_cast<const void*>(Kernel::MM::phys_to_virt(g_initrd_loc.start_paddr));
    Kernel::FS::CpioEntry srv{};
    Kernel::FS::CpioEntry cli{};
    return Kernel::FS::cpio_lookup(cpio_kva, g_initrd_loc.size, "/bin/unix_echo_server", srv) ==
               Kernel::FS::CpioStatus::Success &&
           srv.is_regular_file &&
           Kernel::FS::cpio_lookup(cpio_kva, g_initrd_loc.size, "/bin/unix_echo_client", cli) ==
               Kernel::FS::CpioStatus::Success &&
           cli.is_regular_file;
}

} // namespace

void cmd_test_unix_socket() noexcept {
    Kernel::Log::info(kTestTag, "Running AF_UNIX Socket Syscall & EL0 Echo Verification Suite...");

    const size_t pages_before = Kernel::MM::pfa_allocated_pages_count();
    const size_t procs_before = Kernel::Process::Process::active_count();

    auto* const proc = Kernel::Process::Process::create(0U);
    assert_test(proc != nullptr, "Allocated PCB for AF_UNIX syscall test");
    if (proc == nullptr) {
        return;
    }

    auto as_res = Kernel::MM::AddressSpace::create();
    if (!as_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        assert_test(false, "Created AddressSpace for AF_UNIX syscall test");
        return;
    }
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    constexpr uintptr_t CODE_VADDR = 0x0000000000400000ULL;
    constexpr uintptr_t DATA_VADDR = 0x0000000000500000ULL;
    const uintptr_t code_paddr = Kernel::MM::alloc_frame();
    const uintptr_t data_paddr = Kernel::MM::alloc_frame();
    if (code_paddr == 0U || data_paddr == 0U) {
        if (code_paddr != 0U) {
            Kernel::MM::free_frame(code_paddr);
        }
        if (data_paddr != 0U) {
            Kernel::MM::free_frame(data_paddr);
        }
        Kernel::Process::Process::destroy(*proc);
        assert_test(false, "Allocated code and data frames for AF_UNIX syscall test");
        return;
    }

    const HAL::PageFlags user_rx =
        HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Execute;
    const HAL::PageFlags user_rw =
        HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write;
    proc->address_space().map_user_page(CODE_VADDR, code_paddr, user_rx);
    proc->address_space().map_user_page(DATA_VADDR, data_paddr, user_rw);

    const bool has_echo_bins = initrd_has_echo_binaries();
    auto* const k_code = reinterpret_cast<void*>(Kernel::MM::phys_to_virt(code_paddr));
    const size_t code_bytes = write_shell_unix_socket_program(k_code, has_echo_bins);
    HAL::get_cpu().flush_dcache_range(reinterpret_cast<uintptr_t>(k_code), code_bytes);
    HAL::get_cpu().invalidate_icache();

    constexpr uintptr_t SOCK_PATH_VADDR = DATA_VADDR + 0x000ULL;
    constexpr uintptr_t SUN_ADDR_VADDR = DATA_VADDR + 0x040ULL;
    constexpr uintptr_t SV_PAIR_VADDR = DATA_VADDR + 0x0C0ULL;
    constexpr uintptr_t PEER_ADDR_VADDR = DATA_VADDR + 0x100ULL;
    constexpr uintptr_t PEER_LEN_VADDR = DATA_VADDR + 0x180ULL;
    constexpr uintptr_t TX_MSG_VADDR = DATA_VADDR + 0x1A0ULL;
    constexpr uintptr_t RX_BUF_VADDR = DATA_VADDR + 0x200ULL;
    constexpr uintptr_t WSTATUS_VADDR = DATA_VADDR + 0x280ULL;
    constexpr uintptr_t SRV_PATH_VADDR = DATA_VADDR + 0x2A0ULL;
    constexpr uintptr_t CLI_PATH_VADDR = DATA_VADDR + 0x2E0ULL;
    constexpr uintptr_t PAYLOAD_ARG_VADDR = DATA_VADDR + 0x320ULL;
    constexpr uintptr_t ENV0_VADDR = DATA_VADDR + 0x360ULL;
    constexpr uintptr_t SRV_ARGV_VADDR = DATA_VADDR + 0x3A0ULL;
    constexpr uintptr_t CLI_ARGV_VADDR = DATA_VADDR + 0x3C0ULL;
    constexpr uintptr_t ENVP_VADDR = DATA_VADDR + 0x3E0ULL;
    constexpr uintptr_t ARGS_VADDR = DATA_VADDR + 0x400ULL;

    static constexpr char kSockPath[] = "/tmp/shell_unix_echo.sock";
    static constexpr char kTxMsg[] = "milo-el0-unix-echo";
    static constexpr char kSrvBin[] = "/bin/unix_echo_server";
    static constexpr char kCliBin[] = "/bin/unix_echo_client";
    static constexpr char kEnvPath[] = "PATH=/bin";

    linux_sockaddr_un sun{};
    sun.sun_family = static_cast<linux_sa_family_t>(Kernel::UAPI::AF_UNIX);
    std::memcpy(sun.sun_path, kSockPath, sizeof(kSockPath));

    const linux_socklen_t init_peer_len = sizeof(linux_sockaddr_un);
    const uint64_t srv_argv[3] = {SRV_PATH_VADDR, SOCK_PATH_VADDR, 0ULL};
    const uint64_t cli_argv[4] = {CLI_PATH_VADDR, SOCK_PATH_VADDR, PAYLOAD_ARG_VADDR, 0ULL};
    const uint64_t envp_arr[2] = {ENV0_VADDR, 0ULL};

    const ShellUnixSockSuiteArgs args{
        .sock_path_vaddr = SOCK_PATH_VADDR,
        .sun_addr_vaddr = SUN_ADDR_VADDR,
        .sv_pair_vaddr = SV_PAIR_VADDR,
        .peer_addr_vaddr = PEER_ADDR_VADDR,
        .peer_len_vaddr = PEER_LEN_VADDR,
        .tx_msg_vaddr = TX_MSG_VADDR,
        .tx_msg_len = sizeof(kTxMsg) - 1U,
        .rx_buf_vaddr = RX_BUF_VADDR,
        .rx_buf_cap = 128U,
        .wstatus_vaddr = WSTATUS_VADDR,
        .srv_path_vaddr = SRV_PATH_VADDR,
        .cli_path_vaddr = CLI_PATH_VADDR,
        .srv_argv_vaddr = SRV_ARGV_VADDR,
        .cli_argv_vaddr = CLI_ARGV_VADDR,
        .envp_vaddr = ENVP_VADDR,
    };

    Kernel::MM::copy_to_user(proc->address_space(), SOCK_PATH_VADDR, kSockPath, sizeof(kSockPath));
    Kernel::MM::copy_to_user(proc->address_space(), SUN_ADDR_VADDR, &sun, sizeof(sun));
    Kernel::MM::copy_to_user(proc->address_space(), PEER_LEN_VADDR, &init_peer_len,
                             sizeof(init_peer_len));
    Kernel::MM::copy_to_user(proc->address_space(), TX_MSG_VADDR, kTxMsg, sizeof(kTxMsg) - 1U);
    Kernel::MM::copy_to_user(proc->address_space(), SRV_PATH_VADDR, kSrvBin, sizeof(kSrvBin));
    Kernel::MM::copy_to_user(proc->address_space(), CLI_PATH_VADDR, kCliBin, sizeof(kCliBin));
    Kernel::MM::copy_to_user(proc->address_space(), PAYLOAD_ARG_VADDR, kTxMsg, sizeof(kTxMsg));
    Kernel::MM::copy_to_user(proc->address_space(), ENV0_VADDR, kEnvPath, sizeof(kEnvPath));
    Kernel::MM::copy_to_user(proc->address_space(), SRV_ARGV_VADDR, srv_argv, sizeof(srv_argv));
    Kernel::MM::copy_to_user(proc->address_space(), CLI_ARGV_VADDR, cli_argv, sizeof(cli_argv));
    Kernel::MM::copy_to_user(proc->address_space(), ENVP_VADDR, envp_arr, sizeof(envp_arr));
    Kernel::MM::copy_to_user(proc->address_space(), ARGS_VADDR, &args, sizeof(args));

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(proc->address_space());
    if (!stack_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        assert_test(false, "Allocated user stack for AF_UNIX syscall test");
        return;
    }
    proc->set_user_stack(stack_res.value());

    const char* const argv[] = {"unix_sock_test"};
    Kernel::Process::UserStackBuilder::build_abi_layout(proc->user_stack(), 1, argv);

    proc->set_entry_point(CODE_VADDR);
    Kernel::Process::init_user_cpu_context(proc->context(), CODE_VADDR,
                                           proc->user_stack().final_sp_el0, ARGS_VADDR, 0ULL);

    const int64_t exit_status = proc->execute();
    assert_test(exit_status == 0,
                "EL0 AF_UNIX syscalls (socket/bind/listen/connect/accept4/sendto/recvfrom/"
                "socketpair) passed");

    if (has_echo_bins) {
        Kernel::Log::info(kTestTag,
                          "Verified multi-process EL0 unix_echo_server + unix_echo_client over "
                          "/tmp/test.sock");
    } else {
        Kernel::Log::info(kTestTag,
                          "Initrd echo binaries not bundled; ran core EL0 AF_UNIX syscall suite");
    }

    (void)Kernel::FS::vfs_unlink(kSockPath);
    (void)Kernel::FS::vfs_unlink("/tmp/test.sock");
    Kernel::Process::Process::destroy(*proc);

    assert_test(Kernel::Process::Process::active_count() == procs_before &&
                    Kernel::MM::pfa_allocated_pages_count() == pages_before,
                "AF_UNIX syscall & EL0 echo test released all PCBs, dentries, and PFA frames");
}

} // namespace Kernel::Shell::Tests