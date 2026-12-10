// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define MILO_FBIOGET_VSCREENINFO 0x4600UL
#define MILO_FBIOGET_FSCREENINFO 0x4602UL
#define MILO_FBIO_FLUSH 0x4620UL

struct milo_fb_bitfield {
    uint32_t offset;
    uint32_t length;
    uint32_t msb_right;
};

struct milo_fb_var_screeninfo {
    uint32_t xres;
    uint32_t yres;
    uint32_t xres_virtual;
    uint32_t yres_virtual;
    uint32_t xoffset;
    uint32_t yoffset;
    uint32_t bits_per_pixel;
    uint32_t grayscale;
    struct milo_fb_bitfield red;
    struct milo_fb_bitfield green;
    struct milo_fb_bitfield blue;
    struct milo_fb_bitfield transp;
    uint32_t nonstd;
    uint32_t activate;
    uint32_t height;
    uint32_t width;
    uint32_t accel_flags;
    uint32_t pixclock;
    uint32_t left_margin;
    uint32_t right_margin;
    uint32_t upper_margin;
    uint32_t lower_margin;
    uint32_t hsync_len;
    uint32_t vsync_len;
    uint32_t sync;
    uint32_t vmode;
    uint32_t rotate;
    uint32_t colorspace;
    uint32_t reserved[4];
};

struct milo_fb_fix_screeninfo {
    char id[16];
    uint64_t smem_start;
    uint32_t smem_len;
    uint32_t type;
    uint32_t type_aux;
    uint32_t visual;
    uint16_t xpanstep;
    uint16_t ypanstep;
    uint16_t ywrapstep;
    uint16_t pad0;
    uint32_t line_length;
    uint32_t pad1;
    uint64_t mmio_start;
    uint32_t mmio_len;
    uint32_t accel;
    uint16_t capabilities;
    uint16_t reserved[2];
    uint16_t pad2;
};

static int g_passed = 0;
static int g_skipped = 0;
static int g_failed = 0;
static int g_quiet = 0;

static volatile sig_atomic_t g_sigusr1_seen = 0;

static void handle_sigusr1(int sig) {
    if (sig == SIGUSR1) {
        g_sigusr1_seen = 1;
    }
}

static void record_pass(const char* name) {
    ++g_passed;
    if (!g_quiet) {
        printf("[PASS] %s\n", name);
    }
}

static void record_skip(const char* name, const char* reason) {
    ++g_skipped;
    if (!g_quiet) {
        printf("[SKIP] %s (%s)\n", name, reason);
    }
}

static void record_fail(const char* name, const char* detail) {
    ++g_failed;
    printf("[FAIL] %s (%s, errno=%d)\n", name, detail, errno);
}

static void check_process_and_signals(void) {
    struct utsname uts;
    memset(&uts, 0, sizeof(uts));
    if (uname(&uts) == 0 && strcmp(uts.machine, "aarch64") == 0) {
        record_pass("uname reports aarch64");
    } else {
        record_fail("uname reports aarch64", "unexpected uname output");
    }

    const pid_t self_pid = getpid();
    const pid_t pid = fork();
    if (pid < 0) {
        record_fail("fork/waitpid lifecycle", "fork failed");
        return;
    }
    if (pid == 0) {
        if (getppid() != self_pid) {
            _exit(2);
        }
        _exit(42);
    }

    int status = 0;
    const pid_t reaped = waitpid(pid, &status, 0);
    if (reaped == pid && WIFEXITED(status) && WEXITSTATUS(status) == 42) {
        record_pass("fork/waitpid lifecycle");
    } else {
        record_fail("fork/waitpid lifecycle", "unexpected child exit status");
    }

    struct sigaction sa;
    struct sigaction old_sa;
    memset(&sa, 0, sizeof(sa));
    memset(&old_sa, 0, sizeof(old_sa));
    sa.sa_handler = handle_sigusr1;
    sa.sa_flags = SA_RESTART;
    if (sigaction(SIGUSR1, &sa, &old_sa) != 0) {
        record_fail("sigaction/kill/rt_sigreturn", "sigaction failed");
        return;
    }

    g_sigusr1_seen = 0;
    if (kill(self_pid, SIGUSR1) == 0 && g_sigusr1_seen == 1) {
        record_pass("sigaction/kill/rt_sigreturn");
    } else {
        record_fail("sigaction/kill/rt_sigreturn", "handler did not run");
    }
    (void)sigaction(SIGUSR1, &old_sa, NULL);
}

static void check_time_and_memory(void) {
    struct timespec ts0;
    struct timespec ts1;
    memset(&ts0, 0, sizeof(ts0));
    memset(&ts1, 0, sizeof(ts1));
    if (clock_gettime(CLOCK_MONOTONIC, &ts0) != 0) {
        record_fail("clock_gettime/nanosleep", "clock_gettime failed");
    } else {
        const struct timespec req = {.tv_sec = 0, .tv_nsec = 1000000L};
        if (nanosleep(&req, NULL) == 0 && clock_gettime(CLOCK_MONOTONIC, &ts1) == 0 &&
            (ts1.tv_sec > ts0.tv_sec || (ts1.tv_sec == ts0.tv_sec && ts1.tv_nsec >= ts0.tv_nsec))) {
            record_pass("clock_gettime/nanosleep");
        } else {
            record_fail("clock_gettime/nanosleep", "monotonic clock did not advance");
        }
    }

    struct sysinfo info;
    memset(&info, 0, sizeof(info));
    uint8_t rnd[16];
    memset(rnd, 0, sizeof(rnd));
    if (sysinfo(&info) == 0 && info.totalram > 0 && getrandom(rnd, sizeof(rnd), 0) == 16) {
        record_pass("sysinfo/getrandom");
    } else {
        record_fail("sysinfo/getrandom", "sysinfo or getrandom failed");
    }

    void* const p = mmap(NULL, 8192U, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        record_fail("mmap/mprotect/munmap", "mmap failed");
        return;
    }
    volatile uint32_t* words = (volatile uint32_t*)p;
    words[0] = 0xCAFEBABEU;
    words[1024] = 0xDEADBEEFU;
    if (mprotect(p, 8192U, PROT_READ) == 0 && words[0] == 0xCAFEBABEU &&
        words[1024] == 0xDEADBEEFU && munmap(p, 8192U) == 0) {
        record_pass("mmap/mprotect/munmap");
    } else {
        (void)munmap(p, 8192U);
        record_fail("mmap/mprotect/munmap", "mprotect or munmap failed");
    }
}

static void check_ipc_and_poll(void) {
    int pfd[2] = {-1, -1};
    if (pipe2(pfd, O_CLOEXEC | O_NONBLOCK) != 0) {
        record_fail("pipe2/dup3/fcntl/ppoll", "pipe2 failed");
        return;
    }

    const int dup_wr = dup3(pfd[1], 16, O_CLOEXEC);
    if (dup_wr < 0) {
        close(pfd[0]);
        close(pfd[1]);
        record_fail("pipe2/dup3/fcntl/ppoll", "dup3 failed");
        return;
    }

    const int fl = fcntl(pfd[0], F_GETFL, 0);
    const char msg[] = "milo-pipe";
    const ssize_t wn = write(dup_wr, msg, sizeof(msg) - 1U);
    struct pollfd p = {.fd = pfd[0], .events = POLLIN, .revents = 0};
    const int prc = poll(&p, 1U, 0);
    char rbuf[16];
    memset(rbuf, 0, sizeof(rbuf));
    const ssize_t rn = read(pfd[0], rbuf, sizeof(rbuf));

    close(dup_wr);
    close(pfd[0]);
    close(pfd[1]);

    if (fl >= 0 && (fl & O_NONBLOCK) != 0 && wn == (ssize_t)(sizeof(msg) - 1U) && prc == 1 &&
        (p.revents & POLLIN) != 0 && rn == wn && memcmp(rbuf, msg, (size_t)wn) == 0) {
        record_pass("pipe2/dup3/fcntl/ppoll");
    } else {
        record_fail("pipe2/dup3/fcntl/ppoll", "pipe/poll round-trip mismatch");
    }

    int sv[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv) != 0) {
        record_fail("AF_UNIX socketpair", "socketpair failed");
        return;
    }
    const char smsg[] = "unix-ok";
    char sbuf[16];
    memset(sbuf, 0, sizeof(sbuf));
    const ssize_t sw = write(sv[0], smsg, sizeof(smsg) - 1U);
    const ssize_t sr = read(sv[1], sbuf, sizeof(sbuf));
    close(sv[0]);
    close(sv[1]);

    if (sw == (ssize_t)(sizeof(smsg) - 1U) && sr == sw && memcmp(sbuf, smsg, (size_t)sw) == 0) {
        record_pass("AF_UNIX socketpair");
    } else {
        record_fail("AF_UNIX socketpair", "socketpair echo mismatch");
    }

    // 4. signalfd4 (74) + epoll_pwait2 (441) end-to-end in EL0
    const uint64_t usr1_mask = 1ULL << (SIGUSR1 - 1);
    sigset_t set;
    sigset_t oldset;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigemptyset(&oldset);
    if (sigprocmask(SIG_BLOCK, &set, &oldset) == 0) {
        const long sfd = syscall(74L, -1L, (long)&usr1_mask, (long)sizeof(usr1_mask),
                                 (long)(O_NONBLOCK | O_CLOEXEC));
        const int epfd = epoll_create1(EPOLL_CLOEXEC);
        if (sfd >= 0 && epfd >= 0) {
            struct epoll_event ev;
            memset(&ev, 0, sizeof(ev));
            ev.events = EPOLLIN;
            ev.data.u64 = 0x53494746ULL;
            if (epoll_ctl(epfd, EPOLL_CTL_ADD, (int)sfd, &ev) == 0 &&
                kill(getpid(), SIGUSR1) == 0) {
                struct epoll_event out_ev;
                memset(&out_ev, 0, sizeof(out_ev));
                struct timespec ts_zero = {0, 0};
                const long nready =
                    syscall(441L, (long)epfd, (long)&out_ev, 1L, (long)&ts_zero, 0L, 0L);
                uint8_t ssi[128];
                memset(ssi, 0, sizeof(ssi));
                const ssize_t sr_len = read((int)sfd, ssi, sizeof(ssi));
                uint32_t ssi_signo = 0U;
                memcpy(&ssi_signo, ssi, sizeof(ssi_signo));

                struct timespec ts_subms = {0, 500000L};
                const long empty_ready =
                    syscall(441L, (long)epfd, (long)&out_ev, 1L, (long)&ts_subms, 0L, 0L);
                if (nready == 1 && out_ev.data.u64 == 0x53494746ULL && sr_len == 128 &&
                    ssi_signo == (uint32_t)SIGUSR1 && empty_ready == 0) {
                    record_pass("signalfd4 + epoll_pwait2 EL0");
                } else {
                    record_fail("signalfd4 + epoll_pwait2 EL0", "unexpected event or ssi");
                }
            } else {
                record_fail("signalfd4 + epoll_pwait2 EL0", "epoll_ctl or kill failed");
            }
        } else {
            record_fail("signalfd4 + epoll_pwait2 EL0", "signalfd4 or epoll_create1 failed");
        }
        if (epfd >= 0) {
            close(epfd);
        }
        if (sfd >= 0) {
            close((int)sfd);
        }
        sigprocmask(SIG_SETMASK, &oldset, NULL);
    } else {
        record_fail("signalfd4 + epoll_pwait2 EL0", "sigprocmask failed");
    }
}

static void check_filesystems_and_devices(void) {
    // 1. Read-only rootfs (/init.txt)
    const int init_fd = open("/init.txt", O_RDONLY);
    if (init_fd >= 0) {
        char ibuf[32];
        memset(ibuf, 0, sizeof(ibuf));
        const ssize_t n = read(init_fd, ibuf, sizeof(ibuf) - 1U);
        close(init_fd);
        const int ro_fd = open("/init.txt", O_WRONLY);
        const int ro_err = (ro_fd < 0) ? errno : 0;
        if (ro_fd >= 0) {
            close(ro_fd);
        }
        if (n > 0 && ro_fd < 0 && ro_err == EROFS) {
            record_pass("rootfs read-only /init.txt");
        } else {
            record_fail("rootfs read-only /init.txt", "unexpected read or EROFS check");
        }
    } else {
        record_skip("rootfs read-only /init.txt", "/init.txt absent");
    }

    // 2. Writable tmpfs (/tmp)
    char tmp_a[64];
    char tmp_b[64];
    snprintf(tmp_a, sizeof(tmp_a), "/tmp/test_milo_%d_a.txt", (int)getpid());
    snprintf(tmp_b, sizeof(tmp_b), "/tmp/test_milo_%d_b.txt", (int)getpid());
    unlink(tmp_a);
    unlink(tmp_b);

    const int tfd = open(tmp_a, O_CREAT | O_EXCL | O_RDWR, 0644);
    if (tfd >= 0) {
        const char payload[] = "tmpfs-data";
        const ssize_t tw = write(tfd, payload, sizeof(payload) - 1U);
        const off_t seeked = lseek(tfd, 0, SEEK_SET);
        char tbuf[16];
        memset(tbuf, 0, sizeof(tbuf));
        const ssize_t tr = read(tfd, tbuf, sizeof(tbuf));
        struct stat st;
        memset(&st, 0, sizeof(st));
        const int fstat_rc = fstat(tfd, &st);
        close(tfd);

        const int ren_rc = rename(tmp_a, tmp_b);
        const int unl_rc = unlink(tmp_b);
        if (tw == (ssize_t)(sizeof(payload) - 1U) && seeked == 0 && tr == tw &&
            memcmp(tbuf, payload, (size_t)tw) == 0 && fstat_rc == 0 && st.st_size == tw &&
            ren_rc == 0 && unl_rc == 0) {
            record_pass("tmpfs create/write/read/rename/unlink");
        } else {
            unlink(tmp_a);
            unlink(tmp_b);
            record_fail("tmpfs create/write/read/rename/unlink", "tmpfs operation failed");
        }
    } else {
        record_fail("tmpfs create/write/read/rename/unlink", "open O_CREAT failed");
    }

    // 3. Optional ext2 mount (/mnt/disk)
    char ext2_path[64];
    snprintf(ext2_path, sizeof(ext2_path), "/mnt/disk/test_milo_%d.txt", (int)getpid());
    const int efd = open(ext2_path, O_CREAT | O_RDWR | O_TRUNC, 0644);
    if (efd >= 0) {
        const char epayload[] = "ext2-ok";
        const ssize_t ew = write(efd, epayload, sizeof(epayload) - 1U);
        const int sync_rc = fsync(efd);
        lseek(efd, 0, SEEK_SET);
        char ebuf[16];
        memset(ebuf, 0, sizeof(ebuf));
        const ssize_t er = read(efd, ebuf, sizeof(ebuf));
        close(efd);
        const int eunl = unlink(ext2_path);
        if (ew == (ssize_t)(sizeof(epayload) - 1U) && sync_rc == 0 && er == ew &&
            memcmp(ebuf, epayload, (size_t)ew) == 0 && eunl == 0) {
            record_pass("ext2 /mnt/disk read/write/fsync/unlink");
        } else {
            unlink(ext2_path);
            record_fail("ext2 /mnt/disk read/write/fsync/unlink", "ext2 operation failed");
        }
    } else {
        record_skip("ext2 /mnt/disk read/write/fsync/unlink", "/mnt/disk not mounted");
    }

    // 4. Devfs nodes (/dev/console non-blocking ioctls, /dev/null, /dev/zero, /dev/urandom)
    const int cfd = open("/dev/console", O_RDWR);
    struct termios tio;
    struct winsize ws;
    memset(&tio, 0, sizeof(tio));
    memset(&ws, 0, sizeof(ws));
    if (cfd >= 0 && ioctl(cfd, TCGETS, &tio) == 0 && ioctl(cfd, TIOCGWINSZ, &ws) == 0 &&
        ws.ws_row > 0 && ws.ws_col > 0) {
        close(cfd);
        record_pass("devfs /dev/console TCGETS & TIOCGWINSZ");
    } else {
        if (cfd >= 0) {
            close(cfd);
        }
        record_fail("devfs /dev/console TCGETS & TIOCGWINSZ", "console ioctl failed");
    }

    const int nfd = open("/dev/null", O_RDWR);
    const int zfd = open("/dev/zero", O_RDONLY);
    const int ufd = open("/dev/urandom", O_RDONLY);
    uint8_t zbuf[8];
    uint8_t ubuf[8];
    memset(zbuf, 0x5A, sizeof(zbuf));
    memset(ubuf, 0, sizeof(ubuf));
    const ssize_t nw = (nfd >= 0) ? write(nfd, "abc", 3U) : -1;
    const ssize_t zr = (zfd >= 0) ? read(zfd, zbuf, sizeof(zbuf)) : -1;
    const ssize_t ur = (ufd >= 0) ? read(ufd, ubuf, sizeof(ubuf)) : -1;
    if (nfd >= 0) {
        close(nfd);
    }
    if (zfd >= 0) {
        close(zfd);
    }
    if (ufd >= 0) {
        close(ufd);
    }
    int z_ok = (zr == (ssize_t)sizeof(zbuf));
    for (size_t i = 0U; i < sizeof(zbuf); ++i) {
        if (zbuf[i] != 0U) {
            z_ok = 0;
        }
    }
    if (nw == 3 && z_ok && ur == (ssize_t)sizeof(ubuf)) {
        record_pass("devfs /dev/{null,zero,urandom}");
    } else {
        record_fail("devfs /dev/{null,zero,urandom}", "device node I/O failed");
    }

    // 5. Optional /dev/fb0 (MAP_SHARED + ioctl)
    const int fbfd = open("/dev/fb0", O_RDWR);
    if (fbfd < 0) {
        record_skip("devfs /dev/fb0 ioctl & MAP_SHARED", "/dev/fb0 absent");
        return;
    }

    struct milo_fb_var_screeninfo vinfo;
    struct milo_fb_fix_screeninfo finfo;
    memset(&vinfo, 0, sizeof(vinfo));
    memset(&finfo, 0, sizeof(finfo));
    if (ioctl(fbfd, MILO_FBIOGET_VSCREENINFO, &vinfo) != 0 ||
        ioctl(fbfd, MILO_FBIOGET_FSCREENINFO, &finfo) != 0 || finfo.smem_len == 0U) {
        close(fbfd);
        record_fail("devfs /dev/fb0 ioctl & MAP_SHARED", "fb0 ioctl failed");
        return;
    }

    void* const fb_map = mmap(NULL, finfo.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
    if (fb_map == MAP_FAILED) {
        close(fbfd);
        record_fail("devfs /dev/fb0 ioctl & MAP_SHARED", "fb0 mmap failed");
        return;
    }

    const int flush_rc = ioctl(fbfd, MILO_FBIO_FLUSH, 0);
    (void)munmap(fb_map, finfo.smem_len);
    close(fbfd);

    if (flush_rc == 0) {
        record_pass("devfs /dev/fb0 ioctl & MAP_SHARED");
    } else {
        record_fail("devfs /dev/fb0 ioctl & MAP_SHARED", "FBIO_FLUSH failed");
    }
}

#ifndef SYS_getdents64
#define SYS_getdents64 61L
#endif
#ifndef SYS_mount
#define SYS_mount 40L
#endif
#ifndef SYS_umount2
#define SYS_umount2 39L
#endif
#ifndef SYS_statx
#define SYS_statx 291L
#endif

struct milo_linux_dirent64 {
    uint64_t d_ino;
    int64_t d_off;
    uint16_t d_reclen;
    uint8_t d_type;
    char d_name[];
};

struct milo_statx_timestamp {
    int64_t tv_sec;
    uint32_t tv_nsec;
    int32_t reserved;
};

struct milo_statx {
    uint32_t stx_mask;
    uint32_t stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink;
    uint32_t stx_uid;
    uint32_t stx_gid;
    uint16_t stx_mode;
    uint16_t spare0[1];
    uint64_t stx_ino;
    uint64_t stx_size;
    uint64_t stx_blocks;
    uint64_t stx_attributes_mask;
    struct milo_statx_timestamp stx_atime;
    struct milo_statx_timestamp stx_btime;
    struct milo_statx_timestamp stx_ctime;
    struct milo_statx_timestamp stx_mtime;
    uint32_t stx_rdev_major;
    uint32_t stx_rdev_minor;
    uint32_t stx_dev_major;
    uint32_t stx_dev_minor;
    uint64_t spare2[14];
};

static void check_fs_abi_parity(void) {
    char base_dir[64];
    char file_path[96];
    char nested_path[112];
    char sub_dir[96];
    snprintf(base_dir, sizeof(base_dir), "/tmp/fs_abi_%d", (int)getpid());
    snprintf(file_path, sizeof(file_path), "%s/file.bin", base_dir);
    snprintf(nested_path, sizeof(nested_path), "%s/file.bin/child", base_dir);
    snprintf(sub_dir, sizeof(sub_dir), "%s/sub", base_dir);

    (void)unlink(file_path);
    (void)rmdir(sub_dir);
    (void)rmdir(base_dir);

    if (mkdir(base_dir, 0755) != 0) {
        record_fail("fs abi parity setup", "mkdir base_dir failed");
        return;
    }

    // 1. ENOENT / EEXIST / ENOTDIR / EISDIR / EROFS checks
    int errno_ok = 1;
    errno = 0;
    if (openat(AT_FDCWD, file_path, O_RDONLY) != -1 || errno != ENOENT) {
        errno_ok = 0;
    }

    const int fd = openat(AT_FDCWD, file_path, O_CREAT | O_EXCL | O_RDWR, 0644);
    if (fd < 0) {
        errno_ok = 0;
    } else {
        if (write(fd, "0123456789", 10U) != 10 || fsync(fd) != 0 || ftruncate(fd, 6) != 0) {
            errno_ok = 0;
        }
        struct stat st;
        struct milo_statx stx;
        memset(&st, 0, sizeof(st));
        memset(&stx, 0, sizeof(stx));
        if (fstat(fd, &st) != 0 || st.st_size != 6) {
            errno_ok = 0;
        }
        if (syscall(SYS_statx, AT_FDCWD, file_path, 0L, 0x7FFUL, &stx) != 0 || stx.stx_size != 6U ||
            !S_ISREG(stx.stx_mode)) {
            errno_ok = 0;
        }
        void* const map = mmap(NULL, 4096U, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (map == MAP_FAILED) {
            errno_ok = 0;
        } else {
            if (memcmp(map, "012345", 6U) != 0) {
                errno_ok = 0;
            }
            (void)munmap(map, 4096U);
        }
        close(fd);
    }

    errno = 0;
    if (openat(AT_FDCWD, file_path, O_CREAT | O_EXCL | O_RDWR, 0644) != -1 || errno != EEXIST) {
        errno_ok = 0;
    }
    errno = 0;
    if (openat(AT_FDCWD, nested_path, O_RDONLY) != -1 || errno != ENOTDIR) {
        errno_ok = 0;
    }
    if (mkdir(sub_dir, 0755) != 0) {
        errno_ok = 0;
    }
    errno = 0;
    if (mkdir(sub_dir, 0755) != -1 || errno != EEXIST) {
        errno_ok = 0;
    }
    errno = 0;
    if (openat(AT_FDCWD, sub_dir, O_WRONLY) != -1 || errno != EISDIR) {
        errno_ok = 0;
    }
    errno = 0;
    if (unlink(sub_dir) != -1 || errno != EISDIR) {
        errno_ok = 0;
    }

    // EROFS on procfs and sysfs
    const int pfd = open("/proc/uptime", O_RDONLY);
    if (pfd >= 0) {
        close(pfd);
        errno = 0;
        if (open("/proc/uptime", O_WRONLY) != -1 || errno != EROFS) {
            errno_ok = 0;
        }
    }
    struct stat sys_st;
    if (stat("/sys/class/drm", &sys_st) == 0) {
        errno = 0;
        if (mkdir("/sys/class/milo_ro_test", 0755) != -1 || errno != EROFS) {
            errno_ok = 0;
        }
    }

    // getdents64 on base_dir
    const int dfd = open(base_dir, O_RDONLY | O_DIRECTORY);
    int saw_file = 0;
    int saw_sub = 0;
    if (dfd >= 0) {
        char dbuf[512];
        const long nread = syscall(SYS_getdents64, dfd, dbuf, sizeof(dbuf));
        if (nread > 0) {
            long pos = 0;
            while (pos < nread) {
                const struct milo_linux_dirent64* const d =
                    (const struct milo_linux_dirent64*)(dbuf + pos);
                if (d->d_reclen == 0U) {
                    break;
                }
                if (strcmp(d->d_name, "file.bin") == 0) {
                    saw_file = 1;
                } else if (strcmp(d->d_name, "sub") == 0) {
                    saw_sub = 1;
                }
                pos += d->d_reclen;
            }
        }
        close(dfd);
    }

    // mount / umount2 tmpfs lifecycle
    int mnt_ok = 1;
    if (syscall(SYS_mount, "tmpfs", sub_dir, "tmpfs", 0UL, NULL) == 0) {
        char mfile[128];
        snprintf(mfile, sizeof(mfile), "%s/mnt_ok", sub_dir);
        const int mf = open(mfile, O_CREAT | O_RDWR, 0644);
        if (mf < 0) {
            mnt_ok = 0;
        } else {
            if (write(mf, "ok", 2U) != 2) {
                mnt_ok = 0;
            }
            close(mf);
        }
        if (syscall(SYS_umount2, sub_dir, 0L) != 0) {
            mnt_ok = 0;
        }
    } else {
        mnt_ok = 0;
    }

    (void)unlink(file_path);
    (void)rmdir(sub_dir);
    (void)rmdir(base_dir);

    if (errno_ok && saw_file && saw_sub && mnt_ok) {
        record_pass(
            "EL0 FS ABI parity (errnos, statx, ftruncate, mmap, getdents64, mount/umount2)");
    } else {
        record_fail("EL0 FS ABI parity (errnos, statx, ftruncate, mmap, getdents64, mount/umount2)",
                    "FS ABI parity assertion failed");
    }
}

static void check_enosys_boundaries(void) {
    struct enosys_case {
        long nr;
        const char* name;
    };
    static const struct enosys_case cases[] = {
        {97L, "unshare"},
        {104L, "kexec_load"},
        {241L, "perf_event_open"},
        {268L, "setns"},
        {280L, "bpf"},
        {425L, "io_uring_setup"},
        {426L, "io_uring_enter"},
        {427L, "io_uring_register"},
    };

    const pid_t pid_before = getpid();
    int all_ok = 1;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        errno = 0;
        const long rc = syscall(cases[i].nr, 0L, 0L, 0L, 0L, 0L, 0L);
        if (rc != -1L || errno != ENOSYS) {
            all_ok = 0;
            record_fail(cases[i].name, "expected -1 with ENOSYS");
        }
    }

    if (getpid() != pid_before) {
        all_ok = 0;
        record_fail("enosys post-call trap state", "getpid() mismatch after ENOSYS");
    }

    if (all_ok) {
        record_pass("out-of-scope Linux syscalls return -ENOSYS");
    }
}

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-q") == 0 || strcmp(argv[i], "--quiet") == 0) {
            g_quiet = 1;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: %s [-q|--quiet] [-h|--help]\n", argv[0]);
            return 0;
        }
    }

    check_process_and_signals();
    check_time_and_memory();
    check_ipc_and_poll();
    check_filesystems_and_devices();
    check_fs_abi_parity();
    check_enosys_boundaries();

    printf("test_milo summary: passed=%d skipped=%d failed=%d\n", g_passed, g_skipped, g_failed);
    return (g_failed == 0) ? 0 : 1;
}
