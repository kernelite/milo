// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "loader/elf_loader.hpp"

#include "hal/cpu.hpp"
#include "mm/pfa.hpp"
#include "process/stack_builder.hpp"

namespace Kernel::Loader {

namespace {

constexpr size_t MAX_TRACKED_SEGMENTS = 32U;
constexpr uintptr_t PIE_DEFAULT_LOAD_BIAS = 0x0000000000400000ULL;
constexpr uintptr_t INTERP_DEFAULT_BASE = 0x0000000028000000ULL;
constexpr uintptr_t INTERP_SEARCH_STEP = 0x0000000000200000ULL; // 2 MiB alignment

struct SegmentAllocationRecord {
    uintptr_t paddr_base{0U};
    size_t num_pages{0U};
};

constexpr HAL::PageFlags translate_segment_flags(uint32_t p_flags) noexcept {
    HAL::PageFlags flags = HAL::PageFlags::User;
    if ((p_flags & PF_R) != 0U) {
        flags = flags | HAL::PageFlags::Read;
    }
    if ((p_flags & PF_W) != 0U) {
        flags = flags | HAL::PageFlags::Write;
    }
    if ((p_flags & PF_X) != 0U) {
        flags = flags | HAL::PageFlags::Execute;
    }
    return flags;
}

bool is_range_free_in_space(const MM::AddressSpace& address_space, uintptr_t start_vaddr,
                            uintptr_t end_vaddr, size_t page_size) noexcept {
    if (start_vaddr >= end_vaddr) {
        return false;
    }

    const auto platform = HAL::get_platform_info();
    const uintptr_t va_limit = MM::user_addr_space_limit();
    if (end_vaddr > va_limit) {
        return false;
    }

    const uintptr_t stack_top = platform.user_stack_top;
    const uintptr_t stack_floor = (stack_top >= Process::DEFAULT_USER_STACK_SIZE)
                                      ? (stack_top - Process::DEFAULT_USER_STACK_SIZE)
                                      : 0U;

    const uintptr_t page_mask = page_size - 1U;
    const uintptr_t first_page = start_vaddr & ~page_mask;
    const uintptr_t last_page = (end_vaddr - 1U) & ~page_mask;

    for (uintptr_t page = first_page; page <= last_page; page += page_size) {
        if (page >= stack_floor && page < stack_top) {
            return false;
        }
        if (address_space.find_vma(page) != nullptr) {
            return false;
        }
        uintptr_t tmp_paddr = 0U;
        HAL::PageFlags tmp_flags = HAL::PageFlags::None;
        uint64_t tmp_pte = 0ULL;
        if (address_space.query_user_page(page, tmp_paddr, tmp_flags) ||
            address_space.query_pte_flags(page, tmp_pte)) {
            return false;
        }
        if (page + page_size <= first_page) {
            break;
        }
    }

    return true;
}

bool find_non_overlapping_interp_base(const MM::AddressSpace& address_space, uint64_t min_seg_vaddr,
                                      uint64_t max_seg_end_vaddr, bool is_pie,
                                      uintptr_t min_base_hint, size_t page_size,
                                      uintptr_t& out_base) noexcept {
    out_base = 0U;
    if (max_seg_end_vaddr < min_seg_vaddr) {
        return false;
    }

    const uint64_t span_len = max_seg_end_vaddr - min_seg_vaddr;
    if (span_len == 0ULL) {
        return false;
    }

    const uintptr_t va_limit = MM::user_addr_space_limit();
    const uintptr_t page_mask = page_size - 1U;

    if (!is_pie) {
        const uintptr_t start_vaddr = static_cast<uintptr_t>(min_seg_vaddr);
        const uintptr_t end_vaddr = static_cast<uintptr_t>(max_seg_end_vaddr);
        if (start_vaddr == 0U || end_vaddr < start_vaddr ||
            !is_range_free_in_space(address_space, start_vaddr, end_vaddr, page_size)) {
            return false;
        }
        out_base = 0U;
        return true;
    }

    const uintptr_t aligned_hint =
        (min_base_hint + (INTERP_SEARCH_STEP - 1U)) & ~(INTERP_SEARCH_STEP - 1U);
    uintptr_t search_start =
        (aligned_hint > INTERP_DEFAULT_BASE) ? aligned_hint : INTERP_DEFAULT_BASE;
    search_start &= ~page_mask;

    if (span_len > static_cast<uint64_t>(va_limit)) {
        return false;
    }
    const uintptr_t span_size = static_cast<uintptr_t>(span_len);
    const uintptr_t max_candidate = va_limit - span_size;

    for (uintptr_t cand = search_start; cand <= max_candidate; cand += INTERP_SEARCH_STEP) {
        if (cand > UINT64_MAX - min_seg_vaddr) {
            break;
        }
        const uint64_t cand_start = static_cast<uint64_t>(cand) + min_seg_vaddr;
        const uint64_t cand_end = cand_start + span_len;
        if (cand_end > static_cast<uint64_t>(va_limit)) {
            break;
        }
        if (is_range_free_in_space(address_space, static_cast<uintptr_t>(cand_start),
                                   static_cast<uintptr_t>(cand_end), page_size)) {
            out_base = cand;
            return true;
        }
    }

    return false;
}

} // namespace

const char* elf_loader_error_str(ElfLoaderError error) noexcept {
    switch (error) {
    case ElfLoaderError::Success:
        return "Success";
    case ElfLoaderError::InvalidElf:
        return "InvalidElf";
    case ElfLoaderError::NoLoadSegments:
        return "NoLoadSegments";
    case ElfLoaderError::OutOfMemory:
        return "OutOfMemory";
    case ElfLoaderError::PageMappingFailed:
        return "PageMappingFailed";
    case ElfLoaderError::InvalidSegmentAlignment:
        return "InvalidSegmentAlignment";
    case ElfLoaderError::ArithmeticOverflow:
        return "ArithmeticOverflow";
    case ElfLoaderError::SegmentOutOfBounds:
        return "SegmentOutOfBounds";
    default:
        return "UnknownError";
    }
}

Result<LoadedElf, ElfLoaderError> load_elf(const uint8_t* elf_data, size_t elf_size) noexcept {
    const auto parse_res = Elf64View::parse(elf_data, elf_size);
    if (!parse_res) {
        return ElfLoaderError::InvalidElf;
    }

    const auto& elf = parse_res.value();
    if (elf.load_segment_count() == 0U) {
        return ElfLoaderError::NoLoadSegments;
    }

    auto as_res = MM::AddressSpace::create();
    if (!as_res) {
        return ElfLoaderError::OutOfMemory;
    }
    MM::AddressSpace address_space = static_cast<MM::AddressSpace&&>(as_res.value());

    const size_t page_size = HAL::get_platform_info().page_size;
    const uintptr_t load_bias = elf.is_position_independent() ? PIE_DEFAULT_LOAD_BIAS : 0U;

    SegmentAllocationRecord tracked_allocations[MAX_TRACKED_SEGMENTS];
    size_t tracked_count = 0U;
    uintptr_t max_vaddr = 0U;
    uintptr_t phdr_vaddr = 0U;

    const auto& ehdr = elf.header();
    elf.for_each_segment([&](const Elf64Segment& seg) -> bool {
        if (seg.type == PT_PHDR) {
            phdr_vaddr = static_cast<uintptr_t>(seg.vaddr) + load_bias;
            return false;
        }
        return true;
    });

    if (phdr_vaddr == 0U) {
        elf.for_each_load_segment([&](const Elf64Segment& seg) -> bool {
            if (ehdr.e_phoff >= seg.offset && ehdr.e_phoff < (seg.offset + seg.filesz)) {
                phdr_vaddr = static_cast<uintptr_t>(seg.vaddr) + load_bias +
                             static_cast<uintptr_t>(ehdr.e_phoff - seg.offset);
                return false;
            }
            return true;
        });
    }

    auto rollback_and_abort = [&](ElfLoaderError err) -> Result<LoadedElf, ElfLoaderError> {
        for (size_t i = 0U; i < tracked_count; ++i) {
            Kernel::MM::free_frames(tracked_allocations[i].paddr_base,
                                    tracked_allocations[i].num_pages);
        }
        address_space.destroy();
        return err;
    };

    bool pipeline_failed = false;
    ElfLoaderError failure_reason = ElfLoaderError::Success;

    elf.for_each_load_segment([&](const Elf64Segment& seg) -> bool {
        if (seg.memsz == 0U) {
            return true;
        }

        if (seg.vaddr > UINT64_MAX - load_bias ||
            (seg.vaddr + load_bias) > UINT64_MAX - seg.memsz) {
            pipeline_failed = true;
            failure_reason = ElfLoaderError::ArithmeticOverflow;
            return false;
        }

        const uint64_t seg_vaddr = seg.vaddr + load_bias;
        const uint64_t page_mask = page_size - 1U;
        const uint64_t start_page = seg_vaddr & ~page_mask;
        const uint64_t end_page = (seg_vaddr + seg.memsz + page_mask) & ~page_mask;
        const size_t num_pages = static_cast<size_t>((end_page - start_page) / page_size);

        if (end_page > max_vaddr) {
            max_vaddr = static_cast<uintptr_t>(end_page);
        }

        if (tracked_count >= MAX_TRACKED_SEGMENTS) {
            pipeline_failed = true;
            failure_reason = ElfLoaderError::OutOfMemory;
            return false;
        }

        const uintptr_t paddr_base = Kernel::MM::alloc_frames(num_pages);
        if (paddr_base == 0U) {
            pipeline_failed = true;
            failure_reason = ElfLoaderError::OutOfMemory;
            return false;
        }

        tracked_allocations[tracked_count++] = SegmentAllocationRecord{
            .paddr_base = paddr_base,
            .num_pages = num_pages,
        };

        const uintptr_t higher_half_vaddr = MM::phys_to_virt(paddr_base);
        auto* const dest_base = reinterpret_cast<uint8_t*>(higher_half_vaddr);

        for (size_t i = 0U; i < num_pages * page_size; ++i) {
            dest_base[i] = 0U;
        }

        const uint64_t page_offset = seg_vaddr & page_mask;
        uint8_t* const payload_dest = dest_base + page_offset;

        if (seg.filesz > 0U && seg.data != nullptr) {
            for (size_t i = 0U; i < seg.filesz; ++i) {
                payload_dest[i] = seg.data[i];
            }
        }

        if (seg.memsz > seg.filesz) {
            uint8_t* const bss_dest = payload_dest + seg.filesz;
            const size_t bss_len = static_cast<size_t>(seg.memsz - seg.filesz);
            for (size_t i = 0U; i < bss_len; ++i) {
                bss_dest[i] = 0U;
            }
        }

        HAL::get_cpu().flush_dcache_range(higher_half_vaddr, num_pages * page_size);

        if ((seg.flags & PF_X) != 0U) {
            HAL::get_cpu().invalidate_icache();
        }

        const HAL::PageFlags page_flags = translate_segment_flags(seg.flags);
        for (size_t i = 0U; i < num_pages; ++i) {
            const uintptr_t page_vaddr = start_page + (i * page_size);
            const uintptr_t page_paddr = paddr_base + (i * page_size);

            if (!address_space.map_user_page(page_vaddr, page_paddr, page_flags)) {
                pipeline_failed = true;
                failure_reason = ElfLoaderError::PageMappingFailed;
                return false;
            }
        }

        return true;
    });

    if (pipeline_failed) {
        return rollback_and_abort(failure_reason);
    }

    return LoadedElf{
        .address_space = static_cast<MM::AddressSpace&&>(address_space),
        .entry_point = static_cast<uintptr_t>(elf.entry_point()) + load_bias,
        .max_vaddr = max_vaddr,
        .phdr_vaddr = phdr_vaddr,
        .phentsize = ehdr.e_phentsize,
        .phnum = ehdr.e_phnum,
        .loaded_segment_count = tracked_count,
    };
}

Result<LoadedInterpreter, ElfLoaderError> load_elf_interpreter(const uint8_t* elf_data,
                                                               size_t elf_size,
                                                               MM::AddressSpace& address_space,
                                                               uintptr_t min_base_hint) noexcept {
    if (!address_space.is_valid()) {
        return ElfLoaderError::PageMappingFailed;
    }

    const auto parse_res = Elf64View::parse(elf_data, elf_size);
    if (!parse_res) {
        return ElfLoaderError::InvalidElf;
    }

    const auto& elf = parse_res.value();
    if (elf.load_segment_count() == 0U) {
        return ElfLoaderError::NoLoadSegments;
    }

    const size_t page_size = HAL::get_platform_info().page_size;
    const uint64_t page_mask = page_size - 1U;
    const bool is_pie = elf.is_position_independent();

    bool has_seg = false;
    uint64_t min_seg_vaddr = UINT64_MAX;
    uint64_t max_seg_end_vaddr = 0ULL;
    bool span_overflow = false;

    elf.for_each_load_segment([&](const Elf64Segment& seg) -> bool {
        if (seg.memsz == 0U) {
            return true;
        }
        if (seg.vaddr > UINT64_MAX - seg.memsz) {
            span_overflow = true;
            return false;
        }
        const uint64_t start_aligned = seg.vaddr & ~page_mask;
        const uint64_t end_aligned = (seg.vaddr + seg.memsz + page_mask) & ~page_mask;
        if (!has_seg || start_aligned < min_seg_vaddr) {
            min_seg_vaddr = start_aligned;
        }
        if (end_aligned > max_seg_end_vaddr) {
            max_seg_end_vaddr = end_aligned;
        }
        has_seg = true;
        return true;
    });

    if (span_overflow) {
        return ElfLoaderError::ArithmeticOverflow;
    }
    if (!has_seg) {
        return ElfLoaderError::NoLoadSegments;
    }

    uintptr_t load_bias = 0U;
    if (!find_non_overlapping_interp_base(address_space, min_seg_vaddr, max_seg_end_vaddr, is_pie,
                                          min_base_hint, page_size, load_bias)) {
        return ElfLoaderError::OutOfMemory;
    }

    SegmentAllocationRecord tracked_allocations[MAX_TRACKED_SEGMENTS];
    size_t tracked_count = 0U;
    bool pipeline_failed = false;
    ElfLoaderError failure_reason = ElfLoaderError::Success;

    auto rollback_interp = [&]() noexcept {
        for (size_t i = 0U; i < tracked_count; ++i) {
            Kernel::MM::free_frames(tracked_allocations[i].paddr_base,
                                    tracked_allocations[i].num_pages);
        }
    };

    elf.for_each_load_segment([&](const Elf64Segment& seg) -> bool {
        if (seg.memsz == 0U) {
            return true;
        }

        if (seg.vaddr > UINT64_MAX - load_bias ||
            (seg.vaddr + load_bias) > UINT64_MAX - seg.memsz) {
            pipeline_failed = true;
            failure_reason = ElfLoaderError::ArithmeticOverflow;
            return false;
        }

        const uint64_t seg_vaddr = seg.vaddr + load_bias;
        const uint64_t start_page = seg_vaddr & ~page_mask;
        const uint64_t end_page = (seg_vaddr + seg.memsz + page_mask) & ~page_mask;
        const size_t num_pages = static_cast<size_t>((end_page - start_page) / page_size);

        if (tracked_count >= MAX_TRACKED_SEGMENTS) {
            pipeline_failed = true;
            failure_reason = ElfLoaderError::OutOfMemory;
            return false;
        }

        const uintptr_t paddr_base = Kernel::MM::alloc_frames(num_pages);
        if (paddr_base == 0U) {
            pipeline_failed = true;
            failure_reason = ElfLoaderError::OutOfMemory;
            return false;
        }

        tracked_allocations[tracked_count++] = SegmentAllocationRecord{
            .paddr_base = paddr_base,
            .num_pages = num_pages,
        };

        const uintptr_t higher_half_vaddr = MM::phys_to_virt(paddr_base);
        auto* const dest_base = reinterpret_cast<uint8_t*>(higher_half_vaddr);

        for (size_t i = 0U; i < num_pages * page_size; ++i) {
            dest_base[i] = 0U;
        }

        const uint64_t page_offset = seg_vaddr & page_mask;
        uint8_t* const payload_dest = dest_base + page_offset;

        if (seg.filesz > 0U && seg.data != nullptr) {
            for (size_t i = 0U; i < seg.filesz; ++i) {
                payload_dest[i] = seg.data[i];
            }
        }

        if (seg.memsz > seg.filesz) {
            uint8_t* const bss_dest = payload_dest + seg.filesz;
            const size_t bss_len = static_cast<size_t>(seg.memsz - seg.filesz);
            for (size_t i = 0U; i < bss_len; ++i) {
                bss_dest[i] = 0U;
            }
        }

        HAL::get_cpu().flush_dcache_range(higher_half_vaddr, num_pages * page_size);

        if ((seg.flags & PF_X) != 0U) {
            HAL::get_cpu().invalidate_icache();
        }

        const HAL::PageFlags page_flags = translate_segment_flags(seg.flags);
        for (size_t i = 0U; i < num_pages; ++i) {
            const uintptr_t page_vaddr = start_page + (i * page_size);
            const uintptr_t page_paddr = paddr_base + (i * page_size);

            if (!address_space.map_user_page(page_vaddr, page_paddr, page_flags)) {
                pipeline_failed = true;
                failure_reason = ElfLoaderError::PageMappingFailed;
                return false;
            }
        }

        return true;
    });

    if (pipeline_failed) {
        rollback_interp();
        return failure_reason;
    }

    const uintptr_t interp_base = is_pie ? load_bias : static_cast<uintptr_t>(min_seg_vaddr);
    const uintptr_t interp_entry = static_cast<uintptr_t>(elf.entry_point()) + load_bias;

    return LoadedInterpreter{
        .base_addr = interp_base,
        .entry_point = interp_entry,
        .loaded_segment_count = tracked_count,
    };
}

} // namespace Kernel::Loader