// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "drivers/block/block_device.hpp"
#include "fs/Vfs.hpp"
#include "fs/devfs/devfs.hpp"
#include "fs/ext2/ext2.hpp"
#include "fs/rootfs/rootfs.hpp"
#include "fs/tmpfs/tmpfs.hpp"
#include "hal/cpu.hpp"
#include "hal/platform.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/fs.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>
#include <vector>

namespace {

using namespace Kernel::FS;
using namespace Kernel::Process;
using namespace Kernel::Syscalls;
using namespace Kernel::UAPI;

constexpr uintptr_t kUserPage0 = 0x00400000ULL;
constexpr uintptr_t kUserPage1 = 0x00401000ULL;

class RamBlockDevice final : public Kernel::Drivers::Block::BlockDevice {
  public:
    explicit RamBlockDevice(size_t total_bytes) : m_storage(total_bytes, 0U) {}

    [[nodiscard]] size_t sector_size() const noexcept override { return 512U; }
    [[nodiscard]] uint64_t sector_count() const noexcept override {
        return m_storage.size() / 512U;
    }

    [[nodiscard]] int read_sectors(uint64_t lba, size_t count, void* dst) noexcept override {
        const size_t off = static_cast<size_t>(lba) * 512U;
        const size_t len = count * 512U;
        if (dst == nullptr || off + len > m_storage.size()) {
            return -22;
        }
        std::memcpy(dst, m_storage.data() + off, len);
        return 0;
    }

    [[nodiscard]] int write_sectors(uint64_t lba, size_t count, const void* src) noexcept override {
        const size_t off = static_cast<size_t>(lba) * 512U;
        const size_t len = count * 512U;
        if (src == nullptr || off + len > m_storage.size()) {
            return -22;
        }
        std::memcpy(m_storage.data() + off, src, len);
        return 0;
    }

    [[nodiscard]] uint8_t* raw_data() noexcept { return m_storage.data(); }

  private:
    std::vector<uint8_t> m_storage;
};

void format_ext2_1k(RamBlockDevice& dev) {
    constexpr uint32_t kBlockSize = 1024U;
    constexpr size_t kBlockSizeSz = kBlockSize;
    constexpr uint32_t kTotalBlocks = 1024U;
    constexpr uint32_t kTotalInodes = 128U;
    constexpr uint32_t kBlockBitmapBlk = 3U;
    constexpr uint32_t kInodeBitmapBlk = 4U;
    constexpr uint32_t kInodeTableBlk = 5U;
    constexpr uint32_t kInodeTableBlocks = (kTotalInodes * 128U) / kBlockSize;
    constexpr uint32_t kRootDirBlk = kInodeTableBlk + kInodeTableBlocks;
    constexpr uint32_t kUsedBlocks = kRootDirBlk;

    uint8_t* const img = dev.raw_data();
    std::memset(img, 0, static_cast<size_t>(kTotalBlocks) * kBlockSizeSz);

    Ext2Superblock ext2_sb{};
    ext2_sb.s_inodes_count = kTotalInodes;
    ext2_sb.s_blocks_count = kTotalBlocks;
    ext2_sb.s_free_blocks_count = kTotalBlocks - 1U - kUsedBlocks;
    ext2_sb.s_free_inodes_count = kTotalInodes - 10U;
    ext2_sb.s_first_data_block = 1U;
    ext2_sb.s_log_block_size = 0U;
    ext2_sb.s_log_frag_size = 0U;
    ext2_sb.s_blocks_per_group = kTotalBlocks;
    ext2_sb.s_frags_per_group = kTotalBlocks;
    ext2_sb.s_inodes_per_group = kTotalInodes;
    ext2_sb.s_magic = kExt2SuperMagic;
    ext2_sb.s_state = 1U;
    ext2_sb.s_rev_level = 1U;
    ext2_sb.s_first_ino = 11U;
    ext2_sb.s_inode_size = 128U;
    std::memcpy(img + 1024U, &ext2_sb, sizeof(ext2_sb));

    Ext2BlockGroupDesc bgd{};
    bgd.bg_block_bitmap = kBlockBitmapBlk;
    bgd.bg_inode_bitmap = kInodeBitmapBlk;
    bgd.bg_inode_table = kInodeTableBlk;
    bgd.bg_free_blocks_count = static_cast<uint16_t>(ext2_sb.s_free_blocks_count);
    bgd.bg_free_inodes_count = static_cast<uint16_t>(ext2_sb.s_free_inodes_count);
    bgd.bg_used_dirs_count = 1U;
    std::memcpy(img + (size_t{2U} * kBlockSizeSz), &bgd, sizeof(bgd));

    uint8_t* const bmap = img + (static_cast<size_t>(kBlockBitmapBlk) * kBlockSizeSz);
    for (uint32_t bit = 0U; bit < kUsedBlocks; ++bit) {
        bmap[bit / 8U] |= static_cast<uint8_t>(1U << (bit % 8U));
    }

    uint8_t* const imap = img + (static_cast<size_t>(kInodeBitmapBlk) * kBlockSizeSz);
    for (uint32_t bit = 0U; bit < 10U; ++bit) {
        imap[bit / 8U] |= static_cast<uint8_t>(1U << (bit % 8U));
    }

    Ext2DiskInode root_ino{};
    root_ino.i_mode = static_cast<uint16_t>(kModeDir | 0755U);
    root_ino.i_size = kBlockSize;
    root_ino.i_links_count = 2U;
    root_ino.i_blocks = kBlockSize / 512U;
    root_ino.i_block[0] = kRootDirBlk;
    std::memcpy(img + (static_cast<size_t>(kInodeTableBlk) * kBlockSizeSz) + sizeof(Ext2DiskInode),
                &root_ino, sizeof(root_ino));

    uint8_t* const rdir = img + (static_cast<size_t>(kRootDirBlk) * kBlockSizeSz);
    Ext2DirEntry2 dot{
        .inode = kExt2RootIno,
        .rec_len = 12U,
        .name_len = 1U,
        .file_type = kExt2FtDir,
    };
    std::memcpy(rdir, &dot, sizeof(dot));
    rdir[sizeof(dot)] = '.';

    Ext2DirEntry2 dotdot{
        .inode = kExt2RootIno,
        .rec_len = static_cast<uint16_t>(kBlockSize - 12U),
        .name_len = 2U,
        .file_type = kExt2FtDir,
    };
    std::memcpy(rdir + 12U, &dotdot, sizeof(dotdot));
    rdir[12U + sizeof(dotdot)] = '.';
    rdir[12U + sizeof(dotdot) + 1U] = '.';
}

void init_ext_meta_env() noexcept {
    HostTest::reset_host_hal();
    HAL::get_mmu().activate();
    HAL::get_cpu().enable_interrupts();

    Kernel::Boot::MemoryMap mem_map{};
    mem_map.regions[0] = Kernel::Boot::MemoryRegion{
        .base_paddr = HostTest::SIM_RAM_BASE,
        .size = HostTest::SIM_RAM_SIZE,
    };
    mem_map.count = 1U;
    mem_map.min_paddr = HostTest::SIM_RAM_BASE;
    mem_map.max_paddr = HostTest::SIM_RAM_BASE + HostTest::SIM_RAM_SIZE;
    mem_map.total_usable_bytes = HostTest::SIM_RAM_SIZE;

    Kernel::MM::pfa_init(mem_map, HostTest::SIM_RAM_BASE,
                         HostTest::SIM_RAM_BASE + HostTest::SIM_PAGE_SIZE, 0U, 0U, 0U, 0U, nullptr);
    Kernel::MM::heap_init();

    vfs_reset();
    rootfs_reset();
    devfs_reset();
    tmpfs_reset();
    ext2_reset();
    REQUIRE(rootfs_mount_cpio(nullptr, 0U) == kOk);
    REQUIRE(devfs_init_and_mount() == kOk);
    REQUIRE(tmpfs_init_and_mount() == kOk);

    Kernel::Scheduler::init();
}

struct ScopedProc final {
    Process* proc{nullptr};
    explicit ScopedProc(uint32_t ppid = 0U) noexcept : proc(Process::create(ppid)) {
        if (proc != nullptr) {
            auto as_res = Kernel::MM::AddressSpace::create();
            if (as_res.is_ok()) {
                proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
            }
        }
    }
    ~ScopedProc() noexcept {
        Process::set_current(nullptr);
        if (proc != nullptr) {
            Process::destroy(*proc);
            proc = nullptr;
        }
    }
    ScopedProc(const ScopedProc&) = delete;
    ScopedProc& operator=(const ScopedProc&) = delete;
    ScopedProc(ScopedProc&&) = delete;
    ScopedProc& operator=(ScopedProc&&) = delete;
};

uintptr_t map_rw_user_page(Process& proc, uintptr_t vaddr) noexcept {
    const uintptr_t frame = Kernel::MM::alloc_frame();
    REQUIRE(frame != 0U);
    REQUIRE(proc.address_space().map_user_page(
        vaddr, frame, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));
    return vaddr;
}

void write_cstr(Process& proc, uintptr_t uaddr, const char* str) noexcept {
    REQUIRE(Kernel::MM::copy_to_user(proc.address_space(), uaddr, str, std::strlen(str) + 1U) == 0);
}

void run_ns_leak_cycle() noexcept {
    ScopedProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const uintptr_t frame = Kernel::MM::alloc_frame();
    REQUIRE(frame != 0U);
    REQUIRE(sp.proc->address_space().map_user_page(
        kUserPage0, frame, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));

    const uintptr_t p_target = kUserPage0;
    const uintptr_t p_link = kUserPage0 + 64U;
    const uintptr_t p_hard = kUserPage0 + 128U;
    const uintptr_t p_fifo = kUserPage0 + 192U;
    const uintptr_t p_stx = kUserPage0 + 256U;
    const uintptr_t p_stfs = kUserPage0 + 576U;

    write_cstr(*sp.proc, p_target, "/tmp/ns_orig.txt");
    write_cstr(*sp.proc, p_link, "/tmp/ns_sym");
    write_cstr(*sp.proc, p_hard, "/tmp/ns_hard.txt");
    write_cstr(*sp.proc, p_fifo, "/tmp/ns_fifo");

    const int64_t fd = sys_openat(AT_FDCWD, p_target, O_CREAT | O_RDWR, 0644U);
    REQUIRE(fd >= 0);
    CHECK(sys_close(static_cast<uint64_t>(fd)) == 0);

    CHECK(sys_symlinkat(p_target, AT_FDCWD, p_link) == 0);
    CHECK(sys_linkat(AT_FDCWD, p_target, AT_FDCWD, p_hard, 0ULL) == 0);
    CHECK(sys_mknodat(AT_FDCWD, p_fifo, kModeFifo | 0600U, 0ULL) == 0);
    CHECK(sys_statx(AT_FDCWD, p_link, AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS, p_stx) == 0);
    CHECK(sys_statfs(p_target, p_stfs) == 0);

    CHECK(sys_unlinkat(AT_FDCWD, p_fifo, 0ULL) == 0);
    CHECK(sys_unlinkat(AT_FDCWD, p_hard, 0ULL) == 0);
    CHECK(sys_unlinkat(AT_FDCWD, p_link, 0ULL) == 0);
    CHECK(sys_unlinkat(AT_FDCWD, p_target, 0ULL) == 0);

    (void)sp.proc->address_space().unmap_user_page(kUserPage0);
    Kernel::MM::free_frame(frame);
}

} // namespace

TEST_CASE("statx statfs UAPI structs match Linux AArch64 LP64 ABI", "[fs][uapi][abi]") {
    CHECK(sizeof(linux_statx_timestamp) == 16U);
    CHECK(sizeof(linux_statx) == 256U);
    CHECK(sizeof(linux_statfs) == 120U);
}

TEST_CASE("symlinkat linkat mknodat statx and statfs work on tmpfs rootfs and devfs",
          "[fs][syscalls][tmpfs][rootfs][devfs]") {
    init_ext_meta_env();
    ScopedProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const uintptr_t p0 = map_rw_user_page(*sp.proc, kUserPage0);
    const uintptr_t p1 = map_rw_user_page(*sp.proc, kUserPage1);

    const uintptr_t u_orig = p0;
    const uintptr_t u_sym = p0 + 64U;
    const uintptr_t u_hard = p0 + 128U;
    const uintptr_t u_subdir = p0 + 192U;
    const uintptr_t u_subdir_hard = p0 + 256U;
    const uintptr_t u_fifo = p0 + 320U;
    const uintptr_t u_sock = p0 + 384U;
    const uintptr_t u_reg = p0 + 448U;
    const uintptr_t u_chr = p0 + 512U;
    const uintptr_t u_ro = p0 + 576U;
    const uintptr_t u_dev = p0 + 640U;
    const uintptr_t u_empty = p0 + 704U;

    const uintptr_t u_rlbuf = p1;
    const uintptr_t u_stx = p1 + 256U;
    const uintptr_t u_stfs = p1 + 600U;

    write_cstr(*sp.proc, u_orig, "/tmp/orig.txt");
    write_cstr(*sp.proc, u_sym, "/tmp/sym_orig");
    write_cstr(*sp.proc, u_hard, "/tmp/hard_orig.txt");
    write_cstr(*sp.proc, u_subdir, "/tmp/subdir");
    write_cstr(*sp.proc, u_subdir_hard, "/tmp/subdir_hard");
    write_cstr(*sp.proc, u_fifo, "/tmp/my_fifo");
    write_cstr(*sp.proc, u_sock, "/tmp/my_sock");
    write_cstr(*sp.proc, u_reg, "/tmp/my_reg");
    write_cstr(*sp.proc, u_chr, "/tmp/my_chr");
    write_cstr(*sp.proc, u_ro, "/ro_link");
    write_cstr(*sp.proc, u_dev, "/dev/bad_node");
    write_cstr(*sp.proc, u_empty, "");

    const int64_t fd = sys_openat(AT_FDCWD, u_orig, O_CREAT | O_RDWR, 0644U);
    REQUIRE(fd >= 0);
    const uintptr_t u_data = p1 + 800U;
    write_cstr(*sp.proc, u_data, "payload!");
    REQUIRE(sys_write(static_cast<uint64_t>(fd), u_data, 8U) == 8);

    // symlinkat + readlinkat
    CHECK(sys_symlinkat(u_orig, AT_FDCWD, u_sym) == 0);
    CHECK(sys_symlinkat(u_orig, AT_FDCWD, u_sym) == ERR_EEXIST);
    const int64_t rlen = sys_readlinkat(AT_FDCWD, u_sym, u_rlbuf, 128U);
    REQUIRE(rlen == 13);
    std::array<char, 32> rbuf{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), rbuf.data(), u_rlbuf, 13U) == 0);
    CHECK(std::memcmp(rbuf.data(), "/tmp/orig.txt", 13U) == 0);

    // statx: AT_SYMLINK_NOFOLLOW vs follow vs AT_EMPTY_PATH
    CHECK(sys_statx(AT_FDCWD, u_sym, AT_SYMLINK_NOFOLLOW, STATX_BASIC_STATS, u_stx) == 0);
    linux_statx stx{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &stx, u_stx, sizeof(stx)) == 0);
    CHECK((stx.stx_mask & STATX_BASIC_STATS) == STATX_BASIC_STATS);
    CHECK((stx.stx_mode & kModeTypeMask) == kModeLnk);
    CHECK(stx.stx_size == 13U);

    CHECK(sys_statx(AT_FDCWD, u_sym, 0ULL, STATX_BASIC_STATS, u_stx) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &stx, u_stx, sizeof(stx)) == 0);
    CHECK((stx.stx_mode & kModeTypeMask) == kModeReg);
    CHECK(stx.stx_size == 8U);
    const uint64_t orig_ino = stx.stx_ino;

    CHECK(sys_statx(static_cast<int32_t>(fd), u_empty, AT_EMPTY_PATH, STATX_BASIC_STATS, u_stx) ==
          0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &stx, u_stx, sizeof(stx)) == 0);
    CHECK(stx.stx_ino == orig_ino);
    CHECK(stx.stx_size == 8U);
    CHECK(sys_statx(AT_FDCWD, u_orig, 0x80000ULL, STATX_BASIC_STATS, u_stx) == ERR_EINVAL);

    // linkat: increments nlink, rejects directory hardlinks (-EPERM), supports AT_SYMLINK_FOLLOW
    CHECK(sys_linkat(AT_FDCWD, u_orig, AT_FDCWD, u_hard, 0ULL) == 0);
    CHECK(sys_statx(AT_FDCWD, u_orig, 0ULL, STATX_BASIC_STATS, u_stx) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &stx, u_stx, sizeof(stx)) == 0);
    CHECK(stx.stx_nlink == 2U);

    CHECK(sys_mkdirat(AT_FDCWD, u_subdir, 0755U) == 0);
    CHECK(sys_linkat(AT_FDCWD, u_subdir, AT_FDCWD, u_subdir_hard, 0ULL) == ERR_EPERM);

    // mknodat: S_IFREG, S_IFIFO, S_IFSOCK, collisions, unsupported types, ROFS/devfs
    CHECK(sys_mknodat(AT_FDCWD, u_reg, kModeReg | 0644U, 0ULL) == 0);
    CHECK(sys_mknodat(AT_FDCWD, u_fifo, kModeFifo | 0644U, 0ULL) == 0);
    CHECK(sys_mknodat(AT_FDCWD, u_sock, kModeSock | 0644U, 0ULL) == 0);
    CHECK(sys_mknodat(AT_FDCWD, u_fifo, kModeFifo | 0644U, 0ULL) == ERR_EEXIST);
    CHECK(sys_mknodat(AT_FDCWD, u_chr, kModeChr | 0644U, 0x0103ULL) == ERR_EPERM);

    CHECK(sys_statx(AT_FDCWD, u_fifo, 0ULL, STATX_BASIC_STATS, u_stx) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &stx, u_stx, sizeof(stx)) == 0);
    CHECK((stx.stx_mode & kModeTypeMask) == kModeFifo);

    // rootfs (read-only) & devfs rejections
    CHECK(sys_symlinkat(u_orig, AT_FDCWD, u_ro) == ERR_EROFS);
    CHECK(sys_mknodat(AT_FDCWD, u_ro, kModeFifo | 0644U, 0ULL) == ERR_EROFS);
    CHECK(sys_symlinkat(u_orig, AT_FDCWD, u_dev) == ERR_EPERM);
    CHECK(sys_mknodat(AT_FDCWD, u_dev, kModeFifo | 0644U, 0ULL) == ERR_EPERM);

    // statfs & fstatfs on tmpfs, rootfs, devfs
    linux_statfs stfs{};
    CHECK(sys_statfs(u_orig, u_stfs) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &stfs, u_stfs, sizeof(stfs)) == 0);
    CHECK(stfs.f_type == TMPFS_MAGIC);
    CHECK(stfs.f_bsize == 4096);

    CHECK(sys_fstatfs(static_cast<uint64_t>(fd), u_stfs) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &stfs, u_stfs, sizeof(stfs)) == 0);
    CHECK(stfs.f_type == TMPFS_MAGIC);

    const uintptr_t u_root = p0 + 768U;
    const uintptr_t u_devdir = p0 + 832U;
    write_cstr(*sp.proc, u_root, "/");
    write_cstr(*sp.proc, u_devdir, "/dev");
    CHECK(sys_statfs(u_root, u_stfs) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &stfs, u_stfs, sizeof(stfs)) == 0);
    CHECK(stfs.f_type == RAMFS_MAGIC);

    CHECK(sys_statfs(u_devdir, u_stfs) == 0);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &stfs, u_stfs, sizeof(stfs)) == 0);
    CHECK(stfs.f_type == TMPFS_MAGIC);

    CHECK(sys_close(static_cast<uint64_t>(fd)) == 0);
}

TEST_CASE("ext2 supports symlinkat linkat mknodat statfs and cross-mount EXDEV",
          "[fs][syscalls][ext2]") {
    init_ext_meta_env();
    RamBlockDevice dev(size_t{1024U} * 1024U);
    format_ext2_1k(dev);

    REQUIRE(vfs_mkdir("/tmp/mnt", 0755U) == kOk);
    REQUIRE(ext2_mount(&dev, "/tmp/mnt") == kOk);

    ScopedProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const uintptr_t p0 = map_rw_user_page(*sp.proc, kUserPage0);
    const uintptr_t p1 = map_rw_user_page(*sp.proc, kUserPage1);

    const uintptr_t u_ext_file = p0;
    const uintptr_t u_ext_sym = p0 + 64U;
    const uintptr_t u_ext_long_sym = p0 + 128U;
    const uintptr_t u_long_target = p0 + 192U;
    const uintptr_t u_ext_hard = p0 + 384U;
    const uintptr_t u_tmp_file = p0 + 448U;
    const uintptr_t u_ext_fifo = p0 + 512U;
    const uintptr_t u_rlbuf = p1;
    const uintptr_t u_stx = p1 + 256U;
    const uintptr_t u_stfs = p1 + 600U;

    write_cstr(*sp.proc, u_ext_file, "/tmp/mnt/e_file.txt");
    write_cstr(*sp.proc, u_ext_sym, "/tmp/mnt/e_sym");
    write_cstr(*sp.proc, u_ext_long_sym, "/tmp/mnt/e_long_sym");
    write_cstr(*sp.proc, u_long_target,
               "/tmp/mnt/very_long_symlink_target_name_exceeding_sixty_bytes_inline_limit_12345");
    write_cstr(*sp.proc, u_ext_hard, "/tmp/mnt/e_hard.txt");
    write_cstr(*sp.proc, u_tmp_file, "/tmp/cross.txt");
    write_cstr(*sp.proc, u_ext_fifo, "/tmp/mnt/e_fifo");

    const int64_t efd = sys_openat(AT_FDCWD, u_ext_file, O_CREAT | O_RDWR, 0644U);
    REQUIRE(efd >= 0);
    CHECK(sys_close(static_cast<uint64_t>(efd)) == 0);

    // Fast symlink + readlinkat
    CHECK(sys_symlinkat(u_ext_file, AT_FDCWD, u_ext_sym) == 0);
    CHECK(sys_readlinkat(AT_FDCWD, u_ext_sym, u_rlbuf, 128U) == 19);

    // Slow symlink (> 60 bytes) + readlinkat
    const size_t long_len = std::strlen(
        "/tmp/mnt/very_long_symlink_target_name_exceeding_sixty_bytes_inline_limit_12345");
    CHECK(sys_symlinkat(u_long_target, AT_FDCWD, u_ext_long_sym) == 0);
    CHECK(sys_readlinkat(AT_FDCWD, u_ext_long_sym, u_rlbuf, 256U) ==
          static_cast<int64_t>(long_len));

    // Hardlink on ext2 + cross-mount EXDEV
    CHECK(sys_linkat(AT_FDCWD, u_ext_file, AT_FDCWD, u_ext_hard, 0ULL) == 0);
    CHECK(sys_statx(AT_FDCWD, u_ext_file, 0ULL, STATX_BASIC_STATS, u_stx) == 0);
    linux_statx stx{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &stx, u_stx, sizeof(stx)) == 0);
    CHECK(stx.stx_nlink == 2U);

    CHECK(sys_linkat(AT_FDCWD, u_ext_file, AT_FDCWD, u_tmp_file, 0ULL) == ERR_EXDEV);

    // mknodat on ext2
    CHECK(sys_mknodat(AT_FDCWD, u_ext_fifo, kModeFifo | 0644U, 0ULL) == 0);

    // statfs on ext2
    CHECK(sys_statfs(u_ext_file, u_stfs) == 0);
    linux_statfs stfs{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &stfs, u_stfs, sizeof(stfs)) == 0);
    CHECK(stfs.f_type == EXT2_SUPER_MAGIC);
    CHECK(stfs.f_bsize == 1024);
    CHECK(stfs.f_blocks == 1024U);
    CHECK(stfs.f_files == 128U);
    CHECK(stfs.f_ffree > 0U);
}

TEST_CASE("namespace operations leak zero physical frames or VFS objects",
          "[fs][syscalls][leaks]") {
    init_ext_meta_env();

    run_ns_leak_cycle();
    const uint64_t base_free = Kernel::MM::pfa_free_pages_count();
    const VfsStats base_vfs = vfs_stats();

    for (size_t i = 0U; i < 3U; ++i) {
        run_ns_leak_cycle();
        CHECK(Kernel::MM::pfa_free_pages_count() == base_free);
        const VfsStats cur_vfs = vfs_stats();
        CHECK(cur_vfs.active_inodes == base_vfs.active_inodes);
        CHECK(cur_vfs.active_dentries == base_vfs.active_dentries);
    }
}
