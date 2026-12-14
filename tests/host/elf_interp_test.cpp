// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "loader/elf64.hpp"
#include "loader/elf_loader.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/stack_builder.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>
#include <string_view>

namespace {

constexpr uintptr_t RAM_BASE = HostTest::SIM_RAM_BASE;
constexpr size_t RAM_SIZE = 8UL * 1024UL * 1024UL; // 8 MiB
constexpr uintptr_t KERNEL_START = RAM_BASE;
constexpr uintptr_t KERNEL_END = RAM_BASE + (64UL * 1024UL);

void init_interp_test_env() noexcept {
    HostTest::reset_host_hal();
    Kernel::Boot::MemoryMap map{};
    map.regions[0] = Kernel::Boot::MemoryRegion{.base_paddr = RAM_BASE, .size = RAM_SIZE};
    map.count = 1U;
    map.min_paddr = RAM_BASE;
    map.max_paddr = RAM_BASE + RAM_SIZE;
    map.total_usable_bytes = RAM_SIZE;
    Kernel::MM::pfa_init(map, KERNEL_START, KERNEL_END, 0U, 0U, 0U, 0U, nullptr);
}

template <size_t Cap>
size_t build_elf_with_interp(std::array<uint8_t, Cap>& buf, uint16_t e_type, uint64_t entry,
                             uint64_t seg_vaddr, uint64_t seg_offset, uint64_t seg_filesz,
                             uint64_t seg_memsz, uint32_t seg_flags, std::string_view interp_path) {
    buf.fill(0U);
    const bool has_interp = !interp_path.empty();
    const uint16_t phnum = has_interp ? 2U : 1U;

    auto* const ehdr = reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(buf.data());
    ehdr->e_ident[Kernel::Loader::EI_MAG0] = Kernel::Loader::ELFMAG0;
    ehdr->e_ident[Kernel::Loader::EI_MAG1] = Kernel::Loader::ELFMAG1;
    ehdr->e_ident[Kernel::Loader::EI_MAG2] = Kernel::Loader::ELFMAG2;
    ehdr->e_ident[Kernel::Loader::EI_MAG3] = Kernel::Loader::ELFMAG3;
    ehdr->e_ident[Kernel::Loader::EI_CLASS] = Kernel::Loader::ELFCLASS64;
    ehdr->e_ident[Kernel::Loader::EI_DATA] = Kernel::Loader::ELFDATA2LSB;
    ehdr->e_ident[Kernel::Loader::EI_VERSION] = Kernel::Loader::EV_CURRENT;
    ehdr->e_ident[Kernel::Loader::EI_OSABI] = Kernel::Loader::ELFOSABI_SYSV;
    ehdr->e_type = e_type;
    ehdr->e_machine = Kernel::Loader::EM_AARCH64;
    ehdr->e_version = Kernel::Loader::EV_CURRENT;
    ehdr->e_entry = entry;
    ehdr->e_phoff = sizeof(Kernel::Loader::Elf64_Ehdr);
    ehdr->e_ehsize = sizeof(Kernel::Loader::Elf64_Ehdr);
    ehdr->e_phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
    ehdr->e_phnum = phnum;

    const uint64_t seg_align = HostTest::SIM_PAGE_SIZE;
    const uint64_t aligned_seg_vaddr =
        (seg_vaddr & ~(seg_align - 1U)) | (seg_offset & (seg_align - 1U));

    auto* const phdrs = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(
        buf.data() + sizeof(Kernel::Loader::Elf64_Ehdr));

    phdrs[0].p_type = Kernel::Loader::PT_LOAD;
    phdrs[0].p_flags = seg_flags;
    phdrs[0].p_offset = seg_offset;
    phdrs[0].p_vaddr = aligned_seg_vaddr;
    phdrs[0].p_paddr = aligned_seg_vaddr;
    phdrs[0].p_filesz = seg_filesz;
    phdrs[0].p_memsz = seg_memsz;
    phdrs[0].p_align = seg_align;

    size_t total_size = static_cast<size_t>(seg_offset + seg_filesz);

    if (has_interp) {
        const size_t interp_off = 0x100U;
        const size_t interp_len = interp_path.size() + 1U;
        REQUIRE(interp_off + interp_len <= Cap);
        std::memcpy(buf.data() + interp_off, interp_path.data(), interp_path.size());
        buf[interp_off + interp_path.size()] = '\0';

        phdrs[1].p_type = Kernel::Loader::PT_INTERP;
        phdrs[1].p_flags = Kernel::Loader::PF_R;
        phdrs[1].p_offset = interp_off;
        phdrs[1].p_vaddr = 0U;
        phdrs[1].p_paddr = 0U;
        phdrs[1].p_filesz = interp_len;
        phdrs[1].p_memsz = interp_len;
        phdrs[1].p_align = 1U;

        if (interp_off + interp_len > total_size) {
            total_size = interp_off + interp_len;
        }
    }

    return total_size;
}

uint64_t read_stack_u64(const Kernel::Process::UserStack& stack, uintptr_t vaddr) noexcept {
    const auto* const base =
        reinterpret_cast<const uint8_t*>(Kernel::MM::phys_to_virt(stack.phys_base));
    const size_t offset = static_cast<size_t>(vaddr - stack.virt_base);
    uint64_t val = 0ULL;
    std::memcpy(&val, base + offset, sizeof(val));
    return val;
}

} // namespace

TEST_CASE("Elf64View parses PT_INTERP path and rejects out-of-bounds PT_INTERP", "[elf][interp]") {
    std::array<uint8_t, 1024> elf_buf{};
    const size_t elf_size = build_elf_with_interp(
        elf_buf, Kernel::Loader::ET_DYN, 0x1000ULL, 0ULL, 0x200U, 0x20U, 0x20U,
        Kernel::Loader::PF_R | Kernel::Loader::PF_X, "/lib/ld-musl-aarch64.so.1");

    auto parsed = Kernel::Loader::Elf64View::parse(elf_buf.data(), elf_size);
    REQUIRE(parsed.is_ok());
    CHECK(parsed->has_interpreter());

    char interp_path[64]{};
    REQUIRE(parsed->extract_interpreter_path(interp_path, sizeof(interp_path)));
    CHECK(std::string_view(interp_path) == "/lib/ld-musl-aarch64.so.1");

    // Truncate buffer so PT_INTERP exceeds available size
    auto truncated = Kernel::Loader::Elf64View::parse(elf_buf.data(), 0x105U);
    REQUIRE(truncated.is_err());
    CHECK(truncated.error() == Kernel::Loader::ElfStatus::SegmentOutOfBounds);
}

TEST_CASE("load_elf_interpreter maps non-overlapping dynamic linker and auxv includes AT_BASE",
          "[elf][interp][auxv]") {
    init_interp_test_env();
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();

    std::array<uint8_t, 1024> main_elf{};
    constexpr uint64_t kMainSegVaddr = 0x00400200ULL;
    const size_t main_size = build_elf_with_interp(
        main_elf, Kernel::Loader::ET_EXEC, kMainSegVaddr, kMainSegVaddr, 0x200U, 0x40U, 0x40U,
        Kernel::Loader::PF_R | Kernel::Loader::PF_X, "/lib/ld-linux-aarch64.so.1");

    auto main_loaded_res = Kernel::Loader::load_elf(main_elf.data(), main_size);
    REQUIRE(main_loaded_res.is_ok());
    Kernel::Loader::LoadedElf main_loaded =
        static_cast<Kernel::Loader::LoadedElf&&>(main_loaded_res.value());

    uintptr_t main_seg_pa = 0U;
    HAL::PageFlags main_seg_flags = HAL::PageFlags::None;
    REQUIRE(main_loaded.address_space.query_user_page(kMainSegVaddr, main_seg_pa, main_seg_flags));
    const uintptr_t main_seg_frame = main_seg_pa & ~(HostTest::SIM_PAGE_SIZE - 1U);

    std::array<uint8_t, 1024> interp_elf{};
    constexpr uint64_t kInterpRelEntry = 0x0000000000000400ULL;
    const size_t interp_size =
        build_elf_with_interp(interp_elf, Kernel::Loader::ET_DYN, kInterpRelEntry, 0ULL, 0x200U,
                              0x80U, 0x100U, Kernel::Loader::PF_R | Kernel::Loader::PF_X, "");

    auto interp_res = Kernel::Loader::load_elf_interpreter(
        interp_elf.data(), interp_size, main_loaded.address_space, main_loaded.max_vaddr);
    REQUIRE(interp_res.is_ok());

    const Kernel::Loader::LoadedInterpreter interp = interp_res.value();
    CHECK(interp.base_addr != 0U);
    CHECK(interp.base_addr >= main_loaded.max_vaddr);
    CHECK(interp.entry_point == interp.base_addr + kInterpRelEntry);
    CHECK(interp.loaded_segment_count == 1U);

    uintptr_t mapped_pa = 0U;
    HAL::PageFlags mapped_flags = HAL::PageFlags::None;
    REQUIRE(main_loaded.address_space.query_user_page(interp.base_addr, mapped_pa, mapped_flags));
    CHECK(HAL::has_flag(mapped_flags, HAL::PageFlags::User));
    CHECK(HAL::has_flag(mapped_flags, HAL::PageFlags::Read));
    CHECK(HAL::has_flag(mapped_flags, HAL::PageFlags::Execute));
    const uintptr_t interp_seg_frame = mapped_pa & ~(HostTest::SIM_PAGE_SIZE - 1U);

    auto stack_res = Kernel::Process::UserStackBuilder::create_and_map(main_loaded.address_space);
    REQUIRE(stack_res.is_ok());
    Kernel::Process::UserStack stack = stack_res.value();

    Kernel::Loader::Elf64_auxv_t auxv[Kernel::Process::INTERP_AUXV_COUNT]{};
    const size_t auxv_count = Kernel::Process::populate_standard_auxv(
        main_loaded, auxv, Kernel::Process::INTERP_AUXV_COUNT, interp.base_addr);
    REQUIRE(auxv_count == Kernel::Process::INTERP_AUXV_COUNT);

    const char* const argv[] = {"/bin/dyn_app", nullptr};
    auto abi_res = Kernel::Process::UserStackBuilder::build_abi_layout(stack, 1, argv, nullptr,
                                                                       auxv, auxv_count);
    REQUIRE(abi_res.is_ok());

    // Walk stack past argc (1 word) + argv[0], argv[NULL] (2 words) + envp[NULL] (1 word)
    const uintptr_t auxv_start = abi_res.value() + (4U * sizeof(uint64_t));
    bool found_at_base = false;
    bool found_at_entry = false;
    bool found_at_phdr = false;
    bool found_at_random = false;

    for (size_t idx = 0U; idx <= auxv_count; ++idx) {
        const uintptr_t entry_addr = auxv_start + (idx * sizeof(Kernel::Loader::Elf64_auxv_t));
        const uint64_t a_type = read_stack_u64(stack, entry_addr);
        const uint64_t a_val = read_stack_u64(stack, entry_addr + 8U);
        if (a_type == Kernel::Loader::AT_BASE) {
            found_at_base = true;
            CHECK(a_val == interp.base_addr);
        } else if (a_type == Kernel::Loader::AT_ENTRY) {
            found_at_entry = true;
            CHECK(a_val == main_loaded.entry_point);
        } else if (a_type == Kernel::Loader::AT_PHDR) {
            found_at_phdr = true;
            CHECK(a_val == main_loaded.phdr_vaddr);
        } else if (a_type == Kernel::Loader::AT_RANDOM) {
            found_at_random = true;
            CHECK(a_val != 0ULL);
        }
    }

    CHECK(found_at_base);
    CHECK(found_at_entry);
    CHECK(found_at_phdr);
    CHECK(found_at_random);

    Kernel::MM::free_frames(stack.phys_base, stack.num_pages);
    Kernel::MM::free_frame(interp_seg_frame);
    Kernel::MM::free_frame(main_seg_frame);
    main_loaded.address_space.destroy();
    CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
}

TEST_CASE("load_elf handles shared boundary page and rolls back cleanly on mapping failure",
          "[elf][loader][rollback]") {
    init_interp_test_env();
    const size_t baseline_free = Kernel::MM::pfa_free_pages_count();

    std::array<uint8_t, 2048> elf_buf{};
    elf_buf.fill(0U);

    auto* const ehdr = reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(elf_buf.data());
    ehdr->e_ident[Kernel::Loader::EI_MAG0] = Kernel::Loader::ELFMAG0;
    ehdr->e_ident[Kernel::Loader::EI_MAG1] = Kernel::Loader::ELFMAG1;
    ehdr->e_ident[Kernel::Loader::EI_MAG2] = Kernel::Loader::ELFMAG2;
    ehdr->e_ident[Kernel::Loader::EI_MAG3] = Kernel::Loader::ELFMAG3;
    ehdr->e_ident[Kernel::Loader::EI_CLASS] = Kernel::Loader::ELFCLASS64;
    ehdr->e_ident[Kernel::Loader::EI_DATA] = Kernel::Loader::ELFDATA2LSB;
    ehdr->e_ident[Kernel::Loader::EI_VERSION] = Kernel::Loader::EV_CURRENT;
    ehdr->e_type = Kernel::Loader::ET_EXEC;
    ehdr->e_machine = Kernel::Loader::EM_AARCH64;
    ehdr->e_version = Kernel::Loader::EV_CURRENT;
    ehdr->e_entry = 0x00400200ULL;
    ehdr->e_phoff = sizeof(Kernel::Loader::Elf64_Ehdr);
    ehdr->e_ehsize = sizeof(Kernel::Loader::Elf64_Ehdr);
    ehdr->e_phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
    ehdr->e_phnum = 2U;

    auto* const phdrs = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(
        elf_buf.data() + sizeof(Kernel::Loader::Elf64_Ehdr));

    // Segment 0: RX at 0x00400200..0x00400240 (offset 0x200)
    phdrs[0].p_type = Kernel::Loader::PT_LOAD;
    phdrs[0].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_X;
    phdrs[0].p_offset = 0x200U;
    phdrs[0].p_vaddr = 0x00400200ULL;
    phdrs[0].p_paddr = 0x00400200ULL;
    phdrs[0].p_filesz = 0x40U;
    phdrs[0].p_memsz = 0x40U;
    phdrs[0].p_align = HostTest::SIM_PAGE_SIZE;
    elf_buf[0x200U] = 0xAAU;

    // Segment 1: RW sharing page 0x00400000 at 0x00400300..0x00401100 (offset 0x300)
    phdrs[1].p_type = Kernel::Loader::PT_LOAD;
    phdrs[1].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_W;
    phdrs[1].p_offset = 0x300U;
    phdrs[1].p_vaddr = 0x00400300ULL;
    phdrs[1].p_paddr = 0x00400300ULL;
    phdrs[1].p_filesz = 0x20U;
    phdrs[1].p_memsz = 0xE00U; // Spans into 0x00401000
    phdrs[1].p_align = HostTest::SIM_PAGE_SIZE;
    elf_buf[0x300U] = 0x55U;

    SECTION("Shared boundary page preserves both segments and merges permissions") {
        auto loaded_res = Kernel::Loader::load_elf(elf_buf.data(), 0x400U);
        REQUIRE(loaded_res.is_ok());
        auto loaded = static_cast<Kernel::Loader::LoadedElf&&>(loaded_res.value());

        uintptr_t pa0 = 0U;
        uintptr_t pa1 = 0U;
        HAL::PageFlags fl0 = HAL::PageFlags::None;
        HAL::PageFlags fl1 = HAL::PageFlags::None;
        REQUIRE(loaded.address_space.query_user_page(0x00400000ULL, pa0, fl0));
        REQUIRE(loaded.address_space.query_user_page(0x00401000ULL, pa1, fl1));
        CHECK(HAL::has_flag(fl0, HAL::PageFlags::Execute));
        CHECK(HAL::has_flag(fl0, HAL::PageFlags::Write));

        const auto* const p0 = reinterpret_cast<const uint8_t*>(Kernel::MM::phys_to_virt(pa0));
        CHECK(p0[0x200U] == 0xAAU);
        CHECK(p0[0x300U] == 0x55U);

        Kernel::MM::free_frame(pa0);
        Kernel::MM::free_frame(pa1);
        loaded.address_space.destroy();
        CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
    }

    SECTION("Mapping failure on second page rolls back all allocated frames") {
        HostTest::set_fail_map_after(1U);
        auto fail_res = Kernel::Loader::load_elf(elf_buf.data(), 0x400U);
        REQUIRE(fail_res.is_err());
        CHECK(fail_res.error() == Kernel::Loader::ElfLoaderError::PageMappingFailed);
        CHECK(Kernel::MM::pfa_free_pages_count() == baseline_free);
    }

    SECTION("Rejects p_vaddr + p_memsz arithmetic overflow at parse time") {
        phdrs[1].p_vaddr = UINT64_MAX - 0x100ULL;
        phdrs[1].p_memsz = 0x200ULL;
        phdrs[1].p_filesz = 0x20U;
        phdrs[1].p_align = 1U;
        auto overflow_res = Kernel::Loader::Elf64View::parse(elf_buf.data(), 0x400U);
        REQUIRE(overflow_res.is_err());
        CHECK(overflow_res.error() == Kernel::Loader::ElfStatus::SegmentOutOfBounds);
    }
}

TEST_CASE("elf_loader PT_PHDR, OOM, and invalid ELF paths", "[elf][loader]") {
    init_interp_test_env();

    // InvalidElf
    const uint8_t bad_bytes[16]{};
    auto bad_res = Kernel::Loader::load_elf(bad_bytes, sizeof(bad_bytes));
    REQUIRE(bad_res.is_err());
    CHECK(bad_res.error() == Kernel::Loader::ElfLoaderError::InvalidElf);

    // NoLoadSegments (valid ET_EXEC header with 1 PT_NULL phdr, 0 PT_LOAD)
    std::array<uint8_t, 0x200> zero_load{};
    auto* ehdr = reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(zero_load.data());
    ehdr->e_ident[0] = 0x7FU;
    ehdr->e_ident[1] = 'E';
    ehdr->e_ident[2] = 'L';
    ehdr->e_ident[3] = 'F';
    ehdr->e_ident[4] = Kernel::Loader::ELFCLASS64;
    ehdr->e_ident[5] = Kernel::Loader::ELFDATA2LSB;
    ehdr->e_ident[6] = Kernel::Loader::EV_CURRENT;
    ehdr->e_type = Kernel::Loader::ET_EXEC;
    ehdr->e_machine = HAL::get_platform_info().elf_machine;
    ehdr->e_version = 1U;
    ehdr->e_entry = 0x400000ULL;
    ehdr->e_phoff = sizeof(Kernel::Loader::Elf64_Ehdr);
    ehdr->e_ehsize = sizeof(Kernel::Loader::Elf64_Ehdr);
    ehdr->e_phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
    ehdr->e_phnum = 1U;
    auto no_seg_res = Kernel::Loader::load_elf(zero_load.data(), zero_load.size());
    REQUIRE(no_seg_res.is_err());
    CHECK(no_seg_res.error() == Kernel::Loader::ElfLoaderError::NoLoadSegments);

    // PT_PHDR + PT_LOAD + OutOfMemory (fail_create_root)
    ehdr->e_phnum = 2U;
    auto* phdrs = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(zero_load.data() + ehdr->e_phoff);
    phdrs[0].p_type = Kernel::Loader::PT_PHDR;
    phdrs[0].p_offset = ehdr->e_phoff;
    phdrs[0].p_vaddr = 0x400040ULL;
    phdrs[0].p_filesz = 2U * sizeof(Kernel::Loader::Elf64_Phdr);
    phdrs[0].p_memsz = 2U * sizeof(Kernel::Loader::Elf64_Phdr);
    phdrs[0].p_align = 8U;

    phdrs[1].p_type = Kernel::Loader::PT_LOAD;
    phdrs[1].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_X;
    phdrs[1].p_offset = 0U;
    phdrs[1].p_vaddr = 0x400000ULL;
    phdrs[1].p_filesz = 0x100U;
    phdrs[1].p_memsz = 0x100U;
    phdrs[1].p_align = 0x1000U;

    HostTest::set_fail_create_root(true);
    auto oom_res = Kernel::Loader::load_elf(zero_load.data(), zero_load.size());
    HostTest::set_fail_create_root(false);
    REQUIRE(oom_res.is_err());
    CHECK(oom_res.error() == Kernel::Loader::ElfLoaderError::OutOfMemory);

    auto ok_res = Kernel::Loader::load_elf(zero_load.data(), zero_load.size());
    REQUIRE(ok_res.is_ok());
    CHECK(ok_res.value().phdr_vaddr == 0x400040ULL);

    // load_elf_interpreter with non-PIE ET_EXEC interpreter
    std::array<uint8_t, 0x200> interp_exec{};
    std::memcpy(interp_exec.data(), zero_load.data(), zero_load.size());
    auto* interp_phdrs = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(
        interp_exec.data() + sizeof(Kernel::Loader::Elf64_Ehdr));
    interp_phdrs[0].p_vaddr = 0x600040ULL;
    interp_phdrs[1].p_vaddr = 0x600000ULL;
    auto interp_res = Kernel::Loader::load_elf_interpreter(
        interp_exec.data(), interp_exec.size(), ok_res.value().address_space, 0x500000ULL);
    REQUIRE(interp_res.is_ok());
    CHECK(interp_res.value().base_addr == 0x600000ULL);

    ok_res.value().address_space.destroy();
}

TEST_CASE("Elf64View validation errors and interpreter path edge cases", "[elf][loader]") {
    HostTest::reset_host_hal();

    // Status and error string tables
    using Kernel::Loader::ElfStatus;
    CHECK(std::strcmp(Kernel::Loader::elf_status_str(ElfStatus::Success), "Success") == 0);
    CHECK(std::strcmp(Kernel::Loader::elf_status_str(ElfStatus::BufferTooSmall),
                      "BufferTooSmall") == 0);
    CHECK(std::strcmp(Kernel::Loader::elf_status_str(ElfStatus::InvalidMagic), "InvalidMagic") ==
          0);
    CHECK(std::strcmp(Kernel::Loader::elf_status_str(ElfStatus::UnsupportedClass),
                      "UnsupportedClass") == 0);
    CHECK(std::strcmp(Kernel::Loader::elf_status_str(ElfStatus::UnsupportedEndianness),
                      "UnsupportedEndianness") == 0);
    CHECK(std::strcmp(Kernel::Loader::elf_status_str(ElfStatus::UnsupportedVersion),
                      "UnsupportedVersion") == 0);
    CHECK(std::strcmp(Kernel::Loader::elf_status_str(ElfStatus::UnsupportedMachine),
                      "UnsupportedMachine") == 0);
    CHECK(std::strcmp(Kernel::Loader::elf_status_str(ElfStatus::UnsupportedType),
                      "UnsupportedType") == 0);
    CHECK(std::strcmp(Kernel::Loader::elf_status_str(ElfStatus::MalformedProgramHeaderTable),
                      "MalformedProgramHeaderTable") == 0);
    CHECK(std::strcmp(Kernel::Loader::elf_status_str(ElfStatus::SegmentOutOfBounds),
                      "SegmentOutOfBounds") == 0);
    CHECK(std::strcmp(Kernel::Loader::elf_status_str(ElfStatus::InvalidSegmentAlignment),
                      "InvalidSegmentAlignment") == 0);

    using Kernel::Loader::ElfLoaderError;

    // Default-constructed Elf64View
    Kernel::Loader::Elf64View empty_view;
    CHECK_FALSE(empty_view.has_interpreter());
    char interp_buf[32]{};
    CHECK_FALSE(empty_view.extract_interpreter_path(interp_buf, sizeof(interp_buf)));

    auto make_base_elf = []() {
        std::array<uint8_t, 0x200> buf{};
        auto* eh = reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(buf.data());
        eh->e_ident[0] = 0x7FU;
        eh->e_ident[1] = 'E';
        eh->e_ident[2] = 'L';
        eh->e_ident[3] = 'F';
        eh->e_ident[4] = Kernel::Loader::ELFCLASS64;
        eh->e_ident[5] = Kernel::Loader::ELFDATA2LSB;
        eh->e_ident[6] = Kernel::Loader::EV_CURRENT;
        eh->e_type = Kernel::Loader::ET_EXEC;
        eh->e_machine = HAL::get_platform_info().elf_machine;
        eh->e_version = 1U;
        eh->e_entry = 0x400000ULL;
        eh->e_phoff = sizeof(Kernel::Loader::Elf64_Ehdr);
        eh->e_ehsize = sizeof(Kernel::Loader::Elf64_Ehdr);
        eh->e_phentsize = sizeof(Kernel::Loader::Elf64_Phdr);
        eh->e_phnum = 1U;

        auto* ph = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(buf.data() + eh->e_phoff);
        ph[0].p_type = Kernel::Loader::PT_LOAD;
        ph[0].p_flags = Kernel::Loader::PF_R | Kernel::Loader::PF_X;
        ph[0].p_offset = 0U;
        ph[0].p_vaddr = 0x400000ULL;
        ph[0].p_filesz = 0x100U;
        ph[0].p_memsz = 0x100U;
        ph[0].p_align = 0x1000U;
        return buf;
    };

    {
        auto b = make_base_elf();
        b[0] = 0U;
        CHECK(Kernel::Loader::Elf64View::parse(b.data(), b.size()).error() ==
              ElfStatus::InvalidMagic);
    }
    {
        auto b = make_base_elf();
        b[4] = 1U;
        CHECK(Kernel::Loader::Elf64View::parse(b.data(), b.size()).error() ==
              ElfStatus::UnsupportedClass);
    }
    {
        auto b = make_base_elf();
        b[5] = 2U;
        CHECK(Kernel::Loader::Elf64View::parse(b.data(), b.size()).error() ==
              ElfStatus::UnsupportedEndianness);
    }
    {
        auto b = make_base_elf();
        b[6] = 0U;
        CHECK(Kernel::Loader::Elf64View::parse(b.data(), b.size()).error() ==
              ElfStatus::UnsupportedVersion);
    }
    {
        auto b = make_base_elf();
        reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(b.data())->e_machine = 0xFFFFU;
        CHECK(Kernel::Loader::Elf64View::parse(b.data(), b.size()).error() ==
              ElfStatus::UnsupportedMachine);
    }
    {
        auto b = make_base_elf();
        reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(b.data())->e_type = 1U;
        CHECK(Kernel::Loader::Elf64View::parse(b.data(), b.size()).error() ==
              ElfStatus::UnsupportedType);
    }
    {
        auto b = make_base_elf();
        reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(b.data())->e_ehsize = 32U;
        CHECK(Kernel::Loader::Elf64View::parse(b.data(), b.size()).error() ==
              ElfStatus::MalformedProgramHeaderTable);
    }
    {
        auto b = make_base_elf();
        reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(b.data())->e_phnum = 0U;
        CHECK(Kernel::Loader::Elf64View::parse(b.data(), b.size()).error() ==
              ElfStatus::MalformedProgramHeaderTable);
    }
    {
        auto b = make_base_elf();
        reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(b.data())->e_phentsize = 32U;
        CHECK(Kernel::Loader::Elf64View::parse(b.data(), b.size()).error() ==
              ElfStatus::MalformedProgramHeaderTable);
    }
    {
        auto b = make_base_elf();
        reinterpret_cast<Kernel::Loader::Elf64_Ehdr*>(b.data())->e_phoff = 0x1000U;
        CHECK(Kernel::Loader::Elf64View::parse(b.data(), b.size()).error() ==
              ElfStatus::MalformedProgramHeaderTable);
    }
    {
        auto b = make_base_elf();
        auto* ph = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(
            b.data() + sizeof(Kernel::Loader::Elf64_Ehdr));
        ph[0].p_filesz = 0x200U;
        CHECK(Kernel::Loader::Elf64View::parse(b.data(), b.size()).error() ==
              ElfStatus::SegmentOutOfBounds);
    }
    {
        auto b = make_base_elf();
        auto* ph = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(
            b.data() + sizeof(Kernel::Loader::Elf64_Ehdr));
        ph[0].p_align = 3U;
        CHECK(Kernel::Loader::Elf64View::parse(b.data(), b.size()).error() ==
              ElfStatus::InvalidSegmentAlignment);
    }
    {
        auto b = make_base_elf();
        auto* ph = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(
            b.data() + sizeof(Kernel::Loader::Elf64_Ehdr));
        ph[0].p_vaddr = 0x400004ULL;
        CHECK(Kernel::Loader::Elf64View::parse(b.data(), b.size()).error() ==
              ElfStatus::InvalidSegmentAlignment);
    }
    {
        auto b = make_base_elf();
        auto* ph = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(
            b.data() + sizeof(Kernel::Loader::Elf64_Ehdr));
        ph[0].p_type = Kernel::Loader::PT_INTERP;
        ph[0].p_filesz = 0U;
        CHECK(Kernel::Loader::Elf64View::parse(b.data(), b.size()).error() ==
              ElfStatus::SegmentOutOfBounds);
    }

    // extract_interpreter_path edge cases on valid view without PT_INTERP
    {
        auto b = make_base_elf();
        auto parsed = Kernel::Loader::Elf64View::parse(b.data(), b.size());
        REQUIRE(parsed.is_ok());
        CHECK_FALSE(parsed.value().has_interpreter());
        CHECK_FALSE(parsed.value().extract_interpreter_path(interp_buf, 1U));
        CHECK_FALSE(parsed.value().extract_interpreter_path(interp_buf, sizeof(interp_buf)));
    }

    // load_elf_interpreter error paths
    {
        Kernel::MM::AddressSpace invalid_as;
        auto b = make_base_elf();
        CHECK(Kernel::Loader::load_elf_interpreter(b.data(), b.size(), invalid_as, 0U).error() ==
              ElfLoaderError::PageMappingFailed);
    }
    {
        auto b = make_base_elf();
        auto loaded = Kernel::Loader::load_elf(b.data(), b.size());
        REQUIRE(loaded.is_ok());
        uint8_t junk[8]{};
        CHECK(Kernel::Loader::load_elf_interpreter(junk, sizeof(junk), loaded.value().address_space,
                                                   0U)
                  .error() == ElfLoaderError::InvalidElf);

        // Non-PIE interpreter overlapping existing loaded segment at 0x400000 -> OutOfMemory
        CHECK(Kernel::Loader::load_elf_interpreter(b.data(), b.size(), loaded.value().address_space,
                                                   0U)
                  .error() == ElfLoaderError::OutOfMemory);

        // Zero-memsz PT_LOAD -> NoLoadSegments
        auto* ph = reinterpret_cast<Kernel::Loader::Elf64_Phdr*>(
            b.data() + sizeof(Kernel::Loader::Elf64_Ehdr));
        ph[0].p_filesz = 0U;
        ph[0].p_memsz = 0U;
        CHECK(Kernel::Loader::load_elf_interpreter(b.data(), b.size(), loaded.value().address_space,
                                                   0U)
                  .error() == ElfLoaderError::NoLoadSegments);

        // PT_LOAD vaddr+memsz+page_mask overflow -> ArithmeticOverflow
        ph[0].p_vaddr = UINT64_MAX - 0x100ULL;
        ph[0].p_memsz = 0x100U;
        ph[0].p_align = 0U;
        CHECK(Kernel::Loader::load_elf_interpreter(b.data(), b.size(), loaded.value().address_space,
                                                   0U)
                  .error() == ElfLoaderError::ArithmeticOverflow);

        loaded.value().address_space.destroy();
    }
}
