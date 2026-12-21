// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/procfs/procfs.hpp"

#include "core/PerCpu.hpp"
#include "fs/Dentry.hpp"
#include "fs/File.hpp"
#include "fs/Inode.hpp"
#include "fs/Superblock.hpp"
#include "hal/mmu.hpp"
#include "hal/platform.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "net/Ipv4Stack.hpp"
#include "process/Process.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Kernel::FS {

namespace {

enum class ProcNodeKind : uint8_t {
    Root = 1U,
    SelfLink = 2U,
    Meminfo = 3U,
    Cpuinfo = 4U,
    Uptime = 5U,
    Mounts = 6U,
    PidDir = 7U,
    PidExe = 8U,
    PidMaps = 9U,
    PidStat = 10U,
    PidStatus = 11U,
    PidFdDir = 12U,
    PidFdLink = 13U,
    Cmdline = 14U,
    Version = 15U,
    Stat = 16U,
    PidCmdline = 17U,
    PidEnviron = 18U,
    PidAuxv = 19U,
    NetDev = 20U,
    PidTaskDir = 21U,
};

[[nodiscard]] constexpr uint64_t make_proc_ino(ProcNodeKind kind, uint32_t pid = 0U,
                                               uint32_t sub = 0U) noexcept {
    return (static_cast<uint64_t>(kind) << 48U) |
           (static_cast<uint64_t>(pid & 0xFFFFFFFFU) << 16U) | static_cast<uint64_t>(sub & 0xFFFFU);
}

[[nodiscard]] constexpr ProcNodeKind proc_ino_kind(uint64_t ino) noexcept {
    return static_cast<ProcNodeKind>((ino >> 48U) & 0xFFU);
}

[[nodiscard]] constexpr uint32_t proc_ino_pid(uint64_t ino) noexcept {
    return static_cast<uint32_t>((ino >> 16U) & 0xFFFFFFFFU);
}

[[nodiscard]] constexpr uint32_t proc_ino_sub(uint64_t ino) noexcept {
    return static_cast<uint32_t>(ino & 0xFFFFU);
}

struct TextBuf {
    char* data{nullptr};
    size_t cap{0U};
    size_t len{0U};

    void append_char(char ch) noexcept {
        if (len + 1U < cap) {
            data[len++] = ch;
        }
    }

    void append_bytes(const void* src, size_t nbytes) noexcept {
        if (src == nullptr || len >= cap) {
            return;
        }
        const size_t avail = cap - len;
        const size_t to_copy = (nbytes < avail) ? nbytes : avail;
        std::memcpy(data + len, src, to_copy);
        len += to_copy;
    }

    void append_sv(StringView sv) noexcept {
        for (size_t i = 0U; i < sv.size(); ++i) {
            append_char(sv[i]);
        }
    }

    void append_cstr(const char* str) noexcept {
        if (str != nullptr) {
            append_sv(StringView(str));
        }
    }

    void append_u64(uint64_t val) noexcept {
        char digits[24]{};
        size_t n = 0U;
        if (val == 0ULL) {
            digits[n++] = '0';
        } else {
            while (val > 0ULL && n < sizeof(digits)) {
                digits[n++] = static_cast<char>('0' + (val % 10ULL));
                val /= 10ULL;
            }
        }
        while (n > 0U) {
            append_char(digits[--n]);
        }
    }

    void append_hex64(uint64_t val, size_t min_width = 8U) noexcept {
        constexpr char kHex[] = "0123456789abcdef";
        char digits[16]{};
        size_t n = 0U;
        while (val > 0ULL && n < sizeof(digits)) {
            digits[n++] = kHex[val & 0xFULL];
            val >>= 4U;
        }
        while (n < min_width && n < sizeof(digits)) {
            digits[n++] = '0';
        }
        while (n > 0U) {
            append_char(digits[--n]);
        }
    }

    void finish() const noexcept {
        if (cap > 0U) {
            data[(len < cap) ? len : (cap - 1U)] = '\0';
        }
    }
};

[[nodiscard]] bool parse_u32(StringView sv, uint32_t& out) noexcept {
    if (sv.empty()) {
        return false;
    }
    uint64_t acc = 0ULL;
    for (size_t i = 0U; i < sv.size(); ++i) {
        const char ch = sv[i];
        if (ch < '0' || ch > '9') {
            return false;
        }
        acc = (acc * 10ULL) + static_cast<uint64_t>(static_cast<unsigned char>(ch - '0'));
        if (acc > 0xFFFFFFFFULL) {
            return false;
        }
    }
    out = static_cast<uint32_t>(acc);
    return true;
}

void copy_entry_name(DirEntryInfo& out, StringView name) noexcept {
    const size_t copy_len = (name.size() < kMaxNameLen) ? name.size() : kMaxNameLen;
    for (size_t i = 0U; i < copy_len; ++i) {
        out.name[i] = name[i];
    }
    out.name[copy_len] = '\0';
}

[[nodiscard]] char proc_state_char(Kernel::Process::ProcessState st) noexcept {
    switch (st) {
    case Kernel::Process::ProcessState::Running:
    case Kernel::Process::ProcessState::Ready:
        return 'R';
    case Kernel::Process::ProcessState::Blocked:
        return 'S';
    case Kernel::Process::ProcessState::Stopped:
        return 'T';
    case Kernel::Process::ProcessState::Zombie:
        return 'Z';
    default:
        return 'X';
    }
}

[[nodiscard]] const char* proc_basename(const char* path) noexcept {
    if (path == nullptr || path[0] == '\0') {
        return "milo";
    }
    const char* last = path;
    for (const char* p = path; *p != '\0'; ++p) {
        if (*p == '/' && *(p + 1) != '\0') {
            last = p + 1;
        }
    }
    return last;
}

size_t format_proc_file(uint64_t ino, char* buf, size_t cap) noexcept {
    TextBuf tb{buf, cap, 0U};
    const ProcNodeKind kind = proc_ino_kind(ino);
    const uint32_t pid = proc_ino_pid(ino);

    switch (kind) {
    case ProcNodeKind::Meminfo: {
        const size_t total_kb =
            (Kernel::MM::PageFrameAllocator::instance().total_pages_count() * 4096U) / 1024U;
        const size_t free_kb = (Kernel::MM::pfa_free_pages_count() * 4096U) / 1024U;
        tb.append_sv("MemTotal:       ");
        tb.append_u64(total_kb);
        tb.append_sv(" kB\nMemFree:        ");
        tb.append_u64(free_kb);
        tb.append_sv(" kB\nMemAvailable:   ");
        tb.append_u64(free_kb);
        tb.append_sv(" kB\n");
        break;
    }
    case ProcNodeKind::Cpuinfo: {
        const uint32_t online = Kernel::Core::PerCpu::online_count();
        for (uint32_t cpu = 0U; cpu < online; ++cpu) {
            tb.append_sv("processor\t: ");
            tb.append_u64(cpu);
            tb.append_sv("\nBogoMIPS\t: 125.00\nFeatures\t: fp asimd\n"
                         "CPU implementer\t: 0x41\nCPU architecture: 8\n");
            if (cpu + 1U < online) {
                tb.append_char('\n');
            }
        }
        break;
    }
    case ProcNodeKind::Uptime: {
        const uint64_t ticks = HAL::Platform::timer_counter_ticks();
        const uint64_t freq = HAL::Platform::timer_frequency_hz();
        const uint64_t secs = (freq > 0ULL) ? (ticks / freq) : 0ULL;
        const uint64_t cs = (freq > 0ULL) ? (((ticks % freq) * 100ULL) / freq) : 0ULL;
        tb.append_u64(secs);
        tb.append_char('.');
        if (cs < 10ULL) {
            tb.append_char('0');
        }
        tb.append_u64(cs);
        tb.append_char(' ');
        tb.append_u64(secs);
        tb.append_sv(".00\n");
        break;
    }
    case ProcNodeKind::Mounts: {
        return vfs_format_mounts(buf, cap);
    }
    case ProcNodeKind::Cmdline: {
        tb.append_sv("console=ttyAMA0 root=/dev/ram0 rw\n");
        break;
    }
    case ProcNodeKind::Version: {
        tb.append_sv("Linux version 6.6.0-milo (aarch64) #1 SMP PREEMPT\n");
        break;
    }
    case ProcNodeKind::NetDev: {
        const auto st = Kernel::Net::Ipv4Stack::instance().stats();
        tb.append_sv(
            "Inter-|   Receive                                                |  Transmit\n"
            " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets "
            "errs drop fifo colls carrier compressed\n"
            "    lo: 0       0    0    0    0     0          0         0        0       0    0    "
            "0    0     0       0          0\n"
            "  eth0: ");
        tb.append_u64(st.rx_bytes);
        tb.append_char(' ');
        tb.append_u64(st.rx_frames);
        tb.append_sv(" 0 ");
        tb.append_u64(st.rx_dropped);
        tb.append_sv(" 0 0 0 0 ");
        tb.append_u64(st.tx_bytes);
        tb.append_char(' ');
        tb.append_u64(st.tx_frames);
        tb.append_sv(" 0 0 0 0 0 0\n");
        break;
    }
    case ProcNodeKind::Stat: {
        size_t proc_count = 0U;
        size_t running_count = 0U;
        size_t blocked_count = 0U;
        for (auto* p = Kernel::Process::Process::list_head(); p != nullptr; p = p->next_global()) {
            const auto st = p->state();
            if (st != Kernel::Process::ProcessState::Unused && !p->is_thread()) {
                ++proc_count;
            }
            if (st == Kernel::Process::ProcessState::Running ||
                st == Kernel::Process::ProcessState::Ready) {
                ++running_count;
            } else if (st == Kernel::Process::ProcessState::Blocked) {
                ++blocked_count;
            }
        }
        if (running_count == 0U) {
            running_count = 1U;
        }
        const uint32_t online = Kernel::Core::PerCpu::online_count();
        uint64_t total_ticks = 0ULL;
        for (uint32_t cpu = 0U; cpu < online; ++cpu) {
            const auto* const slot = Kernel::Core::PerCpu::by_id(cpu);
            if (slot != nullptr) {
                total_ticks += slot->timer_ticks();
            }
        }
        tb.append_sv("cpu  ");
        tb.append_u64(total_ticks);
        tb.append_sv(" 0 0 0 0 0 0 0 0 0\n");
        for (uint32_t cpu = 0U; cpu < online; ++cpu) {
            const auto* const slot = Kernel::Core::PerCpu::by_id(cpu);
            const uint64_t ticks = (slot != nullptr) ? slot->timer_ticks() : 0ULL;
            tb.append_sv("cpu");
            tb.append_u64(cpu);
            tb.append_char(' ');
            tb.append_u64(ticks);
            tb.append_sv(" 0 0 0 0 0 0 0 0 0\n");
        }
        tb.append_sv("intr 0\nctxt 0\nbtime 0\nprocesses ");
        tb.append_u64(proc_count);
        tb.append_sv("\nprocs_running ");
        tb.append_u64(running_count);
        tb.append_sv("\nprocs_blocked ");
        tb.append_u64(blocked_count);
        tb.append_char('\n');
        break;
    }
    case ProcNodeKind::PidCmdline: {
        const auto* const proc = Kernel::Process::Process::find_by_pid(pid);
        if (proc == nullptr) {
            break;
        }
        const char* exe = proc->exe_path();
        if (exe == nullptr || exe[0] == '\0') {
            exe = "milo";
        }
        tb.append_cstr(exe);
        tb.append_bytes("", 1U);
        return tb.len;
    }
    case ProcNodeKind::PidEnviron: {
        const auto* const proc = Kernel::Process::Process::find_by_pid(pid);
        if (proc == nullptr) {
            break;
        }
        constexpr char kDefaultEnv[] = "PATH=/bin:/usr/bin";
        tb.append_bytes(kDefaultEnv, sizeof(kDefaultEnv));
        return tb.len;
    }
    case ProcNodeKind::PidAuxv: {
        const auto* const proc = Kernel::Process::Process::find_by_pid(pid);
        if (proc == nullptr) {
            break;
        }
        struct AuxPair {
            uint64_t type;
            uint64_t val;
        };
        const AuxPair pairs[] = {
            {16ULL /*AT_HWCAP*/, 0x3ULL},
            {6ULL /*AT_PAGESZ*/, HAL::get_platform_info().page_size},
            {17ULL /*AT_CLKTCK*/, 100ULL},
            {11ULL /*AT_UID*/, proc->uid()},
            {12ULL /*AT_EUID*/, proc->euid()},
            {13ULL /*AT_GID*/, proc->gid()},
            {14ULL /*AT_EGID*/, proc->egid()},
            {23ULL /*AT_SECURE*/, 0ULL},
            {0ULL /*AT_NULL*/, 0ULL},
        };
        tb.append_bytes(pairs, sizeof(pairs));
        return tb.len;
    }
    case ProcNodeKind::PidMaps: {
        const auto* const proc = Kernel::Process::Process::find_by_pid(pid);
        if (proc == nullptr) {
            break;
        }
        const auto& as = proc->address_space();
        const size_t count = as.vma_count();
        for (size_t i = 0U; i < count; ++i) {
            const auto* const vma = as.vma_at(i);
            if (vma == nullptr) {
                continue;
            }
            tb.append_hex64(vma->start_vaddr, 8U);
            tb.append_char('-');
            tb.append_hex64(vma->end_vaddr, 8U);
            tb.append_char(' ');
            tb.append_char('r');
            tb.append_char(HAL::has_flag(vma->page_flags, HAL::PageFlags::Write) ? 'w' : '-');
            tb.append_char(HAL::has_flag(vma->page_flags, HAL::PageFlags::Execute) ? 'x' : '-');
            tb.append_char((vma->map_flags & 0x01U) != 0U ? 's' : 'p');
            tb.append_char(' ');
            tb.append_hex64(vma->file_offset, 8U);
            tb.append_sv(" 00:00 0 ");
            if (vma->is_file_backed()) {
                tb.append_sv("[file]");
            } else {
                tb.append_sv("[anon]");
            }
            tb.append_char('\n');
        }
        break;
    }
    case ProcNodeKind::PidStat: {
        const auto* const proc = Kernel::Process::Process::find_by_pid(pid);
        if (proc == nullptr) {
            break;
        }
        tb.append_u64(proc->pid());
        tb.append_sv(" (");
        tb.append_cstr(proc_basename(proc->exe_path()));
        tb.append_sv(") ");
        tb.append_char(proc_state_char(proc->state()));
        tb.append_char(' ');
        tb.append_u64(proc->ppid());
        tb.append_char(' ');
        tb.append_u64(proc->pgid());
        tb.append_char(' ');
        tb.append_u64(proc->sid());
        tb.append_sv(" 0 0 0 0 0 0 0 ");
        tb.append_u64(proc->utime());
        tb.append_char(' ');
        tb.append_u64(proc->stime());
        tb.append_sv(" 0 0 20 0 1 0 0 0 0\n");
        break;
    }
    case ProcNodeKind::PidStatus: {
        const auto* const proc = Kernel::Process::Process::find_by_pid(pid);
        if (proc == nullptr) {
            break;
        }
        tb.append_sv("Name:\t");
        tb.append_cstr(proc_basename(proc->exe_path()));
        tb.append_sv("\nState:\t");
        tb.append_char(proc_state_char(proc->state()));
        tb.append_sv("\nTgid:\t");
        tb.append_u64(proc->tgid());
        tb.append_sv("\nPid:\t");
        tb.append_u64(proc->pid());
        tb.append_sv("\nPPid:\t");
        tb.append_u64(proc->ppid());
        tb.append_sv("\nUid:\t");
        tb.append_u64(proc->uid());
        tb.append_char('\n');
        break;
    }
    default:
        break;
    }

    tb.finish();
    return tb.len;
}

int32_t procfs_statfs(Superblock* sb, VfsStatfs* out) noexcept {
    if (sb == nullptr || out == nullptr) {
        return kEinval;
    }
    out->f_type = kProcSuperMagic;
    out->f_bsize = 4096;
    out->f_frsize = 4096;
    out->f_blocks = 0U;
    out->f_bfree = 0U;
    out->f_bavail = 0U;
    out->f_files = 0U;
    out->f_ffree = 0U;
    out->f_namelen = static_cast<int64_t>(kMaxNameLen);
    out->f_flags = static_cast<int64_t>(sb->get_flags());
    return kOk;
}

const SuperblockOperations kProcSbOps{
    .sync_fs = nullptr,
    .alloc_inode = nullptr,
    .destroy_inode = nullptr,
    .statfs = procfs_statfs,
};

extern const InodeOperations kProcDirInodeOps;
extern const InodeOperations kProcFileInodeOps;
extern const InodeOperations kProcLinkInodeOps;
extern const FileOperations kProcDirFileOps;
extern const FileOperations kProcRegFileOps;

[[nodiscard]] Inode* make_proc_inode(Superblock* sb, uint32_t mode, uint64_t ino,
                                     const InodeOperations* i_ops,
                                     const FileOperations* f_ops) noexcept {
    Inode* const inode = vfs_alloc_inode(sb);
    if (inode == nullptr) {
        return nullptr;
    }
    inode->set_mode(mode);
    inode->set_ino(ino);
    inode->set_i_ops(i_ops);
    inode->set_f_ops(f_ops);
    inode->set_nlink((mode & kModeTypeMask) == kModeDir ? 2U : 1U);
    return inode;
}

int32_t procfs_lookup(Inode* dir, Dentry* target) noexcept {
    if (dir == nullptr || target == nullptr || dir->get_sb() == nullptr) {
        return kEinval;
    }
    const StringView name = target->name_view();
    const uint64_t dir_ino = dir->get_ino();
    const ProcNodeKind kind = proc_ino_kind(dir_ino);
    Superblock* const sb = dir->get_sb();

    if (kind == ProcNodeKind::Root) {
        if (name == "self") {
            Inode* const ino =
                make_proc_inode(sb, kModeLnk | 0777U, make_proc_ino(ProcNodeKind::SelfLink),
                                &kProcLinkInodeOps, nullptr);
            if (ino == nullptr) {
                return kEnomem;
            }
            target->bind_inode(ino);
            return kOk;
        }
        ProcNodeKind child_kind = ProcNodeKind::Root;
        if (name == "meminfo") {
            child_kind = ProcNodeKind::Meminfo;
        } else if (name == "cpuinfo") {
            child_kind = ProcNodeKind::Cpuinfo;
        } else if (name == "uptime") {
            child_kind = ProcNodeKind::Uptime;
        } else if (name == "mounts") {
            child_kind = ProcNodeKind::Mounts;
        } else if (name == "cmdline") {
            child_kind = ProcNodeKind::Cmdline;
        } else if (name == "version") {
            child_kind = ProcNodeKind::Version;
        } else if (name == "stat") {
            child_kind = ProcNodeKind::Stat;
        } else if (name == "net_dev") {
            child_kind = ProcNodeKind::NetDev;
        }
        if (child_kind != ProcNodeKind::Root) {
            Inode* const ino = make_proc_inode(sb, kModeReg | 0444U, make_proc_ino(child_kind),
                                               &kProcFileInodeOps, &kProcRegFileOps);
            if (ino == nullptr) {
                return kEnomem;
            }
            target->bind_inode(ino);
            return kOk;
        }

        uint32_t pid = 0U;
        if (parse_u32(name, pid)) {
            const auto* const proc = Kernel::Process::Process::find_by_pid(pid);
            if (proc != nullptr && proc->state() != Kernel::Process::ProcessState::Unused) {
                Inode* const ino =
                    make_proc_inode(sb, kModeDir | 0555U, make_proc_ino(ProcNodeKind::PidDir, pid),
                                    &kProcDirInodeOps, &kProcDirFileOps);
                if (ino == nullptr) {
                    return kEnomem;
                }
                target->bind_inode(ino);
                return kOk;
            }
        }
        return kEnoent;
    }

    if (kind == ProcNodeKind::PidDir) {
        const uint32_t pid = proc_ino_pid(dir_ino);
        const auto* const proc = Kernel::Process::Process::find_by_pid(pid);
        if (proc == nullptr || proc->state() == Kernel::Process::ProcessState::Unused) {
            return kEnoent;
        }
        if (name == "exe") {
            Inode* const ino =
                make_proc_inode(sb, kModeLnk | 0777U, make_proc_ino(ProcNodeKind::PidExe, pid),
                                &kProcLinkInodeOps, nullptr);
            if (ino == nullptr) {
                return kEnomem;
            }
            target->bind_inode(ino);
            return kOk;
        }
        if (name == "fd") {
            Inode* const ino =
                make_proc_inode(sb, kModeDir | 0555U, make_proc_ino(ProcNodeKind::PidFdDir, pid),
                                &kProcDirInodeOps, &kProcDirFileOps);
            if (ino == nullptr) {
                return kEnomem;
            }
            target->bind_inode(ino);
            return kOk;
        }
        if (name == "task") {
            Inode* const ino =
                make_proc_inode(sb, kModeDir | 0555U, make_proc_ino(ProcNodeKind::PidTaskDir, pid),
                                &kProcDirInodeOps, &kProcDirFileOps);
            if (ino == nullptr) {
                return kEnomem;
            }
            target->bind_inode(ino);
            return kOk;
        }
        ProcNodeKind child_kind = ProcNodeKind::Root;
        if (name == "maps") {
            child_kind = ProcNodeKind::PidMaps;
        } else if (name == "stat") {
            child_kind = ProcNodeKind::PidStat;
        } else if (name == "status") {
            child_kind = ProcNodeKind::PidStatus;
        } else if (name == "cmdline") {
            child_kind = ProcNodeKind::PidCmdline;
        } else if (name == "environ") {
            child_kind = ProcNodeKind::PidEnviron;
        } else if (name == "auxv") {
            child_kind = ProcNodeKind::PidAuxv;
        }
        if (child_kind != ProcNodeKind::Root) {
            Inode* const ino = make_proc_inode(sb, kModeReg | 0444U, make_proc_ino(child_kind, pid),
                                               &kProcFileInodeOps, &kProcRegFileOps);
            if (ino == nullptr) {
                return kEnomem;
            }
            target->bind_inode(ino);
            return kOk;
        }
        return kEnoent;
    }

    if (kind == ProcNodeKind::PidTaskDir) {
        const uint32_t pid = proc_ino_pid(dir_ino);
        auto* const proc = Kernel::Process::Process::find_by_pid(pid);
        if (proc == nullptr || proc->state() == Kernel::Process::ProcessState::Unused) {
            return kEnoent;
        }
        uint32_t tid = 0U;
        if (!parse_u32(name, tid)) {
            return kEnoent;
        }
        auto* const thr = Kernel::Process::Process::find_by_pid(tid);
        if (thr == nullptr || thr->state() == Kernel::Process::ProcessState::Unused ||
            thr->state() == Kernel::Process::ProcessState::Zombie || thr->tgid() != proc->tgid()) {
            return kEnoent;
        }
        Inode* const ino =
            make_proc_inode(sb, kModeDir | 0555U, make_proc_ino(ProcNodeKind::PidDir, tid),
                            &kProcDirInodeOps, &kProcDirFileOps);
        if (ino == nullptr) {
            return kEnomem;
        }
        target->bind_inode(ino);
        return kOk;
    }

    if (kind == ProcNodeKind::PidFdDir) {
        const uint32_t pid = proc_ino_pid(dir_ino);
        auto* const proc = Kernel::Process::Process::find_by_pid(pid);
        if (proc == nullptr || proc->state() == Kernel::Process::ProcessState::Unused) {
            return kEnoent;
        }
        uint32_t fd_num = 0U;
        if (!parse_u32(name, fd_num) || fd_num >= proc->fds().capacity()) {
            return kEnoent;
        }
        if (proc->fds().get_handle(fd_num) == nullptr) {
            return kEnoent;
        }
        Inode* const ino = make_proc_inode(sb, kModeLnk | 0700U,
                                           make_proc_ino(ProcNodeKind::PidFdLink, pid, fd_num),
                                           &kProcLinkInodeOps, nullptr);
        if (ino == nullptr) {
            return kEnomem;
        }
        target->bind_inode(ino);
        return kOk;
    }

    return kEnoent;
}

int32_t procfs_readlink(Inode* inode, char* buf, size_t buf_size, size_t* out_len) noexcept {
    if (inode == nullptr || buf == nullptr || out_len == nullptr || buf_size == 0U) {
        return kEinval;
    }
    const uint64_t ino = inode->get_ino();
    const ProcNodeKind kind = proc_ino_kind(ino);
    const uint32_t pid = proc_ino_pid(ino);
    TextBuf tb{buf, buf_size, 0U};

    if (kind == ProcNodeKind::SelfLink) {
        const auto* const cur = Kernel::Process::Process::current();
        tb.append_u64((cur != nullptr) ? cur->pid() : 1U);
    } else if (kind == ProcNodeKind::PidExe) {
        const auto* const proc = Kernel::Process::Process::find_by_pid(pid);
        if (proc == nullptr) {
            return kEnoent;
        }
        const char* exe = proc->exe_path();
        tb.append_cstr((exe != nullptr && exe[0] != '\0') ? exe : "/bin/sh");
    } else if (kind == ProcNodeKind::PidFdLink) {
        tb.append_sv("anon_inode:fd");
        tb.append_u64(proc_ino_sub(ino));
    } else {
        return kEinval;
    }

    tb.finish();
    *out_len = tb.len;
    return kOk;
}

int32_t procfs_ro_create(Inode* /*dir*/, Dentry* /*target*/, uint32_t /*mode*/) noexcept {
    return kErofs;
}

int32_t procfs_ro_unlink(Inode* /*dir*/, Dentry* /*target*/) noexcept {
    return kErofs;
}

int32_t procfs_ro_rename(Inode* /*od*/, Dentry* /*oe*/, Inode* /*nd*/, Dentry* /*ne*/) noexcept {
    return kErofs;
}

int32_t procfs_ro_truncate(Inode* /*inode*/, uint64_t /*new_size*/) noexcept {
    return kErofs;
}

int32_t procfs_ro_mknod(Inode* /*dir*/, Dentry* /*target*/, uint32_t /*mode*/,
                        uint64_t /*rdev*/) noexcept {
    return kErofs;
}

int32_t procfs_ro_symlink(Inode* /*dir*/, Dentry* /*target*/, StringView /*sym*/) noexcept {
    return kErofs;
}

int32_t procfs_ro_link(Dentry* /*old_e*/, Inode* /*dir*/, Dentry* /*new_e*/) noexcept {
    return kErofs;
}

int64_t procfs_read(File* file, void* buf, size_t count, uint64_t* offset) noexcept {
    if (file == nullptr || file->get_inode() == nullptr || buf == nullptr || offset == nullptr) {
        return kEinval;
    }
    char scratch[4096]{};
    const size_t total = format_proc_file(file->get_inode()->get_ino(), scratch, sizeof(scratch));
    if (*offset >= total) {
        return 0;
    }
    const size_t avail = total - static_cast<size_t>(*offset);
    const size_t to_copy = (count < avail) ? count : avail;
    std::memcpy(buf, scratch + *offset, to_copy);
    *offset += to_copy;
    return static_cast<int64_t>(to_copy);
}

int64_t procfs_ro_write(File* /*file*/, const void* /*buf*/, size_t /*count*/,
                        uint64_t* /*offset*/) noexcept {
    return kErofs;
}

int32_t procfs_readdir(File* file, DirEntryInfo* out_entry) noexcept {
    if (file == nullptr || file->get_inode() == nullptr || out_entry == nullptr) {
        return kEinval;
    }
    const uint64_t dir_ino = file->get_inode()->get_ino();
    const ProcNodeKind kind = proc_ino_kind(dir_ino);
    const uint32_t pid = proc_ino_pid(dir_ino);
    const uint64_t idx = file->get_offset();

    if (kind == ProcNodeKind::Root) {
        struct StaticEntry {
            const char* name;
            ProcNodeKind kind;
            uint32_t type;
        };
        constexpr StaticEntry kStatic[] = {
            {"self", ProcNodeKind::SelfLink, kModeLnk},
            {"meminfo", ProcNodeKind::Meminfo, kModeReg},
            {"cpuinfo", ProcNodeKind::Cpuinfo, kModeReg},
            {"uptime", ProcNodeKind::Uptime, kModeReg},
            {"mounts", ProcNodeKind::Mounts, kModeReg},
            {"cmdline", ProcNodeKind::Cmdline, kModeReg},
            {"version", ProcNodeKind::Version, kModeReg},
            {"stat", ProcNodeKind::Stat, kModeReg},
            {"net_dev", ProcNodeKind::NetDev, kModeReg},
        };
        constexpr size_t kNumStatic = sizeof(kStatic) / sizeof(kStatic[0]);
        if (idx < kNumStatic) {
            out_entry->ino = make_proc_ino(kStatic[idx].kind);
            out_entry->type = kStatic[idx].type;
            copy_entry_name(*out_entry, StringView(kStatic[idx].name));
            file->set_offset(idx + 1U);
            return 1;
        }

        uint64_t pid_idx = idx - kNumStatic;
        for (auto* p = Kernel::Process::Process::list_head(); p != nullptr; p = p->next_global()) {
            if (p->state() == Kernel::Process::ProcessState::Unused || p->is_thread()) {
                continue;
            }
            if (pid_idx == 0U) {
                char pid_buf[16]{};
                TextBuf tb{pid_buf, sizeof(pid_buf), 0U};
                tb.append_u64(p->pid());
                tb.finish();
                out_entry->ino = make_proc_ino(ProcNodeKind::PidDir, p->pid());
                out_entry->type = kModeDir;
                copy_entry_name(*out_entry, StringView(pid_buf, tb.len));
                file->set_offset(idx + 1U);
                return 1;
            }
            --pid_idx;
        }
        return 0;
    }

    if (kind == ProcNodeKind::PidDir) {
        struct PidEntry {
            const char* name;
            ProcNodeKind kind;
            uint32_t type;
        };
        constexpr PidEntry kEntries[] = {
            {"exe", ProcNodeKind::PidExe, kModeLnk},
            {"maps", ProcNodeKind::PidMaps, kModeReg},
            {"stat", ProcNodeKind::PidStat, kModeReg},
            {"status", ProcNodeKind::PidStatus, kModeReg},
            {"cmdline", ProcNodeKind::PidCmdline, kModeReg},
            {"environ", ProcNodeKind::PidEnviron, kModeReg},
            {"auxv", ProcNodeKind::PidAuxv, kModeReg},
            {"fd", ProcNodeKind::PidFdDir, kModeDir},
            {"task", ProcNodeKind::PidTaskDir, kModeDir},
        };
        constexpr size_t kNumEntries = sizeof(kEntries) / sizeof(kEntries[0]);
        if (idx >= kNumEntries) {
            return 0;
        }
        out_entry->ino = make_proc_ino(kEntries[idx].kind, pid);
        out_entry->type = kEntries[idx].type;
        copy_entry_name(*out_entry, StringView(kEntries[idx].name));
        file->set_offset(idx + 1U);
        return 1;
    }

    if (kind == ProcNodeKind::PidTaskDir) {
        auto* const proc = Kernel::Process::Process::find_by_pid(pid);
        if (proc == nullptr) {
            return 0;
        }
        const uint32_t target_tgid = proc->tgid();
        uint64_t tid_seen = 0U;
        for (auto* p = Kernel::Process::Process::list_head(); p != nullptr; p = p->next_global()) {
            if (p->state() == Kernel::Process::ProcessState::Unused ||
                p->state() == Kernel::Process::ProcessState::Zombie || p->tgid() != target_tgid) {
                continue;
            }
            if (tid_seen == idx) {
                char tid_buf[16]{};
                TextBuf tb{tid_buf, sizeof(tid_buf), 0U};
                tb.append_u64(p->pid());
                tb.finish();
                out_entry->ino = make_proc_ino(ProcNodeKind::PidDir, p->pid());
                out_entry->type = kModeDir;
                copy_entry_name(*out_entry, StringView(tid_buf, tb.len));
                file->set_offset(idx + 1U);
                return 1;
            }
            ++tid_seen;
        }
        return 0;
    }

    if (kind == ProcNodeKind::PidFdDir) {
        auto* const proc = Kernel::Process::Process::find_by_pid(pid);
        if (proc == nullptr) {
            return 0;
        }
        uint64_t fd_seen = 0U;
        const size_t fd_cap = proc->fds().capacity();
        for (size_t fd = 0U; fd < fd_cap; ++fd) {
            if (proc->fds().get_handle(fd) == nullptr) {
                continue;
            }
            if (fd_seen == idx) {
                char fd_buf[16]{};
                TextBuf tb{fd_buf, sizeof(fd_buf), 0U};
                tb.append_u64(fd);
                tb.finish();
                out_entry->ino =
                    make_proc_ino(ProcNodeKind::PidFdLink, pid, static_cast<uint32_t>(fd));
                out_entry->type = kModeLnk;
                copy_entry_name(*out_entry, StringView(fd_buf, tb.len));
                file->set_offset(idx + 1U);
                return 1;
            }
            ++fd_seen;
        }
        return 0;
    }

    return 0;
}

const InodeOperations kProcDirInodeOps{
    .lookup = procfs_lookup,
    .create = procfs_ro_create,
    .mkdir = procfs_ro_create,
    .unlink = procfs_ro_unlink,
    .rmdir = procfs_ro_unlink,
    .rename = procfs_ro_rename,
    .truncate = procfs_ro_truncate,
    .readlink = nullptr,
    .mknod = procfs_ro_mknod,
    .symlink = procfs_ro_symlink,
    .link = procfs_ro_link,
    .fallocate = nullptr,
};

const InodeOperations kProcFileInodeOps{
    .lookup = nullptr,
    .create = nullptr,
    .mkdir = nullptr,
    .unlink = nullptr,
    .rmdir = nullptr,
    .rename = nullptr,
    .truncate = procfs_ro_truncate,
    .readlink = nullptr,
    .mknod = nullptr,
    .symlink = nullptr,
    .link = nullptr,
    .fallocate = nullptr,
};

const InodeOperations kProcLinkInodeOps{
    .lookup = nullptr,
    .create = nullptr,
    .mkdir = nullptr,
    .unlink = nullptr,
    .rmdir = nullptr,
    .rename = nullptr,
    .truncate = nullptr,
    .readlink = procfs_readlink,
    .mknod = nullptr,
    .symlink = nullptr,
    .link = nullptr,
    .fallocate = nullptr,
};

const FileOperations kProcDirFileOps{
    .read = nullptr,
    .write = nullptr,
    .open = nullptr,
    .release = nullptr,
    .lseek = nullptr,
    .ioctl = nullptr,
    .fsync = nullptr,
    .readdir = procfs_readdir,
    .poll = nullptr,
    .mmap = nullptr,
};

const FileOperations kProcRegFileOps{
    .read = procfs_read,
    .write = procfs_ro_write,
    .open = nullptr,
    .release = nullptr,
    .lseek = nullptr,
    .ioctl = nullptr,
    .fsync = nullptr,
    .readdir = nullptr,
    .poll = nullptr,
    .mmap = nullptr,
};

} // namespace

int32_t procfs_create_sb(Superblock** out_sb) noexcept {
    if (out_sb == nullptr) {
        return kEinval;
    }
    Superblock* const sb = vfs_alloc_superblock();
    if (sb == nullptr) {
        return kEnomem;
    }
    sb->set_fs_type("proc");
    sb->set_block_size(4096U);
    sb->set_flags(kSbReadOnly);
    sb->set_ops(&kProcSbOps);

    Inode* const root_inode =
        make_proc_inode(sb, kModeDir | 0555U, make_proc_ino(ProcNodeKind::Root), &kProcDirInodeOps,
                        &kProcDirFileOps);
    if (root_inode == nullptr) {
        vfs_free_superblock(sb);
        return kEnomem;
    }

    Dentry* const root_dentry = vfs_alloc_dentry(sb, nullptr, StringView("proc"));
    if (root_dentry == nullptr) {
        root_inode->release();
        vfs_free_superblock(sb);
        return kEnomem;
    }
    root_dentry->bind_inode(root_inode);
    sb->set_root(root_dentry);
    *out_sb = sb;
    return kOk;
}

int32_t procfs_init_and_mount() noexcept {
    Superblock* sb = nullptr;
    const int32_t crc = procfs_create_sb(&sb);
    if (crc != kOk || sb == nullptr) {
        return crc;
    }
    const int32_t mrc = vfs_mount("/proc", sb);
    if (mrc != kOk) {
        if (Dentry* const root = sb->get_root(); root != nullptr) {
            root->release();
        }
        vfs_free_superblock(sb);
        return mrc;
    }
    return kOk;
}

} // namespace Kernel::FS
