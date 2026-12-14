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
