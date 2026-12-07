// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "boot/initrd_cpio.hpp"

#include "mm/AddressSpace.hpp"

#include <cstring>

namespace Kernel::Boot {

namespace {

struct [[gnu::packed]] NewcHeader {
    char c_magic[6];
    char c_ino[8];
    char c_mode[8];
    char c_uid[8];
    char c_gid[8];
    char c_nlink[8];
    char c_mtime[8];
    char c_filesize[8];
    char c_maj[8];
    char c_min[8];
    char c_rmaj[8];
    char c_rmin[8];
    char c_namesize[8];
    char c_check[8];
};

static_assert(sizeof(NewcHeader) == 110U, "NewcHeader size mismatch");

constexpr uint32_t kModeTypeMask = 0170000U;
constexpr uint32_t kModeReg = 0100000U;

[[nodiscard]] bool parse_hex8(const char* digits, uint32_t& out_val) noexcept {
    uint32_t acc = 0U;
    for (size_t idx = 0U; idx < 8U; ++idx) {
        const char ch = digits[idx];
        uint32_t nibble = 0U;
        if (ch >= '0' && ch <= '9') {
            nibble = static_cast<uint32_t>(ch - '0');
        } else if (ch >= 'a' && ch <= 'f') {
            nibble = static_cast<uint32_t>(ch - 'a') + 10U;
        } else if (ch >= 'A' && ch <= 'F') {
            nibble = static_cast<uint32_t>(ch - 'A') + 10U;
        } else {
            return false;
        }
        acc = (acc << 4U) | nibble;
    }
    out_val = acc;
    return true;
}

[[nodiscard]] size_t align_up_4(size_t val) noexcept {
    return (val + 3U) & ~size_t{3U};
}

[[nodiscard]] bool match_initrd_path(const char* entry_name, size_t entry_len,
                                     const char* target_path) noexcept {
    const char* lhs = entry_name;
    size_t lhs_len = entry_len;
    if (lhs_len >= 2U && lhs[0] == '.' && lhs[1] == '/') {
        lhs += 2U;
        lhs_len -= 2U;
    } else if (lhs_len >= 1U && lhs[0] == '/') {
        lhs += 1U;
        lhs_len -= 1U;
    }

    const char* rhs = target_path;
    while (*rhs == '/') {
        ++rhs;
    }

    size_t idx = 0U;
    while (idx < lhs_len && rhs[idx] != '\0') {
        if (lhs[idx] != rhs[idx]) {
            return false;
        }
        ++idx;
    }
    return idx == lhs_len && rhs[idx] == '\0';
}

} // namespace

bool initrd_lookup_file(const InitrdLocation& initrd, const char* path, const uint8_t*& out_data,
                        size_t& out_size) noexcept {
    out_data = nullptr;
    out_size = 0U;
    if (!initrd.valid || initrd.start_paddr == 0U || initrd.size < sizeof(NewcHeader) ||
        path == nullptr || *path == '\0') {
        return false;
    }

    const auto* const base =
        reinterpret_cast<const uint8_t*>(Kernel::MM::phys_to_virt(initrd.start_paddr));
    size_t offset = 0U;

    while (offset + sizeof(NewcHeader) <= initrd.size) {
        NewcHeader hdr{};
        std::memcpy(&hdr, base + offset, sizeof(hdr));
        if (std::memcmp(hdr.c_magic, "070701", 6U) != 0 &&
            std::memcmp(hdr.c_magic, "070702", 6U) != 0) {
            return false;
        }

        uint32_t mode = 0U;
        uint32_t filesize = 0U;
        uint32_t namesize = 0U;
        if (!parse_hex8(hdr.c_mode, mode) || !parse_hex8(hdr.c_filesize, filesize) ||
            !parse_hex8(hdr.c_namesize, namesize) || namesize == 0U) {
            return false;
        }

        const size_t name_off = offset + sizeof(NewcHeader);
        const size_t data_off = align_up_4(name_off + static_cast<size_t>(namesize));
        if (data_off > initrd.size || static_cast<size_t>(filesize) > (initrd.size - data_off)) {
            return false;
        }

        const char* const name_ptr = reinterpret_cast<const char*>(base + name_off);
        const size_t name_len = static_cast<size_t>(namesize) - 1U;
        if (name_len == 10U && std::memcmp(name_ptr, "TRAILER!!!", 10U) == 0) {
            return false;
        }

        if ((mode & kModeTypeMask) == kModeReg && match_initrd_path(name_ptr, name_len, path)) {
            out_data = base + data_off;
            out_size = static_cast<size_t>(filesize);
            return true;
        }

        offset = align_up_4(data_off + static_cast<size_t>(filesize));
    }
    return false;
}

} // namespace Kernel::Boot
