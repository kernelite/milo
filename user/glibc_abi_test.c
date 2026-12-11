// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <termios.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

/* Compile-time Linux AArch64 ABI parity assertions against kernel::UAPI assumptions */
_Static_assert(sizeof(struct stat) == 128, "aarch64 struct stat size");
_Static_assert(offsetof(struct stat, st_size) == 48, "aarch64 struct stat st_size offset");
_Static_assert(offsetof(struct stat, st_blksize) == 56, "aarch64 struct stat st_blksize offset");
_Static_assert(offsetof(struct stat, st_blocks) == 64, "aarch64 struct stat st_blocks offset");
_Static_assert(sizeof(struct statfs) == 120, "aarch64 struct statfs size");
_Static_assert(sizeof(struct epoll_event) == 16, "aarch64 struct epoll_event size");
_Static_assert(offsetof(struct epoll_event, data) == 8, "aarch64 epoll_event data offset");
_Static_assert(sizeof(stack_t) == 24, "aarch64 stack_t size");
_Static_assert(sizeof(siginfo_t) == 128, "aarch64 siginfo_t size");
_Static_assert(offsetof(ucontext_t, uc_stack) == 16, "aarch64 ucontext_t uc_stack offset");
_Static_assert(offsetof(ucontext_t, uc_sigmask) == 40, "aarch64 ucontext_t uc_sigmask offset");
_Static_assert(offsetof(ucontext_t, uc_mcontext) == 176, "aarch64 ucontext_t uc_mcontext offset");
_Static_assert(O_DIRECTORY == 0x4000, "aarch64 O_DIRECTORY");
_Static_assert(O_CLOEXEC == 0x80000, "aarch64 O_CLOEXEC");
_Static_assert(O_NONBLOCK == 0x800, "aarch64 O_NONBLOCK");
_Static_assert(TCGETS == 0x5401, "TCGETS ioctl");
_Static_assert(TIOCGPGRP == 0x540F, "TIOCGPGRP ioctl");
_Static_assert(TIOCGWINSZ == 0x5413, "TIOCGWINSZ ioctl");
_Static_assert(FIONREAD == 0x541B, "FIONREAD ioctl");
_Static_assert(EAGAIN == 11 && EINTR == 4 && ENOTTY == 25 && ENOSYS == 38 && EAFNOSUPPORT == 97,
               "Linux AArch64 errno constants");

static __thread uint64_t g_tls_counter = 0xAA000000ULL;
static int g_ctor_ran = 0;

__attribute__((constructor)) static void on_init_array(void) {
    g_ctor_ran = 1;
}

static uint64_t read_tpidr_el0(void) {
    uint64_t val = 0;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(val));
    return val;
}

struct tls_arg {
    int id;
    uint64_t main_tpidr;
    int ok;
};

static void* tls_worker(void* p) {
    struct tls_arg* a = (struct tls_arg*)p;
    const uint64_t tp1 = read_tpidr_el0();
    g_tls_counter += (uint64_t)(a->id + 1);
    for (int i = 0; i < 4; ++i) {
        sched_yield();
        struct timespec ts = {0, 1000000L};
        nanosleep(&ts, NULL);
    }
    const uint64_t tp2 = read_tpidr_el0();
    a->ok = (tp1 != 0 && tp1 == tp2 && tp1 != a->main_tpidr &&
             g_tls_counter == 0xAA000000ULL + (uint64_t)(a->id + 1));
    pthread_exit((void*)(uintptr_t)a->ok);
}

static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static pthread_barrier_t g_barrier;
static int g_shared_sum = 0;
static int g_go = 0;

static void* sync_worker(void* p) {
    const int loops = (int)(uintptr_t)p;
    pthread_mutex_lock(&g_mtx);
    while (!g_go) {
        pthread_cond_wait(&g_cond, &g_mtx);
    }
    pthread_mutex_unlock(&g_mtx);

    for (int i = 0; i < loops; ++i) {
        pthread_mutex_lock(&g_mtx);
        g_shared_sum += 1;
        pthread_mutex_unlock(&g_mtx);
    }
    pthread_barrier_wait(&g_barrier);
    return NULL;
}

struct robust_ctx {
    pthread_mutex_t mtx;
    int waiter_started;
    int die_now;
    int waiter_saw_eownerdead;
};

static void* robust_owner_dies(void* p) {
    struct robust_ctx* rc = (struct robust_ctx*)p;
    void* head = NULL;
    size_t len = 0;
    if (syscall(SYS_get_robust_list, 0, &head, &len) != 0 || head == NULL || len != 24) {
        printf("FAIL: get_robust_list inside thread head=%p len=%zu errno=%d\n", head, len, errno);
        return (void*)1;
    }
    if (pthread_mutex_lock(&rc->mtx) != 0) {
        return (void*)2;
    }
    while (!__atomic_load_n(&rc->die_now, __ATOMIC_ACQUIRE)) {
        struct timespec ts = {0, 1000000L};
        nanosleep(&ts, NULL);
    }
    /* Exit while holding robust mutex so kernel cleanup_robust_list sets FUTEX_OWNER_DIED and wakes
     * waiter */
    pthread_exit(NULL);
}

static void* robust_contended_waiter(void* p) {
    struct robust_ctx* rc = (struct robust_ctx*)p;
    __atomic_store_n(&rc->waiter_started, 1, __ATOMIC_RELEASE);
    const int lock_rc = pthread_mutex_lock(&rc->mtx);
    if (lock_rc != EOWNERDEAD) {
        printf("FAIL: waiter expected EOWNERDEAD (%d) got %d\n", EOWNERDEAD, lock_rc);
        return (void*)1;
    }
    if (pthread_mutex_consistent(&rc->mtx) != 0 || pthread_mutex_unlock(&rc->mtx) != 0) {
        printf("FAIL: waiter pthread_mutex_consistent/unlock failed\n");
        return (void*)2;
    }
    rc->waiter_saw_eownerdead = 1;
    return NULL;
}

static pthread_key_t g_key;
static int g_dtor_calls = 0;

static void key_dtor(void* v) {
    (void)v;
    __atomic_fetch_add(&g_dtor_calls, 1, __ATOMIC_SEQ_CST);
}

static void* key_worker(void* p) {
    (void)p;
    pthread_setspecific(g_key, (void*)0x1234);
    return pthread_getspecific(g_key);
}

static volatile sig_atomic_t g_sig_ran = 0;
static volatile int g_sig_ok = 0;
static volatile int g_dbg_code = 0;
static volatile int g_dbg_val = 0;
static volatile int g_dbg_cur_flags = 0;
static volatile int g_dbg_uc_flags = 0;
static volatile int g_dbg_had_usr2 = 0;
static uint8_t g_alt_stack[16384] __attribute__((aligned(16)));

static void sigusr1_sa_handler(int sig, siginfo_t* info, void* uctx) {
    const ucontext_t* uc = (const ucontext_t*)uctx;
    stack_t cur_ss;
    memset(&cur_ss, 0, sizeof(cur_ss));
    const int ss_rc = sigaltstack(NULL, &cur_ss);

    /* Clobber caller-saved & callee-saved NEON vectors inside handler */
    __asm__ volatile("movi v16.16b, #0x5a\n\t"
                     "movi v17.16b, #0x3c\n\t"
                     :
                     :
                     : "v16", "v17");

    sigset_t expected_usr2;
    sigemptyset(&expected_usr2);
    sigaddset(&expected_usr2, SIGUSR2);
    const int had_usr2_in_uc = uc && sigismember(&uc->uc_sigmask, SIGUSR2) == 1;

    g_dbg_code = info ? info->si_code : -999;
    g_dbg_val = info ? info->si_value.sival_int : 0;
    g_dbg_cur_flags = cur_ss.ss_flags;
    g_dbg_uc_flags = uc ? uc->uc_stack.ss_flags : -999;
    g_dbg_had_usr2 = had_usr2_in_uc;

    g_sig_ok = (sig == SIGUSR1) && info != NULL && (info->si_signo == SIGUSR1) &&
               (info->si_code == SI_QUEUE) && (info->si_value.sival_int == 0x13572468) &&
               (ss_rc == 0) && ((cur_ss.ss_flags & SS_ONSTACK) != 0) && uc != NULL &&
               (uc->uc_stack.ss_sp == g_alt_stack) &&
               (uc->uc_stack.ss_size == sizeof(g_alt_stack)) && (uc->uc_stack.ss_flags == 0) &&
               had_usr2_in_uc;
    g_sig_ran = 1;
}

__attribute__((noinline)) static int fire_tkill_and_check_simd(int tid) {
    uint64_t out_q16[2] = {0, 0};
    uint64_t out_q17[2] = {0, 0};
    const uint64_t in_q16[2] = {0x1122334455667788ULL, 0x99AABBCCDDEEFF00ULL};
    const uint64_t in_q17[2] = {0xCAFEBABEDEADBEEFULL, 0x0123456789ABCDEFULL};

    register long x0 __asm__("x0") = tid;
    register long x1 __asm__("x1") = SIGUSR1;
    register long x8 __asm__("x8") = SYS_tkill;
    __asm__ volatile("ldr q16, [%3]\n\t"
                     "ldr q17, [%4]\n\t"
                     "svc #0\n\t"
                     "str q16, [%5]\n\t"
                     "str q17, [%6]\n\t"
                     : "+r"(x0)
                     : "r"(x1), "r"(x8), "r"(in_q16), "r"(in_q17), "r"(out_q16), "r"(out_q17)
                     : "memory", "cc", "q16", "q17");
    if (x0 != 0) {
        return 0;
    }
    return out_q16[0] == in_q16[0] && out_q16[1] == in_q16[1] && out_q17[0] == in_q17[0] &&
           out_q17[1] == in_q17[1];
}

int main(void) {
    if (!g_ctor_ran) {
        printf("FAIL: .init_array constructor did not run\n");
        return 1;
    }
    if (getauxval(AT_PAGESZ) != 4096UL || getauxval(AT_BASE) == 0UL || getauxval(AT_PHDR) == 0UL ||
        getauxval(AT_ENTRY) == 0UL) {
        printf("FAIL: unexpected ELF auxv values\n");
        return 1;
    }
    const uint64_t main_tp = read_tpidr_el0();
    if (main_tp == 0) {
        printf("FAIL: main TPIDR_EL0 is 0\n");
        return 1;
    }
    printf("PASS: ld-linux startup & auxv (AT_BASE=0x%lx TPIDR_EL0=0x%lx)\n",
           (unsigned long)getauxval(AT_BASE), (unsigned long)main_tp);

    /* 1. Multi-thread TPIDR_EL0 TLS + CLONE_THREAD + CLONE_SETTLS + pthread_exit (libgcc_s.so.1) */
    enum { N_TLS = 6 };
    pthread_t th[N_TLS];
    struct tls_arg args[N_TLS];
    for (int i = 0; i < N_TLS; ++i) {
        args[i] = (struct tls_arg){.id = i, .main_tpidr = main_tp, .ok = 0};
        if (pthread_create(&th[i], NULL, tls_worker, &args[i]) != 0) {
            printf("FAIL: pthread_create tls %d errno=%d\n", i, errno);
            return 1;
        }
    }
    for (int i = 0; i < N_TLS; ++i) {
        void* ret = NULL;
        pthread_join(th[i], &ret);
        if (!args[i].ok || ret != (void*)1) {
            printf("FAIL: TLS check failed thread=%d ok=%d\n", i, args[i].ok);
            return 1;
        }
    }
    if (g_tls_counter != 0xAA000000ULL || read_tpidr_el0() != main_tp) {
        printf("FAIL: main TLS corrupted\n");
        return 1;
    }
    printf("PASS: TLS (TPIDR_EL0) & CLONE_THREAD/CLONE_SETTLS (%d threads)\n", N_TLS);

    /* 2. Futex contention, condvar broadcast (FUTEX_CMP_REQUEUE), and barrier */
    pthread_barrier_init(&g_barrier, NULL, 4);
    for (int i = 0; i < 4; ++i) {
        if (pthread_create(&th[i], NULL, sync_worker, (void*)500) != 0) {
            printf("FAIL: pthread_create sync %d\n", i);
            return 1;
        }
    }
    struct timespec short_sleep = {0, 10000000L};
    nanosleep(&short_sleep, NULL);
    pthread_mutex_lock(&g_mtx);
    g_go = 1;
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_mtx);
    for (int i = 0; i < 4; ++i) {
        pthread_join(th[i], NULL);
    }
    pthread_barrier_destroy(&g_barrier);
    if (g_shared_sum != 2000) {
        printf("FAIL: mutex sum=%d expected 2000\n", g_shared_sum);
        return 1;
    }
    printf("PASS: futex mutex, condvar broadcast & barrier (sum=%d)\n", g_shared_sum);

    /* 3. FUTEX_WAIT_BITSET timedwait timeout */
    pthread_mutex_lock(&g_mtx);
    struct timespec abs_to;
    clock_gettime(CLOCK_REALTIME, &abs_to);
    abs_to.tv_nsec += 20000000L;
    if (abs_to.tv_nsec >= 1000000000L) {
        abs_to.tv_sec += 1;
        abs_to.tv_nsec -= 1000000000L;
    }
    int tw_rc = 0;
    for (;;) {
        tw_rc = pthread_cond_timedwait(&g_cond, &g_mtx, &abs_to);
        if (tw_rc == ETIMEDOUT) {
            break;
        }
    }
    pthread_mutex_unlock(&g_mtx);
    if (tw_rc != ETIMEDOUT) {
        printf("FAIL: pthread_cond_timedwait rc=%d\n", tw_rc);
        return 1;
    }
    printf("PASS: futex FUTEX_WAIT_BITSET timedwait ETIMEDOUT\n");

    /* 4. Robust mutex death with contended waiter -> EOWNERDEAD recovery */
    struct robust_ctx rctx;
    memset(&rctx, 0, sizeof(rctx));
    pthread_mutexattr_t mattr;
    pthread_mutexattr_init(&mattr);
    pthread_mutexattr_setrobust(&mattr, PTHREAD_MUTEX_ROBUST);
    pthread_mutex_init(&rctx.mtx, &mattr);
    pthread_mutexattr_destroy(&mattr);

    pthread_t owner_th;
    pthread_t waiter_th;
    if (pthread_create(&owner_th, NULL, robust_owner_dies, &rctx) != 0) {
        printf("FAIL: pthread_create robust owner\n");
        return 1;
    }
    struct timespec wait_owner = {0, 10000000L};
    nanosleep(&wait_owner, NULL);
    if (pthread_create(&waiter_th, NULL, robust_contended_waiter, &rctx) != 0) {
        printf("FAIL: pthread_create robust waiter\n");
        return 1;
    }
    while (!__atomic_load_n(&rctx.waiter_started, __ATOMIC_ACQUIRE)) {
        sched_yield();
    }
    nanosleep(&wait_owner, NULL);
    __atomic_store_n(&rctx.die_now, 1, __ATOMIC_RELEASE);

    pthread_join(owner_th, NULL);
    pthread_join(waiter_th, NULL);
    if (!rctx.waiter_saw_eownerdead) {
        printf("FAIL: contended waiter did not recover EOWNERDEAD\n");
        return 1;
    }
    printf("PASS: set_robust_list/get_robust_list & contended EOWNERDEAD recovery\n");

    /* 5. Sequential pthread waves exceeding initial rlimit_nproc baseline (reaping check) */
    pthread_key_create(&g_key, key_dtor);
    enum { N_WAVES = 300 };
    for (int i = 0; i < N_WAVES; ++i) {
        pthread_t wth;
        if (pthread_create(&wth, NULL, key_worker, NULL) != 0) {
            printf("FAIL: wave pthread_create failed at i=%d errno=%d\n", i, errno);
            return 1;
        }
        void* val = NULL;
        pthread_join(wth, &val);
        if (val != (void*)0x1234) {
            printf("FAIL: pthread_getspecific mismatch at i=%d\n", i);
            return 1;
        }
    }
    if (g_dtor_calls != N_WAVES) {
        printf("FAIL: key dtor calls=%d expected %d\n", g_dtor_calls, N_WAVES);
        return 1;
    }
    printf("PASS: %d sequential pthread waves & TLS destructors (reaped cleanly)\n", N_WAVES);

    /* 6. dlopen/dlsym runtime relocation */
    void* handle = dlopen("libc.so.6", RTLD_LAZY);
    if (!handle || !dlsym(handle, "printf")) {
        printf("FAIL: dlopen/dlsym libc.so.6\n");
        return 1;
    }
    dlclose(handle);
    printf("PASS: ld-linux dlopen/dlsym\n");

    /* 7. Signals: SA_SIGINFO | SA_ONSTACK, sigaltstack, sigqueue, ucontext & NEON rt_sigreturn */
    stack_t alt_ss = {.ss_sp = g_alt_stack, .ss_flags = 0, .ss_size = sizeof(g_alt_stack)};
    if (sigaltstack(&alt_ss, NULL) != 0) {
        printf("FAIL: sigaltstack setup errno=%d\n", errno);
        return 1;
    }
    sigset_t blk_set;
    sigset_t old_blk;
    sigemptyset(&blk_set);
    sigaddset(&blk_set, SIGUSR2);
    if (sigprocmask(SIG_SETMASK, &blk_set, &old_blk) != 0) {
        printf("FAIL: sigprocmask setup errno=%d\n", errno);
        return 1;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = sigusr1_sa_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR1, &sa, NULL) != 0) {
        printf("FAIL: sigaction SIGUSR1 errno=%d\n", errno);
        return 1;
    }
    union sigval sv;
    sv.sival_int = 0x13572468;
    if (sigqueue(getpid(), SIGUSR1, sv) != 0 || !g_sig_ran || !g_sig_ok) {
        printf("FAIL: sigqueue ran=%d ok=%d code=%d val=0x%x cur_f=%d uc_f=%d usr2=%d errno=%d\n",
               (int)g_sig_ran, g_sig_ok, g_dbg_code, (unsigned)g_dbg_val, g_dbg_cur_flags,
               g_dbg_uc_flags, g_dbg_had_usr2, errno);
        return 1;
    }
    g_sig_ran = 0;
    if (!fire_tkill_and_check_simd((int)syscall(SYS_gettid))) {
        printf("FAIL: NEON q16/q17 not preserved across signal rt_sigreturn\n");
        return 1;
    }
    sigset_t after_blk;
    sigemptyset(&after_blk);
    if (sigprocmask(SIG_SETMASK, NULL, &after_blk) != 0 || sigismember(&after_blk, SIGUSR2) != 1 ||
        sigismember(&after_blk, SIGUSR1) != 0) {
        printf("FAIL: signal mask corrupted across rt_sigreturn\n");
        return 1;
    }
    sigprocmask(SIG_SETMASK, &old_blk, NULL);
    printf("PASS: SA_SIGINFO, sigaltstack SS_ONSTACK, ucontext & NEON rt_sigreturn\n");

    /* 8. poll / ppoll / epoll / ioctl & errno ABI parity */
    int pfd[2] = {-1, -1};
    if (pipe2(pfd, O_NONBLOCK | O_CLOEXEC) != 0) {
        printf("FAIL: pipe2 errno=%d\n", errno);
        return 1;
    }
    struct termios tio;
    errno = 0;
    if (ioctl(pfd[0], TCGETS, &tio) != -1 || errno != ENOTTY) {
        printf("FAIL: ioctl(pipe, TCGETS) expected ENOTTY got errno=%d\n", errno);
        return 1;
    }
    errno = 0;
    if (ioctl(-1, TCGETS, &tio) != -1 || errno != EBADF) {
        printf("FAIL: ioctl(-1, TCGETS) expected EBADF got errno=%d\n", errno);
        return 1;
    }
    int fionread_avail = -1;
    if (ioctl(STDIN_FILENO, FIONREAD, &fionread_avail) != 0 || fionread_avail < 0) {
        printf("FAIL: ioctl(stdin, FIONREAD) errno=%d avail=%d\n", errno, fionread_avail);
        return 1;
    }

    struct pollfd pfds[3] = {
        {.fd = pfd[0], .events = POLLIN, .revents = 0},
        {.fd = pfd[1], .events = POLLOUT, .revents = 0},
        {.fd = -1, .events = POLLIN, .revents = POLLERR},
    };
    if (poll(pfds, 3, 0) != 1 || (pfds[1].revents & POLLOUT) == 0 || pfds[2].revents != 0) {
        printf("FAIL: poll initial revents\n");
        return 1;
    }
    const char ping[4] = "abi";
    if (write(pfd[1], ping, 4) != 4) {
        printf("FAIL: pipe write errno=%d\n", errno);
        return 1;
    }
    struct timespec zero_ts = {0, 0};
    if (ppoll(pfds, 2, &zero_ts, NULL) != 2 || (pfds[0].revents & POLLIN) == 0) {
        printf("FAIL: ppoll ready revents=%d\n", pfds[0].revents);
        return 1;
    }

    const int epfd = epoll_create1(EPOLL_CLOEXEC);
    if (epfd < 0) {
        printf("FAIL: epoll_create1 errno=%d\n", errno);
        return 1;
    }
    struct epoll_event eev;
    memset(&eev, 0, sizeof(eev));
    eev.events = EPOLLIN;
    eev.data.u64 = 0xABCD1234ULL;
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, pfd[0], &eev) != 0) {
        printf("FAIL: epoll_ctl ADD errno=%d\n", errno);
        return 1;
    }
    errno = 0;
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, pfd[0], &eev) != -1 || errno != EEXIST) {
        printf("FAIL: epoll_ctl dup ADD expected EEXIST got errno=%d\n", errno);
        return 1;
    }
    struct epoll_event out_eev;
    memset(&out_eev, 0, sizeof(out_eev));
    if (epoll_pwait(epfd, &out_eev, 1, 0, NULL) != 1 || out_eev.data.u64 != 0xABCD1234ULL ||
        (out_eev.events & EPOLLIN) == 0) {
        printf("FAIL: epoll_pwait ready check\n");
        return 1;
    }
    /* Reuse closed FD number and verify epoll_ctl ADD evicts stale watch cleanly */
    const int saved_rd_fd = pfd[0];
    close(pfd[0]);
    const int null_fd = open("/dev/null", O_RDONLY);
    if (null_fd == saved_rd_fd) {
        eev.data.u64 = 0x5555ULL;
        if (epoll_ctl(epfd, EPOLL_CTL_ADD, null_fd, &eev) != 0) {
            printf("FAIL: epoll_ctl ADD on reused FD=%d errno=%d\n", null_fd, errno);
            return 1;
        }
    }
    if (null_fd >= 0) {
        close(null_fd);
    }
    close(pfd[1]);
    close(epfd);
    printf("PASS: poll, ppoll, epoll_pwait, ioctl FIONREAD/ENOTTY & errno parity\n");
    return 0;
}
