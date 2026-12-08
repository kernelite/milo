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
constexpr uintptr_t kUserPage2 = 0x00402000ULL;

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

void init_transfer_env() noexcept {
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

void run_transfer_leak_cycle() noexcept {
    ScopedProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const uintptr_t frame = Kernel::MM::alloc_frame();
    REQUIRE(frame != 0U);
    REQUIRE(sp.proc->address_space().map_user_page(
        kUserPage0, frame, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));

    const uintptr_t u_src = kUserPage0;
    const uintptr_t u_dst = kUserPage0 + 64U;
    const uintptr_t u_data = kUserPage0 + 128U;
    write_cstr(*sp.proc, u_src, "/tmp/lk_src.bin");
    write_cstr(*sp.proc, u_dst, "/tmp/lk_dst.bin");
    write_cstr(*sp.proc, u_data, "cycle_data");

    const int64_t sfd = sys_openat(AT_FDCWD, u_src, O_CREAT | O_RDWR, 0644U);
    const int64_t dfd = sys_openat(AT_FDCWD, u_dst, O_CREAT | O_RDWR, 0644U);
    REQUIRE(sfd >= 0);
    REQUIRE(dfd >= 0);
    CHECK(sys_fallocate(static_cast<uint64_t>(sfd), 0U, 0, 8192) == 0);
    CHECK(sys_pwrite64(static_cast<uint64_t>(sfd), u_data, 10U, 0) == 10);
    CHECK(sys_flock(static_cast<uint64_t>(sfd), LOCK_EX) == 0);
    CHECK(sys_copy_file_range(static_cast<uint64_t>(sfd), 0U, static_cast<uint64_t>(dfd), 0U, 10U,
                              0U) == 10);
    CHECK(sys_close(static_cast<uint64_t>(sfd)) == 0);
    CHECK(sys_close(static_cast<uint64_t>(dfd)) == 0);
    CHECK(sys_unlinkat(AT_FDCWD, u_src, 0ULL) == 0);
    CHECK(sys_unlinkat(AT_FDCWD, u_dst, 0ULL) == 0);

    (void)sp.proc->address_space().unmap_user_page(kUserPage0);
    Kernel::MM::free_frame(frame);
}

} // namespace

TEST_CASE("sendfile copy_file_range and splice transfer multi-page data accurately",
          "[fs][syscalls][sendfile][copy_file_range][splice]") {
    init_transfer_env();
    ScopedProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const uintptr_t p0 = map_rw_user_page(*sp.proc, kUserPage0);
    const uintptr_t p1 = map_rw_user_page(*sp.proc, kUserPage1);
    const uintptr_t p2 = map_rw_user_page(*sp.proc, kUserPage2);

    const uintptr_t u_src = p0;
    const uintptr_t u_sf_dst = p0 + 64U;
    const uintptr_t u_cfr_dst = p0 + 128U;
    const uintptr_t u_sp_dst = p0 + 192U;
    const uintptr_t u_off_in = p0 + 256U;
    const uintptr_t u_off_out = p0 + 264U;
    const uintptr_t u_pipes = p0 + 288U;

    write_cstr(*sp.proc, u_src, "/tmp/tf_src.bin");
    write_cstr(*sp.proc, u_sf_dst, "/tmp/tf_sf.bin");
    write_cstr(*sp.proc, u_cfr_dst, "/tmp/tf_cfr.bin");
    write_cstr(*sp.proc, u_sp_dst, "/tmp/tf_sp.bin");

    const int64_t sfd = sys_openat(AT_FDCWD, u_src, O_CREAT | O_RDWR, 0644U);
    const int64_t sf_dfd = sys_openat(AT_FDCWD, u_sf_dst, O_CREAT | O_RDWR, 0644U);
    const int64_t cfr_dfd = sys_openat(AT_FDCWD, u_cfr_dst, O_CREAT | O_RDWR, 0644U);
    const int64_t sp_dfd = sys_openat(AT_FDCWD, u_sp_dst, O_CREAT | O_RDWR, 0644U);
    REQUIRE(sfd >= 0);
    REQUIRE(sf_dfd >= 0);
    REQUIRE(cfr_dfd >= 0);
    REQUIRE(sp_dfd >= 0);

    // Populate 6000 bytes (> 1 page) in source
    constexpr size_t kTotalBytes = 6000U;
    std::array<uint8_t, 4096> chunk{};
    for (size_t i = 0U; i < 4096U; ++i) {
        chunk[i] = static_cast<uint8_t>((i * 7U + 3U) & 0xFFU);
    }
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), p1, chunk.data(), 4096U) == 0);
    REQUIRE(sys_write(static_cast<uint64_t>(sfd), p1, 4096U) == 4096);
    REQUIRE(sys_write(static_cast<uint64_t>(sfd), p1, kTotalBytes - 4096U) ==
            static_cast<int64_t>(kTotalBytes - 4096U));
    CHECK(sys_lseek(static_cast<uint64_t>(sfd), 123, SEEK_SET) == 123);

    // sendfile with explicit off_in leaves open offset (123) untouched
    int64_t off_in = 100;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), u_off_in, &off_in, sizeof(off_in)) ==
            0);
    CHECK(sys_sendfile(static_cast<uint64_t>(sf_dfd), static_cast<uint64_t>(sfd), u_off_in,
                       kTotalBytes - 100U) == static_cast<int64_t>(kTotalBytes - 100U));
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), &off_in, u_off_in,
                                       sizeof(off_in)) == 0);
    CHECK(off_in == static_cast<int64_t>(kTotalBytes));
    CHECK(sys_lseek(static_cast<uint64_t>(sfd), 0, SEEK_CUR) == 123);

    // copy_file_range with explicit off_in and off_out
    off_in = 0;
    int64_t off_out = 16;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), u_off_in, &off_in, sizeof(off_in)) ==
            0);
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), u_off_out, &off_out,
                                     sizeof(off_out)) == 0);
    CHECK(sys_copy_file_range(static_cast<uint64_t>(sfd), u_off_in, static_cast<uint64_t>(cfr_dfd),
                              u_off_out, kTotalBytes, 0U) == static_cast<int64_t>(kTotalBytes));
    CHECK(sys_lseek(static_cast<uint64_t>(sfd), 0, SEEK_CUR) == 123);
    CHECK(sys_lseek(static_cast<uint64_t>(cfr_dfd), 0, SEEK_CUR) == 0);
    CHECK(sys_copy_file_range(static_cast<uint64_t>(sfd), 0U, static_cast<uint64_t>(cfr_dfd), 0U,
                              10U, 1U) == ERR_EINVAL);

    // Verify copied bytes at offset 16 + 4096
    CHECK(sys_pread64(static_cast<uint64_t>(cfr_dfd), p2, 64U, 16 + 4096) == 64);
    std::array<uint8_t, 64> verify_buf{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), verify_buf.data(), p2, 64U) == 0);
    CHECK(std::memcmp(verify_buf.data(), chunk.data(), 64U) == 0);

    // splice: requires at least one pipe FD, handles SPLICE_F_NONBLOCK
    CHECK(sys_splice(static_cast<uint64_t>(sfd), 0U, static_cast<uint64_t>(sp_dfd), 0U, 100U, 0U) ==
          ERR_EINVAL);

    REQUIRE(sys_pipe2(u_pipes, 0U) == 0);
    std::array<int32_t, 2> pfds{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), pfds.data(), u_pipes,
                                       sizeof(pfds)) == 0);

    CHECK(sys_splice(static_cast<uint64_t>(pfds[0]), 0U, static_cast<uint64_t>(sp_dfd), 0U, 100U,
                     SPLICE_F_NONBLOCK) == ERR_EAGAIN);
    CHECK(sys_splice(static_cast<uint64_t>(pfds[0]), u_off_in, static_cast<uint64_t>(sp_dfd), 0U,
                     100U, 0U) == ERR_ESPIPE);
    CHECK(sys_sendfile(static_cast<uint64_t>(sp_dfd), static_cast<uint64_t>(pfds[0]), 0U, 100U) ==
          ERR_EINVAL);

    off_in = 0;
    REQUIRE(Kernel::MM::copy_to_user(sp.proc->address_space(), u_off_in, &off_in, sizeof(off_in)) ==
            0);
    CHECK(sys_splice(static_cast<uint64_t>(sfd), u_off_in, static_cast<uint64_t>(pfds[1]), 0U, 256U,
                     0U) == 256);
    CHECK(sys_splice(static_cast<uint64_t>(pfds[0]), 0U, static_cast<uint64_t>(sp_dfd), 0U, 256U,
                     0U) == 256);
    CHECK(sys_pread64(static_cast<uint64_t>(sp_dfd), p2, 64U, 0) == 64);
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), verify_buf.data(), p2, 64U) == 0);
    CHECK(std::memcmp(verify_buf.data(), chunk.data(), 64U) == 0);

    CHECK(sys_close(static_cast<uint64_t>(pfds[0])) == 0);
    CHECK(sys_close(static_cast<uint64_t>(pfds[1])) == 0);
    CHECK(sys_close(static_cast<uint64_t>(sp_dfd)) == 0);
    CHECK(sys_close(static_cast<uint64_t>(cfr_dfd)) == 0);
    CHECK(sys_close(static_cast<uint64_t>(sf_dfd)) == 0);
    CHECK(sys_close(static_cast<uint64_t>(sfd)) == 0);
}

TEST_CASE("flock enforces shared exclusive conflicts and releases on final close",
          "[fs][syscalls][flock]") {
    init_transfer_env();
    ScopedProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const uintptr_t p0 = map_rw_user_page(*sp.proc, kUserPage0);
    write_cstr(*sp.proc, p0, "/tmp/flock.bin");

    const int64_t fd1 = sys_openat(AT_FDCWD, p0, O_CREAT | O_RDWR, 0644U);
    const int64_t fd2 = sys_openat(AT_FDCWD, p0, O_RDWR, 0644U);
    REQUIRE(fd1 >= 0);
    REQUIRE(fd2 >= 0);
    const auto ufd1 = static_cast<uint64_t>(fd1);
    const auto ufd2 = static_cast<uint64_t>(fd2);

    // Multiple shared locks succeed
    CHECK(sys_flock(ufd1, LOCK_SH) == 0);
    CHECK(sys_flock(ufd2, LOCK_SH) == 0);
    CHECK(sys_flock(ufd1, LOCK_EX | LOCK_NB) == ERR_EAGAIN);

    // Release fd2 -> fd1 can upgrade to exclusive
    CHECK(sys_flock(ufd2, LOCK_UN) == 0);
    CHECK(sys_flock(ufd1, LOCK_EX | LOCK_NB) == 0);
    CHECK(sys_flock(ufd2, LOCK_SH | LOCK_NB) == ERR_EAGAIN);
    CHECK(sys_flock(ufd2, LOCK_EX | LOCK_NB) == ERR_EAGAIN);

    // Closing fd1 automatically releases lock so fd2 can acquire LOCK_EX
    CHECK(sys_close(ufd1) == 0);
    CHECK(sys_flock(ufd2, LOCK_EX | LOCK_NB) == 0);

    // Invalid operations / bad FD
    CHECK(sys_flock(ufd2, 0U) == ERR_EINVAL);
    CHECK(sys_flock(999U, LOCK_SH) == ERR_EBADF);
    CHECK(sys_close(ufd2) == 0);
}

TEST_CASE("fallocate sync syncfs and xattr boundaries work across tmpfs and ext2",
          "[fs][syscalls][fallocate][sync][xattr]") {
    init_transfer_env();
    RamBlockDevice dev(size_t{1024U} * 1024U);
    format_ext2_1k(dev);
    REQUIRE(vfs_mkdir("/tmp/mnt", 0755U) == kOk);
    REQUIRE(ext2_mount(&dev, "/tmp/mnt") == kOk);

    ScopedProc sp;
    REQUIRE(sp.proc != nullptr);
    Process::set_current(sp.proc);

    const uintptr_t p0 = map_rw_user_page(*sp.proc, kUserPage0);
    const uintptr_t u_tmp = p0;
    const uintptr_t u_ext = p0 + 64U;
    const uintptr_t u_missing = p0 + 128U;
    const uintptr_t u_xname = p0 + 192U;
    const uintptr_t u_buf = p0 + 256U;
    write_cstr(*sp.proc, u_tmp, "/tmp/alloc.bin");
    write_cstr(*sp.proc, u_ext, "/tmp/mnt/alloc.bin");
    write_cstr(*sp.proc, u_missing, "/tmp/no_such_file");
    write_cstr(*sp.proc, u_xname, "user.test");
    write_cstr(*sp.proc, u_buf, "ABCD");

    // tmpfs fallocate
    const int64_t tfd = sys_openat(AT_FDCWD, u_tmp, O_CREAT | O_RDWR, 0644U);
    REQUIRE(tfd >= 0);
    REQUIRE(sys_write(static_cast<uint64_t>(tfd), u_buf, 4U) == 4);
    CHECK(sys_fallocate(static_cast<uint64_t>(tfd), 0U, 0, 8192) == 0);
    CHECK(sys_lseek(static_cast<uint64_t>(tfd), 0, SEEK_END) == 8192);
    CHECK(sys_fallocate(static_cast<uint64_t>(tfd), FALLOC_FL_KEEP_SIZE, 8192, 4096) == 0);
    CHECK(sys_lseek(static_cast<uint64_t>(tfd), 0, SEEK_END) == 8192);
    CHECK(sys_fallocate(static_cast<uint64_t>(tfd), FALLOC_FL_PUNCH_HOLE, 0, 4096) ==
          ERR_EOPNOTSUPP);
    CHECK(sys_fallocate(static_cast<uint64_t>(tfd), FALLOC_FL_COLLAPSE_RANGE, 0, 4096) ==
          ERR_EOPNOTSUPP);
    CHECK(sys_pread64(static_cast<uint64_t>(tfd), u_buf + 64U, 4U, 0) == 4);
    std::array<char, 4> hdr{};
    REQUIRE(Kernel::MM::copy_from_user(sp.proc->address_space(), hdr.data(), u_buf + 64U, 4U) == 0);
    CHECK(std::memcmp(hdr.data(), "ABCD", 4U) == 0);

    // ext2 fallocate + syncfs + sync
    const int64_t efd = sys_openat(AT_FDCWD, u_ext, O_CREAT | O_RDWR, 0644U);
    REQUIRE(efd >= 0);
    REQUIRE(sys_write(static_cast<uint64_t>(efd), u_buf, 4U) == 4);
    CHECK(sys_fallocate(static_cast<uint64_t>(efd), 0U, 0, 2048) == 0);
    CHECK(sys_lseek(static_cast<uint64_t>(efd), 0, SEEK_END) == 2048);
    CHECK(sys_fallocate(static_cast<uint64_t>(efd), FALLOC_FL_KEEP_SIZE, 2048, 1024) == 0);
    CHECK(sys_lseek(static_cast<uint64_t>(efd), 0, SEEK_END) == 2048);
    CHECK(sys_syncfs(static_cast<uint64_t>(efd)) == 0);
    CHECK(sys_syncfs(static_cast<uint64_t>(tfd)) == 0);
    CHECK(sys_syncfs(999U) == ERR_EBADF);
    CHECK(sys_sync() == 0);

    // *xattr boundaries
    CHECK(sys_setxattr(u_tmp, u_xname, u_buf, 4U, 0) == ERR_EOPNOTSUPP);
    CHECK(sys_lsetxattr(u_tmp, u_xname, u_buf, 4U, 0) == ERR_EOPNOTSUPP);
    CHECK(sys_fsetxattr(static_cast<uint64_t>(tfd), u_xname, u_buf, 4U, 0) == ERR_EOPNOTSUPP);
    CHECK(sys_getxattr(u_tmp, u_xname, u_buf, 4U) == ERR_EOPNOTSUPP);
    CHECK(sys_lgetxattr(u_tmp, u_xname, u_buf, 4U) == ERR_EOPNOTSUPP);
    CHECK(sys_fgetxattr(static_cast<uint64_t>(tfd), u_xname, u_buf, 4U) == ERR_EOPNOTSUPP);
    CHECK(sys_listxattr(u_tmp, u_buf, 64U) == ERR_EOPNOTSUPP);
    CHECK(sys_llistxattr(u_tmp, u_buf, 64U) == ERR_EOPNOTSUPP);
    CHECK(sys_flistxattr(static_cast<uint64_t>(tfd), u_buf, 64U) == ERR_EOPNOTSUPP);
    CHECK(sys_removexattr(u_tmp, u_xname) == ERR_EOPNOTSUPP);
    CHECK(sys_lremovexattr(u_tmp, u_xname) == ERR_EOPNOTSUPP);
    CHECK(sys_fremovexattr(static_cast<uint64_t>(tfd), u_xname) == ERR_EOPNOTSUPP);

    CHECK(sys_getxattr(u_missing, u_xname, u_buf, 4U) == ERR_ENOENT);
    CHECK(sys_fgetxattr(999U, u_xname, u_buf, 4U) == ERR_EBADF);
    CHECK(sys_setxattr(0U, u_xname, u_buf, 4U, 0) == ERR_EFAULT);
    CHECK(sys_setxattr(u_tmp, 0U, u_buf, 4U, 0) == ERR_EFAULT);

    CHECK(sys_close(static_cast<uint64_t>(efd)) == 0);
    CHECK(sys_close(static_cast<uint64_t>(tfd)) == 0);
}

TEST_CASE("transfer flock and fallocate teardown leaks zero frames or VFS objects",
          "[fs][syscalls][leaks]") {
    init_transfer_env();

    run_transfer_leak_cycle();
    const uint64_t base_free = Kernel::MM::pfa_free_pages_count();
    const VfsStats base_vfs = vfs_stats();

    for (size_t i = 0U; i < 3U; ++i) {
        run_transfer_leak_cycle();
        CHECK(Kernel::MM::pfa_free_pages_count() == base_free);
        const VfsStats cur_vfs = vfs_stats();
        CHECK(cur_vfs.active_inodes == base_vfs.active_inodes);
        CHECK(cur_vfs.active_dentries == base_vfs.active_dentries);
    }
}
