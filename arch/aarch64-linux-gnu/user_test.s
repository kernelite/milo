// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

.section .text
.balign 4

// ==========================================================================
// EL0 TTY ioctl & non-blocking sys_read verification suite
// Entry: x0 = pointer to HAL::Test::TtyIoctlSuiteArgs in user memory
//   [x0, #0]  = rw_buf_vaddr
//   [x0, #8]  = ro_buf_vaddr
//   [x0, #16] = crossing_buf_vaddr
//   [x0, #24] = crossing_buf_len
//   [x0, #32] = non_tty_fd
// Exits via SYS_EXIT (#93) with failure count in x0 (0 == all passed)
// ==========================================================================
.global el0_tty_ioctl_suite_start
.global el0_tty_ioctl_suite_end
el0_tty_ioctl_suite_start:
    mov     x20, x0                 // Save args pointer
    mov     x19, #0                 // Failure accumulator

    // 1) ioctl(fd=1, TCGETS=0x5401, rw_buf_vaddr) -> 0, ICANON|ECHO set in c_lflag
    mov     x8, #29                 // SYS_IOCTL
    mov     x0, #1                  // STDOUT
    mov     x1, #0x5401             // TCGETS
    ldr     x2, [x20, #0]           // rw_buf_vaddr
    svc     #0
    cbz     x0, 1f
    add     x19, x19, #1
1:
    ldr     x1, [x20, #0]
    ldr     w4, [x1, #12]           // ktermios.c_lflag
    mov     w6, #0xA                // ICANON (0x2) | ECHO (0x8)
    and     w5, w4, w6
    cmp     w5, w6
    b.eq    2f
    add     x19, x19, #1
2:

    // 2) ioctl(fd=0, TCGETS=0x5401, rw_buf_vaddr) -> 0
    mov     x8, #29                 // SYS_IOCTL
    mov     x0, #0                  // STDIN
    mov     x1, #0x5401             // TCGETS
    ldr     x2, [x20, #0]
    svc     #0
    cbz     x0, 3f
    add     x19, x19, #1
3:

    // 3) ioctl(fd=2, TCGETS=0x5401, rw_buf_vaddr) -> 0
    mov     x8, #29                 // SYS_IOCTL
    mov     x0, #2                  // STDERR
    mov     x1, #0x5401             // TCGETS
    ldr     x2, [x20, #0]
    svc     #0
    cbz     x0, 4f
    add     x19, x19, #1
4:

    // 4) Modify c_lflag via TCSETS (0x5402), verify via TCGETS, restore via TCSETSW (0x5403)
    ldr     x1, [x20, #0]
    ldr     w21, [x1, #12]          // Save original c_lflag
    eor     w4, w21, #1             // Toggle bit 0
    str     w4, [x1, #12]

    mov     x8, #29                 // SYS_IOCTL
    mov     x0, #1
    mov     x1, #0x5402             // TCSETS
    ldr     x2, [x20, #0]
    svc     #0
    cbz     x0, 5f
    add     x19, x19, #1
5:

    ldr     x1, [x20, #0]
    str     wzr, [x1, #12]          // Clear local copy before reading back
    mov     x8, #29                 // SYS_IOCTL
    mov     x0, #1
    mov     x1, #0x5401             // TCGETS
    ldr     x2, [x20, #0]
    svc     #0
    cbz     x0, 6f
    add     x19, x19, #1
6:
    ldr     x1, [x20, #0]
    ldr     w4, [x1, #12]
    eor     w5, w21, #1
    cmp     w4, w5
    b.eq    7f
    add     x19, x19, #1
7:

    str     w21, [x1, #12]          // Restore original c_lflag
    mov     x8, #29                 // SYS_IOCTL
    mov     x0, #1
    mov     x1, #0x5403             // TCSETSW
    ldr     x2, [x20, #0]
    svc     #0
    cbz     x0, 8f
    add     x19, x19, #1
8:

    // 5) ioctl(fd=1, TIOCGWINSZ=0x5413, rw_buf_vaddr) -> 0, ws_row==24, ws_col==80
    mov     x8, #29                 // SYS_IOCTL
    mov     x0, #1
    mov     x1, #0x5413             // TIOCGWINSZ
    ldr     x2, [x20, #0]
    svc     #0
    cbz     x0, 9f
    add     x19, x19, #1
9:
    ldr     x1, [x20, #0]
    ldrh    w4, [x1, #0]            // winsize.ws_row
    cmp     w4, #24
    b.eq    10f
    add     x19, x19, #1
10:
    ldrh    w5, [x1, #2]            // winsize.ws_col
    cmp     w5, #80
    b.eq    11f
    add     x19, x19, #1
11:

    // 6) ioctl(fd=99, TCGETS, rw_buf_vaddr) -> -9 (-EBADF)
    mov     x8, #29                 // SYS_IOCTL
    mov     x0, #99
    mov     x1, #0x5401
    ldr     x2, [x20, #0]
    svc     #0
    cmn     x0, #9
    b.eq    12f
    add     x19, x19, #1
12:

    // 7) ioctl(fd=5 [closed], TCGETS, rw_buf_vaddr) -> -9 (-EBADF)
    mov     x8, #29                 // SYS_IOCTL
    mov     x0, #5
    mov     x1, #0x5401
    ldr     x2, [x20, #0]
    svc     #0
    cmn     x0, #9
    b.eq    13f
    add     x19, x19, #1
13:

    // 8) ioctl(non_tty_fd, TCGETS, rw_buf_vaddr) -> -25 (-ENOTTY)
    mov     x8, #29                 // SYS_IOCTL
    ldr     x0, [x20, #32]          // non_tty_fd
    mov     x1, #0x5401
    ldr     x2, [x20, #0]
    svc     #0
    cmn     x0, #25
    b.eq    14f
    add     x19, x19, #1
14:

    // 9) ioctl(fd=1, 0x9999, rw_buf_vaddr) -> -22 (-EINVAL)
    mov     x8, #29                 // SYS_IOCTL
    mov     x0, #1
    mov     x1, #0x9999
    ldr     x2, [x20, #0]
    svc     #0
    cmn     x0, #22
    b.eq    15f
    add     x19, x19, #1
15:

    // 10) ioctl(fd=1, TCGETS, ro_buf_vaddr) -> -14 (-EFAULT)
    mov     x8, #29                 // SYS_IOCTL
    mov     x0, #1
    mov     x1, #0x5401
    ldr     x2, [x20, #8]           // ro_buf_vaddr
    svc     #0
    cmn     x0, #14
    b.eq    16f
    add     x19, x19, #1
16:

    // 11) sys_read(fd=0, ro_buf_vaddr, 4) -> -14 (-EFAULT) without blocking
    mov     x8, #63                 // SYS_READ
    mov     x0, #0
    ldr     x1, [x20, #8]           // ro_buf_vaddr
    mov     x2, #4
    svc     #0
    cmn     x0, #14
    b.eq    17f
    add     x19, x19, #1
17:

    // 12) sys_read(fd=0, crossing_buf_vaddr, crossing_buf_len) -> -14 (-EFAULT)
    mov     x8, #63                 // SYS_READ
    mov     x0, #0
    ldr     x1, [x20, #16]          // crossing_buf_vaddr
    ldr     x2, [x20, #24]          // crossing_buf_len
    svc     #0
    cmn     x0, #14
    b.eq    18f
    add     x19, x19, #1
18:

    // 13) sys_read(fd=1 [write-only], rw_buf_vaddr, 4) -> -9 (-EBADF)
    mov     x8, #63                 // SYS_READ
    mov     x0, #1
    ldr     x1, [x20, #0]
    mov     x2, #4
    svc     #0
    cmn     x0, #9
    b.eq    19f
    add     x19, x19, #1
19:

    // 14) sys_read(fd=99, rw_buf_vaddr, 4) -> -9 (-EBADF)
    mov     x8, #63                 // SYS_READ
    mov     x0, #99
    ldr     x1, [x20, #0]
    mov     x2, #4
    svc     #0
    cmn     x0, #9
    b.eq    20f
    add     x19, x19, #1
20:

    // 15) sys_read(fd=0, rw_buf_vaddr, 0) -> 0 without blocking
    mov     x8, #63                 // SYS_READ
    mov     x0, #0
    ldr     x1, [x20, #0]
    mov     x2, #0
    svc     #0
    cbz     x0, 21f
    add     x19, x19, #1
21:

    // 16) Exit with accumulated failure count
    mov     x8, #93                 // SYS_EXIT
    mov     x0, x19
    svc     #0
el0_tty_ioctl_suite_end:

// ==========================================================================
// EL0 Interactive TTY Echo Program
// Entry: x0 = pointer to HAL::Test::TtyEchoArgs in user memory
//   [x0, #0]  = prompt_vaddr
//   [x0, #8]  = prompt_len
//   [x0, #16] = prefix_vaddr
//   [x0, #24] = prefix_len
//   [x0, #32] = line_buf_vaddr
//   [x0, #40] = line_buf_cap
// ==========================================================================
.global el0_tty_echo_start
.global el0_tty_echo_end
el0_tty_echo_start:
    mov     x20, x0                 // Save args pointer
    mov     x19, #0                 // Exit status

    // 1) write(fd=1, prompt_vaddr, prompt_len)
    mov     x8, #64                 // SYS_WRITE
    mov     x0, #1
    ldr     x1, [x20, #0]
    ldr     x2, [x20, #8]
    svc     #0

    // 2) n = read(fd=0, line_buf_vaddr, line_buf_cap)
    mov     x8, #63                 // SYS_READ
    mov     x0, #0
    ldr     x1, [x20, #32]
    ldr     x2, [x20, #40]
    svc     #0
    mov     x21, x0                 // Save bytes read

    cmp     x21, #0
    b.gt    1f
    add     x19, x19, #1
    b       2f
1:
    // 3) write(fd=1, prefix_vaddr, prefix_len)
    mov     x8, #64                 // SYS_WRITE
    mov     x0, #1
    ldr     x1, [x20, #16]
    ldr     x2, [x20, #24]
    svc     #0

    // 4) write(fd=1, line_buf_vaddr, x21)
    mov     x8, #64                 // SYS_WRITE
    mov     x0, #1
    ldr     x1, [x20, #32]
    mov     x2, x21
    svc     #0
2:
    // 5) exit(x19)
    mov     x8, #93                 // SYS_EXIT
    mov     x0, x19
    svc     #0
el0_tty_echo_end:

// ==========================================================================
// EL0 System V ABI argc/argv Echo Test
// Entry: x0 = argc, x1 = argv (NULL-terminated array of char* pointers)
// Prints all argv[0..argc-1] arguments to STDOUT (fd=1), verifies
// argv[argc] == NULL, and exits via SYS_EXIT (#93) with 0 on success.
// ==========================================================================
.global el0_user_echo_start
.global el0_user_echo_end
el0_user_echo_start:
    mov     x19, x0                 // x19 = argc
    mov     x20, x1                 // x20 = argv
    mov     x21, #0                 // x21 = i = 0
    mov     x22, #0                 // x22 = failure count = 0

    // Verify argc > 0 and argv != NULL
    cmp     x19, #0
    b.le    .Lecho_fail_exit
    cbz     x20, .Lecho_fail_exit

    // Print header "  [EL0 argv] "
    mov     x8, #64                 // SYS_WRITE
    mov     x0, #1                  // STDOUT
    adr     x1, .Lecho_hdr
    mov     x2, #13
    svc     #0
    cmp     x0, #13
    b.eq    .Lecho_loop
    add     x22, x22, #1

.Lecho_loop:
    cmp     x21, x19
    b.ge    .Lecho_loop_done

    // Load argv[i]
    ldr     x23, [x20, x21, lsl #3]
    cbz     x23, .Lecho_null_arg

    // Compute strlen(argv[i]) in x24
    mov     x24, #0
.Lecho_strlen:
    ldrb    w25, [x23, x24]
    cbz     w25, .Lecho_strlen_done
    add     x24, x24, #1
    b       .Lecho_strlen

.Lecho_strlen_done:
    // write(1, argv[i], len)
    mov     x8, #64                 // SYS_WRITE
    mov     x0, #1
    mov     x1, x23
    mov     x2, x24
    svc     #0
    cmp     x0, x24
    b.eq    1f
    add     x22, x22, #1
1:
    // Print space separator if (i + 1) < argc
    add     x25, x21, #1
    cmp     x25, x19
    b.ge    2f
    mov     x8, #64                 // SYS_WRITE
    mov     x0, #1
    adr     x1, .Lecho_space
    mov     x2, #1
    svc     #0
2:
    add     x21, x21, #1
    b       .Lecho_loop

.Lecho_null_arg:
    add     x22, x22, #1

.Lecho_loop_done:
    // Verify System V ABI invariant: argv[argc] == NULL
    ldr     x23, [x20, x19, lsl #3]
    cbz     x23, 3f
    add     x22, x22, #1
3:
    // Print "\r\n"
    mov     x8, #64                 // SYS_WRITE
    mov     x0, #1
    adr     x1, .Lecho_crlf
    mov     x2, #2
    svc     #0

    // exit(x22)
    mov     x8, #93                 // SYS_EXIT
    mov     x0, x22
    svc     #0

.Lecho_fail_exit:
    mov     x8, #93                 // SYS_EXIT
    mov     x0, #1
    svc     #0

.Lecho_hdr:
    .ascii  "  [EL0 argv] "
.Lecho_space:
    .ascii  " "
.Lecho_crlf:
    .ascii  "\r\n"
.balign 4
el0_user_echo_end:

// ==========================================================================
// EL0 User Heap (sys_brk) & Anonymous Virtual Memory (sys_mmap/sys_munmap) Test
// Entry: x0 = pointer to HAL::Test::UserMmSuiteArgs in user memory
//   [x0, #0] = expected_brk_start (page-aligned end of ELF .bss)
// Exits via SYS_EXIT (#93) with failure count in x0 (0 == all passed)
// ==========================================================================
.global el0_user_mm_suite_start
.global el0_user_mm_suite_end
el0_user_mm_suite_start:
    mov     x20, x0                 // Save args pointer
    mov     x19, #0                 // Failure accumulator
    ldr     x21, [x20, #0]          // x21 = expected_brk_start

    // 1) brk(0) -> must return expected_brk_start
    mov     x8, #214                // SYS_BRK
    mov     x0, #0
    svc     #0
    cmp     x0, x21
    b.eq    1f
    add     x19, x19, #1
1:

    // 2) brk(brk_start - 0x1000) -> below brk_start must return unchanged brk_start
    mov     x8, #214                // SYS_BRK
    sub     x0, x21, #0x1000
    svc     #0
    cmp     x0, x21
    b.eq    2f
    add     x19, x19, #1
2:

    // 3) Expand brk by 3 pages (brk_start + 0x3000) -> returns new break
    add     x22, x21, #0x3000       // x22 = target expanded break
    mov     x8, #214                // SYS_BRK
    mov     x0, x22
    svc     #0
    cmp     x0, x22
    b.eq    3f
    add     x19, x19, #1
3:

    // Verify new heap pages are zero-filled and read/write accessible across all 3 pages
    ldr     x4, [x21, #0]
    cbz     x4, 4f
    add     x19, x19, #1
4:
    movz    x5, #0x7788
    movk    x5, #0x5566, lsl #16
    movk    x5, #0x3344, lsl #32
    movk    x5, #0x1122, lsl #48
    str     x5, [x21, #0]           // Page 0
    str     x5, [x21, #0x1000]      // Page 1
    mov     x6, #0x2FF8
    add     x6, x21, x6             // End of Page 2
    str     x5, [x6]

    ldr     x4, [x21, #0x1000]
    cmp     x4, x5
    b.eq    5f
    add     x19, x19, #1
5:
    ldr     x4, [x6]
    cmp     x4, x5
    b.eq    6f
    add     x19, x19, #1
6:

    // 4) brk(0x3FFE0000) above heap ceiling -> must fail and return unchanged x22
    mov     x8, #214                // SYS_BRK
    mov     x0, #0x3FFE0000
    svc     #0
    cmp     x0, x22
    b.eq    7f
    add     x19, x19, #1
7:

    // 5) Shrink brk back to expected_brk_start -> returns x21
    mov     x8, #214                // SYS_BRK
    mov     x0, x21
    svc     #0
    cmp     x0, x21
    b.eq    8f
    add     x19, x19, #1
8:

    // 6) mmap(0, 2 * 4096, PROT_READ|PROT_WRITE (0x3), MAP_PRIVATE|MAP_ANONYMOUS (0x22), -1, 0)
    mov     x8, #222                // SYS_MMAP
    mov     x0, #0
    mov     x1, #0x2000             // 2 pages (8192 bytes)
    mov     x2, #0x3                // PROT_READ | PROT_WRITE
    mov     x3, #0x22               // MAP_PRIVATE | MAP_ANONYMOUS
    mov     x4, #-1                 // fd = -1
    mov     x5, #0                  // offset = 0
    svc     #0
    mov     x23, x0                 // Save mapped address

    // Verify mapped address is in [0x30000000, 0x3FFE0000) and 4 KiB aligned
    mov     x3, #0x30000000
    cmp     x23, x3
    b.hs    9f
    add     x19, x19, #1
9:
    mov     x3, #0x3FFE0000
    cmp     x23, x3
    b.lo    10f
    add     x19, x19, #1
10:
    tst     x23, #0xFFF
    b.eq    11f
    add     x19, x19, #1
11:

    // Verify anonymous mmap pages are zero-filled and read/write accessible
    ldr     x4, [x23, #0]
    cbz     x4, 12f
    add     x19, x19, #1
12:
    movz    x5, #0x5678
    movk    x5, #0x1234, lsl #16
    movk    x5, #0xBABE, lsl #32
    movk    x5, #0xCAFE, lsl #48
    str     x5, [x23, #0]
    str     x5, [x23, #0x1FF8]
    ldr     x4, [x23, #0x1FF8]
    cmp     x4, x5
    b.eq    13f
    add     x19, x19, #1
13:

    // 7a) mmap with zero length (0) -> -22 (-EINVAL)
    mov     x8, #222                // SYS_MMAP
    mov     x0, #0
    mov     x1, #0
    mov     x2, #0x3
    mov     x3, #0x22
    mov     x4, #-1
    mov     x5, #0
    svc     #0
    cmn     x0, #22
    b.eq    14f
    add     x19, x19, #1
14:

    // 7b) mmap with unaligned length (1234) -> rounds up to 1 page, then munmap(addr, 1234) -> 0
    mov     x8, #222                // SYS_MMAP
    mov     x0, #0
    mov     x1, #1234
    mov     x2, #0x3
    mov     x3, #0x22
    mov     x4, #-1
    mov     x5, #0
    svc     #0
    tbnz    x0, #63, 141f
    mov     x8, #215                // SYS_MUNMAP
    mov     x1, #1234
    svc     #0
    cbz     x0, 142f
141:
    add     x19, x19, #1
142:

    // 8) mmap without MAP_ANONYMOUS (flags = MAP_PRIVATE = 0x2) -> -22 (-EINVAL)
    mov     x8, #222                // SYS_MMAP
    mov     x0, #0
    mov     x1, #0x1000
    mov     x2, #0x3
    mov     x3, #0x2
    mov     x4, #-1
    mov     x5, #0
    svc     #0
    cmn     x0, #22
    b.eq    15f
    add     x19, x19, #1
15:

    // 9) munmap with unaligned address -> -22 (-EINVAL)
    mov     x8, #215                // SYS_MUNMAP
    add     x0, x23, #16
    mov     x1, #0x1000
    svc     #0
    cmn     x0, #22
    b.eq    16f
    add     x19, x19, #1
16:

    // 10) munmap valid mapped region -> 0
    mov     x8, #215                // SYS_MUNMAP
    mov     x0, x23
    mov     x1, #0x2000
    svc     #0
    cbz     x0, 17f
    add     x19, x19, #1
17:

    // Exit with failure count
    mov     x8, #93                 // SYS_EXIT
    mov     x0, x19
    svc     #0
el0_user_mm_suite_end:

// ==========================================================================
// EL0 Process Lifecycle Verification Suite (SYS_GETPID, SYS_EXIT, SYS_EXIT_GROUP)
// Entry: x0 = expected_pid, x1 = use_exit_group (0 = SYS_EXIT, 1 = SYS_EXIT_GROUP)
// ==========================================================================
.global el0_proc_lifecycle_suite_start
.global el0_proc_lifecycle_suite_end
el0_proc_lifecycle_suite_start:
    mov     x19, x0                 // x19 = expected_pid
    mov     x20, x1                 // x20 = exit syscall selector

    // 1) First SYS_GETPID (#172) call -> must be non-zero and match expected_pid
    mov     x8, #172                // SYS_GETPID
    svc     #0
    cbz     x0, .Lproc_fail_1
    cmp     x0, x19
    b.ne    .Lproc_fail_2

    // 2) Second SYS_GETPID (#172) call -> must remain consistent
    mov     x8, #172                // SYS_GETPID
    svc     #0
    cmp     x0, x19
    b.ne    .Lproc_fail_3

    // 3) Exit with status 42 (with upper 32 bits set to verify int32_t narrowing)
    movz    x0, #42
    movk    x0, #0xBEEF, lsl #32
    movk    x0, #0xDEAD, lsl #48
    cbnz    x20, .Lproc_exit_group

    mov     x8, #93                 // SYS_EXIT
    svc     #0

.Lproc_exit_group:
    mov     x8, #94                 // SYS_EXIT_GROUP
    svc     #0

.Lproc_fail_1:
    mov     x8, #93
    mov     x0, #1
    svc     #0

.Lproc_fail_2:
    mov     x8, #93
    mov     x0, #2
    svc     #0

.Lproc_fail_3:
    mov     x8, #93
    mov     x0, #3
    svc     #0
el0_proc_lifecycle_suite_end:

// ==========================================================================
// EL0 Fork (SYS_CLONE) + Execve (SYS_EXECVE) + Wait4 (SYS_WAIT4) Suite
// Entry: x0 = pointer to HAL::Test::ForkExecSuiteArgs in user memory
//   [x0, #0]  = exec_path_vaddr ("/bin/hello")
//   [x0, #8]  = bad_path_vaddr  ("/nonexistent")
//   [x0, #16] = argv_vaddr
//   [x0, #24] = envp_vaddr
//   [x0, #32] = wstatus_vaddr
//   [x0, #40] = canary_vaddr
// ==========================================================================
.global el0_fork_exec_suite_start
.global el0_fork_exec_suite_end
el0_fork_exec_suite_start:
    mov     x20, x0                 // x20 = ForkExecSuiteArgs*
    mov     x19, #0                 // x19 = failure count

    // 1) wait4(-1, wstatus, 0, NULL) with no children -> -10 (-ECHILD)
    mov     x8, #260                // SYS_WAIT4
    mov     x0, #-1
    ldr     x1, [x20, #32]
    mov     x2, #0
    mov     x3, #0
    svc     #0
    cmn     x0, #10
    b.eq    1f
    add     x19, x19, #1
1:
    // Set canary value in parent memory and a sentinel in callee-saved x21
    ldr     x4, [x20, #40]          // canary_vaddr
    movz    x5, #0x7788
    movk    x5, #0x5566, lsl #16
    movk    x5, #0x3344, lsl #32
    movk    x5, #0x1122, lsl #48
    str     x5, [x4]

    movz    x21, #0x5678
    movk    x21, #0x1234, lsl #16
    movk    x21, #0xBABE, lsl #32
    movk    x21, #0xCAFE, lsl #48

    // 2) clone(SIGCHLD=17, stack=0, NULL, 0, NULL)
    mov     x8, #220                // SYS_CLONE
    mov     x0, #17                 // SIGCHLD
    mov     x1, #0                  // inherit sp_el0
    mov     x2, #0
    mov     x3, #0
    mov     x4, #0
    svc     #0

    cmp     x0, #0
    b.lt    .Lfork_fail
    cbz     x0, .Lfork_child

    // --- Parent branch (x0 == child_pid) ---
    mov     x22, x0                 // x22 = child_pid

    // 3) wait4(-1, wstatus_vaddr, 0, NULL) -> must return child_pid and wstatus == (77 << 8)
    mov     x8, #260                // SYS_WAIT4
    mov     x0, #-1
    ldr     x1, [x20, #32]
    mov     x2, #0
    mov     x3, #0
    svc     #0
    cmp     x0, x22
    b.eq    2f
    add     x19, x19, #1
2:
    ldr     x1, [x20, #32]
    ldr     w4, [x1]
    mov     w5, #(77 << 8)
    cmp     w4, w5
    b.eq    3f
    add     x19, x19, #1
3:
    // 4) Verify parent canary was not modified by child's write (address space isolation)
    ldr     x4, [x20, #40]
    ldr     x6, [x4]
    movz    x5, #0x7788
    movk    x5, #0x5566, lsl #16
    movk    x5, #0x3344, lsl #32
    movk    x5, #0x1122, lsl #48
    cmp     x6, x5
    b.eq    4f
    add     x19, x19, #1
4:
    // 5) Subsequent wait4(-1, ...) must return -10 (-ECHILD)
    mov     x8, #260                // SYS_WAIT4
    mov     x0, #-1
    ldr     x1, [x20, #32]
    mov     x2, #0
    mov     x3, #0
    svc     #0
    cmn     x0, #10
    b.eq    5f
    add     x19, x19, #1
5:
    mov     x8, #93                 // SYS_EXIT
    mov     x0, x19
    svc     #0

.Lfork_fail:
    mov     x8, #93                 // SYS_EXIT
    mov     x0, #99
    svc     #0

    // --- Child branch (x0 == 0) ---
.Lfork_child:
    // Verify callee-saved x21 survived clone intact
    movz    x5, #0x5678
    movk    x5, #0x1234, lsl #16
    movk    x5, #0xBABE, lsl #32
    movk    x5, #0xCAFE, lsl #48
    cmp     x21, x5
    b.ne    .Lchild_fail

    // Verify cloned canary matches parent's value, then overwrite in child's isolated page
    ldr     x4, [x20, #40]
    ldr     x6, [x4]
    movz    x5, #0x7788
    movk    x5, #0x5566, lsl #16
    movk    x5, #0x3344, lsl #32
    movk    x5, #0x1122, lsl #48
    cmp     x6, x5
    b.ne    .Lchild_fail

    movz    x7, #0xDEAD
    movk    x7, #0xDEAD, lsl #16
    movk    x7, #0xDEAD, lsl #32
    movk    x7, #0xDEAD, lsl #48
    str     x7, [x4]

    // Failed execve("/nonexistent", argv, envp) -> must return -2 (-ENOENT) and preserve memory
    mov     x8, #221                // SYS_EXECVE
    ldr     x0, [x20, #8]           // bad_path_vaddr
    ldr     x1, [x20, #16]          // argv_vaddr
    ldr     x2, [x20, #24]          // envp_vaddr
    svc     #0
    cmn     x0, #2
    b.ne    .Lchild_fail

    // Verify child's address space is still intact after failed execve
    ldr     x4, [x20, #40]
    ldr     x6, [x4]
    cmp     x6, x7
    b.ne    .Lchild_fail

    // Valid execve("/bin/hello", argv, envp) -> replaces image and exits with status 77
    mov     x8, #221                // SYS_EXECVE
    ldr     x0, [x20, #0]           // exec_path_vaddr
    ldr     x1, [x20, #16]          // argv_vaddr
    ldr     x2, [x20, #24]          // envp_vaddr
    svc     #0

.Lchild_fail:
    mov     x8, #93                 // SYS_EXIT
    mov     x0, #88
    svc     #0
el0_fork_exec_suite_end:

// ==========================================================================
// EL0 Preemptive Timeslice & WaitQueue Verification Suite
// Entry: x0 = pointer to HAL::Test::SchedSuiteArgs in user memory
//   [x0, #0] = worker_a_pid (written by parent)
//   [x0, #4] = worker_b_pid (written by parent)
// ==========================================================================
.global el0_sched_suite_start
.global el0_sched_suite_end
el0_sched_suite_start:
    mov     x20, x0                 // x20 = SchedSuiteArgs*
    mov     x19, #0                 // x19 = failure count

    // Fork Worker A
    mov     x8, #220                // SYS_CLONE
    mov     x0, #17                 // SIGCHLD
    mov     x1, #0
    mov     x2, #0
    mov     x3, #0
    mov     x4, #0
    svc     #0
    cmp     x0, #0
    b.lt    .Lsched_fail
    cbz     x0, .Lworker_loop
    mov     x21, x0                 // x21 = pid_a

    // Fork Worker B
    mov     x8, #220                // SYS_CLONE
    mov     x0, #17                 // SIGCHLD
    mov     x1, #0
    mov     x2, #0
    mov     x3, #0
    mov     x4, #0
    svc     #0
    cmp     x0, #0
    b.lt    .Lsched_fail
    cbz     x0, .Lworker_loop
    mov     x22, x0                 // x22 = pid_b

    // Record child PIDs in parent's args page for kernel tick verification
    str     w21, [x20, #0]
    str     w22, [x20, #4]

    // Block on WaitQueue via SYS_WAIT4 until both CPU-bound workers complete
    mov     x8, #260                // SYS_WAIT4
    mov     x0, x21
    mov     x1, #0
    mov     x2, #0
    mov     x3, #0
    svc     #0
    cmp     x0, x21
    b.eq    1f
    add     x19, x19, #1
1:
    mov     x8, #260                // SYS_WAIT4
    mov     x0, x22
    mov     x1, #0
    mov     x2, #0
    mov     x3, #0
    svc     #0
    cmp     x0, x22
    b.eq    2f
    add     x19, x19, #1
2:
    mov     x8, #93                 // SYS_EXIT
    mov     x0, x19
    svc     #0

.Lworker_loop:
    // Pure CPU-bound loop (~25M iterations, spanning multiple 50ms timer timeslices)
    movz    x4, #0x0180, lsl #16
3:
    subs    x4, x4, #1
    b.ne    3b
    mov     x8, #93                 // SYS_EXIT
    mov     x0, #0
    svc     #0

.Lsched_fail:
    mov     x8, #93                 // SYS_EXIT
    mov     x0, #99
    svc     #0
el0_sched_suite_end:

// ==========================================================================
// EL0 Copy-on-Write (CoW) Isolation Verification Suite
// Entry: x0 = global_var_vaddr (pointer to uint64_t in writable user page)
//   - Parent writes 0x1111 to global variable, calls SYS_CLONE (#220)
//   - Child reads variable (asserts 0x1111), writes 0x2222, exits
//   - Parent calls SYS_WAIT4 (#260) and asserts variable is still 0x1111
// Exits via SYS_EXIT (#93) with failure count in x0 (0 == all passed)
// ==========================================================================
.global el0_cow_isolation_suite_start
.global el0_cow_isolation_suite_end
el0_cow_isolation_suite_start:
    mov     x20, x0                 // x20 = global_var_vaddr
    mov     x19, #0                 // x19 = failure accumulator

    // 1) Parent writes 0x1111 to shared global variable
    mov     x4, #0x1111
    str     x4, [x20]

    // 2) Parent calls SYS_CLONE (#220) with SIGCHLD (17), inheriting user stack
    mov     x8, #220                // SYS_CLONE
    mov     x0, #17                 // SIGCHLD
    mov     x1, #0                  // child_stack = 0 (inherit sp_el0 via CoW)
    mov     x2, #0                  // parent_tid = NULL
    mov     x3, #0                  // tls = 0
    mov     x4, #0                  // child_tid = NULL
    svc     #0

    cmp     x0, #0
    b.lt    .Lcow_clone_fail
    cbz     x0, .Lcow_child

    // --- Parent branch (x0 == child_pid) ---
    mov     x21, x0                 // x21 = child_pid

    // 3) Parent calls SYS_WAIT4 (#260) and waits for child exit
    sub     sp, sp, #16
    mov     x8, #260                // SYS_WAIT4
    mov     x0, x21                 // target_pid = child_pid
    mov     x1, sp                  // user_wstatus
    mov     x2, #0                  // options = 0
    mov     x3, #0                  // user_rusage = NULL
    svc     #0
    cmp     x0, x21
    b.eq    1f
    add     x19, x19, #1
1:
    ldr     w4, [sp]
    add     sp, sp, #16
    cbz     w4, 2f                  // child exited with status 0 -> wstatus == 0
    add     x19, x19, #1
2:
    // 4) Parent reads global variable after child dies: MUST still be 0x1111
    ldr     x4, [x20]
    mov     x5, #0x1111
    cmp     x4, x5
    b.eq    3f
    add     x19, x19, #1
3:
    mov     x8, #93                 // SYS_EXIT
    mov     x0, x19
    svc     #0

.Lcow_clone_fail:
    mov     x8, #93                 // SYS_EXIT
    mov     x0, #99
    svc     #0

    // --- Child branch (x0 == 0) ---
.Lcow_child:
    // Child reads global variable and asserts it is 0x1111
    ldr     x4, [x20]
    mov     x5, #0x1111
    cmp     x4, x5
    b.ne    .Lcow_child_fail

    // Child writes 0x2222 (triggers CoW write fault & private frame copy)
    mov     x6, #0x2222
    str     x6, [x20]

    // Verify child's private copy reads back 0x2222
    ldr     x4, [x20]
    cmp     x4, x6
    b.ne    .Lcow_child_fail

    mov     x8, #93                 // SYS_EXIT
    mov     x0, #0
    svc     #0

.Lcow_child_fail:
    mov     x8, #93                 // SYS_EXIT
    mov     x0, #1
    svc     #0
el0_cow_isolation_suite_end:

// ==========================================================================
// EL0 Demand-Zero 1 GiB Capacity Verification Suite
// Entry: x0 = unused
//   - Calls SYS_MMAP (#222) for 1 GiB (0x40000000 bytes, exceeding 256 MiB RAM)
//   - Asserts valid pointer returned (!= -ENOMEM)
//   - Touches strictly 3 pages (first, middle, last), writes 0xBEEF, reads back
// Exits via SYS_EXIT (#93) with failure count in x0 (0 == all passed)
// ==========================================================================
.global el0_demand_paging_suite_start
.global el0_demand_paging_suite_end
el0_demand_paging_suite_start:
    mov     x19, #0                 // x19 = failure accumulator

    // 1) SYS_MMAP (#222) for 1 GiB (0x40000000 bytes)
    mov     x8, #222                // SYS_MMAP
    mov     x0, #0                  // addr = NULL
    movz    x1, #0x4000, lsl #16    // length = 1 GiB (0x40000000)
    mov     x2, #0x3                // PROT_READ | PROT_WRITE
    mov     x3, #0x22               // MAP_PRIVATE | MAP_ANONYMOUS
    mov     x4, #-1                 // fd = -1
    mov     x5, #0                  // offset = 0
    svc     #0

    // Assert SYS_MMAP did not return -ENOMEM (-12) and returned a valid page-aligned pointer
    cmn     x0, #12
    b.eq    .Ldp_mmap_fail
    cmp     x0, #0
    b.le    .Ldp_mmap_fail
    tst     x0, #0xFFF
    b.ne    .Ldp_mmap_fail

    mov     x20, x0                 // x20 = first page vaddr (offset 0)

    // Compute middle page vaddr (offset 512 MiB = 0x20000000)
    movz    x4, #0x2000, lsl #16
    add     x21, x20, x4            // x21 = middle page vaddr

    // Compute last page vaddr (offset 1 GiB - 4096 = 0x3FFFF000)
    movz    x4, #0x4000, lsl #16
    sub     x4, x4, #0x1000
    add     x22, x20, x4            // x22 = last page vaddr

    // 2) Touch first page: verify zero-initialized, then write 0xBEEF
    ldr     x4, [x20]
    cbz     x4, 1f
    add     x19, x19, #1
1:
    mov     x5, #0xBEEF
    str     x5, [x20]

    // 3) Touch middle page: verify zero-initialized, then write 0xBEEF
    ldr     x4, [x21]
    cbz     x4, 2f
    add     x19, x19, #1
2:
    str     x5, [x21]

    // 4) Touch last page: verify zero-initialized, then write 0xBEEF
    ldr     x4, [x22]
    cbz     x4, 3f
    add     x19, x19, #1
3:
    str     x5, [x22]

    // 5) Read back all three pages and verify 0xBEEF persists
    ldr     x4, [x20]
    cmp     x4, x5
    b.eq    4f
    add     x19, x19, #1
4:
    ldr     x4, [x21]
    cmp     x4, x5
    b.eq    5f
    add     x19, x19, #1
5:
    ldr     x4, [x22]
    cmp     x4, x5
    b.eq    6f
    add     x19, x19, #1
6:
    // 6) Unmap the 1 GiB allocation via SYS_MUNMAP (#215)
    mov     x8, #215                // SYS_MUNMAP
    mov     x0, x20
    movz    x1, #0x4000, lsl #16    // length = 1 GiB (0x40000000)
    svc     #0
    cbz     x0, 7f
    add     x19, x19, #1
7:
    mov     x8, #93                 // SYS_EXIT
    mov     x0, x19
    svc     #0

.Ldp_mmap_fail:
    mov     x8, #93                 // SYS_EXIT
    mov     x0, #99
    svc     #0
el0_demand_paging_suite_end:

// ==========================================================================
// EL0 UXN fault test: branch directly to user stack (Execute-Never)
// ==========================================================================
.global el0_uxn_branch_to_stack_start
.global el0_uxn_branch_to_stack_end
el0_uxn_branch_to_stack_start:
    mov     x0, sp
    br      x0
el0_uxn_branch_to_stack_end:
