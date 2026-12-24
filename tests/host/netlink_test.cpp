// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/Vfs.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "net/Ipv4Stack.hpp"
#include "net/NetlinkSocket.hpp"
#include "net/NetworkDevice.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/fs.hpp"
#include "uapi/socket.hpp"
#include "uapi/sys.hpp"

#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>

namespace {

using namespace Kernel::FS;
using namespace Kernel::Net;

class DummyNlNic final : public NetworkDevice {
  public:
    MacAddress mac{0x02U, 0xAAU, 0xBBU, 0xCCU, 0xDDU, 0xEEU};
    [[nodiscard]] MacAddress mac_address() const noexcept override { return mac; }
    [[nodiscard]] bool link_up() const noexcept override { return true; }
    [[nodiscard]] int send_frame(const void* /*frame*/, size_t /*len*/) noexcept override {
        return 0;
    }
    [[nodiscard]] int receive_frame(void* /*dst_buf*/, size_t /*max_len*/) noexcept override {
        return 0;
    }
    size_t poll() noexcept override { return 0U; }
    [[nodiscard]] NetStats stats() const noexcept override { return NetStats{}; }
};

void init_nl_test_env() noexcept {
    HostTest::reset_host_hal();
    HAL::get_mmu().activate();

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
    Ipv4Stack::instance().reset();
    NetlinkSocket::reset_registry();
    Kernel::Scheduler::init();
}

struct ScopedProc final {
    Kernel::Process::Process* proc{nullptr};
    explicit ScopedProc(uint32_t ppid = 0U) noexcept
        : proc(Kernel::Process::Process::create(ppid)) {
        if (proc != nullptr) {
            auto as_res = Kernel::MM::AddressSpace::create();
            if (as_res.is_ok()) {
                proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
            }
        }
    }
    ~ScopedProc() noexcept {
        Kernel::Process::Process::set_current(nullptr);
        if (proc != nullptr) {
            Kernel::Process::Process::destroy(*proc);
            proc = nullptr;
        }
    }
    ScopedProc(const ScopedProc&) = delete;
    ScopedProc& operator=(const ScopedProc&) = delete;
    ScopedProc(ScopedProc&&) = delete;
    ScopedProc& operator=(ScopedProc&&) = delete;
};

uintptr_t map_rw_page(Kernel::Process::Process& proc, uintptr_t vaddr) noexcept {
    const uintptr_t frame = Kernel::MM::alloc_frame();
    REQUIRE(frame != 0U);
    REQUIRE(proc.address_space().map_user_page(
        vaddr, frame, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));
    return vaddr;
}

} // namespace

TEST_CASE("AF_NETLINK UAPI structs match Linux AArch64 LP64 ABI", "[netlink][uapi]") {
    CHECK(Kernel::UAPI::AF_NETLINK == 16);
    CHECK(Kernel::UAPI::NETLINK_ROUTE == 0);
    CHECK(Kernel::UAPI::NETLINK_KOBJECT_UEVENT == 15);
    CHECK(sizeof(linux_sockaddr_nl) == 12U);
    CHECK(sizeof(linux_nlmsghdr) == 16U);
    CHECK(Kernel::UAPI::nlmsg_align(17U) == 20U);
}

TEST_CASE("AF_NETLINK validates protocols, socket types, and truncated messages",
          "[netlink][errors]") {
    init_nl_test_env();
    ScopedProc scoped;
    REQUIRE(scoped.proc != nullptr);
    Kernel::Process::Process::set_current(scoped.proc);

    CHECK(Kernel::Syscalls::sys_socket(Kernel::UAPI::AF_NETLINK, Kernel::UAPI::SOCK_RAW, 99) ==
          Kernel::UAPI::ERR_EPROTONOSUPPORT);
    CHECK(Kernel::Syscalls::sys_socket(Kernel::UAPI::AF_NETLINK, Kernel::UAPI::SOCK_STREAM,
                                       Kernel::UAPI::NETLINK_ROUTE) ==
          Kernel::UAPI::ERR_EPROTONOSUPPORT);

    auto* const nl = new NetlinkSocket(Kernel::UAPI::SOCK_RAW, Kernel::UAPI::NETLINK_ROUTE);
    REQUIRE(nl != nullptr);

    const uint8_t tiny[4]{};
    CHECK(nl->send_msg(tiny, sizeof(tiny), nullptr, false, true) == kEinval);

    linux_nlmsghdr bad_len{};
    bad_len.nlmsg_len = 64U; // exceeds actual buffer length 16
    bad_len.nlmsg_type = Kernel::UAPI::RTM_GETLINK;
    CHECK(nl->send_msg(&bad_len, sizeof(bad_len), nullptr, false, true) == kEinval);

    nl->close_endpoint();
    nl->release();
}

TEST_CASE("NETLINK_ROUTE RTM_GETLINK and RTM_GETADDR return NLMSG_DONE-terminated dumps",
          "[netlink][route]") {
    init_nl_test_env();
    DummyNlNic nic;
    Ipv4Stack::instance().set_nic(&nic);

    ScopedProc scoped;
    auto* const proc = scoped.proc;
    REQUIRE(proc != nullptr);
    Kernel::Process::Process::set_current(proc);
    const uintptr_t user_page = map_rw_page(*proc, 0x0000000010000000ULL);

    const int64_t fd = Kernel::Syscalls::sys_socket(
        Kernel::UAPI::AF_NETLINK,
        static_cast<int32_t>(static_cast<uint32_t>(Kernel::UAPI::SOCK_RAW) |
                             static_cast<uint32_t>(Kernel::UAPI::SOCK_NONBLOCK)),
        Kernel::UAPI::NETLINK_ROUTE);
    REQUIRE(fd >= 0);

    linux_sockaddr_nl addr{};
    addr.nl_family = static_cast<linux_sa_family_t>(Kernel::UAPI::AF_NETLINK);
    addr.nl_pid = 4242U;
    const uintptr_t u_addr = user_page;
    const uintptr_t u_addrlen = user_page + 32U;
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), u_addr, &addr,
                                     sizeof(addr)) >= 0);
    CHECK(Kernel::Syscalls::sys_bind(static_cast<uint64_t>(fd), u_addr, sizeof(addr)) == 0);

    linux_socklen_t got_len = sizeof(addr);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), u_addrlen, &got_len,
                                     sizeof(got_len)) >= 0);
    CHECK(Kernel::Syscalls::sys_getsockname(static_cast<uint64_t>(fd), u_addr, u_addrlen) == 0);
    linux_sockaddr_nl bound{};
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space().root_paddr(), &bound, u_addr,
                                       sizeof(bound)) >= 0);
    CHECK(bound.nl_pid == 4242U);

    // Send RTM_GETLINK dump request
    linux_nlmsghdr req{};
    req.nlmsg_len = sizeof(req);
    req.nlmsg_type = Kernel::UAPI::RTM_GETLINK;
    req.nlmsg_flags = Kernel::UAPI::NLM_F_REQUEST | Kernel::UAPI::NLM_F_DUMP;
    req.nlmsg_seq = 1U;
    req.nlmsg_pid = 4242U;

    const uintptr_t u_req = user_page + 64U;
    const uintptr_t u_rx = user_page + 128U;
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), u_req, &req,
                                     sizeof(req)) >= 0);
    CHECK(Kernel::Syscalls::sys_sendto(static_cast<uint64_t>(fd), u_req, sizeof(req), 0, 0U,
                                       0ULL) == static_cast<int64_t>(sizeof(req)));

    // Expect lo, eth0, and NLMSG_DONE
    size_t link_count = 0U;
    bool saw_done = false;
    for (int i = 0; i < 4; ++i) {
        const int64_t n =
            Kernel::Syscalls::sys_recvfrom(static_cast<uint64_t>(fd), u_rx, 512U, 0, 0U, 0U);
        REQUIRE(n >= static_cast<int64_t>(sizeof(linux_nlmsghdr)));
        linux_nlmsghdr hdr{};
        REQUIRE(Kernel::MM::copy_from_user(proc->address_space().root_paddr(), &hdr, u_rx,
                                           sizeof(hdr)) >= 0);
        CHECK((hdr.nlmsg_len % 4U) == 0U);
        CHECK(hdr.nlmsg_seq == 1U);
        if (hdr.nlmsg_type == Kernel::UAPI::RTM_NEWLINK) {
            ++link_count;
        } else if (hdr.nlmsg_type == Kernel::UAPI::NLMSG_DONE) {
            saw_done = true;
            break;
        }
    }
    CHECK(link_count == 2U);
    CHECK(saw_done);

    // Send RTM_GETADDR dump request
    req.nlmsg_type = Kernel::UAPI::RTM_GETADDR;
    req.nlmsg_seq = 2U;
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), u_req, &req,
                                     sizeof(req)) >= 0);
    CHECK(Kernel::Syscalls::sys_sendto(static_cast<uint64_t>(fd), u_req, sizeof(req), 0, 0U,
                                       0ULL) == static_cast<int64_t>(sizeof(req)));

    size_t addr_count = 0U;
    saw_done = false;
    for (int i = 0; i < 4; ++i) {
        const int64_t n =
            Kernel::Syscalls::sys_recvfrom(static_cast<uint64_t>(fd), u_rx, 512U, 0, 0U, 0U);
        REQUIRE(n >= static_cast<int64_t>(sizeof(linux_nlmsghdr)));
        linux_nlmsghdr hdr{};
        REQUIRE(Kernel::MM::copy_from_user(proc->address_space().root_paddr(), &hdr, u_rx,
                                           sizeof(hdr)) >= 0);
        CHECK(hdr.nlmsg_seq == 2U);
        if (hdr.nlmsg_type == Kernel::UAPI::RTM_NEWADDR) {
            ++addr_count;
        } else if (hdr.nlmsg_type == Kernel::UAPI::NLMSG_DONE) {
            saw_done = true;
            break;
        }
    }
    CHECK(addr_count == 2U);
    CHECK(saw_done);

    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(fd)) == 0);
}

TEST_CASE("NETLINK_KOBJECT_UEVENT delivers multicast uevents and integrates with poll",
          "[netlink][uevent]") {
    init_nl_test_env();
    ScopedProc scoped;
    auto* const proc = scoped.proc;
    REQUIRE(proc != nullptr);
    Kernel::Process::Process::set_current(proc);
    const uintptr_t user_page = map_rw_page(*proc, 0x0000000010000000ULL);

    const int64_t fd = Kernel::Syscalls::sys_socket(
        Kernel::UAPI::AF_NETLINK,
        static_cast<int32_t>(static_cast<uint32_t>(Kernel::UAPI::SOCK_DGRAM) |
                             static_cast<uint32_t>(Kernel::UAPI::SOCK_NONBLOCK)),
        Kernel::UAPI::NETLINK_KOBJECT_UEVENT);
    REQUIRE(fd >= 0);

    linux_sockaddr_nl addr{};
    addr.nl_family = static_cast<linux_sa_family_t>(Kernel::UAPI::AF_NETLINK);
    addr.nl_groups = 1U;
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), user_page, &addr,
                                     sizeof(addr)) >= 0);
    CHECK(Kernel::Syscalls::sys_bind(static_cast<uint64_t>(fd), user_page, sizeof(addr)) == 0);

    auto* const file =
        Kernel::FS::File::from_handle(proc->fds().get_handle(static_cast<uint64_t>(fd)));
    REQUIRE(file != nullptr);
    CHECK((static_cast<uint16_t>(file->poll(0x0001)) & 0x0001U) == 0U);

    const char uevent[] = "add@/devices/platform/virtio-net\0ACTION=add\0SUBSYSTEM=net\0";
    NetlinkSocket::broadcast_uevent(1U, uevent, sizeof(uevent));
    CHECK((static_cast<uint16_t>(file->poll(0x0001)) & 0x0001U) != 0U);

    const uintptr_t u_rx = user_page + 128U;
    const int64_t recvd =
        Kernel::Syscalls::sys_recvfrom(static_cast<uint64_t>(fd), u_rx, sizeof(uevent), 0, 0U, 0U);
    CHECK(recvd == static_cast<int64_t>(sizeof(uevent)));

    char got[sizeof(uevent)]{};
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space().root_paddr(), got, u_rx,
                                       sizeof(got)) >= 0);
    CHECK(std::memcmp(got, uevent, sizeof(uevent)) == 0);

    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(fd)) == 0);
}

TEST_CASE("NetlinkSocket broadcast_device_uevent formats standard add uevent payload",
          "[net][netlink][uevent]") {
    init_nl_test_env();
    ScopedProc scoped;
    REQUIRE(scoped.proc != nullptr);
    Kernel::Process::Process::set_current(scoped.proc);

    const uintptr_t user_page = map_rw_page(*scoped.proc, 0x0000000010000000ULL);
    const int64_t fd = Kernel::Syscalls::sys_socket(
        Kernel::UAPI::AF_NETLINK,
        static_cast<int32_t>(static_cast<uint32_t>(Kernel::UAPI::SOCK_DGRAM) |
                             static_cast<uint32_t>(Kernel::UAPI::SOCK_NONBLOCK)),
        Kernel::UAPI::NETLINK_KOBJECT_UEVENT);
    REQUIRE(fd >= 0);

    linux_sockaddr_nl addr{};
    addr.nl_family = static_cast<linux_sa_family_t>(Kernel::UAPI::AF_NETLINK);
    addr.nl_groups = 1U;
    REQUIRE(Kernel::MM::copy_to_user(scoped.proc->address_space().root_paddr(), user_page, &addr,
                                     sizeof(addr)) >= 0);
    CHECK(Kernel::Syscalls::sys_bind(static_cast<uint64_t>(fd), user_page, sizeof(addr)) == 0);

    NetlinkSocket::broadcast_device_uevent("/devices/platform/virtio-blk", "block", "vda");

    const char expected[] = "add@/devices/platform/virtio-blk\0ACTION=add\0"
                            "DEVPATH=/devices/platform/virtio-blk\0SUBSYSTEM=block\0DEVNAME=vda";
    const uintptr_t u_rx = user_page + 128U;
    const int64_t recvd =
        Kernel::Syscalls::sys_recvfrom(static_cast<uint64_t>(fd), u_rx, 256U, 0, 0U, 0U);
    CHECK(recvd == static_cast<int64_t>(sizeof(expected)));

    char got[sizeof(expected)]{};
    REQUIRE(Kernel::MM::copy_from_user(scoped.proc->address_space().root_paddr(), got, u_rx,
                                       sizeof(got)) >= 0);
    CHECK(std::memcmp(got, expected, sizeof(expected)) == 0);

    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(fd)) == 0);
}

TEST_CASE("NetlinkSocket RTM_GETLINK/GETADDR/GETROUTE dumps and error paths",
          "[net][netlink][edge]") {
    init_nl_test_env();

    DummyNlNic nic;
    Ipv4Stack::instance().set_nic(&nic);

    auto* const proc = Kernel::Process::Process::create(0U);
    REQUIRE(proc != nullptr);
    auto as_res = Kernel::MM::AddressSpace::create();
    REQUIRE(as_res.is_ok());
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());
    Kernel::Process::Process::set_current(proc);

    const uintptr_t user_page = 0x20000000ULL;
    const uintptr_t paddr = Kernel::MM::alloc_frame();
    REQUIRE(paddr != 0U);
    REQUIRE(proc->address_space().map_user_page(
        user_page, paddr, HAL::PageFlags::User | HAL::PageFlags::Read | HAL::PageFlags::Write));

    const int64_t fd = Kernel::Syscalls::sys_socket(
        Kernel::UAPI::AF_NETLINK,
        static_cast<int32_t>(static_cast<uint32_t>(Kernel::UAPI::SOCK_RAW) |
                             static_cast<uint32_t>(Kernel::UAPI::SOCK_NONBLOCK)),
        0 /* NETLINK_ROUTE */);
    REQUIRE(fd >= 0);

    // Send RTM_GETLINK (18), RTM_GETADDR (22), RTM_GETROUTE (26) nlmsghdr requests
    struct NlHdr {
        uint32_t nlmsg_len;
        uint16_t nlmsg_type;
        uint16_t nlmsg_flags;
        uint32_t nlmsg_seq;
        uint32_t nlmsg_pid;
    };
    for (uint16_t rtm_type : {uint16_t{18U}, uint16_t{22U}, uint16_t{26U}}) {
        NlHdr req{.nlmsg_len = sizeof(NlHdr),
                  .nlmsg_type = rtm_type,
                  .nlmsg_flags = 0x0301U,
                  .nlmsg_seq = 1U,
                  .nlmsg_pid = 0U};
        REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), user_page, &req,
                                         sizeof(req)) >= 0);
        CHECK(Kernel::Syscalls::sys_sendto(static_cast<uint64_t>(fd), user_page, sizeof(req), 0, 0U,
                                           0ULL) == static_cast<int64_t>(sizeof(req)));
        CHECK(Kernel::Syscalls::sys_recvfrom(static_cast<uint64_t>(fd), user_page + 128U, 512U, 0,
                                             0U, 0U) > 0);
    }

    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(fd)) == 0);
    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*proc);
    Ipv4Stack::instance().set_nic(nullptr);
}
