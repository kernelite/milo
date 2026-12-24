// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/Dentry.hpp"
#include "fs/File.hpp"
#include "fs/Inode.hpp"
#include "fs/Superblock.hpp"
#include "fs/Vfs.hpp"
#include "fs/devfs/devfs.hpp"
#include "fs/procfs/procfs.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "fs/sysfs/sysfs.hpp"
#include "fs/tmpfs/tmpfs.hpp"
#include "hal/mmu.hpp"
#include "mocks/host_hal.hpp"
#include "process/Process.hpp"

#include <cstring>
#include <snitch/snitch.hpp>
#include <string>

namespace {

void setup_vfs_with_proc_and_sys() {
    HostTest::reset_host_hal();
    Kernel::FS::vfs_reset();
    Kernel::FS::rootfs_reset();
    Kernel::FS::tmpfs_reset();

    Kernel::FS::Superblock* root_sb = nullptr;
    REQUIRE(Kernel::FS::tmpfs_create_sb(&root_sb) == Kernel::FS::kOk);
    REQUIRE(root_sb != nullptr);
    REQUIRE(Kernel::FS::vfs_mount("/", root_sb) == Kernel::FS::kOk);

    REQUIRE(Kernel::FS::vfs_mkdir("/proc", 0755U) == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_mkdir("/sys", 0755U) == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_mkdir("/tmp", 0777U) == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::tmpfs_init_and_mount() == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::procfs_init_and_mount() == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::sysfs_init_and_mount() == Kernel::FS::kOk);
}

void read_whole_file(Kernel::FS::StringView path, char* out, size_t cap, size_t& out_len) {
    Kernel::FS::File* f = nullptr;
    REQUIRE(Kernel::FS::vfs_open(path, Kernel::FS::kOpenReadOnly, 0U, &f) == Kernel::FS::kOk);
    REQUIRE(f != nullptr);
    const int64_t n = Kernel::FS::vfs_read(f, out, cap - 1U);
    REQUIRE(n >= 0);
    out_len = static_cast<size_t>(n);
    out[out_len] = '\0';
    f->release();
}

} // namespace

TEST_CASE("procfs exposes meminfo, cpuinfo, uptime, mounts, and per-process nodes",
          "[fs][procfs]") {
    setup_vfs_with_proc_and_sys();

    auto* const proc = Kernel::Process::Process::create(0U);
    REQUIRE(proc != nullptr);
    proc->set_exe_path("/usr/bin/wayland-info");
    REQUIRE(proc->address_space().add_vma(
        0x400000ULL, 0x402000ULL, HAL::PageFlags::User | HAL::PageFlags::Execute, 0x5ULL, 0x02ULL));
    Kernel::Process::Process::set_current(proc);

    char buf[2048]{};
    size_t len = 0U;

    SECTION("system pseudo-files and statfs magic") {
        read_whole_file("/proc/meminfo", buf, sizeof(buf), len);
        REQUIRE(std::strstr(buf, "MemTotal:") != nullptr);
        REQUIRE(std::strstr(buf, "MemFree:") != nullptr);

        read_whole_file("/proc/cpuinfo", buf, sizeof(buf), len);
        REQUIRE(std::strstr(buf, "CPU architecture: 8") != nullptr);

        read_whole_file("/proc/uptime", buf, sizeof(buf), len);
        REQUIRE(len > 0U);

        read_whole_file("/proc/mounts", buf, sizeof(buf), len);
        REQUIRE(std::strstr(buf, "tmpfs /tmp tmpfs rw") != nullptr);
        REQUIRE(std::strstr(buf, "proc /proc proc ro") != nullptr);
        REQUIRE(std::strstr(buf, "sysfs /sys sysfs ro") != nullptr);

        read_whole_file("/proc/cmdline", buf, sizeof(buf), len);
        REQUIRE(std::strstr(buf, "console=ttyAMA0") != nullptr);

        read_whole_file("/proc/version", buf, sizeof(buf), len);
        REQUIRE(std::strstr(buf, "Linux version") != nullptr);

        read_whole_file("/proc/stat", buf, sizeof(buf), len);
        REQUIRE(std::strstr(buf, "cpu  0") != nullptr);
        REQUIRE(std::strstr(buf, "processes ") != nullptr);

        Kernel::FS::Dentry* d = nullptr;
        REQUIRE(Kernel::FS::vfs_namei("/proc", nullptr, &d) == Kernel::FS::kOk);
        Kernel::FS::VfsStatfs st{};
        REQUIRE(Kernel::FS::vfs_statfs(d->get_sb(), &st) == Kernel::FS::kOk);
        REQUIRE(st.f_type == Kernel::FS::kProcSuperMagic);
        d->release();
    }

    SECTION("self, exe, maps, stat, and status") {
        char link_buf[256]{};
        size_t link_len = 0U;
        REQUIRE(Kernel::FS::vfs_readlink("/proc/self", nullptr, link_buf, sizeof(link_buf),
                                         &link_len) == Kernel::FS::kOk);
        REQUIRE(link_len > 0U);

        REQUIRE(Kernel::FS::vfs_readlink("/proc/self/exe", nullptr, link_buf, sizeof(link_buf),
                                         &link_len) == Kernel::FS::kOk);
        REQUIRE(std::strcmp(link_buf, "/usr/bin/wayland-info") == 0);

        read_whole_file("/proc/self/maps", buf, sizeof(buf), len);
        REQUIRE(std::strstr(buf, "00400000-00402000 r-xp") != nullptr);

        read_whole_file("/proc/self/stat", buf, sizeof(buf), len);
        REQUIRE(std::strstr(buf, "(wayland-info)") != nullptr);

        read_whole_file("/proc/self/status", buf, sizeof(buf), len);
        REQUIRE(std::strstr(buf, "Name:\twayland-info") != nullptr);

        read_whole_file("/proc/self/cmdline", buf, sizeof(buf), len);
        REQUIRE(len == sizeof("/usr/bin/wayland-info"));
        REQUIRE(std::strcmp(buf, "/usr/bin/wayland-info") == 0);

        read_whole_file("/proc/self/environ", buf, sizeof(buf), len);
        REQUIRE(len == sizeof("PATH=/bin:/usr/bin"));
        REQUIRE(std::strcmp(buf, "PATH=/bin:/usr/bin") == 0);

        read_whole_file("/proc/self/auxv", buf, sizeof(buf), len);
        REQUIRE(len >= 32U);
        REQUIRE((len % 16U) == 0U);
    }

    SECTION("read-only enforcement and ENOENT") {
        Kernel::FS::File* f = nullptr;
        REQUIRE(Kernel::FS::vfs_open("/proc/meminfo", Kernel::FS::kOpenWriteOnly, 0U, &f) ==
                Kernel::FS::kErofs);
        REQUIRE(Kernel::FS::vfs_open("/proc/nonexistent", Kernel::FS::kOpenReadOnly, 0U, &f) ==
                Kernel::FS::kEnoent);
        REQUIRE(Kernel::FS::vfs_mkdir("/proc/newdir", 0755U) == Kernel::FS::kErofs);
        REQUIRE(Kernel::FS::vfs_unlink("/proc/meminfo") == Kernel::FS::kErofs);
    }

    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*proc);
}

TEST_CASE("sysfs exposes class, devices, and read-only enforcement", "[fs][sysfs]") {
    setup_vfs_with_proc_and_sys();

    Kernel::FS::Dentry* d = nullptr;
    REQUIRE(Kernel::FS::vfs_namei("/sys/class/drm", nullptr, &d) == Kernel::FS::kOk);
    Kernel::FS::VfsStatfs st{};
    REQUIRE(Kernel::FS::vfs_statfs(d->get_sb(), &st) == Kernel::FS::kOk);
    REQUIRE(st.f_type == Kernel::FS::kSysfsMagic);
    d->release();

    REQUIRE(Kernel::FS::vfs_namei("/sys/devices/platform", nullptr, &d) == Kernel::FS::kOk);
    d->release();

    REQUIRE(Kernel::FS::vfs_mkdir("/sys/class/foo", 0755U) == Kernel::FS::kErofs);
    REQUIRE(Kernel::FS::vfs_namei("/sys/does_not_exist", nullptr, &d) == Kernel::FS::kEnoent);
}

TEST_CASE("proc/mounts formats nested mounts and rootfs prepares standard dirs",
          "[fs][procfs][rootfs]") {
    HostTest::reset_host_hal();
    Kernel::FS::vfs_reset();
    Kernel::FS::rootfs_reset();
    Kernel::FS::devfs_reset();
    Kernel::FS::tmpfs_reset();

    REQUIRE(Kernel::FS::rootfs_mount_cpio(nullptr, 0U) == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::devfs_init_and_mount() == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::tmpfs_init_and_mount() == Kernel::FS::kOk);

    Kernel::FS::Superblock* shm_sb = nullptr;
    REQUIRE(Kernel::FS::tmpfs_create_sb(&shm_sb) == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_mount("/dev/shm", shm_sb) == Kernel::FS::kOk);

    Kernel::FS::Superblock* run_sb = nullptr;
    REQUIRE(Kernel::FS::tmpfs_create_sb(&run_sb) == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_mount("/run", run_sb) == Kernel::FS::kOk);

    Kernel::FS::Superblock* var_sb = nullptr;
    REQUIRE(Kernel::FS::tmpfs_create_sb(&var_sb) == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::vfs_mount("/var", var_sb) == Kernel::FS::kOk);

    REQUIRE(Kernel::FS::procfs_init_and_mount() == Kernel::FS::kOk);
    REQUIRE(Kernel::FS::sysfs_init_and_mount() == Kernel::FS::kOk);

    for (const char* dir : {"/dev", "/etc", "/proc", "/run", "/sys", "/tmp", "/var", "/mnt/disk"}) {
        Kernel::FS::Dentry* d = nullptr;
        REQUIRE(Kernel::FS::vfs_namei(dir, nullptr, &d) == Kernel::FS::kOk);
        REQUIRE(d != nullptr);
        d->release();
    }

    char buf[2048]{};
    size_t len = 0U;
    read_whole_file("/proc/mounts", buf, sizeof(buf), len);
    REQUIRE(std::strstr(buf, "rootfs / rootfs ro") != nullptr);
    REQUIRE(std::strstr(buf, "devfs /dev devfs rw") != nullptr);
    REQUIRE(std::strstr(buf, "tmpfs /tmp tmpfs rw") != nullptr);
    REQUIRE(std::strstr(buf, "tmpfs /dev/shm tmpfs rw") != nullptr);
    REQUIRE(std::strstr(buf, "tmpfs /run tmpfs rw") != nullptr);
    REQUIRE(std::strstr(buf, "tmpfs /var tmpfs rw") != nullptr);
    REQUIRE(std::strstr(buf, "proc /proc proc ro") != nullptr);
    REQUIRE(std::strstr(buf, "sysfs /sys sysfs ro") != nullptr);
}

TEST_CASE("sysfs and procfs readdir, fd links, and read-only mutating ops", "[fs][procfs][sysfs]") {
    setup_vfs_with_proc_and_sys();

    // sysfs readdir across /sys, /sys/class, /sys/block, /sys/devices
    for (const char* dir_path : {"/sys", "/sys/class", "/sys/block", "/sys/devices"}) {
        Kernel::FS::File* dir = nullptr;
        REQUIRE(Kernel::FS::vfs_open(dir_path,
                                     Kernel::FS::kOpenReadOnly | Kernel::FS::kOpenDirectory, 0U,
                                     &dir) == Kernel::FS::kOk);
        Kernel::FS::DirEntryInfo entry{};
        while (Kernel::FS::vfs_readdir(dir, &entry) == 1) {
        }
        CHECK(Kernel::FS::vfs_close(dir) == Kernel::FS::kOk);
    }

    // sysfs lookup of remaining subdirs and read-only ops
    for (const char* p : {"/sys/class/input", "/sys/class/net", "/sys/class/graphics",
                          "/sys/devices/virtual", "/sys/block", "/sys/fs", "/sys/fs/cgroup"}) {
        Kernel::FS::Dentry* d = nullptr;
        CHECK(Kernel::FS::vfs_namei(p, nullptr, &d) == Kernel::FS::kOk);
        if (d != nullptr) {
            d->release();
        }
    }
    CHECK(Kernel::FS::vfs_unlink("/sys/class") == Kernel::FS::kErofs);
    CHECK(Kernel::FS::vfs_rmdir("/sys/class") == Kernel::FS::kErofs);
    CHECK(Kernel::FS::vfs_rename("/sys/class", "/sys/class2") == Kernel::FS::kErofs);
    CHECK(Kernel::FS::vfs_symlink("target", "/sys/link") == Kernel::FS::kErofs);
    CHECK(Kernel::FS::vfs_link("/sys/class", "/sys/link2") == Kernel::FS::kEperm);
    CHECK(Kernel::FS::vfs_mknod("/sys/node", Kernel::FS::kModeChr | 0666U, 0U) ==
          Kernel::FS::kErofs);
    Kernel::FS::File* sys_f = nullptr;
    CHECK(Kernel::FS::vfs_open("/sys/newfile", Kernel::FS::kOpenCreate | Kernel::FS::kOpenWriteOnly,
                               0644U, &sys_f) == Kernel::FS::kErofs);

    // procfs readdir across /proc, /proc/<pid>, /proc/<pid>/fd + fd readlink
    auto* const proc = Kernel::Process::Process::create(0U);
    REQUIRE(proc != nullptr);
    proc->set_state(Kernel::Process::ProcessState::Running);
    Kernel::Process::Process::set_current(proc);

    Kernel::FS::File* proc_f = nullptr;
    REQUIRE(Kernel::FS::vfs_open("/proc/meminfo", Kernel::FS::kOpenReadOnly, 0U, &proc_f) ==
            Kernel::FS::kOk);
    constexpr int32_t fd_num = 3;
    REQUIRE(proc->fds().install(static_cast<uint32_t>(fd_num), proc_f, 0U));

    for (const char* dir_path : {"/proc", "/proc/self", "/proc/self/fd"}) {
        Kernel::FS::File* dir = nullptr;
        REQUIRE(Kernel::FS::vfs_open(dir_path,
                                     Kernel::FS::kOpenReadOnly | Kernel::FS::kOpenDirectory, 0U,
                                     &dir) == Kernel::FS::kOk);
        Kernel::FS::DirEntryInfo entry{};
        while (Kernel::FS::vfs_readdir(dir, &entry) == 1) {
        }
        CHECK(Kernel::FS::vfs_close(dir) == Kernel::FS::kOk);
    }

    const std::string fd_path =
        "/proc/" + std::to_string(proc->pid()) + "/fd/" + std::to_string(fd_num);
    char link_buf[64]{};
    size_t link_len = 0U;
    CHECK(Kernel::FS::vfs_readlink(fd_path.c_str(), nullptr, link_buf, sizeof(link_buf),
                                   &link_len) == Kernel::FS::kOk);
    CHECK(std::strstr(link_buf, "anon_inode:fd") != nullptr);

    // procfs error and read-only ops
    CHECK(Kernel::FS::procfs_create_sb(nullptr) == Kernel::FS::kEinval);
    CHECK(Kernel::FS::sysfs_create_sb(nullptr) == Kernel::FS::kEinval);
    CHECK(Kernel::FS::vfs_rename("/proc/meminfo", "/proc/m2") == Kernel::FS::kErofs);
    CHECK(Kernel::FS::vfs_rmdir("/proc/self/fd") == Kernel::FS::kErofs);
    CHECK(Kernel::FS::vfs_symlink("x", "/proc/link") == Kernel::FS::kErofs);
    CHECK(Kernel::FS::vfs_link("/proc/meminfo", "/proc/link2") == Kernel::FS::kErofs);
    CHECK(Kernel::FS::vfs_mknod("/proc/node", Kernel::FS::kModeChr | 0666U, 0U) ==
          Kernel::FS::kErofs);
    uint64_t off = 0U;
    CHECK(proc_f->get_f_ops()->write(proc_f, "x", 1U, &off) == Kernel::FS::kErofs);

    proc->fds().close(static_cast<uint32_t>(fd_num));
    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*proc);
}
