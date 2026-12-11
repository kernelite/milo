// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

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
    return 0;
}
