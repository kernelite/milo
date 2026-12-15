// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/vfat/vfat.hpp"

#include "fs/Dentry.hpp"
#include "fs/File.hpp"
#include "fs/Inode.hpp"
#include "fs/Superblock.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Kernel::FS {

namespace {

inline constexpr size_t kMaxVfatMounts = 4U;
inline constexpr size_t kMaxVfatNodes = 256U;
inline constexpr size_t kSectorSize = 512U;

struct VfatNode {
    bool in_use{false};
    uint32_t parent_cluster{0U};
    uint64_t dir_entry_byte_off{0U};
    uint32_t first_cluster{0U};
    uint32_t size{0U};
    bool is_dir{false};
    bool is_read_only{false};
};

struct VfatFilesystem {
    Kernel::Drivers::Block::BlockDevice* dev{nullptr};
    uint64_t fat_start_lba{0U};
    uint64_t data_start_lba{0U};
    uint64_t next_ino{2U};
    VfatNode nodes[kMaxVfatNodes]{};
    uint32_t bytes_per_sec{512U};
    uint32_t sec_per_clus{1U};
    uint32_t cluster_bytes{512U};
    uint32_t fat_sectors{0U};
    uint32_t num_fats{2U};
    uint32_t root_cluster{2U};
    uint32_t total_clusters{0U};
    bool active{false};
};

VfatFilesystem g_vfat_fs[kMaxVfatMounts]{};

[[nodiscard]] VfatFilesystem* alloc_vfat_fs() noexcept {
    for (auto& fs : g_vfat_fs) {
        if (!fs.active) {
            fs = VfatFilesystem{};
            fs.active = true;
            return &fs;
        }
    }
    return nullptr;
}

[[nodiscard]] VfatFilesystem* get_vfat_fs(const Superblock* sb) noexcept {
    return (sb != nullptr) ? static_cast<VfatFilesystem*>(sb->get_fs_private()) : nullptr;
}

[[nodiscard]] VfatNode* alloc_vfat_node(VfatFilesystem* fs) noexcept {
    if (fs == nullptr) {
        return nullptr;
    }
    for (auto& n : fs->nodes) {
        if (!n.in_use) {
            n = VfatNode{};
            n.in_use = true;
            return &n;
        }
    }
    return nullptr;
}

[[nodiscard]] VfatNode* get_vfat_node(const Inode* inode) noexcept {
    return (inode != nullptr) ? static_cast<VfatNode*>(inode->get_fs_private()) : nullptr;
}

[[nodiscard]] constexpr char to_lower_ascii(char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch + ('a' - 'A')) : ch;
}

[[nodiscard]] constexpr char to_upper_ascii(char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') ? static_cast<char>(ch - ('a' - 'A')) : ch;
}

[[nodiscard]] bool eq_nocase(StringView a, StringView b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0U; i < a.size(); ++i) {
        if (to_lower_ascii(a[i]) != to_lower_ascii(b[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] int32_t dev_read_bytes(VfatFilesystem* fs, uint64_t byte_off, void* dst,
                                     size_t len) noexcept {
    if (fs == nullptr || fs->dev == nullptr || dst == nullptr) {
        return kEinval;
    }
    auto* out = static_cast<uint8_t*>(dst);
    uint8_t sector_buf[kSectorSize]{};
    size_t done = 0U;
    while (done < len) {
        const uint64_t cur = byte_off + done;
        const uint64_t lba = cur / kSectorSize;
        const size_t sec_off = static_cast<size_t>(cur % kSectorSize);
        const size_t avail = kSectorSize - sec_off;
        const size_t chunk = (len - done < avail) ? (len - done) : avail;
        if (fs->dev->read_sectors(lba, 1U, sector_buf) != 0) {
            return kEio;
        }
        std::memcpy(out + done, sector_buf + sec_off, chunk);
        done += chunk;
    }
    return kOk;
}

[[nodiscard]] int32_t dev_write_bytes(VfatFilesystem* fs, uint64_t byte_off, const void* src,
                                      size_t len) noexcept {
    if (fs == nullptr || fs->dev == nullptr || src == nullptr) {
        return kEinval;
    }
    const auto* in = static_cast<const uint8_t*>(src);
    uint8_t sector_buf[kSectorSize]{};
    size_t done = 0U;
    while (done < len) {
        const uint64_t cur = byte_off + done;
        const uint64_t lba = cur / kSectorSize;
        const size_t sec_off = static_cast<size_t>(cur % kSectorSize);
        const size_t avail = kSectorSize - sec_off;
        const size_t chunk = (len - done < avail) ? (len - done) : avail;
        if (sec_off != 0U || chunk < kSectorSize) {
            if (fs->dev->read_sectors(lba, 1U, sector_buf) != 0) {
                return kEio;
            }
        }
        std::memcpy(sector_buf + sec_off, in + done, chunk);
        if (fs->dev->write_sectors(lba, 1U, sector_buf) != 0) {
            return kEio;
        }
        done += chunk;
    }
    return kOk;
}

[[nodiscard]] uint64_t cluster_byte_offset(const VfatFilesystem* fs, uint32_t cluster) noexcept {
    const uint64_t lba =
        fs->data_start_lba + (static_cast<uint64_t>(cluster - 2U) * fs->sec_per_clus);
    return lba * kSectorSize;
}

[[nodiscard]] int32_t fat_get(VfatFilesystem* fs, uint32_t cluster, uint32_t& out_next) noexcept {
    if (cluster < 2U || cluster >= fs->total_clusters + 2U) {
        return kEinval;
    }
    const uint64_t off =
        (fs->fat_start_lba * kSectorSize) + (static_cast<uint64_t>(cluster) * 4ULL);
    uint32_t raw = 0U;
    const int32_t rc = dev_read_bytes(fs, off, &raw, sizeof(raw));
    if (rc != kOk) {
        return rc;
    }
    out_next = raw & kFat32Mask;
    return kOk;
}

[[nodiscard]] int32_t fat_set(VfatFilesystem* fs, uint32_t cluster, uint32_t val) noexcept {
    if (cluster < 2U || cluster >= fs->total_clusters + 2U) {
        return kEinval;
    }
    const uint64_t rel = static_cast<uint64_t>(cluster) * 4ULL;
    for (uint32_t f = 0U; f < fs->num_fats; ++f) {
        const uint64_t fat_base =
            (fs->fat_start_lba + (static_cast<uint64_t>(f) * fs->fat_sectors)) * kSectorSize;
        uint32_t cur = 0U;
        if (dev_read_bytes(fs, fat_base + rel, &cur, sizeof(cur)) != kOk) {
            return kEio;
        }
        const uint32_t updated = (cur & ~kFat32Mask) | (val & kFat32Mask);
        if (dev_write_bytes(fs, fat_base + rel, &updated, sizeof(updated)) != kOk) {
            return kEio;
        }
    }
    return kOk;
}

[[nodiscard]] int32_t zero_cluster(VfatFilesystem* fs, uint32_t cluster) noexcept {
    uint8_t zeros[kSectorSize]{};
    const uint64_t base = cluster_byte_offset(fs, cluster);
    for (uint32_t s = 0U; s < fs->sec_per_clus; ++s) {
        if (dev_write_bytes(fs, base + (static_cast<uint64_t>(s) * kSectorSize), zeros,
                            kSectorSize) != kOk) {
            return kEio;
        }
    }
    return kOk;
}

[[nodiscard]] int32_t alloc_cluster(VfatFilesystem* fs, uint32_t prev_cluster,
                                    uint32_t& out_cluster) noexcept {
    for (uint32_t c = 2U; c < fs->total_clusters + 2U; ++c) {
        uint32_t val = 0U;
        if (fat_get(fs, c, val) != kOk) {
            return kEio;
        }
        if (val == 0U) {
            if (fat_set(fs, c, kFat32EocMark) != kOk) {
                return kEio;
            }
            if (zero_cluster(fs, c) != kOk) {
                return kEio;
            }
            if (prev_cluster >= 2U) {
                if (fat_set(fs, prev_cluster, c) != kOk) {
                    return kEio;
                }
            }
            out_cluster = c;
            return kOk;
        }
    }
    return kEnospc;
}

void free_cluster_chain(VfatFilesystem* fs, uint32_t start_cluster) noexcept {
    uint32_t cur = start_cluster;
    while (cur >= 2U && cur < fs->total_clusters + 2U) {
        uint32_t next = 0U;
        if (fat_get(fs, cur, next) != kOk) {
            break;
        }
        (void)fat_set(fs, cur, 0U);
        if (next >= kFat32Eoc || next < 2U) {
            break;
        }
        cur = next;
    }
}

[[nodiscard]] uint8_t lfn_checksum(const uint8_t short_name[11]) noexcept {
    uint8_t sum = 0U;
    for (size_t i = 0U; i < 11U; ++i) {
        sum = static_cast<uint8_t>((((sum & 1U) != 0U) ? 0x80U : 0U) + (sum >> 1U) + short_name[i]);
    }
    return sum;
}

void decode_short_name(const FatDirEntry& de, char* out, size_t out_cap) noexcept {
    size_t pos = 0U;
    size_t base_end = 8U;
    while (base_end > 0U && de.name[base_end - 1U] == ' ') {
        --base_end;
    }
    for (size_t i = 0U; i < base_end && pos + 1U < out_cap; ++i) {
        out[pos++] = to_lower_ascii(static_cast<char>(de.name[i]));
    }
    size_t ext_end = 11U;
    while (ext_end > 8U && de.name[ext_end - 1U] == ' ') {
        --ext_end;
    }
    if (ext_end > 8U && pos + 1U < out_cap) {
        out[pos++] = '.';
        for (size_t i = 8U; i < ext_end && pos + 1U < out_cap; ++i) {
            out[pos++] = to_lower_ascii(static_cast<char>(de.name[i]));
        }
    }
    out[pos] = '\0';
}

void make_short_name(StringView name, uint32_t seq, uint8_t out_83[11]) noexcept {
    std::memset(out_83, ' ', 11U);
    size_t dot = name.size();
    for (size_t i = name.size(); i > 0U; --i) {
        if (name[i - 1U] == '.') {
            dot = i - 1U;
            break;
        }
    }
    size_t base_idx = 0U;
    for (size_t i = 0U; i < dot && base_idx < 6U; ++i) {
        const char ch = name[i];
        if (ch != ' ' && ch != '.') {
            out_83[base_idx++] = static_cast<uint8_t>(to_upper_ascii(ch));
        }
    }
    if (base_idx == 0U) {
        out_83[base_idx++] = 'F';
    }
    out_83[base_idx++] = '~';
    out_83[base_idx++] = static_cast<uint8_t>('0' + ((seq % 9U) + 1U));

    if (dot < name.size()) {
        size_t ext_idx = 8U;
        for (size_t i = dot + 1U; i < name.size() && ext_idx < 11U; ++i) {
            const char ch = name[i];
            if (ch != ' ' && ch != '.') {
                out_83[ext_idx++] = static_cast<uint8_t>(to_upper_ascii(ch));
            }
        }
    }
}

void extract_lfn_part(const FatLfnEntry& lfn, char* dst, size_t max_len) noexcept {
    const uint32_t ord = static_cast<uint32_t>(lfn.ord & 0x1FU);
    if (ord == 0U) {
        return;
    }
    const size_t base = static_cast<size_t>(ord - 1U) * 13U;
    auto put_u16 = [&](size_t idx, uint16_t ch16) noexcept {
        if (base + idx >= max_len) {
            return;
        }
        if (ch16 == 0x0000U || ch16 == 0xFFFFU) {
            dst[base + idx] = '\0';
        } else {
            dst[base + idx] = static_cast<char>(ch16 & 0xFFU);
        }
    };
    for (size_t i = 0U; i < 5U; ++i) {
        put_u16(i, lfn.name1[i]);
    }
    for (size_t i = 0U; i < 6U; ++i) {
        put_u16(5U + i, lfn.name2[i]);
    }
    for (size_t i = 0U; i < 2U; ++i) {
        put_u16(11U + i, lfn.name3[i]);
    }
}

struct FoundDirEntry {
    FatDirEntry de{};
    uint64_t byte_off{0U};
    uint64_t lfn_start_off{0U};
    size_t lfn_count{0U};
    char name[kMaxNameLen + 1U]{};
};

[[nodiscard]] int32_t scan_dir_entry(VfatFilesystem* fs, uint32_t dir_cluster, size_t target_idx,
                                     StringView target_name, bool by_name,
                                     FoundDirEntry& out) noexcept {
    uint32_t cur = dir_cluster;
    char lfn_buf[kMaxNameLen + 1U]{};
    bool has_lfn = false;
    uint64_t lfn_start = 0U;
    size_t lfn_cnt = 0U;
    size_t cur_idx = 0U;

    while (cur >= 2U && cur < fs->total_clusters + 2U) {
        const uint64_t clus_base = cluster_byte_offset(fs, cur);
        const size_t entries_per_clus = fs->cluster_bytes / sizeof(FatDirEntry);
        for (size_t e = 0U; e < entries_per_clus; ++e) {
            const uint64_t entry_off = clus_base + (e * sizeof(FatDirEntry));
            FatDirEntry de{};
            if (dev_read_bytes(fs, entry_off, &de, sizeof(de)) != kOk) {
                return kEio;
            }
            if (de.name[0] == 0x00U) {
                return kEnoent;
            }
            if (de.name[0] == 0xE5U) {
                has_lfn = false;
                lfn_cnt = 0U;
                continue;
            }
            if (de.attr == kFatAttrLfn) {
                FatLfnEntry lfn{};
                std::memcpy(&lfn, &de, sizeof(lfn));
                if ((lfn.ord & 0x40U) != 0U) {
                    std::memset(lfn_buf, 0, sizeof(lfn_buf));
                    has_lfn = true;
                    lfn_start = entry_off;
                    lfn_cnt = 1U;
                } else {
                    ++lfn_cnt;
                }
                extract_lfn_part(lfn, lfn_buf, kMaxNameLen);
                continue;
            }
            if ((de.attr & kFatAttrVolumeId) != 0U) {
                has_lfn = false;
                lfn_cnt = 0U;
                continue;
            }

            char decoded[kMaxNameLen + 1U]{};
            if (has_lfn && lfn_buf[0] != '\0') {
                std::memcpy(decoded, lfn_buf, sizeof(decoded));
            } else {
                decode_short_name(de, decoded, sizeof(decoded));
            }

            const bool is_dot = (StringView(decoded) == "." || StringView(decoded) == "..");
            if (by_name) {
                if (eq_nocase(StringView(decoded), target_name)) {
                    out.de = de;
                    out.byte_off = entry_off;
                    out.lfn_start_off = has_lfn ? lfn_start : entry_off;
                    out.lfn_count = has_lfn ? lfn_cnt : 0U;
                    std::memcpy(out.name, decoded, sizeof(out.name));
                    return kOk;
                }
            } else if (!is_dot) {
                if (cur_idx == target_idx) {
                    out.de = de;
                    out.byte_off = entry_off;
                    out.lfn_start_off = has_lfn ? lfn_start : entry_off;
                    out.lfn_count = has_lfn ? lfn_cnt : 0U;
                    std::memcpy(out.name, decoded, sizeof(out.name));
                    return kOk;
                }
                ++cur_idx;
            }

            has_lfn = false;
            lfn_cnt = 0U;
        }

        uint32_t next = 0U;
        if (fat_get(fs, cur, next) != kOk) {
            return kEio;
        }
        if (next >= kFat32Eoc || next < 2U) {
            break;
        }
        cur = next;
    }
    return kEnoent;
}

[[nodiscard]] int32_t write_dir_entry_with_lfn(VfatFilesystem* fs, uint32_t dir_cluster,
                                               StringView name, uint8_t attr, uint32_t first_clus,
                                               uint32_t file_size, uint64_t& out_de_off) noexcept {
    if (name.empty() || name.size() > kMaxNameLen) {
        return kEinval;
    }
    const size_t lfn_needed = (name.size() + 12U) / 13U;
    const size_t slots_needed = lfn_needed + 1U;

    uint32_t cur = dir_cluster;
    uint32_t prev = 0U;
    size_t run_len = 0U;
    constexpr size_t kVfatMaxSlots = ((kMaxNameLen + 12U) / 13U) + 1U;
    uint64_t slot_offs[kVfatMaxSlots]{};
    static_assert(kVfatMaxSlots >= ((kMaxNameLen + 12U) / 13U) + 1U, "slot_offs too small");

    while (true) {
        if (cur < 2U || cur >= fs->total_clusters + 2U) {
            uint32_t new_clus = 0U;
            const int32_t arc = alloc_cluster(fs, prev, new_clus);
            if (arc != kOk) {
                return arc;
            }
            cur = new_clus;
        }
        const uint64_t clus_base = cluster_byte_offset(fs, cur);
        const size_t entries_per_clus = fs->cluster_bytes / sizeof(FatDirEntry);
        for (size_t e = 0U; e < entries_per_clus; ++e) {
            const uint64_t entry_off = clus_base + (e * sizeof(FatDirEntry));
            FatDirEntry de{};
            if (dev_read_bytes(fs, entry_off, &de, sizeof(de)) != kOk) {
                return kEio;
            }
            if (de.name[0] == 0x00U || de.name[0] == 0xE5U) {
                slot_offs[run_len++] = entry_off;
                if (run_len == slots_needed) {
                    uint8_t short_83[11]{};
                    make_short_name(name, static_cast<uint32_t>(entry_off & 0xFFU), short_83);
                    const uint8_t csum = lfn_checksum(short_83);

                    for (size_t k = 0U; k < lfn_needed; ++k) {
                        const size_t ord_num = lfn_needed - k;
                        FatLfnEntry lfn{};
                        std::memset(&lfn, 0xFF, sizeof(lfn));
                        lfn.ord = static_cast<uint8_t>(ord_num | ((k == 0U) ? 0x40U : 0U));
                        lfn.attr = kFatAttrLfn;
                        lfn.type = 0U;
                        lfn.chksum = csum;
                        lfn.fst_clus_lo = 0U;

                        const size_t char_base = (ord_num - 1U) * 13U;
                        auto get_ch16 = [&](size_t idx) noexcept -> uint16_t {
                            const size_t pos = char_base + idx;
                            if (pos < name.size()) {
                                return static_cast<uint16_t>(static_cast<uint8_t>(name[pos]));
                            }
                            if (pos == name.size()) {
                                return 0x0000U;
                            }
                            return 0xFFFFU;
                        };
                        for (size_t i = 0U; i < 5U; ++i) {
                            lfn.name1[i] = get_ch16(i);
                        }
                        for (size_t i = 0U; i < 6U; ++i) {
                            lfn.name2[i] = get_ch16(5U + i);
                        }
                        for (size_t i = 0U; i < 2U; ++i) {
                            lfn.name3[i] = get_ch16(11U + i);
                        }
                        if (dev_write_bytes(fs, slot_offs[k], &lfn, sizeof(lfn)) != kOk) {
                            return kEio;
                        }
                    }

                    FatDirEntry new_de{};
                    std::memcpy(new_de.name, short_83, 11U);
                    new_de.attr = attr;
                    new_de.fst_clus_hi = static_cast<uint16_t>((first_clus >> 16U) & 0xFFFFU);
                    new_de.fst_clus_lo = static_cast<uint16_t>(first_clus & 0xFFFFU);
                    new_de.file_size = file_size;
                    out_de_off = slot_offs[lfn_needed];
                    return dev_write_bytes(fs, out_de_off, &new_de, sizeof(new_de));
                }
            } else {
                run_len = 0U;
            }
        }
        prev = cur;
        uint32_t next = 0U;
        if (fat_get(fs, cur, next) != kOk) {
            return kEio;
        }
        cur = (next >= kFat32Eoc || next < 2U) ? 0U : next;
    }
}

[[nodiscard]] int32_t mark_deleted_range(VfatFilesystem* fs, const FoundDirEntry& found) noexcept {
    uint8_t del_mark = 0xE5U;
    if (dev_write_bytes(fs, found.byte_off, &del_mark, 1U) != kOk) {
        return kEio;
    }
    // Also mark preceding LFN entries if contiguous
    if (found.lfn_count > 0U && found.lfn_start_off < found.byte_off) {
        for (uint64_t off = found.lfn_start_off; off < found.byte_off; off += sizeof(FatDirEntry)) {
            (void)dev_write_bytes(fs, off, &del_mark, 1U);
        }
    }
    return kOk;
}

[[nodiscard]] int32_t update_dir_entry_meta(VfatFilesystem* fs, const VfatNode* node) noexcept {
    if (node == nullptr || node->dir_entry_byte_off == 0U) {
        return kOk;
    }
    FatDirEntry de{};
    if (dev_read_bytes(fs, node->dir_entry_byte_off, &de, sizeof(de)) != kOk) {
        return kEio;
    }
    de.fst_clus_hi = static_cast<uint16_t>((node->first_cluster >> 16U) & 0xFFFFU);
    de.fst_clus_lo = static_cast<uint16_t>(node->first_cluster & 0xFFFFU);
    de.file_size = node->is_dir ? 0U : node->size;
    return dev_write_bytes(fs, node->dir_entry_byte_off, &de, sizeof(de));
}

int32_t vfat_statfs(Superblock* sb, VfsStatfs* out) noexcept {
    VfatFilesystem* const fs = get_vfat_fs(sb);
    if (fs == nullptr || out == nullptr) {
        return kEinval;
    }
    uint32_t free_clus = 0U;
    for (uint32_t c = 2U; c < fs->total_clusters + 2U; ++c) {
        uint32_t val = 0U;
        if (fat_get(fs, c, val) == kOk && val == 0U) {
            ++free_clus;
        }
    }
    out->f_type = kMsdosSuperMagic;
    out->f_bsize = static_cast<int64_t>(fs->cluster_bytes);
    out->f_frsize = static_cast<int64_t>(fs->cluster_bytes);
    out->f_blocks = fs->total_clusters;
    out->f_bfree = free_clus;
    out->f_bavail = free_clus;
    out->f_files = 0U;
    out->f_ffree = 0U;
    out->f_namelen = static_cast<int64_t>(kMaxNameLen);
    out->f_flags = static_cast<int64_t>(sb->get_flags());
    return kOk;
}

void vfat_destroy_inode(Inode* inode) noexcept {
    VfatNode* const node = get_vfat_node(inode);
    if (node != nullptr) {
        *node = VfatNode{};
        inode->set_fs_private(nullptr);
    }
}

const SuperblockOperations kVfatSbOps{
    .sync_fs = nullptr,
    .alloc_inode = nullptr,
    .destroy_inode = vfat_destroy_inode,
    .statfs = vfat_statfs,
};

extern const InodeOperations kVfatInodeOps;
extern const FileOperations kVfatFileOps;

[[nodiscard]] Inode* make_vfat_inode(Superblock* sb, VfatFilesystem* fs, uint32_t parent_clus,
                                     uint64_t de_off, uint32_t first_clus, uint32_t size,
                                     bool is_dir, bool is_ro) noexcept {
    VfatNode* const node = alloc_vfat_node(fs);
    if (node == nullptr) {
        return nullptr;
    }
    Inode* const inode = vfs_alloc_inode(sb);
    if (inode == nullptr) {
        *node = VfatNode{};
        return nullptr;
    }
    node->parent_cluster = parent_clus;
    node->dir_entry_byte_off = de_off;
    node->first_cluster = first_clus;
    node->size = size;
    node->is_dir = is_dir;
    node->is_read_only = is_ro;

    inode->set_ino(fs->next_ino++);
    inode->set_mode((is_dir ? kModeDir : kModeReg) | (is_ro ? 0555U : 0755U));
    inode->set_size(is_dir ? 0U : size);
    inode->set_nlink(is_dir ? 2U : 1U);
    inode->set_i_ops(&kVfatInodeOps);
    inode->set_f_ops(&kVfatFileOps);
    inode->set_fs_private(node);
    return inode;
}

int32_t vfat_lookup(Inode* dir, Dentry* target) noexcept {
    VfatFilesystem* const fs = get_vfat_fs(dir != nullptr ? dir->get_sb() : nullptr);
    VfatNode* const dir_node = get_vfat_node(dir);
    if (fs == nullptr || dir_node == nullptr || target == nullptr || !dir_node->is_dir) {
        return kEinval;
    }
    FoundDirEntry found{};
    const int32_t rc =
        scan_dir_entry(fs, dir_node->first_cluster, 0U, target->name_view(), true, found);
    if (rc != kOk) {
        return rc;
    }
    const uint32_t clus = (static_cast<uint32_t>(found.de.fst_clus_hi) << 16U) |
                          static_cast<uint32_t>(found.de.fst_clus_lo);
    const bool is_dir = (found.de.attr & kFatAttrDirectory) != 0U;
    const bool is_ro = (found.de.attr & kFatAttrReadOnly) != 0U;
    Inode* const inode = make_vfat_inode(dir->get_sb(), fs, dir_node->first_cluster, found.byte_off,
                                         clus, found.de.file_size, is_dir, is_ro);
    if (inode == nullptr) {
        return kEnomem;
    }
    target->bind_inode(inode);
    return kOk;
}

int32_t vfat_create_common(Inode* dir, Dentry* target, bool is_dir) noexcept {
    if (dir == nullptr || dir->get_sb() == nullptr || target == nullptr) {
        return kEinval;
    }
    if (dir->get_sb()->is_read_only()) {
        return kErofs;
    }
    VfatFilesystem* const fs = get_vfat_fs(dir->get_sb());
    VfatNode* const dir_node = get_vfat_node(dir);
    if (fs == nullptr || dir_node == nullptr || !dir_node->is_dir) {
        return kEinval;
    }
    FoundDirEntry existing{};
    if (scan_dir_entry(fs, dir_node->first_cluster, 0U, target->name_view(), true, existing) ==
        kOk) {
        return kEexist;
    }

    uint32_t first_clus = 0U;
    if (is_dir) {
        const int32_t arc = alloc_cluster(fs, 0U, first_clus);
        if (arc != kOk) {
            return arc;
        }
        FatDirEntry dot{};
        std::memset(dot.name, ' ', 11U);
        dot.name[0] = '.';
        dot.attr = kFatAttrDirectory;
        dot.fst_clus_hi = static_cast<uint16_t>((first_clus >> 16U) & 0xFFFFU);
        dot.fst_clus_lo = static_cast<uint16_t>(first_clus & 0xFFFFU);

        FatDirEntry dotdot{};
        std::memset(dotdot.name, ' ', 11U);
        dotdot.name[0] = '.';
        dotdot.name[1] = '.';
        dotdot.attr = kFatAttrDirectory;
        const uint32_t parent_clus =
            (dir_node->first_cluster == fs->root_cluster) ? 0U : dir_node->first_cluster;
        dotdot.fst_clus_hi = static_cast<uint16_t>((parent_clus >> 16U) & 0xFFFFU);
        dotdot.fst_clus_lo = static_cast<uint16_t>(parent_clus & 0xFFFFU);

        const uint64_t base = cluster_byte_offset(fs, first_clus);
        (void)dev_write_bytes(fs, base, &dot, sizeof(dot));
        (void)dev_write_bytes(fs, base + sizeof(FatDirEntry), &dotdot, sizeof(dotdot));
    }

    uint64_t de_off = 0U;
    const uint8_t attr = is_dir ? kFatAttrDirectory : kFatAttrArchive;
    const int32_t wrc = write_dir_entry_with_lfn(fs, dir_node->first_cluster, target->name_view(),
                                                 attr, first_clus, 0U, de_off);
    if (wrc != kOk) {
        if (first_clus >= 2U) {
            free_cluster_chain(fs, first_clus);
        }
        return wrc;
    }

    Inode* const inode = make_vfat_inode(dir->get_sb(), fs, dir_node->first_cluster, de_off,
                                         first_clus, 0U, is_dir, false);
    if (inode == nullptr) {
        return kEnomem;
    }
    target->bind_inode(inode);
    return kOk;
}

int32_t vfat_create(Inode* dir, Dentry* target, uint32_t /*mode*/) noexcept {
    return vfat_create_common(dir, target, false);
}

int32_t vfat_mkdir(Inode* dir, Dentry* target, uint32_t /*mode*/) noexcept {
    return vfat_create_common(dir, target, true);
}

int32_t vfat_unlink(Inode* dir, Dentry* target) noexcept {
    if (dir == nullptr || dir->get_sb() == nullptr || target == nullptr) {
        return kEinval;
    }
    if (dir->get_sb()->is_read_only()) {
        return kErofs;
    }
    VfatFilesystem* const fs = get_vfat_fs(dir->get_sb());
    VfatNode* const dir_node = get_vfat_node(dir);
    if (fs == nullptr || dir_node == nullptr) {
        return kEinval;
    }
    FoundDirEntry found{};
    const int32_t rc =
        scan_dir_entry(fs, dir_node->first_cluster, 0U, target->name_view(), true, found);
    if (rc != kOk) {
        return rc;
    }
    if ((found.de.attr & kFatAttrDirectory) != 0U) {
        return kEisdir;
    }
    const uint32_t clus = (static_cast<uint32_t>(found.de.fst_clus_hi) << 16U) |
                          static_cast<uint32_t>(found.de.fst_clus_lo);
    if (clus >= 2U) {
        free_cluster_chain(fs, clus);
    }
    return mark_deleted_range(fs, found);
}

int32_t vfat_rmdir(Inode* dir, Dentry* target) noexcept {
    if (dir == nullptr || dir->get_sb() == nullptr || target == nullptr) {
        return kEinval;
    }
    if (dir->get_sb()->is_read_only()) {
        return kErofs;
    }
    VfatFilesystem* const fs = get_vfat_fs(dir->get_sb());
    VfatNode* const dir_node = get_vfat_node(dir);
    if (fs == nullptr || dir_node == nullptr) {
        return kEinval;
    }
    FoundDirEntry found{};
    const int32_t rc =
        scan_dir_entry(fs, dir_node->first_cluster, 0U, target->name_view(), true, found);
    if (rc != kOk) {
        return rc;
    }
    if ((found.de.attr & kFatAttrDirectory) == 0U) {
        return kEnotdir;
    }
    const uint32_t clus = (static_cast<uint32_t>(found.de.fst_clus_hi) << 16U) |
                          static_cast<uint32_t>(found.de.fst_clus_lo);
    if (clus >= 2U) {
        FoundDirEntry child{};
        if (scan_dir_entry(fs, clus, 0U, {}, false, child) == kOk) {
            return kEnotempty;
        }
        free_cluster_chain(fs, clus);
    }
    return mark_deleted_range(fs, found);
}

int32_t vfat_rename(Inode* old_dir, Dentry* old_dentry, Inode* new_dir,
                    Dentry* new_dentry) noexcept {
    if (old_dir == nullptr || old_dir->get_sb() == nullptr || new_dir == nullptr ||
        old_dentry == nullptr || new_dentry == nullptr) {
        return kEinval;
    }
    if (old_dir->get_sb()->is_read_only()) {
        return kErofs;
    }
    VfatFilesystem* const fs = get_vfat_fs(old_dir->get_sb());
    VfatNode* const old_dir_node = get_vfat_node(old_dir);
    VfatNode* const new_dir_node = get_vfat_node(new_dir);
    if (fs == nullptr || old_dir_node == nullptr || new_dir_node == nullptr) {
        return kEinval;
    }

    FoundDirEntry src{};
    const int32_t rc =
        scan_dir_entry(fs, old_dir_node->first_cluster, 0U, old_dentry->name_view(), true, src);
    if (rc != kOk) {
        return rc;
    }

    // Remove destination if it already exists
    FoundDirEntry dst{};
    if (scan_dir_entry(fs, new_dir_node->first_cluster, 0U, new_dentry->name_view(), true, dst) ==
        kOk) {
        const uint32_t dclus = (static_cast<uint32_t>(dst.de.fst_clus_hi) << 16U) |
                               static_cast<uint32_t>(dst.de.fst_clus_lo);
        if (dclus >= 2U) {
            free_cluster_chain(fs, dclus);
        }
        (void)mark_deleted_range(fs, dst);
    }

    const uint32_t src_clus = (static_cast<uint32_t>(src.de.fst_clus_hi) << 16U) |
                              static_cast<uint32_t>(src.de.fst_clus_lo);
    uint64_t new_de_off = 0U;
    const int32_t wrc =
        write_dir_entry_with_lfn(fs, new_dir_node->first_cluster, new_dentry->name_view(),
                                 src.de.attr, src_clus, src.de.file_size, new_de_off);
    if (wrc != kOk) {
        return wrc;
    }
    if (old_dentry->get_inode() != nullptr) {
        if (VfatNode* const vn = get_vfat_node(old_dentry->get_inode()); vn != nullptr) {
            vn->parent_cluster = new_dir_node->first_cluster;
            vn->dir_entry_byte_off = new_de_off;
        }
    }
    return mark_deleted_range(fs, src);
}

int32_t vfat_truncate(Inode* inode, uint64_t new_size) noexcept {
    if (inode == nullptr || inode->get_sb() == nullptr) {
        return kEinval;
    }
    if (inode->get_sb()->is_read_only()) {
        return kErofs;
    }
    VfatFilesystem* const fs = get_vfat_fs(inode->get_sb());
    VfatNode* const node = get_vfat_node(inode);
    if (fs == nullptr || node == nullptr) {
        return kEinval;
    }
    if (node->is_dir) {
        return kEisdir;
    }
    if (new_size > 0xFFFFFFFFULL) {
        return kEinval;
    }

    const uint32_t target_sz = static_cast<uint32_t>(new_size);
    const size_t need_clusters =
        (target_sz == 0U) ? 0U : ((target_sz + fs->cluster_bytes - 1U) / fs->cluster_bytes);

    if (need_clusters == 0U) {
        if (node->first_cluster >= 2U) {
            free_cluster_chain(fs, node->first_cluster);
            node->first_cluster = 0U;
        }
    } else {
        uint32_t cur = node->first_cluster;
        uint32_t prev = 0U;
        for (size_t idx = 0U; idx < need_clusters; ++idx) {
            if (cur < 2U || cur >= fs->total_clusters + 2U) {
                uint32_t new_c = 0U;
                const int32_t arc = alloc_cluster(fs, prev, new_c);
                if (arc != kOk) {
                    return arc;
                }
                if (node->first_cluster < 2U) {
                    node->first_cluster = new_c;
                }
                cur = new_c;
            }
            prev = cur;
            uint32_t next = 0U;
            if (fat_get(fs, cur, next) != kOk) {
                return kEio;
            }
            cur = (next >= kFat32Eoc || next < 2U) ? 0U : next;
        }
        if (prev >= 2U) {
            (void)fat_set(fs, prev, kFat32EocMark);
        }
        if (cur >= 2U) {
            free_cluster_chain(fs, cur);
        }
    }

    node->size = target_sz;
    inode->set_size(target_sz);
    return update_dir_entry_meta(fs, node);
}

int64_t vfat_read(File* file, void* buf, size_t count, uint64_t* offset) noexcept {
    if (file == nullptr || file->get_inode() == nullptr || buf == nullptr || offset == nullptr) {
        return kEinval;
    }
    VfatFilesystem* const fs = get_vfat_fs(file->get_inode()->get_sb());
    VfatNode* const node = get_vfat_node(file->get_inode());
    if (fs == nullptr || node == nullptr) {
        return kEinval;
    }
    if (node->is_dir) {
        return kEisdir;
    }
    if (*offset >= node->size || count == 0U) {
        return 0;
    }
    const size_t avail = static_cast<size_t>(node->size - *offset);
    const size_t to_read = (count < avail) ? count : avail;

    uint32_t cur = node->first_cluster;
    size_t clus_idx = static_cast<size_t>(*offset / fs->cluster_bytes);
    while (clus_idx > 0U && cur >= 2U && cur < fs->total_clusters + 2U) {
        uint32_t next = 0U;
        if (fat_get(fs, cur, next) != kOk || next >= kFat32Eoc || next < 2U) {
            cur = 0U;
            break;
        }
        cur = next;
        --clus_idx;
    }

    auto* out = static_cast<uint8_t*>(buf);
    size_t done = 0U;
    size_t in_clus_off = static_cast<size_t>(*offset % fs->cluster_bytes);

    while (done < to_read && cur >= 2U && cur < fs->total_clusters + 2U) {
        const size_t clus_rem = fs->cluster_bytes - in_clus_off;
        const size_t chunk = (to_read - done < clus_rem) ? (to_read - done) : clus_rem;
        const uint64_t off = cluster_byte_offset(fs, cur) + in_clus_off;
        const int32_t rrc = dev_read_bytes(fs, off, out + done, chunk);
        if (rrc != kOk) {
            return rrc;
        }
        done += chunk;
        in_clus_off = 0U;
        if (done < to_read) {
            uint32_t next = 0U;
            if (fat_get(fs, cur, next) != kOk || next >= kFat32Eoc || next < 2U) {
                break;
            }
            cur = next;
        }
    }

    *offset += done;
    return static_cast<int64_t>(done);
}

int64_t vfat_write(File* file, const void* buf, size_t count, uint64_t* offset) noexcept {
    if (file == nullptr || file->get_inode() == nullptr || buf == nullptr || offset == nullptr) {
        return kEinval;
    }
    if (file->get_inode()->get_sb()->is_read_only()) {
        return kErofs;
    }
    VfatFilesystem* const fs = get_vfat_fs(file->get_inode()->get_sb());
    VfatNode* const node = get_vfat_node(file->get_inode());
    if (fs == nullptr || node == nullptr) {
        return kEinval;
    }
    if (node->is_dir) {
        return kEisdir;
    }
    if (count == 0U) {
        return 0;
    }
    if (*offset + count > 0xFFFFFFFFULL) {
        return kEinval;
    }

    const uint64_t end_off = *offset + count;
    if (end_off > node->size) {
        const int32_t trc = vfat_truncate(file->get_inode(), end_off);
        if (trc != kOk) {
            return trc;
        }
    }

    uint32_t cur = node->first_cluster;
    size_t clus_idx = static_cast<size_t>(*offset / fs->cluster_bytes);
    while (clus_idx > 0U && cur >= 2U && cur < fs->total_clusters + 2U) {
        uint32_t next = 0U;
        if (fat_get(fs, cur, next) != kOk || next >= kFat32Eoc || next < 2U) {
            return kEio;
        }
        cur = next;
        --clus_idx;
    }

    const auto* in = static_cast<const uint8_t*>(buf);
    size_t done = 0U;
    size_t in_clus_off = static_cast<size_t>(*offset % fs->cluster_bytes);

    while (done < count && cur >= 2U && cur < fs->total_clusters + 2U) {
        const size_t clus_rem = fs->cluster_bytes - in_clus_off;
        const size_t chunk = (count - done < clus_rem) ? (count - done) : clus_rem;
        const uint64_t off = cluster_byte_offset(fs, cur) + in_clus_off;
        const int32_t wrc = dev_write_bytes(fs, off, in + done, chunk);
        if (wrc != kOk) {
            return wrc;
        }
        done += chunk;
        in_clus_off = 0U;
        if (done < count) {
            uint32_t next = 0U;
            if (fat_get(fs, cur, next) != kOk || next >= kFat32Eoc || next < 2U) {
                break;
            }
            cur = next;
        }
    }

    *offset += done;
    return static_cast<int64_t>(done);
}

int32_t vfat_readdir(File* file, DirEntryInfo* out_entry) noexcept {
    if (file == nullptr || file->get_inode() == nullptr || out_entry == nullptr) {
        return kEinval;
    }
    VfatFilesystem* const fs = get_vfat_fs(file->get_inode()->get_sb());
    VfatNode* const dir_node = get_vfat_node(file->get_inode());
    if (fs == nullptr || dir_node == nullptr || !dir_node->is_dir) {
        return kEnotdir;
    }

    FoundDirEntry found{};
    const uint64_t idx = file->get_offset();
    const int32_t rc =
        scan_dir_entry(fs, dir_node->first_cluster, static_cast<size_t>(idx), {}, false, found);
    if (rc != kOk) {
        return rc;
    }
    const uint32_t clus = (static_cast<uint32_t>(found.de.fst_clus_hi) << 16U) |
                          static_cast<uint32_t>(found.de.fst_clus_lo);
    out_entry->ino = (clus >= 2U) ? clus : 1U;
    out_entry->type = ((found.de.attr & kFatAttrDirectory) != 0U) ? kModeDir : kModeReg;
    std::memcpy(out_entry->name, found.name, sizeof(out_entry->name));
    file->set_offset(idx + 1U);
    return kOk;
}

int32_t vfat_fsync(File* /*file*/, int32_t /*datasync*/) noexcept {
    return kOk;
}

const InodeOperations kVfatInodeOps{
    .lookup = vfat_lookup,
    .create = vfat_create,
    .mkdir = vfat_mkdir,
    .unlink = vfat_unlink,
    .rmdir = vfat_rmdir,
    .rename = vfat_rename,
    .truncate = vfat_truncate,
    .readlink = nullptr,
    .mknod = nullptr,
    .symlink = nullptr,
    .link = nullptr,
    .fallocate = nullptr,
};

const FileOperations kVfatFileOps{
    .read = vfat_read,
    .write = vfat_write,
    .open = nullptr,
    .release = nullptr,
    .lseek = nullptr,
    .ioctl = nullptr,
    .fsync = vfat_fsync,
    .readdir = vfat_readdir,
    .poll = nullptr,
    .mmap = nullptr,
};

} // namespace

void vfat_reset() noexcept {
    for (auto& fs : g_vfat_fs) {
        fs = VfatFilesystem{};
    }
}

int32_t vfat_create_sb(Kernel::Drivers::Block::BlockDevice* dev, Superblock** out_sb) noexcept {
    if (dev == nullptr || out_sb == nullptr) {
        return kEinval;
    }
    Fat32Bpb bpb{};
    if (dev->read_sectors(0U, 1U, &bpb) != 0) {
        return kEio;
    }
    if (bpb.trail_sig != 0xAA55U || bpb.bytes_per_sec != kSectorSize || bpb.sec_per_clus == 0U ||
        bpb.num_fats == 0U || bpb.fat_sz32 == 0U || bpb.root_clus < 2U) {
        return kEinval;
    }

    const uint64_t total_sec = (bpb.tot_sec16 != 0U) ? bpb.tot_sec16 : bpb.tot_sec32;
    const uint64_t fat_start = bpb.rsvd_sec_cnt;
    const uint64_t data_start = fat_start + (static_cast<uint64_t>(bpb.num_fats) * bpb.fat_sz32);
    if (total_sec <= data_start) {
        return kEinval;
    }
    const uint64_t data_secs = total_sec - data_start;
    const uint32_t total_clus = static_cast<uint32_t>(data_secs / bpb.sec_per_clus);
    if (total_clus < 2U) {
        return kEinval;
    }

    VfatFilesystem* const fs = alloc_vfat_fs();
    if (fs == nullptr) {
        return kEnomem;
    }
    fs->dev = dev;
    fs->bytes_per_sec = bpb.bytes_per_sec;
    fs->sec_per_clus = bpb.sec_per_clus;
    fs->cluster_bytes = static_cast<uint32_t>(bpb.bytes_per_sec) * bpb.sec_per_clus;
    fs->fat_start_lba = fat_start;
    fs->fat_sectors = bpb.fat_sz32;
    fs->num_fats = bpb.num_fats;
    fs->data_start_lba = data_start;
    fs->root_cluster = bpb.root_clus;
    fs->total_clusters = total_clus;

    Superblock* const sb = vfs_alloc_superblock();
    if (sb == nullptr) {
        *fs = VfatFilesystem{};
        return kEnomem;
    }
    sb->set_fs_type("vfat");
    sb->set_block_size(fs->cluster_bytes);
    sb->set_ops(&kVfatSbOps);
    sb->set_fs_private(fs);

    Inode* const root_inode = make_vfat_inode(sb, fs, 0U, 0U, fs->root_cluster, 0U, true, false);
    if (root_inode == nullptr) {
        vfs_free_superblock(sb);
        *fs = VfatFilesystem{};
        return kEnomem;
    }
    Dentry* const root_dentry = vfs_alloc_dentry(sb, nullptr, StringView("/"));
    if (root_dentry == nullptr) {
        root_inode->release();
        vfs_free_superblock(sb);
        *fs = VfatFilesystem{};
        return kEnomem;
    }
    root_dentry->bind_inode(root_inode);
    sb->set_root(root_dentry);
    *out_sb = sb;
    return kOk;
}

int32_t vfat_mount(Kernel::Drivers::Block::BlockDevice* dev, StringView mount_path,
                   Superblock** out_sb) noexcept {
    Superblock* sb = nullptr;
    const int32_t crc = vfat_create_sb(dev, &sb);
    if (crc != kOk || sb == nullptr) {
        return crc;
    }
    const int32_t mrc = vfs_mount(mount_path, sb);
    if (mrc != kOk) {
        if (Dentry* const root = sb->get_root(); root != nullptr) {
            root->release();
        }
        vfs_free_superblock(sb);
        if (VfatFilesystem* const fs = get_vfat_fs(sb); fs != nullptr) {
            *fs = VfatFilesystem{};
        }
        return mrc;
    }
    if (out_sb != nullptr) {
        *out_sb = sb;
    }
    return kOk;
}

} // namespace Kernel::FS
