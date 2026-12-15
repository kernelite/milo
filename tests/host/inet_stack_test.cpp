// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/Vfs.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "net/InetSocket.hpp"
#include "net/Ipv4Stack.hpp"
#include "net/NetworkDevice.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/fs.hpp"
#include "uapi/socket.hpp"
#include "uapi/sys.hpp"
#include "uapi/termios.hpp"

#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>

namespace {

using namespace Kernel::FS;
using namespace Kernel::Net;

class MockNic final : public NetworkDevice {
  public:
    MacAddress mac{0x02U, 0x11U, 0x22U, 0x33U, 0x44U, 0x55U};
    bool up{true};
    uint8_t last_tx[ETH_MAX_FRAME_LEN]{};
    size_t last_tx_len{0U};
    size_t tx_count{0U};

    uint8_t queued_rx[ETH_MAX_FRAME_LEN]{};
    size_t queued_rx_len{0U};

    [[nodiscard]] MacAddress mac_address() const noexcept override { return mac; }
    [[nodiscard]] bool link_up() const noexcept override { return up; }

    [[nodiscard]] int send_frame(const void* frame, size_t len) noexcept override {
        if (!up || frame == nullptr || len == 0U || len > sizeof(last_tx)) {
            return -1;
        }
        std::memcpy(last_tx, frame, len);
        last_tx_len = len;
        ++tx_count;
        return 0;
    }

    [[nodiscard]] int receive_frame(void* dst_buf, size_t max_len) noexcept override {
        if (queued_rx_len == 0U || dst_buf == nullptr) {
            return 0;
        }
        const size_t copy_len = (queued_rx_len < max_len) ? queued_rx_len : max_len;
        std::memcpy(dst_buf, queued_rx, copy_len);
        queued_rx_len = 0U;
        return static_cast<int>(copy_len);
    }

    size_t poll() noexcept override { return (queued_rx_len > 0U) ? 1U : 0U; }
    [[nodiscard]] NetStats stats() const noexcept override { return NetStats{}; }
};

void init_inet_test_env() noexcept {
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
    InetSocket::reset_registry();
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

linux_sockaddr_in make_sin(uint32_t ip_host, uint16_t port_host) noexcept {
    linux_sockaddr_in sin{};
    sin.sin_family = static_cast<linux_sa_family_t>(Kernel::UAPI::AF_INET);
    sin.sin_port = htons(port_host);
    sin.sin_addr.s_addr = htonl(ip_host);
    return sin;
}

} // namespace

TEST_CASE("AF_INET UAPI sockaddr_in matches Linux AArch64 LP64 ABI", "[inet][uapi]") {
    CHECK(Kernel::UAPI::AF_INET == 2);
    CHECK(Kernel::UAPI::IPPROTO_ICMP == 1);
    CHECK(Kernel::UAPI::IPPROTO_TCP == 6);
    CHECK(Kernel::UAPI::IPPROTO_UDP == 17);
    CHECK(sizeof(linux_in_addr) == 4U);
    CHECK(sizeof(linux_sockaddr_in) == 16U);
    CHECK(offsetof(linux_sockaddr_in, sin_family) == 0U);
    CHECK(offsetof(linux_sockaddr_in, sin_port) == 2U);
    CHECK(offsetof(linux_sockaddr_in, sin_addr) == 4U);
    CHECK(offsetof(linux_sockaddr_in, sin_zero) == 8U);
}

TEST_CASE("Ipv4Stack handles ARP, ICMP echo, and drops malformed frames safely", "[inet][stack]") {
    init_inet_test_env();
    MockNic nic;
    auto& stack = Ipv4Stack::instance();
    stack.set_nic(&nic);

    // 1. Incoming ARP request for 10.0.2.15 triggers ARP reply and caches sender
    uint8_t arp_req[60]{};
    std::memset(arp_req, 0xFF, ETH_ALEN);
    const uint8_t peer_mac[ETH_ALEN] = {0x52U, 0x54U, 0x00U, 0x12U, 0x34U, 0x56U};
    std::memcpy(arp_req + ETH_ALEN, peer_mac, ETH_ALEN);
    write_be16(arp_req + 12, ETH_P_ARP);
    uint8_t* arp = arp_req + ETH_HEADER_LEN;
    write_be16(arp + 0, ARP_HRD_ETHER);
    write_be16(arp + 2, ETH_P_IP);
    arp[4] = ETH_ALEN;
    arp[5] = 4U;
    write_be16(arp + 6, ARP_OP_REQUEST);
    std::memcpy(arp + 8, peer_mac, ETH_ALEN);
    write_be32(arp + 14, kDefaultGatewayIp);
    write_be32(arp + 24, kDefaultNicIp);

    stack.rx_frame(arp_req, sizeof(arp_req));
    CHECK(stack.stats().rx_arp == 1ULL);
    CHECK(nic.tx_count == 1U);
    CHECK(read_be16(nic.last_tx + 12) == ETH_P_ARP);
    CHECK(read_be16(nic.last_tx + ETH_HEADER_LEN + 6) == ARP_OP_REPLY);

    MacAddress cached{};
    CHECK(stack.lookup_arp(kDefaultGatewayIp, cached));
    CHECK(std::memcmp(cached.bytes, peer_mac, ETH_ALEN) == 0);

    // 2. Loopback ICMP echo request produces matching ICMP echo reply
    stack.clear_last_echo_reply();
    const uint8_t ping_data[4] = {1U, 2U, 3U, 4U};
    CHECK(stack.send_icmp_echo(kLoopbackIp, 0xBEEFU, 7U, ping_data, sizeof(ping_data)) == 0);
    const auto reply = stack.last_echo_reply();
    CHECK(reply.received);
    CHECK(reply.src_ip == kLoopbackIp);
    CHECK(reply.id == 0xBEEFU);
    CHECK(reply.seq == 7U);
    CHECK(reply.payload_len == sizeof(ping_data));

    // 3. Outbound ICMP echo to gateway sends Ethernet+IPv4+ICMP frame over NIC using cached ARP
    nic.tx_count = 0U;
    CHECK(stack.send_icmp_echo(kDefaultGatewayIp, 0xCAFEU, 2U, ping_data, sizeof(ping_data)) == 0);
    CHECK(nic.tx_count == 1U);
    CHECK(read_be16(nic.last_tx + 12) == ETH_P_IP);
    CHECK(nic.last_tx[ETH_HEADER_LEN + 9] == IP_PROTO_ICMP);

    // 4. Malformed / truncated frames are dropped safely without OOB reads
    const uint64_t drops_before = stack.stats().rx_dropped;
    stack.rx_frame(nullptr, 10U);
    uint8_t tiny[8]{};
    stack.rx_frame(tiny, sizeof(tiny));

    uint8_t bad_ip[ETH_HEADER_LEN + kIpv4HeaderMinLen]{};
    write_be16(bad_ip + 12, ETH_P_IP);
    bad_ip[ETH_HEADER_LEN] = 0x65U; // wrong IP version (6)
    stack.rx_frame(bad_ip, sizeof(bad_ip));

    uint8_t bad_len_ip[ETH_HEADER_LEN + kIpv4HeaderMinLen]{};
    write_be16(bad_len_ip + 12, ETH_P_IP);
    bad_len_ip[ETH_HEADER_LEN] = 0x45U;
    write_be16(bad_len_ip + ETH_HEADER_LEN + 2, 128U); // exceeds frame len
    stack.rx_frame(bad_len_ip, sizeof(bad_len_ip));

    uint8_t bad_udp[ETH_HEADER_LEN + kIpv4HeaderMinLen + kUdpHeaderLen]{};
    write_be16(bad_udp + 12, ETH_P_IP);
    bad_udp[ETH_HEADER_LEN] = 0x45U;
    write_be16(bad_udp + ETH_HEADER_LEN + 2, kIpv4HeaderMinLen + kUdpHeaderLen);
    bad_udp[ETH_HEADER_LEN + 9] = IP_PROTO_UDP;
    write_be32(bad_udp + ETH_HEADER_LEN + 12, kLoopbackIp);
    write_be32(bad_udp + ETH_HEADER_LEN + 16, kLoopbackIp);
    write_be16(bad_udp + ETH_HEADER_LEN + 10,
               ipv4_checksum(bad_udp + ETH_HEADER_LEN, kIpv4HeaderMinLen));
    write_be16(bad_udp + ETH_HEADER_LEN + kIpv4HeaderMinLen + 4, 2U); // invalid UDP length < 8
    stack.rx_frame(bad_udp, sizeof(bad_udp));

    CHECK(stack.stats().rx_dropped == drops_before + 5ULL);
}

TEST_CASE("Loopback AF_INET UDP sockets exchange datagrams and support non-blocking poll",
          "[inet][udp][loopback]") {
    init_inet_test_env();

    auto* const srv = new InetSocket(Kernel::UAPI::SOCK_DGRAM, Kernel::UAPI::IPPROTO_UDP);
    auto* const cli = new InetSocket(Kernel::UAPI::SOCK_DGRAM, Kernel::UAPI::IPPROTO_UDP);
    REQUIRE(srv != nullptr);
    REQUIRE(cli != nullptr);

    const auto srv_addr = make_sin(kLoopbackIp, 9001U);
    CHECK(srv->bind(srv_addr) == kOk);

    // Duplicate bind without SO_REUSEADDR fails with -EADDRINUSE
    auto* const dup = new InetSocket(Kernel::UAPI::SOCK_DGRAM, Kernel::UAPI::IPPROTO_UDP);
    CHECK(dup->bind(srv_addr) == kEaddrinuse);
    dup->close_endpoint();
    dup->release();

    // Non-blocking recvfrom before data returns -EAGAIN
    uint8_t rx_buf[64]{};
    linux_sockaddr_in from_addr{};
    CHECK(srv->dgram_recvfrom(rx_buf, sizeof(rx_buf), &from_addr, true) == kEagain);
    CHECK((static_cast<uint16_t>(srv->poll(static_cast<int16_t>(0x0001U | 0x0004U))) & 0x0001U) ==
          0U);
    CHECK((static_cast<uint16_t>(srv->poll(static_cast<int16_t>(0x0001U | 0x0004U))) & 0x0004U) !=
          0U);

    const char msg[] = "hello-udp";
    CHECK(cli->dgram_sendto(msg, sizeof(msg), &srv_addr, true, true, false) ==
          static_cast<int64_t>(sizeof(msg)));
    CHECK((static_cast<uint16_t>(srv->poll(0x0001)) & 0x0001U) != 0U);

    CHECK(srv->dgram_recvfrom(rx_buf, sizeof(rx_buf), &from_addr, true) ==
          static_cast<int64_t>(sizeof(msg)));
    CHECK(std::memcmp(rx_buf, msg, sizeof(msg)) == 0);
    CHECK(ntohl(from_addr.sin_addr.s_addr) == kLoopbackIp);
    CHECK(ntohs(from_addr.sin_port) >= 49152U);

    // Reply back to client's ephemeral port
    const char ack[] = "pong";
    CHECK(srv->dgram_sendto(ack, sizeof(ack), &from_addr, true, true, false) ==
          static_cast<int64_t>(sizeof(ack)));
    CHECK(cli->dgram_recvfrom(rx_buf, sizeof(rx_buf), nullptr, true) ==
          static_cast<int64_t>(sizeof(ack)));
    CHECK(std::memcmp(rx_buf, ack, sizeof(ack)) == 0);

    cli->close_endpoint();
    cli->release();
    srv->close_endpoint();
    srv->release();
}

TEST_CASE("Loopback AF_INET TCP sockets complete handshake, exchange data, and handle shutdown",
          "[inet][tcp][loopback]") {
    init_inet_test_env();

    auto* const listener = new InetSocket(Kernel::UAPI::SOCK_STREAM, Kernel::UAPI::IPPROTO_TCP);
    auto* const client = new InetSocket(Kernel::UAPI::SOCK_STREAM, Kernel::UAPI::IPPROTO_TCP);
    REQUIRE(listener != nullptr);
    REQUIRE(client != nullptr);

    const auto bind_addr = make_sin(kLoopbackIp, 8080U);
    CHECK(listener->bind(bind_addr) == kOk);
    CHECK(listener->listen(4) == kOk);

    // Non-blocking accept returns -EAGAIN while backlog is empty
    InetSocket* accepted = nullptr;
    CHECK(listener->accept(accepted, true) == kEagain);

    CHECK(client->connect(bind_addr, true) == kOk);
    CHECK(client->state() == InetSocketState::Established);
    CHECK((static_cast<uint16_t>(listener->poll(0x0001)) & 0x0001U) != 0U);

    CHECK(listener->accept(accepted, true) == kOk);
    REQUIRE(accepted != nullptr);
    CHECK(accepted->state() == InetSocketState::Established);

    linux_sockaddr_in peer{};
    CHECK(accepted->getpeername(peer) == kOk);
    CHECK(ntohl(peer.sin_addr.s_addr) == kLoopbackIp);

    const char payload[] = "GET / HTTP/1.1\r\n";
    CHECK(client->stream_write(payload, sizeof(payload) - 1U, true, false) ==
          static_cast<int64_t>(sizeof(payload) - 1U));
    CHECK((static_cast<uint16_t>(accepted->poll(0x0001)) & 0x0001U) != 0U);

    char rx[64]{};
    CHECK(accepted->stream_read(rx, sizeof(rx), true) ==
          static_cast<int64_t>(sizeof(payload) - 1U));
    CHECK(std::memcmp(rx, payload, sizeof(payload) - 1U) == 0);

    // Graceful shutdown sends FIN -> peer sees EOF (0) and POLLHUP
    CHECK(client->shutdown_rw(Kernel::UAPI::SHUT_WR) == kOk);
    CHECK(accepted->stream_read(rx, sizeof(rx), true) == 0);
    CHECK((static_cast<uint16_t>(accepted->poll(0x0001)) & 0x0010U) != 0U);

    accepted->close_endpoint();
    accepted->release();
    client->close_endpoint();
    client->release();
    listener->close_endpoint();
    listener->release();
}

TEST_CASE("AF_INET socket syscalls work end-to-end through Process FD table", "[inet][syscall]") {
    init_inet_test_env();

    ScopedProc scoped;
    auto* const proc = scoped.proc;
    REQUIRE(proc != nullptr);
    Kernel::Process::Process::set_current(proc);

    const uintptr_t user_page = map_rw_page(*proc, 0x0000000010000000ULL);

    const int64_t srv_fd = Kernel::Syscalls::sys_socket(
        Kernel::UAPI::AF_INET,
        static_cast<int32_t>(static_cast<uint32_t>(Kernel::UAPI::SOCK_STREAM) |
                             static_cast<uint32_t>(Kernel::UAPI::SOCK_NONBLOCK)),
        0);
    const int64_t cli_fd = Kernel::Syscalls::sys_socket(
        Kernel::UAPI::AF_INET,
        static_cast<int32_t>(static_cast<uint32_t>(Kernel::UAPI::SOCK_STREAM) |
                             static_cast<uint32_t>(Kernel::UAPI::SOCK_NONBLOCK)),
        0);
    REQUIRE(srv_fd >= 0);
    REQUIRE(cli_fd >= 0);

    // Set SO_REUSEADDR & TCP_NODELAY
    int32_t one = 1;
    const uintptr_t u_opt = user_page;
    const uintptr_t u_optlen = user_page + 16U;
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), u_opt, &one,
                                     sizeof(one)) >= 0);
    CHECK(Kernel::Syscalls::sys_setsockopt(static_cast<uint64_t>(srv_fd), Kernel::UAPI::SOL_SOCKET,
                                           Kernel::UAPI::SO_REUSEADDR, u_opt, sizeof(one)) == 0);
    CHECK(Kernel::Syscalls::sys_setsockopt(static_cast<uint64_t>(cli_fd), Kernel::UAPI::SOL_TCP,
                                           Kernel::UAPI::TCP_NODELAY, u_opt, sizeof(one)) == 0);

    linux_socklen_t optlen = sizeof(int32_t);
    int32_t got_val = 0;
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), u_optlen, &optlen,
                                     sizeof(optlen)) >= 0);
    CHECK(Kernel::Syscalls::sys_getsockopt(static_cast<uint64_t>(srv_fd), Kernel::UAPI::SOL_SOCKET,
                                           Kernel::UAPI::SO_REUSEADDR, u_opt, u_optlen) == 0);
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space().root_paddr(), &got_val, u_opt,
                                       sizeof(got_val)) >= 0);
    CHECK(got_val == 1);

    const uintptr_t u_addr = user_page + 64U;
    const uintptr_t u_addrlen = user_page + 96U;
    const auto sin = make_sin(kLoopbackIp, 9090U);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), u_addr, &sin,
                                     sizeof(sin)) >= 0);

    CHECK(Kernel::Syscalls::sys_bind(static_cast<uint64_t>(srv_fd), u_addr, sizeof(sin)) == 0);
    CHECK(Kernel::Syscalls::sys_listen(static_cast<uint64_t>(srv_fd), 8) == 0);
    CHECK(Kernel::Syscalls::sys_connect(static_cast<uint64_t>(cli_fd), u_addr, sizeof(sin)) == 0);

    linux_socklen_t sin_len = sizeof(linux_sockaddr_in);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), u_addrlen, &sin_len,
                                     sizeof(sin_len)) >= 0);
    const int64_t acc_fd = Kernel::Syscalls::sys_accept4(static_cast<uint64_t>(srv_fd), u_addr,
                                                         u_addrlen, Kernel::UAPI::SOCK_CLOEXEC);
    REQUIRE(acc_fd >= 0);

    const uintptr_t u_tx = user_page + 128U;
    const uintptr_t u_rx = user_page + 256U;
    const char msg[] = "syscall-tcp-ok";
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), u_tx, msg, sizeof(msg)) >=
            0);
    CHECK(Kernel::Syscalls::sys_sendto(static_cast<uint64_t>(cli_fd), u_tx, sizeof(msg), 0, 0U,
                                       0ULL) == static_cast<int64_t>(sizeof(msg)));
    CHECK(Kernel::Syscalls::sys_recvfrom(static_cast<uint64_t>(acc_fd), u_rx, sizeof(msg), 0, 0U,
                                         0U) == static_cast<int64_t>(sizeof(msg)));

    char rx_buf[sizeof(msg)]{};
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space().root_paddr(), rx_buf, u_rx,
                                       sizeof(rx_buf)) >= 0);
    CHECK(std::memcmp(rx_buf, msg, sizeof(msg)) == 0);

    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(acc_fd)) == 0);
    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(cli_fd)) == 0);
    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(srv_fd)) == 0);
}

TEST_CASE("InetSocket UDP bind/sendto/recvfrom/connect/shutdown and Ipv4Stack bad frames",
          "[net][inet][udp][edge]") {
    init_inet_test_env();

    // Direct UDP InetSocket round-trip over loopback via syscalls
    ScopedProc scoped;
    auto* const proc = scoped.proc;
    REQUIRE(proc != nullptr);
    Kernel::Process::Process::set_current(proc);

    const uintptr_t u_page = map_rw_page(*proc, 0x0000000010000000ULL);
    const int64_t udp_srv = Kernel::Syscalls::sys_socket(
        Kernel::UAPI::AF_INET,
        static_cast<int32_t>(static_cast<uint32_t>(Kernel::UAPI::SOCK_DGRAM) |
                             static_cast<uint32_t>(Kernel::UAPI::SOCK_NONBLOCK)),
        0);
    const int64_t udp_cli = Kernel::Syscalls::sys_socket(
        Kernel::UAPI::AF_INET,
        static_cast<int32_t>(static_cast<uint32_t>(Kernel::UAPI::SOCK_DGRAM) |
                             static_cast<uint32_t>(Kernel::UAPI::SOCK_NONBLOCK)),
        0);
    REQUIRE(udp_srv >= 0);
    REQUIRE(udp_cli >= 0);

    const auto srv_addr = make_sin(kLoopbackIp, 9090U);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), u_page, &srv_addr,
                                     sizeof(srv_addr)) >= 0);
    CHECK(Kernel::Syscalls::sys_bind(static_cast<uint64_t>(udp_srv), u_page, sizeof(srv_addr)) ==
          0);
    CHECK(Kernel::Syscalls::sys_connect(static_cast<uint64_t>(udp_cli), u_page, sizeof(srv_addr)) ==
          0);

    const uintptr_t u_peer = u_page + 64U;
    const uintptr_t u_plen = u_page + 128U;
    uint32_t plen = sizeof(linux_sockaddr_in);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), u_plen, &plen,
                                     sizeof(plen)) >= 0);
    CHECK(Kernel::Syscalls::sys_getpeername(static_cast<uint64_t>(udp_cli), u_peer, u_plen) == 0);
    CHECK(Kernel::Syscalls::sys_getsockname(static_cast<uint64_t>(udp_srv), u_peer, u_plen) == 0);

    const char dgram[] = "udp-hello";
    const uintptr_t u_tx = u_page + 192U;
    const uintptr_t u_rx = u_page + 256U;
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), u_tx, dgram,
                                     sizeof(dgram)) >= 0);
    CHECK(Kernel::Syscalls::sys_sendto(static_cast<uint64_t>(udp_cli), u_tx, sizeof(dgram), 0, 0U,
                                       0ULL) == static_cast<int64_t>(sizeof(dgram)));
    CHECK(Kernel::Syscalls::sys_recvfrom(static_cast<uint64_t>(udp_srv), u_rx, sizeof(dgram), 0,
                                         u_peer, u_plen) == static_cast<int64_t>(sizeof(dgram)));
    CHECK(Kernel::Syscalls::sys_recvfrom(static_cast<uint64_t>(udp_srv), u_rx, sizeof(dgram), 0, 0U,
                                         0U) == Kernel::UAPI::ERR_EAGAIN);
    CHECK(Kernel::Syscalls::sys_shutdown(static_cast<uint64_t>(udp_cli), Kernel::UAPI::SHUT_RDWR) ==
          0);

    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(udp_cli)) == 0);
    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(udp_srv)) == 0);

    // Malformed Ethernet / IPv4 frames dropped cleanly by Ipv4Stack
    MockNic nic;
    auto& stack = Ipv4Stack::instance();
    stack.set_nic(&nic);
    uint8_t short_eth[8]{};
    stack.rx_frame(short_eth, sizeof(short_eth));
    uint8_t bad_ipv4[64]{};
    bad_ipv4[12] = 0x08U;
    bad_ipv4[13] = 0x00U;
    bad_ipv4[14] = 0x65U; // version 6 instead of 4
    stack.rx_frame(bad_ipv4, sizeof(bad_ipv4));
    stack.set_nic(nullptr);
}

TEST_CASE("TCP retransmissions, exponential backoff timeout, TIME_WAIT, and window flow control",
          "[net][inet][tcp][retx]") {
    init_inet_test_env();

    MockNic nic;
    auto& stack = Ipv4Stack::instance();
    stack.set_nic(&nic);
    const MacAddress gw_mac{.bytes = {0x52U, 0x54U, 0x00U, 0xAAU, 0xBBU, 0xCCU}};
    stack.set_arp_entry(kDefaultGatewayIp, gw_mac);

    // 1) SYN retransmission + exponential RTO backoff -> ETIMEDOUT
    auto* const syn_sock = new InetSocket(Kernel::UAPI::SOCK_STREAM, Kernel::UAPI::IPPROTO_TCP);
    REQUIRE(syn_sock != nullptr);
    linux_sockaddr_in remote{};
    remote.sin_family = static_cast<linux_sa_family_t>(Kernel::UAPI::AF_INET);
    remote.sin_port = htons(8080U);
    remote.sin_addr.s_addr = htonl(0x01010101U);

    CHECK(syn_sock->connect(remote, /*nonblock=*/true) == Kernel::FS::kEinprogress);
    CHECK(syn_sock->state() == InetSocketState::SynSent);
    CHECK(nic.tx_count == 1U);

    uint64_t now_ns = 300'000'000ULL;
    for (uint8_t r = 0U; r < kTcpMaxRetries; ++r) {
        InetSocket::tick_timers(now_ns);
        CHECK(nic.tx_count == static_cast<size_t>(2U + r));
        now_ns += 10'000'000'000ULL;
    }

    // Exceeding kTcpMaxRetries transitions to Closed with ETIMEDOUT
    InetSocket::tick_timers(now_ns);
    CHECK(syn_sock->state() == InetSocketState::Closed);
    char tmp_rx[8]{};
    CHECK(syn_sock->stream_read(tmp_rx, sizeof(tmp_rx), true) == Kernel::FS::kEtimedout);
    int32_t so_err = 0;
    size_t so_err_len = sizeof(so_err);
    REQUIRE(syn_sock->getsockopt(Kernel::UAPI::SOL_SOCKET, Kernel::UAPI::SO_ERROR, &so_err,
                                 so_err_len) == Kernel::FS::kOk);
    CHECK(so_err == -Kernel::FS::kEtimedout);
    syn_sock->close_endpoint();
    syn_sock->release();
    stack.set_nic(nullptr);

    // 2) Loopback flow control (zero window -> EAGAIN -> window reopen) + TIME_WAIT & SO_REUSEADDR
    auto* const listener = new InetSocket(Kernel::UAPI::SOCK_STREAM, Kernel::UAPI::IPPROTO_TCP);
    auto* const client = new InetSocket(Kernel::UAPI::SOCK_STREAM, Kernel::UAPI::IPPROTO_TCP);
    REQUIRE(listener != nullptr);
    REQUIRE(client != nullptr);

    linux_sockaddr_in srv_addr{};
    srv_addr.sin_family = static_cast<linux_sa_family_t>(Kernel::UAPI::AF_INET);
    srv_addr.sin_port = htons(9090U);
    srv_addr.sin_addr.s_addr = htonl(kLoopbackIp);
    REQUIRE(listener->bind(srv_addr) == Kernel::FS::kOk);
    REQUIRE(listener->listen(4) == Kernel::FS::kOk);
    REQUIRE(client->connect(srv_addr, false) == Kernel::FS::kOk);

    InetSocket* accepted = nullptr;
    REQUIRE(listener->accept(accepted, true) == Kernel::FS::kOk);
    REQUIRE(accepted != nullptr);

    linux_sockaddr_in cli_addr{};
    REQUIRE(client->getsockname(cli_addr) == Kernel::FS::kOk);

    // Peer advertises 0-byte receive window -> stream_write returns kEagain
    TcpSegmentView zero_win{};
    zero_win.src_ip = kLoopbackIp;
    zero_win.dst_ip = kLoopbackIp;
    zero_win.src_port = 9090U;
    zero_win.dst_port = ntohs(cli_addr.sin_port);
    zero_win.flags = TCP_ACK;
    zero_win.window = 0U;
    InetSocket::deliver_tcp(zero_win);
    CHECK(client->stream_write("abc", 3U, /*nonblock=*/true, true) == Kernel::FS::kEagain);

    // Peer reopens receive window -> stream_write succeeds
    zero_win.window = 4096U;
    InetSocket::deliver_tcp(zero_win);
    CHECK(client->stream_write("abc", 3U, /*nonblock=*/true, true) == 3);

    // Graceful close on both sides -> client enters TimeWait
    REQUIRE(client->shutdown_rw(Kernel::UAPI::SHUT_WR) == Kernel::FS::kOk);
    REQUIRE(accepted->shutdown_rw(Kernel::UAPI::SHUT_WR) == Kernel::FS::kOk);
    CHECK(client->state() == InetSocketState::TimeWait);

    // SO_REUSEADDR allows binding a new socket while client is in TimeWait
    auto* const reuser = new InetSocket(Kernel::UAPI::SOCK_STREAM, Kernel::UAPI::IPPROTO_TCP);
    REQUIRE(reuser != nullptr);
    int32_t reuse = 1;
    CHECK(reuser->setsockopt(Kernel::UAPI::SOL_SOCKET, Kernel::UAPI::SO_REUSEADDR, &reuse,
                             sizeof(reuse)) == Kernel::FS::kOk);
    CHECK(reuser->bind(cli_addr) == Kernel::FS::kOk);
    reuser->close_endpoint();
    reuser->release();

    // TimeWait expires after kTcpTimeWaitNs
    InetSocket::tick_timers(100'000'000'000ULL);
    CHECK(client->state() == InetSocketState::Closed);

    accepted->close_endpoint();
    accepted->release();
    client->close_endpoint();
    client->release();
    listener->close_endpoint();
    listener->release();
}

TEST_CASE("InetSocket SO_LINGER and MSG_PEEK / MSG_DONTWAIT via syscalls", "[net][inet][sockopt]") {
    init_inet_test_env();
    ScopedProc scoped;
    auto* const proc = scoped.proc;
    REQUIRE(proc != nullptr);
    Kernel::Process::Process::set_current(proc);

    const uintptr_t user_page = map_rw_page(*proc, 0x0000000010000000ULL);

    const int64_t srv_fd =
        Kernel::Syscalls::sys_socket(Kernel::UAPI::AF_INET, Kernel::UAPI::SOCK_STREAM, 0);
    const int64_t cli_fd =
        Kernel::Syscalls::sys_socket(Kernel::UAPI::AF_INET, Kernel::UAPI::SOCK_STREAM, 0);
    REQUIRE(srv_fd >= 0);
    REQUIRE(cli_fd >= 0);

    // SO_LINGER round-trip
    linux_linger linger_in{.l_onoff = 1, .l_linger = 5};
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), user_page, &linger_in,
                                     sizeof(linger_in)) >= 0);
    CHECK(Kernel::Syscalls::sys_setsockopt(static_cast<uint64_t>(cli_fd), Kernel::UAPI::SOL_SOCKET,
                                           Kernel::UAPI::SO_LINGER, user_page,
                                           sizeof(linger_in)) == 0);
    linux_socklen_t llen = sizeof(linux_linger);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), user_page + 16U, &llen,
                                     sizeof(llen)) >= 0);
    CHECK(Kernel::Syscalls::sys_getsockopt(static_cast<uint64_t>(cli_fd), Kernel::UAPI::SOL_SOCKET,
                                           Kernel::UAPI::SO_LINGER, user_page + 32U,
                                           user_page + 16U) == 0);
    linux_linger linger_out{};
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space().root_paddr(), &linger_out,
                                       user_page + 32U, sizeof(linger_out)) >= 0);
    CHECK(linger_out.l_onoff == 1);
    CHECK(linger_out.l_linger == 5);

    // Stream MSG_PEEK + MSG_DONTWAIT
    linux_sockaddr_in addr{};
    addr.sin_family = static_cast<linux_sa_family_t>(Kernel::UAPI::AF_INET);
    addr.sin_port = htons(19091U);
    addr.sin_addr.s_addr = htonl(kLoopbackIp);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), user_page, &addr,
                                     sizeof(addr)) >= 0);
    REQUIRE(Kernel::Syscalls::sys_bind(static_cast<uint64_t>(srv_fd), user_page, sizeof(addr)) ==
            0);
    REQUIRE(Kernel::Syscalls::sys_listen(static_cast<uint64_t>(srv_fd), 4) == 0);
    REQUIRE(Kernel::Syscalls::sys_connect(static_cast<uint64_t>(cli_fd), user_page, sizeof(addr)) ==
            0);
    const int64_t acc_fd = Kernel::Syscalls::sys_accept(static_cast<uint64_t>(srv_fd), 0U, 0U);
    REQUIRE(acc_fd >= 0);

    const char msg[] = "peek-tcp";
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), user_page + 64U, msg,
                                     sizeof(msg)) >= 0);
    CHECK(Kernel::Syscalls::sys_sendto(static_cast<uint64_t>(cli_fd), user_page + 64U, sizeof(msg),
                                       0, 0U, 0U) == static_cast<int64_t>(sizeof(msg)));

    const int32_t peek_flags =
        static_cast<int32_t>(static_cast<uint32_t>(Kernel::UAPI::MSG_PEEK) |
                             static_cast<uint32_t>(Kernel::UAPI::MSG_DONTWAIT));
    CHECK(Kernel::Syscalls::sys_recvfrom(static_cast<uint64_t>(acc_fd), user_page + 128U,
                                         sizeof(msg), peek_flags, 0U,
                                         0U) == static_cast<int64_t>(sizeof(msg)));
    CHECK(Kernel::Syscalls::sys_recvfrom(static_cast<uint64_t>(acc_fd), user_page + 128U,
                                         sizeof(msg), Kernel::UAPI::MSG_DONTWAIT, 0U,
                                         0U) == static_cast<int64_t>(sizeof(msg)));
    CHECK(Kernel::Syscalls::sys_recvfrom(static_cast<uint64_t>(acc_fd), user_page + 128U,
                                         sizeof(msg), Kernel::UAPI::MSG_DONTWAIT, 0U,
                                         0U) == Kernel::UAPI::ERR_EAGAIN);

    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(acc_fd)) == 0);
    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(cli_fd)) == 0);
    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(srv_fd)) == 0);

    // Datagram MSG_PEEK
    const int64_t udp_srv =
        Kernel::Syscalls::sys_socket(Kernel::UAPI::AF_INET, Kernel::UAPI::SOCK_DGRAM, 0);
    const int64_t udp_cli =
        Kernel::Syscalls::sys_socket(Kernel::UAPI::AF_INET, Kernel::UAPI::SOCK_DGRAM, 0);
    REQUIRE(udp_srv >= 0);
    REQUIRE(udp_cli >= 0);
    addr.sin_port = htons(19092U);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), user_page, &addr,
                                     sizeof(addr)) >= 0);
    REQUIRE(Kernel::Syscalls::sys_bind(static_cast<uint64_t>(udp_srv), user_page, sizeof(addr)) ==
            0);
    REQUIRE(Kernel::Syscalls::sys_sendto(static_cast<uint64_t>(udp_cli), user_page + 64U,
                                         sizeof(msg), 0, user_page,
                                         sizeof(addr)) == static_cast<int64_t>(sizeof(msg)));
    CHECK(Kernel::Syscalls::sys_recvfrom(static_cast<uint64_t>(udp_srv), user_page + 128U,
                                         sizeof(msg), peek_flags, 0U,
                                         0U) == static_cast<int64_t>(sizeof(msg)));
    CHECK(Kernel::Syscalls::sys_recvfrom(static_cast<uint64_t>(udp_srv), user_page + 128U,
                                         sizeof(msg), Kernel::UAPI::MSG_DONTWAIT, 0U,
                                         0U) == static_cast<int64_t>(sizeof(msg)));
    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(udp_cli)) == 0);
    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(udp_srv)) == 0);
}

TEST_CASE("Socket ioctl SIOCGIF* and FIONREAD on AF_INET sockets", "[net][inet][ioctl]") {
    init_inet_test_env();
    ScopedProc scoped;
    auto* const proc = scoped.proc;
    REQUIRE(proc != nullptr);
    Kernel::Process::Process::set_current(proc);

    const uintptr_t user_page = map_rw_page(*proc, 0x0000000010000000ULL);
    MockNic nic;
    Ipv4Stack::instance().set_nic(&nic);

    const int64_t srv_fd =
        Kernel::Syscalls::sys_socket(Kernel::UAPI::AF_INET, Kernel::UAPI::SOCK_STREAM, 0);
    const int64_t cli_fd =
        Kernel::Syscalls::sys_socket(Kernel::UAPI::AF_INET, Kernel::UAPI::SOCK_STREAM, 0);
    REQUIRE(srv_fd >= 0);
    REQUIRE(cli_fd >= 0);

    // SIOCGIFCONF returns lo + eth0
    linux_ifconf ifc{};
    ifc.ifc_len = static_cast<int32_t>(2U * sizeof(linux_ifreq));
    ifc.ifc_ifcu.ifc_req = reinterpret_cast<linux_ifreq*>(user_page + 64U);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), user_page, &ifc,
                                     sizeof(ifc)) >= 0);
    CHECK(Kernel::Syscalls::sys_ioctl(static_cast<uint64_t>(cli_fd), Kernel::UAPI::SIOCGIFCONF,
                                      user_page) == 0);
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space().root_paddr(), &ifc, user_page,
                                       sizeof(ifc)) >= 0);
    CHECK(ifc.ifc_len == static_cast<int32_t>(2U * sizeof(linux_ifreq)));

    linux_ifreq ifs[2]{};
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space().root_paddr(), ifs, user_page + 64U,
                                       sizeof(ifs)) >= 0);
    CHECK(std::strcmp(ifs[0].ifr_name, "lo") == 0);
    CHECK(std::strcmp(ifs[1].ifr_name, "eth0") == 0);

    // SIOCGIFFLAGS / SIOCGIFADDR / SIOCGIFNETMASK / SIOCGIFMTU / SIOCGIFINDEX on lo
    linux_ifreq ifr{};
    std::memcpy(ifr.ifr_name, "lo", 3U);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), user_page, &ifr,
                                     sizeof(ifr)) >= 0);
    CHECK(Kernel::Syscalls::sys_ioctl(static_cast<uint64_t>(cli_fd), Kernel::UAPI::SIOCGIFFLAGS,
                                      user_page) == 0);
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space().root_paddr(), &ifr, user_page,
                                       sizeof(ifr)) >= 0);
    CHECK((static_cast<uint32_t>(ifr.ifr_ifru.ifr_flags) & Kernel::UAPI::IFF_LOOPBACK) != 0U);

    CHECK(Kernel::Syscalls::sys_ioctl(static_cast<uint64_t>(cli_fd), Kernel::UAPI::SIOCGIFADDR,
                                      user_page) == 0);
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space().root_paddr(), &ifr, user_page,
                                       sizeof(ifr)) >= 0);
    CHECK(ntohl(ifr.ifr_ifru.ifr_addr.sin_addr.s_addr) == kLoopbackIp);

    CHECK(Kernel::Syscalls::sys_ioctl(static_cast<uint64_t>(cli_fd), Kernel::UAPI::SIOCGIFMTU,
                                      user_page) == 0);
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space().root_paddr(), &ifr, user_page,
                                       sizeof(ifr)) >= 0);
    CHECK(ifr.ifr_ifru.ifr_mtu == 65536);

    // Unknown interface -> -ENODEV, unknown ioctl -> -ENOTTY
    std::memcpy(ifr.ifr_name, "eth9", 5U);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), user_page, &ifr,
                                     sizeof(ifr)) >= 0);
    CHECK(Kernel::Syscalls::sys_ioctl(static_cast<uint64_t>(cli_fd), Kernel::UAPI::SIOCGIFFLAGS,
                                      user_page) == -19);
    CHECK(Kernel::Syscalls::sys_ioctl(static_cast<uint64_t>(cli_fd), 0x1234U, user_page) == -25);

    // FIONREAD on connected TCP stream
    linux_sockaddr_in addr{};
    addr.sin_family = static_cast<linux_sa_family_t>(Kernel::UAPI::AF_INET);
    addr.sin_port = htons(19100U);
    addr.sin_addr.s_addr = htonl(kLoopbackIp);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), user_page, &addr,
                                     sizeof(addr)) >= 0);
    REQUIRE(Kernel::Syscalls::sys_bind(static_cast<uint64_t>(srv_fd), user_page, sizeof(addr)) ==
            0);
    REQUIRE(Kernel::Syscalls::sys_listen(static_cast<uint64_t>(srv_fd), 4) == 0);
    REQUIRE(Kernel::Syscalls::sys_connect(static_cast<uint64_t>(cli_fd), user_page, sizeof(addr)) ==
            0);
    const int64_t acc_fd = Kernel::Syscalls::sys_accept(static_cast<uint64_t>(srv_fd), 0U, 0U);
    REQUIRE(acc_fd >= 0);

    const char msg[] = "fionread";
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), user_page + 64U, msg,
                                     sizeof(msg)) >= 0);
    REQUIRE(Kernel::Syscalls::sys_sendto(static_cast<uint64_t>(cli_fd), user_page + 64U,
                                         sizeof(msg), 0, 0U,
                                         0U) == static_cast<int64_t>(sizeof(msg)));
    int32_t avail = -1;
    CHECK(Kernel::Syscalls::sys_ioctl(static_cast<uint64_t>(acc_fd), Kernel::UAPI::FIONREAD,
                                      user_page + 128U) == 0);
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space().root_paddr(), &avail, user_page + 128U,
                                       sizeof(avail)) >= 0);
    CHECK(avail == static_cast<int32_t>(sizeof(msg)));

    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(acc_fd)) == 0);
    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(cli_fd)) == 0);
    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(srv_fd)) == 0);
    Ipv4Stack::instance().set_nic(nullptr);
}

TEST_CASE("AF_INET6 loopback ::1 TCP/UDP and IPV6_V6ONLY dual-stack ABI", "[net][inet6][syscall]") {
    init_inet_test_env();
    ScopedProc scoped;
    auto* const proc = scoped.proc;
    REQUIRE(proc != nullptr);
    Kernel::Process::Process::set_current(proc);

    const uintptr_t user_page = map_rw_page(*proc, 0x0000000010000000ULL);

    const int64_t srv_fd =
        Kernel::Syscalls::sys_socket(Kernel::UAPI::AF_INET6, Kernel::UAPI::SOCK_STREAM, 0);
    const int64_t cli_fd =
        Kernel::Syscalls::sys_socket(Kernel::UAPI::AF_INET6, Kernel::UAPI::SOCK_STREAM, 0);
    REQUIRE(srv_fd >= 0);
    REQUIRE(cli_fd >= 0);

    // IPV6_V6ONLY round-trip
    int32_t v6only = 1;
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), user_page, &v6only,
                                     sizeof(v6only)) >= 0);
    CHECK(Kernel::Syscalls::sys_setsockopt(static_cast<uint64_t>(srv_fd),
                                           Kernel::UAPI::IPPROTO_IPV6, Kernel::UAPI::IPV6_V6ONLY,
                                           user_page, sizeof(v6only)) == 0);
    linux_socklen_t optlen = sizeof(int32_t);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), user_page + 16U, &optlen,
                                     sizeof(optlen)) >= 0);
    CHECK(Kernel::Syscalls::sys_getsockopt(static_cast<uint64_t>(srv_fd),
                                           Kernel::UAPI::IPPROTO_IPV6, Kernel::UAPI::IPV6_V6ONLY,
                                           user_page + 32U, user_page + 16U) == 0);
    int32_t got_v6only = 0;
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space().root_paddr(), &got_v6only,
                                       user_page + 32U, sizeof(got_v6only)) >= 0);
    CHECK(got_v6only == 1);

    // Bind, listen, connect, accept on ::1
    linux_sockaddr_in6 addr6{};
    addr6.sin6_family = static_cast<linux_sa_family_t>(Kernel::UAPI::AF_INET6);
    addr6.sin6_port = htons(19200U);
    addr6.sin6_addr.s6_addr[15] = 1U; // ::1
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), user_page, &addr6,
                                     sizeof(addr6)) >= 0);
    REQUIRE(Kernel::Syscalls::sys_bind(static_cast<uint64_t>(srv_fd), user_page, sizeof(addr6)) ==
            0);
    REQUIRE(Kernel::Syscalls::sys_listen(static_cast<uint64_t>(srv_fd), 4) == 0);
    REQUIRE(Kernel::Syscalls::sys_connect(static_cast<uint64_t>(cli_fd), user_page,
                                          sizeof(addr6)) == 0);

    linux_socklen_t alen = sizeof(addr6);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), user_page + 64U, &alen,
                                     sizeof(alen)) >= 0);
    const int64_t acc_fd = Kernel::Syscalls::sys_accept(static_cast<uint64_t>(srv_fd),
                                                        user_page + 128U, user_page + 64U);
    REQUIRE(acc_fd >= 0);

    linux_sockaddr_in6 peer6{};
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space().root_paddr(), &peer6, user_page + 128U,
                                       sizeof(peer6)) >= 0);
    CHECK(peer6.sin6_family == static_cast<linux_sa_family_t>(Kernel::UAPI::AF_INET6));
    CHECK(peer6.sin6_addr.s6_addr[15] == 1U);

    const char msg[] = "hello-v6";
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space().root_paddr(), user_page + 256U, msg,
                                     sizeof(msg)) >= 0);
    CHECK(Kernel::Syscalls::sys_sendto(static_cast<uint64_t>(cli_fd), user_page + 256U, sizeof(msg),
                                       0, 0U, 0U) == static_cast<int64_t>(sizeof(msg)));
    CHECK(Kernel::Syscalls::sys_recvfrom(static_cast<uint64_t>(acc_fd), user_page + 320U,
                                         sizeof(msg), 0, 0U,
                                         0U) == static_cast<int64_t>(sizeof(msg)));

    char rx[16]{};
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space().root_paddr(), rx, user_page + 320U,
                                       sizeof(msg)) >= 0);
    CHECK(std::memcmp(rx, msg, sizeof(msg)) == 0);

    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(acc_fd)) == 0);
    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(cli_fd)) == 0);
    CHECK(Kernel::Syscalls::sys_close(static_cast<uint64_t>(srv_fd)) == 0);
}

TEST_CASE("QEMU user-net default IPv4 and DNS configuration", "[net][inet][dns]") {
    auto& stack = Ipv4Stack::instance();
    CHECK(kDefaultNicIp == 0x0A00020FU);
    CHECK(kDefaultNicMask == 0xFFFFFF00U);
    CHECK(kDefaultGatewayIp == 0x0A000202U);
    CHECK(kDefaultDnsIp == 0x0A000203U);
    CHECK(stack.dns_ip() == kDefaultDnsIp);

    stack.set_dns_ip(0x01010101U);
    CHECK(stack.dns_ip() == 0x01010101U);
    stack.set_dns_ip(kDefaultDnsIp);
    CHECK(stack.dns_ip() == kDefaultDnsIp);
}
