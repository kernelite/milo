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
constexpr uintptr_t PIE_HIGH_LOAD_BIAS = 0x0000000080000000ULL;
constexpr uintptr_t UART_GUARD_VA = 0x09000000ULL;
constexpr uintptr_t INTERP_DEFAULT_BASE = 0x0000000028000000ULL;
constexpr uintptr_t INTERP_SEARCH_STEP = 0x0000000000200000ULL; // 2 MiB alignment
constexpr uintptr_t RESERVED_KERNEL_RAM_START = 0x0000000040000000ULL;
constexpr uintptr_t RESERVED_KERNEL_RAM_END = 0x0000000080000000ULL;

struct SegmentMapRecord {
    uintptr_t start_page{0U};
    uintptr_t end_page{0U};
};

void rollback_mapped_segments(MM::AddressSpace& address_space, const SegmentMapRecord* records,
                              size_t count, size_t page_size) noexcept {
    for (size_t s = 0U; s < count; ++s) {
        for (uintptr_t v = records[s].start_page; v < records[s].end_page; v += page_size) {
            uintptr_t paddr = 0U;
            HAL::PageFlags flags = HAL::PageFlags::None;
            if (address_space.query_user_page(v, paddr, flags)) {
                (void)address_space.unmap_user_page(v);
                Kernel::MM::free_frame(paddr);
            }
        }
    }
}

void copy_segment_slice_to_page(uint8_t* page_kva, uintptr_t page_vaddr, size_t page_size,
                                uint64_t seg_vaddr, const Elf64Segment& seg,
                                bool already_zeroed) noexcept {
    const uint64_t page_end = static_cast<uint64_t>(page_vaddr) + page_size;
    const uint64_t file_end = seg_vaddr + seg.filesz;
    const uint64_t mem_end = seg_vaddr + seg.memsz;

    if (!already_zeroed && mem_end > page_vaddr && seg_vaddr < page_end) {
        const uint64_t z_start = (seg_vaddr > page_vaddr) ? seg_vaddr : page_vaddr;
        const uint64_t z_end = (mem_end < page_end) ? mem_end : page_end;
        const size_t z_off = static_cast<size_t>(z_start - page_vaddr);
        const size_t z_len = static_cast<size_t>(z_end - z_start);
        for (size_t i = 0U; i < z_len; ++i) {
            page_kva[z_off + i] = 0U;
        }
    }

    if (seg.filesz > 0U && seg.data != nullptr && file_end > page_vaddr && seg_vaddr < page_end) {
        const uint64_t c_start = (seg_vaddr > page_vaddr) ? seg_vaddr : page_vaddr;
        const uint64_t c_end = (file_end < page_end) ? file_end : page_end;
        const size_t dst_off = static_cast<size_t>(c_start - page_vaddr);
        const size_t src_off = static_cast<size_t>(c_start - seg_vaddr);
        const size_t c_len = static_cast<size_t>(c_end - c_start);
        for (size_t i = 0U; i < c_len; ++i) {
            page_kva[dst_off + i] = seg.data[src_off + i];
        }
    }
}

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

bool map_elf_segment(MM::AddressSpace& address_space, const Elf64Segment& seg, uintptr_t load_bias,
                     size_t page_size, SegmentMapRecord* records, size_t& tracked_count,
                     uintptr_t& max_vaddr, ElfLoaderError& out_error) noexcept {
    if (seg.memsz == 0U) {
        return true;
    }

    const uint64_t page_mask = page_size - 1U;
    if (seg.vaddr > UINT64_MAX - load_bias || (seg.vaddr + load_bias) > UINT64_MAX - seg.memsz ||
        (seg.vaddr + load_bias + seg.memsz) > UINT64_MAX - page_mask) {
        out_error = ElfLoaderError::ArithmeticOverflow;
        return false;
    }

    const uint64_t seg_vaddr = seg.vaddr + load_bias;
    const uint64_t start_page = seg_vaddr & ~page_mask;
    const uint64_t end_page = (seg_vaddr + seg.memsz + page_mask) & ~page_mask;

    if (end_page > max_vaddr) {
        max_vaddr = static_cast<uintptr_t>(end_page);
    }

    if (tracked_count >= MAX_TRACKED_SEGMENTS) {
        out_error = ElfLoaderError::OutOfMemory;
        return false;
    }

    const size_t seg_pages = static_cast<size_t>((end_page - start_page) / page_size);
    if (seg_pages > Kernel::MM::pfa_free_pages_count() + 2U) {
        out_error = ElfLoaderError::OutOfMemory;
        return false;
    }

    SegmentMapRecord& rec = records[tracked_count++];
    rec.start_page = static_cast<uintptr_t>(start_page);
    rec.end_page = static_cast<uintptr_t>(start_page);

    const HAL::PageFlags page_flags = translate_segment_flags(seg.flags);
    for (uint64_t page_va = start_page; page_va < end_page; page_va += page_size) {
        const auto page_vaddr = static_cast<uintptr_t>(page_va);
        uintptr_t existing_paddr = 0U;
        HAL::PageFlags existing_flags = HAL::PageFlags::None;

        if (address_space.query_user_page(page_vaddr, existing_paddr, existing_flags)) {
            const uintptr_t kva = MM::phys_to_virt(existing_paddr);
            copy_segment_slice_to_page(reinterpret_cast<uint8_t*>(kva), page_vaddr, page_size,
                                       seg_vaddr, seg, false);
            HAL::get_cpu().flush_dcache_range(kva, page_size);
            if (!address_space.protect_user_page(page_vaddr, existing_flags | page_flags)) {
                out_error = ElfLoaderError::PageMappingFailed;
                return false;
            }
        } else {
            const uintptr_t page_paddr = Kernel::MM::alloc_frame();
            if (page_paddr == 0U) {
                out_error = ElfLoaderError::OutOfMemory;
                return false;
            }

            const uintptr_t kva = MM::phys_to_virt(page_paddr);
            auto* const page_kva = reinterpret_cast<uint8_t*>(kva);
            for (size_t i = 0U; i < page_size; ++i) {
                page_kva[i] = 0U;
            }
            copy_segment_slice_to_page(page_kva, page_vaddr, page_size, seg_vaddr, seg, true);
            HAL::get_cpu().flush_dcache_range(kva, page_size);

            if (!address_space.map_user_page(page_vaddr, page_paddr, page_flags)) {
                const bool oom = (Kernel::MM::pfa_free_pages_count() == 0U);
                Kernel::MM::free_frame(page_paddr);
                out_error = oom ? ElfLoaderError::OutOfMemory : ElfLoaderError::PageMappingFailed;
                return false;
            }
        }

        rec.end_page = page_vaddr + page_size;
    }

    if ((seg.flags & PF_X) != 0U) {
        HAL::get_cpu().invalidate_icache();
    }

    return true;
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
        if (span_len > UINT64_MAX - cand_start) {
            break;
        }
        const uint64_t cand_end = cand_start + span_len;
        if (cand_end > static_cast<uint64_t>(va_limit)) {
            break;
        }
        if (cand_end > RESERVED_KERNEL_RAM_START && cand_start < RESERVED_KERNEL_RAM_END) {
            continue;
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
    uintptr_t load_bias = 0U;
    if (elf.is_position_independent()) {
        bool crosses_uart_guard = false;
        elf.for_each_load_segment([&](const Elf64Segment& seg) -> bool {
            if (seg.memsz > 0U && (seg.vaddr > UART_GUARD_VA - PIE_DEFAULT_LOAD_BIAS ||
                                   seg.memsz > UART_GUARD_VA - PIE_DEFAULT_LOAD_BIAS - seg.vaddr)) {
                crosses_uart_guard = true;
                return false;
            }
            return true;
        });
        load_bias = crosses_uart_guard ? PIE_HIGH_LOAD_BIAS : PIE_DEFAULT_LOAD_BIAS;
    }

    SegmentMapRecord tracked_segments[MAX_TRACKED_SEGMENTS];
    size_t tracked_count = 0U;
    uintptr_t max_vaddr = 0U;
    uintptr_t phdr_vaddr = 0U;

    const auto& ehdr = elf.header();
    elf.for_each_segment([&](const Elf64Segment& seg) -> bool {
        if (seg.type == PT_PHDR) {
            if (seg.vaddr <= UINT64_MAX - load_bias) {
                phdr_vaddr = static_cast<uintptr_t>(seg.vaddr) + load_bias;
            }
            return false;
        }
        return true;
    });

    if (phdr_vaddr == 0U) {
        elf.for_each_load_segment([&](const Elf64Segment& seg) -> bool {
            if (ehdr.e_phoff >= seg.offset && ehdr.e_phoff < (seg.offset + seg.filesz)) {
                if (seg.vaddr <= UINT64_MAX - load_bias) {
                    phdr_vaddr = static_cast<uintptr_t>(seg.vaddr) + load_bias +
                                 static_cast<uintptr_t>(ehdr.e_phoff - seg.offset);
                }
                return false;
            }
            return true;
        });
    }

    auto rollback_and_abort = [&](ElfLoaderError err) -> Result<LoadedElf, ElfLoaderError> {
        rollback_mapped_segments(address_space, tracked_segments, tracked_count, page_size);
        address_space.destroy();
        return err;
    };

    bool pipeline_failed = false;
    ElfLoaderError failure_reason = ElfLoaderError::Success;

    elf.for_each_load_segment([&](const Elf64Segment& seg) -> bool {
        if (!map_elf_segment(address_space, seg, load_bias, page_size, tracked_segments,
                             tracked_count, max_vaddr, failure_reason)) {
            pipeline_failed = true;
            return false;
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
        if (seg.vaddr > UINT64_MAX - seg.memsz ||
            (seg.vaddr + seg.memsz) > UINT64_MAX - page_mask) {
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

    SegmentMapRecord tracked_segments[MAX_TRACKED_SEGMENTS];
    size_t tracked_count = 0U;
    uintptr_t interp_max_vaddr = 0U;
    bool pipeline_failed = false;
    ElfLoaderError failure_reason = ElfLoaderError::Success;

    elf.for_each_load_segment([&](const Elf64Segment& seg) -> bool {
        if (!map_elf_segment(address_space, seg, load_bias, page_size, tracked_segments,
                             tracked_count, interp_max_vaddr, failure_reason)) {
            pipeline_failed = true;
            return false;
        }
        return true;
    });

    if (pipeline_failed) {
        rollback_mapped_segments(address_space, tracked_segments, tracked_count, page_size);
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