// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/Vfs.hpp"
#include "hal/mmu.hpp"
#include "ipc/Endpoint.hpp"
#include "ipc/EventLoop.hpp"
#include "ipc/Pipe.hpp"
#include "mm/AddressSpace.hpp"
#include "mm/heap.hpp"
#include "mm/pfa.hpp"
#include "mocks/host_hal.hpp"
#include "process/Process.hpp"
#include "process/Signal.hpp"
#include "syscalls/SyscallInternal.hpp"
#include "uapi/errno.hpp"
#include "uapi/ipc.hpp"
#include "uapi/sys.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <snitch/snitch.hpp>

namespace {

using Kernel::IPC::Endpoint;
using namespace Kernel::UAPI;

constexpr int16_t kPollInOut =
    static_cast<int16_t>(static_cast<uint16_t>(POLLIN) | static_cast<uint16_t>(POLLOUT));
constexpr int16_t kPollHupErr =
    static_cast<int16_t>(static_cast<uint16_t>(POLLHUP) | static_cast<uint16_t>(POLLERR));

class ScopedStdioOverride final {
  public:
    explicit ScopedStdioOverride(Kernel::Process::StdioInitFn fn) noexcept
        : m_prev(Kernel::Process::default_stdio_initializer()) {
        Kernel::Process::set_default_stdio_initializer(fn);
    }
    ~ScopedStdioOverride() noexcept { Kernel::Process::set_default_stdio_initializer(m_prev); }

    ScopedStdioOverride(const ScopedStdioOverride&) = delete;
    ScopedStdioOverride& operator=(const ScopedStdioOverride&) = delete;
    ScopedStdioOverride(ScopedStdioOverride&&) = delete;
    ScopedStdioOverride& operator=(ScopedStdioOverride&&) = delete;

  private:
    Kernel::Process::StdioInitFn m_prev{nullptr};
};

void init_ipc_host_env() noexcept {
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
    Kernel::FS::vfs_reset();
    Endpoint::reset_registry();
    Kernel::Process::Process::set_current(nullptr);
}

Kernel::Process::Process* create_user_test_proc(uintptr_t& out_user_vaddr) noexcept {
    auto* const proc = Kernel::Process::Process::create(0U);
    if (proc == nullptr) {
        return nullptr;
    }
    auto as_res = Kernel::MM::AddressSpace::create();
    if (!as_res.is_ok()) {
        Kernel::Process::Process::destroy(*proc);
        return nullptr;
    }
    proc->address_space() = static_cast<Kernel::MM::AddressSpace&&>(as_res.value());

    constexpr uintptr_t kUserPage = 0x20000000ULL;
    const uintptr_t frame_pa = Kernel::MM::alloc_frame();
    if (frame_pa == 0U ||
        !proc->address_space().map_user_page(kUserPage, frame_pa,
                                             HAL::PageFlags::User | HAL::PageFlags::Read |
                                                 HAL::PageFlags::Write)) {
        if (frame_pa != 0U) {
            Kernel::MM::free_frame(frame_pa);
        }
        Kernel::Process::Process::destroy(*proc);
        return nullptr;
    }
    out_user_vaddr = kUserPage;
    return proc;
}

} // namespace

TEST_CASE("IPC Endpoint handles FIFO send/recv, wrap-around, payload bounds, and poll readiness",
          "[ipc][endpoint]") {
    init_ipc_host_env();

    Endpoint* const ep = Endpoint::create(0U);
    REQUIRE(ep != nullptr);
    CHECK(Endpoint::active_endpoint_count() == 1U);
    CHECK(!ep->is_closed());
    CHECK(ep->queued_count() == 0U);
    CHECK(ep->poll(kPollInOut) == POLLOUT);

    // Oversized payload is rejected with ERR_EMSGSIZE
    ipc_message oversized{};
    oversized.header.opcode = 1U;
    oversized.header.payload_len = IPC_MAX_MSG_BYTES + 1U;
    CHECK(ep->send(oversized, IPC_TIMEOUT_IMMEDIATE) == ERR_EMSGSIZE);

    // Non-blocking recv on empty queue returns ERR_EAGAIN
    ipc_message rx{};
    CHECK(ep->recv(rx, IPC_TIMEOUT_IMMEDIATE) == ERR_EAGAIN);

    // Fill queue to full capacity (IPC_MAX_QUEUE_DEPTH)
    for (size_t idx = 0U; idx < IPC_MAX_QUEUE_DEPTH; ++idx) {
        ipc_message tx{};
        tx.header.opcode = static_cast<uint32_t>(100U + idx);
        tx.header.payload_len = 8U;
        const uint64_t val = 0xCAFE0000ULL + idx;
        std::memcpy(tx.payload, &val, sizeof(val));
        CHECK(ep->send(tx, IPC_TIMEOUT_IMMEDIATE) == 0);
    }

    CHECK(ep->queued_count() == IPC_MAX_QUEUE_DEPTH);
    CHECK(ep->poll(kPollInOut) == POLLIN);

    // Next immediate send on full queue fails with ERR_EAGAIN
    ipc_message extra{};
    extra.header.opcode = 999U;
    CHECK(ep->send(extra, IPC_TIMEOUT_IMMEDIATE) == ERR_EAGAIN);

    // Drain half, send half again to verify circular buffer wrap-around
    for (size_t idx = 0U; idx < (IPC_MAX_QUEUE_DEPTH / 2U); ++idx) {
        ipc_message out{};
        REQUIRE(ep->recv(out, IPC_TIMEOUT_IMMEDIATE) == 0);
        CHECK(out.header.opcode == static_cast<uint32_t>(100U + idx));
        CHECK(out.header.payload_len == 8U);
        CHECK(out.header.reply_token == 0ULL);
        uint64_t val = 0ULL;
        std::memcpy(&val, out.payload, sizeof(val));
        CHECK(val == 0xCAFE0000ULL + idx);
    }
    CHECK(ep->poll(kPollInOut) == kPollInOut);

    for (size_t idx = 0U; idx < (IPC_MAX_QUEUE_DEPTH / 2U); ++idx) {
        ipc_message tx{};
        tx.header.opcode = static_cast<uint32_t>(200U + idx);
        tx.header.payload_len = IPC_MAX_MSG_BYTES;
        std::memset(tx.payload, static_cast<int>(0x30U + idx), IPC_MAX_MSG_BYTES);
        CHECK(ep->send(tx, IPC_TIMEOUT_IMMEDIATE) == 0);
    }

    // Drain remaining messages and verify exact FIFO ordering & max-size payload integrity
    for (size_t idx = (IPC_MAX_QUEUE_DEPTH / 2U); idx < IPC_MAX_QUEUE_DEPTH; ++idx) {
        ipc_message out{};
        REQUIRE(ep->recv(out, IPC_TIMEOUT_IMMEDIATE) == 0);
        CHECK(out.header.opcode == static_cast<uint32_t>(100U + idx));
    }
    for (size_t idx = 0U; idx < (IPC_MAX_QUEUE_DEPTH / 2U); ++idx) {
        ipc_message out{};
        REQUIRE(ep->recv(out, IPC_TIMEOUT_IMMEDIATE) == 0);
        CHECK(out.header.opcode == static_cast<uint32_t>(200U + idx));
        CHECK(out.header.payload_len == IPC_MAX_MSG_BYTES);
        CHECK(out.payload[0] == static_cast<uint8_t>(0x30U + idx));
        CHECK(out.payload[IPC_MAX_MSG_BYTES - 1U] == static_cast<uint8_t>(0x30U + idx));
    }

    CHECK(ep->queued_count() == 0U);
    ep->release();
    CHECK(Endpoint::active_endpoint_count() == 0U);
}

TEST_CASE("IPC Endpoint call/reply handles timeouts, stale pruning, invalid tokens, and signals",
          "[ipc][endpoint]") {
    init_ipc_host_env();
    const ScopedStdioOverride no_stdio(nullptr);

    Endpoint* const ep = Endpoint::create(0U);
    REQUIRE(ep != nullptr);

    // Invalid reply tokens are rejected cleanly
    ipc_message bad_reply{};
    bad_reply.header.reply_token = 0ULL;
    CHECK(ep->reply(bad_reply) == ERR_EINVAL);

    bad_reply.header.reply_token = 0xDEADBEEFULL;
    CHECK(ep->reply(bad_reply) == ERR_ENOENT);

    bad_reply.header.payload_len = IPC_MAX_MSG_BYTES + 4U;
    CHECK(ep->reply(bad_reply) == ERR_EMSGSIZE);

    // Call with immediate timeout queues request, times out cleanly, and prunes stale entry on recv
    ipc_message req{};
    req.header.opcode = 42U;
    req.header.payload_len = 4U;
    ipc_message resp{};
    CHECK(ep->call(req, resp, IPC_TIMEOUT_IMMEDIATE) == ERR_ETIMEDOUT);
    CHECK(ep->pending_call_count() == 0U);
    CHECK(ep->queued_count() == 0U);

    // Call with no current process and IPC_NO_TIMEOUT refuses to deadlock (returns ERR_EAGAIN)
    CHECK(ep->call(req, resp, IPC_NO_TIMEOUT) == ERR_EAGAIN);
    CHECK(ep->pending_call_count() == 0U);
    CHECK(ep->queued_count() == 0U);

    // Pending signal interrupts blocking send/recv/call with ERR_EINTR
    uintptr_t user_page = 0U;
    auto* const proc = create_user_test_proc(user_page);
    REQUIRE(proc != nullptr);
    Kernel::Process::Process::set_current(proc);
    Kernel::Process::send_signal(*proc, Kernel::Process::SIG_TERM);

    CHECK(ep->recv(resp, IPC_NO_TIMEOUT) == ERR_EINTR);
    CHECK(ep->call(req, resp, IPC_NO_TIMEOUT) == ERR_EINTR);
    CHECK(ep->pending_call_count() == 0U);
    CHECK(ep->queued_count() == 0U);

    // Fill queue, then verify pending signal interrupts blocking send with ERR_EINTR
    for (size_t idx = 0U; idx < IPC_MAX_QUEUE_DEPTH; ++idx) {
        CHECK(ep->send(req, IPC_TIMEOUT_IMMEDIATE) == 0);
    }
    CHECK(ep->send(req, IPC_NO_TIMEOUT) == ERR_EINTR);

    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*proc);
    ep->release();
    CHECK(Endpoint::active_endpoint_count() == 0U);
}

TEST_CASE("IPC Endpoint teardown and process exit close owner endpoints and fail operations",
          "[ipc][endpoint][teardown]") {
    init_ipc_host_env();
    const ScopedStdioOverride no_stdio(nullptr);

    uintptr_t srv_page = 0U;
    uintptr_t cli_page = 0U;
    auto* const srv = create_user_test_proc(srv_page);
    auto* const cli = create_user_test_proc(cli_page);
    REQUIRE(srv != nullptr);
    REQUIRE(cli != nullptr);

    // Server creates an endpoint owned by srv->tgid()
    Kernel::Process::Process::set_current(srv);
    const int64_t ep_fd = Kernel::Syscalls::sys_milo_ipc_create(0U);
    REQUIRE(ep_fd >= 0);

    // Duplicate handle into client's FdTable to simulate server->client handle sharing
    Kernel::Core::KernelHandle* const shared_handle =
        srv->fds().get_handle(static_cast<uint64_t>(ep_fd));
    REQUIRE(shared_handle != nullptr);
    auto* const ep = Endpoint::from_handle(shared_handle);
    REQUIRE(ep != nullptr);
    CHECK(ep->owner_pid() == srv->tgid());

    shared_handle->retain();
    REQUIRE(cli->fds().install(0U, shared_handle, 0U));

    // Non-owner client cannot shut down server's endpoint via sys_milo_ipc_close
    Kernel::Process::Process::set_current(cli);
    CHECK(Kernel::Syscalls::sys_milo_ipc_close(0) == ERR_EPERM);
    CHECK(!ep->is_closed());

    // Queue a message from client before server dies
    ipc_message msg{};
    msg.header.opcode = 77U;
    msg.header.payload_len = 4U;
    REQUIRE(Kernel::MM::copy_to_user(cli->address_space(), cli_page, &msg, sizeof(msg)) == 0);
    CHECK(Kernel::Syscalls::sys_milo_ipc_send(0, cli_page, IPC_TIMEOUT_IMMEDIATE) == 0);
    CHECK(ep->queued_count() == 1U);

    // Destroying the server process invokes Endpoint::on_process_exit(srv->tgid()),
    // closing the endpoint even though client still holds an open FD reference.
    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*srv);

    CHECK(ep->is_closed());
    CHECK(ep->queued_count() == 0U);
    CHECK(ep->poll(kPollInOut) == kPollHupErr);

    // Subsequent client send/recv/call/reply all fail cleanly with ERR_EPIPE
    Kernel::Process::Process::set_current(cli);
    CHECK(Kernel::Syscalls::sys_milo_ipc_send(0, cli_page, IPC_TIMEOUT_IMMEDIATE) == ERR_EPIPE);
    CHECK(Kernel::Syscalls::sys_milo_ipc_recv(0, cli_page, IPC_TIMEOUT_IMMEDIATE) == ERR_EPIPE);
    CHECK(Kernel::Syscalls::sys_milo_ipc_call(0, cli_page, cli_page + sizeof(ipc_message),
                                              IPC_TIMEOUT_IMMEDIATE) == ERR_EPIPE);
    msg.header.reply_token = 1ULL;
    REQUIRE(Kernel::MM::copy_to_user(cli->address_space(), cli_page, &msg, sizeof(msg)) == 0);
    CHECK(Kernel::Syscalls::sys_milo_ipc_reply(0, cli_page) == ERR_EPIPE);

    // Destroying client drops final File reference and frees Endpoint cleanly
    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*cli);
    CHECK(Endpoint::active_endpoint_count() == 0U);
}

TEST_CASE("IPC syscalls validate handles, flags, pointers, nonblock mode, and owner close",
          "[ipc][syscalls]") {
    init_ipc_host_env();
    const ScopedStdioOverride no_stdio(nullptr);

    // No current process -> ERR_EINVAL
    CHECK(Kernel::Syscalls::sys_milo_ipc_create(0U) == ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_milo_ipc_close(0) == ERR_EINVAL);

    uintptr_t user_page = 0U;
    auto* const proc = create_user_test_proc(user_page);
    REQUIRE(proc != nullptr);
    Kernel::Process::Process::set_current(proc);

    // Invalid creation flags -> ERR_EINVAL
    CHECK(Kernel::Syscalls::sys_milo_ipc_create(0x8000U) == ERR_EINVAL);

    // Create NONBLOCK | CLOEXEC endpoint
    const int64_t ep_fd =
        Kernel::Syscalls::sys_milo_ipc_create(IPC_FLAG_NONBLOCK | IPC_FLAG_CLOEXEC);
    REQUIRE(ep_fd >= 0);

    // Invalid / unopened FDs -> ERR_EBADF
    CHECK(Kernel::Syscalls::sys_milo_ipc_send(-1, user_page, IPC_TIMEOUT_IMMEDIATE) == ERR_EBADF);
    CHECK(Kernel::Syscalls::sys_milo_ipc_send(99, user_page, IPC_TIMEOUT_IMMEDIATE) == ERR_EBADF);
    CHECK(Kernel::Syscalls::sys_milo_ipc_recv(-1, user_page, IPC_TIMEOUT_IMMEDIATE) == ERR_EBADF);
    CHECK(Kernel::Syscalls::sys_milo_ipc_call(99, user_page, user_page + sizeof(ipc_message),
                                              IPC_TIMEOUT_IMMEDIATE) == ERR_EBADF);
    CHECK(Kernel::Syscalls::sys_milo_ipc_reply(99, user_page) == ERR_EBADF);
    CHECK(Kernel::Syscalls::sys_milo_ipc_close(99) == ERR_EBADF);

    // Non-IPC FD (pipe) -> ERR_EINVAL
    Kernel::Core::KernelHandle* pipe_r = nullptr;
    Kernel::Core::KernelHandle* pipe_w = nullptr;
    REQUIRE(Kernel::IPC::create_pipe_handles(&pipe_r, &pipe_w) == 0);
    const int pipe_fd = proc->fds().allocate(proc->rlim_nofile().rlim_cur);
    REQUIRE(pipe_fd >= 0);
    REQUIRE(proc->fds().install(static_cast<size_t>(pipe_fd), pipe_r, 0U));
    pipe_w->release();
    CHECK(Kernel::Syscalls::sys_milo_ipc_send(pipe_fd, user_page, IPC_TIMEOUT_IMMEDIATE) ==
          ERR_EINVAL);
    CHECK(Kernel::Syscalls::sys_milo_ipc_close(pipe_fd) == ERR_EINVAL);

    // Null / unmapped user pointers -> ERR_EFAULT
    const auto ep_fd_i32 = static_cast<int32_t>(ep_fd);
    CHECK(Kernel::Syscalls::sys_milo_ipc_send(ep_fd_i32, 0U, IPC_TIMEOUT_IMMEDIATE) == ERR_EFAULT);
    CHECK(Kernel::Syscalls::sys_milo_ipc_recv(ep_fd_i32, 0U, IPC_TIMEOUT_IMMEDIATE) == ERR_EFAULT);
    CHECK(Kernel::Syscalls::sys_milo_ipc_recv(ep_fd_i32, 0x30000000ULL, IPC_TIMEOUT_IMMEDIATE) ==
          ERR_EFAULT);
    CHECK(Kernel::Syscalls::sys_milo_ipc_call(ep_fd_i32, 0U, user_page, IPC_TIMEOUT_IMMEDIATE) ==
          ERR_EFAULT);
    CHECK(Kernel::Syscalls::sys_milo_ipc_call(ep_fd_i32, user_page, 0U, IPC_TIMEOUT_IMMEDIATE) ==
          ERR_EFAULT);
    CHECK(Kernel::Syscalls::sys_milo_ipc_reply(ep_fd_i32, 0U) == ERR_EFAULT);

    // Send & receive round-trip via syscalls; verify NONBLOCK overrides IPC_NO_TIMEOUT
    ipc_message tx{};
    tx.header.opcode = 0x1234U;
    tx.header.payload_len = 5U;
    std::memcpy(tx.payload, "hello", 5U);
    REQUIRE(Kernel::MM::copy_to_user(proc->address_space(), user_page, &tx, sizeof(tx)) == 0);
    CHECK(Kernel::Syscalls::sys_milo_ipc_send(ep_fd_i32, user_page, IPC_NO_TIMEOUT) == 0);

    const uintptr_t rx_uaddr = user_page + sizeof(ipc_message);
    CHECK(Kernel::Syscalls::sys_milo_ipc_recv(ep_fd_i32, rx_uaddr, IPC_NO_TIMEOUT) == 0);
    ipc_message rx{};
    REQUIRE(Kernel::MM::copy_from_user(proc->address_space(), &rx, rx_uaddr, sizeof(rx)) == 0);
    CHECK(rx.header.opcode == 0x1234U);
    CHECK(rx.header.sender_pid == proc->tgid());
    CHECK(rx.header.payload_len == 5U);
    CHECK(std::memcmp(rx.payload, "hello", 5U) == 0);

    // Because FD has IPC_FLAG_NONBLOCK, recv with IPC_NO_TIMEOUT returns ERR_EAGAIN immediately
    CHECK(Kernel::Syscalls::sys_milo_ipc_recv(ep_fd_i32, rx_uaddr, IPC_NO_TIMEOUT) == ERR_EAGAIN);

    // Owner close shuts down endpoint cleanly
    CHECK(Kernel::Syscalls::sys_milo_ipc_close(ep_fd_i32) == 0);
    CHECK(Kernel::Syscalls::sys_milo_ipc_recv(ep_fd_i32, rx_uaddr, IPC_NO_TIMEOUT) == ERR_EPIPE);

    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*proc);
    CHECK(Endpoint::active_endpoint_count() == 0U);
}

TEST_CASE("Pipe and Endpoint edge cases: EAGAIN, EPIPE, EINTR, poll, and handle guards",
          "[ipc][pipe][endpoint][edge]") {
    init_ipc_host_env();
    const ScopedStdioOverride no_stdio(nullptr);

    // Pipe::create_handles null-pointer guards
    Kernel::Core::KernelHandle* r_h = nullptr;
    Kernel::Core::KernelHandle* w_h = nullptr;
    CHECK(Kernel::IPC::create_pipe_handles(nullptr, &w_h) == ERR_EINVAL);
    CHECK(Kernel::IPC::create_pipe_handles(&r_h, nullptr) == ERR_EINVAL);

    REQUIRE(Kernel::IPC::create_pipe_handles(&r_h, &w_h) == 0);
    REQUIRE(r_h != nullptr);
    REQUIRE(w_h != nullptr);

    char buf[64]{};
    // Invalid read/write/seek/direction guards
    r_h->set_status_flags(Kernel::Core::kHandleNonBlock);
    w_h->set_status_flags(Kernel::Core::kHandleNonBlock);
    CHECK(r_h->read(buf, 0U) == 0);
    CHECK(r_h->read(nullptr, 4U) == ERR_EINVAL);
    CHECK(r_h->read(buf, 4U) == ERR_EAGAIN);
    CHECK(r_h->write(buf, 4U) == ERR_EBADF);
    CHECK(r_h->seek_raw(0, 0) == ERR_ESPIPE);
    CHECK(w_h->write(buf, 0U) == 0);
    CHECK(w_h->write(nullptr, 4U) == ERR_EINVAL);
    CHECK(w_h->read(buf, 4U) == ERR_EBADF);

    // Poll on empty pipe
    CHECK(r_h->poll(POLLIN) == 0);
    CHECK((static_cast<uint16_t>(w_h->poll(POLLOUT)) & static_cast<uint16_t>(POLLOUT)) != 0U);

    // Fill pipe buffer completely and verify nonblock EAGAIN
    std::array<uint8_t, Kernel::IPC::PIPE_BUF_SIZE> full_buf{};
    full_buf.fill(0x5AU);
    CHECK(w_h->write(full_buf.data(), full_buf.size()) ==
          static_cast<int64_t>(Kernel::IPC::PIPE_BUF_SIZE));
    CHECK(w_h->write(buf, 1U) == ERR_EAGAIN);
    CHECK((static_cast<uint16_t>(r_h->poll(POLLIN)) & static_cast<uint16_t>(POLLIN)) != 0U);
    CHECK(w_h->poll(POLLOUT) == 0);

    // Pending signal interrupts blocking read/write with ERR_EINTR
    uintptr_t proc_page = 0U;
    auto* const proc = create_user_test_proc(proc_page);
    REQUIRE(proc != nullptr);
    Kernel::Process::Process::set_current(proc);
    Kernel::Process::send_signal(*proc, Kernel::Process::SIG_TERM);
    r_h->set_status_flags(0U);
    w_h->set_status_flags(0U);
    CHECK(w_h->write(buf, 1U) == ERR_EINTR);

    // Drain pipe, then test blocking read EINTR
    CHECK(r_h->read(full_buf.data(), full_buf.size()) ==
          static_cast<int64_t>(Kernel::IPC::PIPE_BUF_SIZE));
    CHECK(r_h->read(buf, 1U) == ERR_EINTR);

    // Closing write end -> POLLHUP and EOF (0)
    w_h->release();
    CHECK((static_cast<uint16_t>(r_h->poll(POLLIN)) & static_cast<uint16_t>(POLLHUP)) != 0U);
    CHECK(r_h->read(buf, 4U) == 0);
    r_h->release();

    // Closing read end -> POLLERR and EPIPE + SIG_PIPE
    REQUIRE(Kernel::IPC::create_pipe_handles(&r_h, &w_h) == 0);
    r_h->release();
    CHECK((static_cast<uint16_t>(w_h->poll(POLLOUT)) & static_cast<uint16_t>(POLLERR)) != 0U);
    CHECK(w_h->write("x", 1U) == ERR_EPIPE);
    w_h->release();

    // Endpoint direct guards
    CHECK(Endpoint::from_handle(nullptr) == nullptr);
    Endpoint* const ep = Endpoint::create(proc->tgid());
    REQUIRE(ep != nullptr);
    ipc_message msg{};
    CHECK(ep->reply(msg) == ERR_EINVAL);
    msg.header.reply_token = 12345ULL;
    CHECK(ep->reply(msg) == ERR_ENOENT);
    ep->close();
    CHECK(ep->poll(kPollInOut) == kPollHupErr);
    ep->release();

    Kernel::Process::Process::set_current(nullptr);
    Kernel::Process::Process::destroy(*proc);
    CHECK(Endpoint::active_endpoint_count() == 0U);
}
