// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

#ifdef HOST_TEST
#undef SIG_BLOCK
#undef SIG_UNBLOCK
#undef SIG_SETMASK
#undef SIG_DFL
#undef SIG_IGN
#undef SA_NODEFER
#undef SA_RESETHAND
#undef SA_ONSTACK
#undef SA_SIGINFO
#undef SS_ONSTACK
#undef SS_DISABLE
#undef MINSIGSTKSZ
#undef SIGSTKSZ
#undef SI_USER
#undef SI_KERNEL
#undef SI_QUEUE
#undef SI_TKILL
#undef CLD_EXITED
#undef CLD_KILLED
#undef CLD_DUMPED
#undef CLD_TRAPPED
#undef CLD_STOPPED
#undef CLD_CONTINUED
#endif

namespace Kernel::UAPI {

inline constexpr size_t MAX_SIGNALS = 64U;

// Standard Linux AArch64 signal numbers
inline constexpr uint32_t SIG_HUP = 1U;
inline constexpr uint32_t SIG_INT = 2U;
inline constexpr uint32_t SIG_QUIT = 3U;
inline constexpr uint32_t SIG_KILL = 9U;
inline constexpr uint32_t SIG_PIPE = 13U;
inline constexpr uint32_t SIG_ALRM = 14U;
inline constexpr uint32_t SIG_TERM = 15U;
inline constexpr uint32_t SIG_CHLD = 17U;
inline constexpr uint32_t SIG_CONT = 18U;
inline constexpr uint32_t SIG_STOP = 19U;
inline constexpr uint32_t SIG_TSTP = 20U;
inline constexpr uint32_t SIG_TTIN = 21U;
inline constexpr uint32_t SIG_TTOU = 22U;
inline constexpr uint64_t SIGCHLD_NUM = 17ULL;

// Signal disposition & sigaction flags
inline constexpr uint64_t SIG_DFL = 0ULL;
inline constexpr uint64_t SIG_IGN = 1ULL;
inline constexpr uint64_t SA_SIGINFO = 0x00000004ULL;
inline constexpr uint64_t SA_FLAG_RESTORER = 0x04000000ULL;
inline constexpr uint64_t SA_ONSTACK = 0x08000000ULL;
inline constexpr uint64_t SA_NODEFER = 0x40000000ULL;
inline constexpr uint64_t SA_RESETHAND = 0x80000000ULL;

// sigaltstack() flags & bounds
inline constexpr uint32_t SS_ONSTACK = 1U;
inline constexpr uint32_t SS_DISABLE = 2U;
inline constexpr size_t MINSIGSTKSZ = 2048U;
inline constexpr size_t SIGSTKSZ = 8192U;

// siginfo_t si_code values
inline constexpr int32_t SI_USER = 0;
inline constexpr int32_t SI_KERNEL = 0x80;
inline constexpr int32_t SI_QUEUE = -1;
inline constexpr int32_t SI_TKILL = -6;

// siginfo_t SIGCHLD si_code values
inline constexpr int32_t CLD_EXITED = 1;
inline constexpr int32_t CLD_KILLED = 2;
inline constexpr int32_t CLD_DUMPED = 3;
inline constexpr int32_t CLD_TRAPPED = 4;
inline constexpr int32_t CLD_STOPPED = 5;
inline constexpr int32_t CLD_CONTINUED = 6;

// rt_sigprocmask() how selectors & signal bitmasks
inline constexpr uint64_t SIG_BLOCK = 0ULL;
inline constexpr uint64_t SIG_UNBLOCK = 1ULL;
inline constexpr uint64_t SIG_SETMASK = 2ULL;

inline constexpr uint64_t SIG_UNMASKABLE_MASK =
    (1ULL << (SIG_KILL - 1U)) | (1ULL << (SIG_STOP - 1U));
inline constexpr uint64_t SIG_STOP_MASK = (1ULL << (SIG_STOP - 1U)) | (1ULL << (SIG_TSTP - 1U)) |
                                          (1ULL << (SIG_TTIN - 1U)) | (1ULL << (SIG_TTOU - 1U));

// EL0 signal return frame & AArch64 fpsimd magic values
inline constexpr uint64_t RT_SIGFRAME_MAGIC = 0x5349474652414D45ULL;
inline constexpr uint32_t AARCH64_FPSIMD_MAGIC = 0x46508001U;

} // namespace Kernel::UAPI

extern "C" struct linux_sigaction {
    uint64_t sa_handler;
    uint64_t sa_flags;
    uint64_t sa_restorer;
    uint64_t sa_mask;
};
static_assert(std::is_standard_layout_v<linux_sigaction>,
              "linux_sigaction must be standard layout");
static_assert(std::is_trivial_v<linux_sigaction>, "linux_sigaction must be trivial");
static_assert(sizeof(linux_sigaction) == 32U, "linux_sigaction must be 32 bytes");
static_assert(offsetof(linux_sigaction, sa_handler) == 0U);
static_assert(offsetof(linux_sigaction, sa_flags) == 8U);
static_assert(offsetof(linux_sigaction, sa_restorer) == 16U);
static_assert(offsetof(linux_sigaction, sa_mask) == 24U);

extern "C" struct linux_stack_t {
    uint64_t ss_sp;
    int32_t ss_flags;
    int32_t pad;
    uint64_t ss_size;
};
static_assert(std::is_standard_layout_v<linux_stack_t>, "linux_stack_t must be standard layout");
static_assert(std::is_trivial_v<linux_stack_t>, "linux_stack_t must be trivial");
static_assert(sizeof(linux_stack_t) == 24U, "linux_stack_t must be 24 bytes");
static_assert(offsetof(linux_stack_t, ss_sp) == 0U);
static_assert(offsetof(linux_stack_t, ss_flags) == 8U);
static_assert(offsetof(linux_stack_t, ss_size) == 16U);

extern "C" struct linux_sigset_argpack {
    uint64_t ss;
    uint64_t ss_len;
};
static_assert(std::is_standard_layout_v<linux_sigset_argpack>,
              "linux_sigset_argpack must be standard layout");
static_assert(std::is_trivial_v<linux_sigset_argpack>, "linux_sigset_argpack must be trivial");
static_assert(sizeof(linux_sigset_argpack) == 16U, "linux_sigset_argpack must be 16 bytes");
static_assert(offsetof(linux_sigset_argpack, ss) == 0U);
static_assert(offsetof(linux_sigset_argpack, ss_len) == 8U);

extern "C" struct linux_siginfo_t {
    int32_t si_signo;
    int32_t si_errno;
    int32_t si_code;
    int32_t pad0;
    int32_t si_pid;
    uint32_t si_uid;
    uint64_t si_value;
    uint8_t pad1[96];
};
static_assert(std::is_standard_layout_v<linux_siginfo_t>,
              "linux_siginfo_t must be standard layout");
static_assert(std::is_trivial_v<linux_siginfo_t>, "linux_siginfo_t must be trivial");
static_assert(sizeof(linux_siginfo_t) == 128U, "linux_siginfo_t must be 128 bytes");
static_assert(offsetof(linux_siginfo_t, si_signo) == 0U);
static_assert(offsetof(linux_siginfo_t, si_errno) == 4U);
static_assert(offsetof(linux_siginfo_t, si_code) == 8U);
static_assert(offsetof(linux_siginfo_t, si_pid) == 16U);
static_assert(offsetof(linux_siginfo_t, si_uid) == 20U);
static_assert(offsetof(linux_siginfo_t, si_value) == 24U);

// Linux AArch64 struct fpsimd_context (528 bytes, 16-byte aligned)
extern "C" struct alignas(16) linux_fpsimd_context {
    uint32_t magic;
    uint32_t size;
    uint32_t fpsr;
    uint32_t fpcr;
    uint64_t vregs[64];
};
static_assert(std::is_standard_layout_v<linux_fpsimd_context>,
              "linux_fpsimd_context must be standard layout");
static_assert(std::is_trivial_v<linux_fpsimd_context>, "linux_fpsimd_context must be trivial");
static_assert(sizeof(linux_fpsimd_context) == 528U, "linux_fpsimd_context must be 528 bytes");
static_assert(offsetof(linux_fpsimd_context, vregs) == 16U);

// Linux AArch64 _aarch64_ctx terminator record (8 bytes + 8 bytes pad = 16 bytes for frame
// alignment)
extern "C" struct linux_aarch64_ctx_end {
    uint32_t magic;
    uint32_t size;
    uint64_t pad;
};
static_assert(sizeof(linux_aarch64_ctx_end) == 16U, "linux_aarch64_ctx_end must be 16 bytes");

// Linux AArch64 struct sigcontext prefix matching ucontext_t::uc_mcontext layout
extern "C" struct alignas(16) linux_sigcontext {
    uint64_t fault_address;
    uint64_t regs[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t pstate;
    uint64_t _pad_resv;
    linux_fpsimd_context fpsimd;
    linux_aarch64_ctx_end end;
};
static_assert(std::is_standard_layout_v<linux_sigcontext>,
              "linux_sigcontext must be standard layout");
static_assert(std::is_trivial_v<linux_sigcontext>, "linux_sigcontext must be trivial");
static_assert(offsetof(linux_sigcontext, fault_address) == 0U);
static_assert(offsetof(linux_sigcontext, regs) == 8U);
static_assert(offsetof(linux_sigcontext, sp) == 256U);
static_assert(offsetof(linux_sigcontext, pc) == 264U);
static_assert(offsetof(linux_sigcontext, pstate) == 272U);
static_assert(offsetof(linux_sigcontext, fpsimd) == 288U);

// Linux AArch64 ucontext_t layout (field offsets up to uc_mcontext.__reserved match glibc LP64 ABI)
extern "C" struct alignas(16) linux_ucontext_frame {
    uint64_t uc_flags;
    uint64_t uc_link;
    linux_stack_t uc_stack;
    uint64_t uc_sigmask;
    uint64_t uc_sigmask_pad[15];
    uint64_t _pad_mcontext;
    linux_sigcontext uc_mcontext;
};
static_assert(std::is_standard_layout_v<linux_ucontext_frame>,
              "linux_ucontext_frame must be standard layout");
static_assert(std::is_trivial_v<linux_ucontext_frame>, "linux_ucontext_frame must be trivial");
static_assert(offsetof(linux_ucontext_frame, uc_stack) == 16U);
static_assert(offsetof(linux_ucontext_frame, uc_sigmask) == 40U);
static_assert(offsetof(linux_ucontext_frame, uc_mcontext) == 176U);
static_assert(offsetof(linux_ucontext_frame, uc_mcontext) + offsetof(linux_sigcontext, sp) == 432U);
static_assert(offsetof(linux_ucontext_frame, uc_mcontext) + offsetof(linux_sigcontext, pc) == 440U);
static_assert(offsetof(linux_ucontext_frame, uc_mcontext) + offsetof(linux_sigcontext, pstate) ==
              448U);
static_assert(offsetof(linux_ucontext_frame, uc_mcontext) + offsetof(linux_sigcontext, fpsimd) ==
              464U);

// Linux AArch64 rt_sigframe layout pushed onto EL0 user stack (< MINSIGSTKSZ)
extern "C" struct alignas(16) linux_rt_sigframe {
    linux_siginfo_t info;
    linux_ucontext_frame uc;
    uint64_t magic;
    uint64_t tpidr_el0;
    // 2-instruction return trampoline: mov x8, #139 (SYS_RT_SIGRETURN); svc #0
    uint32_t trampoline[2];
    uint64_t pad;
};
static_assert(std::is_standard_layout_v<linux_rt_sigframe>,
              "linux_rt_sigframe must be standard layout");
static_assert(std::is_trivial_v<linux_rt_sigframe>, "linux_rt_sigframe must be trivial");
static_assert((sizeof(linux_rt_sigframe) % 16U) == 0U, "linux_rt_sigframe must be 16-byte aligned");
static_assert(sizeof(linux_rt_sigframe) < Kernel::UAPI::MINSIGSTKSZ,
              "linux_rt_sigframe must fit within MINSIGSTKSZ");
