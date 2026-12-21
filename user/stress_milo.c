// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_passed = 0;
static int g_failed = 0;
static int g_quiet = 0;
static volatile sig_atomic_t g_sigusr1_count = 0;

static void handle_sigusr1(int sig) {
    if (sig == SIGUSR1) {
        ++g_sigusr1_count;
    }
}

static void report_pass(const char* stage, int iters) {
    ++g_passed;
    if (!g_quiet) {
        printf("[STRESS][PASS] stage=%s iters=%d\n", stage, iters);
    }
}

static void report_fail(const char* stage, const char* reason, int err) {
    ++g_failed;
    printf("[STRESS][FAIL] stage=%s reason=%s errno=%d\n", stage, reason, err);
}

static void stress_vm(int iters) {
    const size_t page_sz = 4096U;
    const size_t map_sz = 16U * page_sz;
    for (int i = 0; i < iters; ++i) {
        void* p = mmap(NULL, map_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            report_fail("vm", "mmap failed", errno);
            return;
        }
        volatile uint8_t* bytes = (volatile uint8_t*)p;
        for (size_t off = 0U; off < map_sz; off += page_sz) {
            bytes[off] = (uint8_t)((i + (int)(off / page_sz)) & 0xFF);
        }
        if (mprotect(p, map_sz, PROT_READ) != 0) {
            (void)munmap(p, map_sz);
            report_fail("vm", "mprotect PROT_READ failed", errno);
            return;
        }
        for (size_t off = 0U; off < map_sz; off += page_sz) {
            const uint8_t expected = (uint8_t)((i + (int)(off / page_sz)) & 0xFF);
            if (bytes[off] != expected) {
                (void)munmap(p, map_sz);
                report_fail("vm", "page content mismatch after mprotect", 0);
                return;
            }
        }
        if (madvise(p, map_sz, MADV_DONTNEED) != 0) {
            (void)munmap(p, map_sz);
            report_fail("vm", "madvise MADV_DONTNEED failed", errno);
            return;
        }
        if (munmap(p, map_sz) != 0) {
            report_fail("vm", "munmap failed", errno);
            return;
        }
    }
    report_pass("vm", iters);
}

static void stress_ipc(int iters) {
    for (int i = 0; i < iters; ++i) {
        int pfd[2] = {-1, -1};
        if (pipe2(pfd, O_NONBLOCK | O_CLOEXEC) != 0) {
            report_fail("ipc", "pipe2 failed", errno);
            return;
        }
        const uint32_t msg = (uint32_t)i ^ 0xA5A55A5AU;
        if (write(pfd[1], &msg, sizeof(msg)) != (ssize_t)sizeof(msg)) {
            close(pfd[0]);
            close(pfd[1]);
            report_fail("ipc", "pipe write failed", errno);
            return;
        }
        struct pollfd p;
        p.fd = pfd[0];
        p.events = POLLIN;
        p.revents = 0;
        if (poll(&p, 1, 1000) != 1 || (p.revents & POLLIN) == 0) {
            close(pfd[0]);
            close(pfd[1]);
            report_fail("ipc", "poll POLLIN failed", errno);
            return;
        }
        uint32_t out = 0U;
        if (read(pfd[0], &out, sizeof(out)) != (ssize_t)sizeof(out) || out != msg) {
            close(pfd[0]);
            close(pfd[1]);
            report_fail("ipc", "pipe read mismatch", errno);
            return;
        }
        close(pfd[0]);
        close(pfd[1]);

        int sv[2] = {-1, -1};
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0) {
            const char ping = (char)('A' + (i % 26));
            char pong = '\0';
            const ssize_t nw = write(sv[0], &ping, 1);
            const ssize_t nr = read(sv[1], &pong, 1);
            close(sv[0]);
            close(sv[1]);
            if (nw != 1 || nr != 1 || pong != ping) {
                report_fail("ipc", "AF_UNIX socketpair ping/pong mismatch", errno);
                return;
            }
        }
    }
    report_pass("ipc", iters);
}

static void stress_signal(int iters) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sigusr1;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR1, &sa, NULL) != 0) {
        report_fail("signal", "sigaction failed", errno);
        return;
    }

    g_sigusr1_count = 0;
    const pid_t self = getpid();
    for (int i = 0; i < iters; ++i) {
        const sig_atomic_t before = g_sigusr1_count;
        if (kill(self, SIGUSR1) != 0) {
            report_fail("signal", "kill(self, SIGUSR1) failed", errno);
            return;
        }
        if (g_sigusr1_count != before + 1) {
            report_fail("signal", "signal handler delivery missed", 0);
            return;
        }
    }
    report_pass("signal", iters);
}

static void stress_vfs(int iters) {
    const pid_t pid = getpid();
    char path_a[128];
    char path_b[128];
    snprintf(path_a, sizeof(path_a), "/tmp/stress_vfs_%d_a.tmp", (int)pid);
    snprintf(path_b, sizeof(path_b), "/tmp/stress_vfs_%d_b.tmp", (int)pid);

    for (int i = 0; i < iters; ++i) {
        const int fd = open(path_a, O_CREAT | O_TRUNC | O_RDWR, 0644);
        if (fd < 0) {
            report_fail("vfs", "open O_CREAT failed", errno);
            return;
        }
        char payload[64];
        const int len = snprintf(payload, sizeof(payload), "milo-vfs-stress-%d-%d", (int)pid, i);
        if (write(fd, payload, (size_t)len) != (ssize_t)len) {
            close(fd);
            (void)unlink(path_a);
            report_fail("vfs", "write failed", errno);
            return;
        }
        if (lseek(fd, 0, SEEK_SET) != 0) {
            close(fd);
            (void)unlink(path_a);
            report_fail("vfs", "lseek failed", errno);
            return;
        }
        char verify[64];
        memset(verify, 0, sizeof(verify));
        if (read(fd, verify, (size_t)len) != (ssize_t)len ||
            memcmp(payload, verify, (size_t)len) != 0) {
            close(fd);
            (void)unlink(path_a);
            report_fail("vfs", "readback mismatch", errno);
            return;
        }
        close(fd);
        if (rename(path_a, path_b) != 0 || unlink(path_b) != 0) {
            (void)unlink(path_a);
            (void)unlink(path_b);
            report_fail("vfs", "rename/unlink failed", errno);
            return;
        }
    }
    report_pass("vfs", iters);
}

static void stress_proc(int iters, int jobs) {
    if (jobs < 1) {
        jobs = 1;
    }
    if (jobs > 16) {
        jobs = 16;
    }
    for (int wave = 0; wave < iters; ++wave) {
        pid_t pids[16];
        for (int j = 0; j < jobs; ++j) {
            const pid_t pid = fork();
            if (pid < 0) {
                for (int k = 0; k < j; ++k) {
                    if (pids[k] > 0) {
                        (void)waitpid(pids[k], NULL, 0);
                    }
                }
                report_fail("proc", "fork failed", errno);
                return;
            }
            if (pid == 0) {
                // Child exercises quick VM + exit lifecycle under parallel load
                void* scratch =
                    mmap(NULL, 4096U, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (scratch != MAP_FAILED) {
                    ((volatile uint8_t*)scratch)[0] = (uint8_t)(j & 0xFF);
                    (void)munmap(scratch, 4096U);
                }
                _exit((j + wave) & 0x3F);
            }
            pids[j] = pid;
        }

        for (int j = 0; j < jobs; ++j) {
            int status = 0;
            if (waitpid(pids[j], &status, 0) != pids[j] || !WIFEXITED(status) ||
                WEXITSTATUS(status) != ((j + wave) & 0x3F)) {
                report_fail("proc", "waitpid exit status mismatch", errno);
                return;
            }
        }
    }
    report_pass("proc", iters);
}

typedef struct {
    pthread_mutex_t* mtx;
    pthread_cond_t* cv;
    int* ready_count;
    int total_threads;
    int tid;
    int iters;
    atomic_uint_fast64_t* shared_sum;
    int ok;
} SmpThreadArgs;

static void* smp_thread_worker(void* raw) {
    SmpThreadArgs* const args = (SmpThreadArgs*)raw;
    const size_t page_sz = 4096U;
    const size_t map_sz = 4U * page_sz;

    pthread_mutex_lock(args->mtx);
    ++(*args->ready_count);
    if (*args->ready_count == args->total_threads) {
        pthread_cond_broadcast(args->cv);
    } else {
        while (*args->ready_count < args->total_threads) {
            pthread_cond_wait(args->cv, args->mtx);
        }
    }
    pthread_mutex_unlock(args->mtx);

    for (int i = 0; i < args->iters; ++i) {
        void* p = mmap(NULL, map_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) {
            args->ok = 0;
            return NULL;
        }
        volatile uint8_t* bytes = (volatile uint8_t*)p;
        const uint8_t tag = (uint8_t)((args->tid * 31 + i) & 0xFF);
        for (size_t off = 0U; off < map_sz; off += page_sz) {
            bytes[off] = tag;
        }
        if (mprotect(p, map_sz, PROT_READ) != 0) {
            (void)munmap(p, map_sz);
            args->ok = 0;
            return NULL;
        }
        for (size_t off = 0U; off < map_sz; off += page_sz) {
            if (bytes[off] != tag) {
                (void)munmap(p, map_sz);
                args->ok = 0;
                return NULL;
            }
        }
        (void)munmap(p, map_sz);
        atomic_fetch_add_explicit(args->shared_sum, 1ULL, memory_order_relaxed);
    }
    args->ok = 1;
    return NULL;
}

static void stress_smp(int iters, int jobs) {
    if (jobs < 2) {
        jobs = 2;
    }
    if (jobs > 8) {
        jobs = 8;
    }

    // 1. Concurrent pthread + futex (mutex/condvar) + mmap/mprotect workload
    pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
    int ready_count = 0;
    atomic_uint_fast64_t shared_sum = 0ULL;
    pthread_t threads[8];
    SmpThreadArgs targs[8];

    for (int t = 0; t < jobs; ++t) {
        targs[t].mtx = &mtx;
        targs[t].cv = &cv;
        targs[t].ready_count = &ready_count;
        targs[t].total_threads = jobs;
        targs[t].tid = t;
        targs[t].iters = iters;
        targs[t].shared_sum = &shared_sum;
        targs[t].ok = 0;
        if (pthread_create(&threads[t], NULL, smp_thread_worker, &targs[t]) != 0) {
            for (int k = 0; k < t; ++k) {
                (void)pthread_join(threads[k], NULL);
            }
            report_fail("smp", "pthread_create failed", errno);
            return;
        }
    }
    for (int t = 0; t < jobs; ++t) {
        (void)pthread_join(threads[t], NULL);
        if (!targs[t].ok) {
            report_fail("smp", "pthread mmap/mprotect worker failed", 0);
            return;
        }
    }
    const uint64_t expected_sum = (uint64_t)jobs * (uint64_t)iters;
    if (atomic_load_explicit(&shared_sum, memory_order_acquire) != expected_sum) {
        report_fail("smp", "atomic shared_sum mismatch across threads", 0);
        return;
    }

    // 2. Concurrent fork + pipe + mmap/mprotect children
    pid_t pids[8];
    int pfds[8][2];
    for (int j = 0; j < jobs; ++j) {
        if (pipe2(pfds[j], O_CLOEXEC) != 0) {
            for (int k = 0; k < j; ++k) {
                close(pfds[k][0]);
                (void)waitpid(pids[k], NULL, 0);
            }
            report_fail("smp", "pipe2 failed", errno);
            return;
        }
        const pid_t pid = fork();
        if (pid < 0) {
            close(pfds[j][0]);
            close(pfds[j][1]);
            for (int k = 0; k < j; ++k) {
                close(pfds[k][0]);
                (void)waitpid(pids[k], NULL, 0);
            }
            report_fail("smp", "fork failed", errno);
            return;
        }
        if (pid == 0) {
            close(pfds[j][0]);
            uint64_t acc = 0ULL;
            for (int i = 0; i < iters; ++i) {
                void* p =
                    mmap(NULL, 4096U, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (p == MAP_FAILED) {
                    _exit(2);
                }
                volatile uint8_t* b = (volatile uint8_t*)p;
                b[0] = (uint8_t)((j + i) & 0xFF);
                if (mprotect(p, 4096U, PROT_READ) != 0) {
                    _exit(3);
                }
                acc += b[0];
                (void)munmap(p, 4096U);
            }
            const uint64_t token = ((uint64_t)j << 32U) ^ acc;
            if (write(pfds[j][1], &token, sizeof(token)) != (ssize_t)sizeof(token)) {
                _exit(4);
            }
            close(pfds[j][1]);
            _exit(0);
        }
        close(pfds[j][1]);
        pids[j] = pid;
    }

    for (int j = 0; j < jobs; ++j) {
        uint64_t expected_acc = 0ULL;
        for (int i = 0; i < iters; ++i) {
            expected_acc += (uint64_t)((j + i) & 0xFF);
        }
        const uint64_t expected_token = ((uint64_t)j << 32U) ^ expected_acc;
        uint64_t got_token = 0ULL;
        const ssize_t nr = read(pfds[j][0], &got_token, sizeof(got_token));
        close(pfds[j][0]);
        int status = 0;
        if (waitpid(pids[j], &status, 0) != pids[j] || !WIFEXITED(status) ||
            WEXITSTATUS(status) != 0 || nr != (ssize_t)sizeof(got_token) ||
            got_token != expected_token) {
            report_fail("smp", "fork+pipe child verification failed", errno);
            return;
        }
    }

    report_pass("smp", iters);
}

int main(int argc, char** argv) {
    const char* stage = "all";
    int iters = 32;
    int jobs = 4;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--stage") == 0 && i + 1 < argc) {
            stage = argv[++i];
        } else if (strcmp(argv[i], "--iters") == 0 && i + 1 < argc) {
            iters = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--jobs") == 0 && i + 1 < argc) {
            jobs = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-q") == 0 || strcmp(argv[i], "--quiet") == 0) {
            g_quiet = 1;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf(
                "Usage: %s [--stage all|vm|ipc|signal|vfs|proc|smp] [--iters N] [--jobs J] [-q]\n",
                argv[0]);
            return 0;
        }
    }

    if (iters < 1) {
        iters = 1;
    }

    if (strcmp(stage, "all") == 0 || strcmp(stage, "vm") == 0) {
        stress_vm(iters);
    }
    if (strcmp(stage, "all") == 0 || strcmp(stage, "ipc") == 0) {
        stress_ipc(iters);
    }
    if (strcmp(stage, "all") == 0 || strcmp(stage, "signal") == 0) {
        stress_signal(iters);
    }
    if (strcmp(stage, "all") == 0 || strcmp(stage, "vfs") == 0) {
        stress_vfs(iters);
    }
    if (strcmp(stage, "all") == 0 || strcmp(stage, "proc") == 0) {
        stress_proc(iters, jobs);
    }
    if (strcmp(stage, "all") == 0 || strcmp(stage, "smp") == 0) {
        stress_smp(iters, jobs);
    }

    printf("[STRESS] summary: passed=%d failed=%d\n", g_passed, g_failed);
    return (g_failed == 0 && g_passed > 0) ? 0 : 1;
}
