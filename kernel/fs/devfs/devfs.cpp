// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#ifndef MILO_ENABLE_VIRTIO_GPU
#define MILO_ENABLE_VIRTIO_GPU 1
#endif
#ifndef MILO_ENABLE_VIRTIO_INPUT
#define MILO_ENABLE_VIRTIO_INPUT 1
#endif

#include "fs/devfs/devfs.hpp"

#include "core/log.hpp"
#if MILO_ENABLE_VIRTIO_GPU
#include "drivers/video/framebuffer.hpp"
#endif
#if MILO_ENABLE_VIRTIO_INPUT
#include "drivers/virtio/virtio_input.hpp"
#endif
#include "hal/console.hpp"
#include "hal/cpu.hpp"
#include "hal/mmu.hpp"
#include "hal/platform.hpp"
#if MILO_ENABLE_VIRTIO_INPUT
#include "input/InputEvent.hpp"
#include "input/InputQueue.hpp"
#endif
#include "mm/AddressSpace.hpp"
#include "mm/pfa.hpp"
#include "process/Process.hpp"
#include "process/scheduler.hpp"
#include "sync/SpinLock.hpp"
#include "uapi/fb.hpp"
#include "uapi/fs.hpp"
#include "uapi/input.hpp"
#include "uapi/sys.hpp"
#include "uapi/termios.hpp"

#include <cstring>

namespace Kernel::FS {

namespace {

constinit Kernel::Sync::IrqSpinLock g_devfs_tty_lock{};

constexpr uint16_t kDefaultTtyRows = 24U;
constexpr uint16_t kDefaultTtyCols = 80U;
constexpr size_t kTtyRxBufSize = 256U;

constexpr linux_ktermios default_termios() noexcept {
    return linux_ktermios{
        .c_iflag = Kernel::UAPI::ICRNL,
        .c_oflag = Kernel::UAPI::OPOST | Kernel::UAPI::ONLCR,
        .c_cflag = Kernel::UAPI::CS8 | Kernel::UAPI::CREAD | Kernel::UAPI::CLOCAL,
        .c_lflag = Kernel::UAPI::ISIG | Kernel::UAPI::ICANON | Kernel::UAPI::ECHO |
                   Kernel::UAPI::ECHOE | Kernel::UAPI::ECHOK,
        .c_line = 0U,
        .c_cc = {0x03U, 0x1CU, 0x7FU, 0x15U, 0x04U, 0x00U, 0x01U, 0x00U, 0x11U, 0x13U, 0x1AU, 0x00U,
                 0x12U, 0x0FU, 0x17U, 0x16U, 0x00U, 0x00U, 0x00U},
    };
}

void wait_for_tty_event() noexcept {
    auto& cpu = HAL::get_cpu();
    Kernel::Scheduler::yield();
    cpu.enable_interrupts();
    cpu.halt();
    cpu.disable_interrupts();
}

class ConsoleTty final {
  public:
    constexpr ConsoleTty() noexcept = default;
    ~ConsoleTty() noexcept = default;

    ConsoleTty(const ConsoleTty&) = delete;
    ConsoleTty& operator=(const ConsoleTty&) = delete;
    ConsoleTty(ConsoleTty&&) = delete;
    ConsoleTty& operator=(ConsoleTty&&) = delete;

    void reset() noexcept {
        m_termios = default_termios();
        Kernel::Process::set_foreground_pgid(1U);
        flush_rx_unlocked();
    }

    void poll_rx() noexcept {
        const Kernel::Sync::IrqSpinLockGuard irq_guard(g_devfs_tty_lock);
        pump_uart_unlocked();
    }

    static void set_foreground_pgid(uint32_t pgid) noexcept {
        Kernel::Process::set_foreground_pgid(pgid);
    }

    [[nodiscard]] static uint32_t foreground_pgid() noexcept {
        return Kernel::Process::get_foreground_pgid();
    }

    [[nodiscard]] int64_t read(File* file, void* buf, size_t count) noexcept {
        if (file == nullptr || (count > 0U && buf == nullptr)) {
            return kEinval;
        }
        if (count == 0U) {
            return 0;
        }

        auto* const proc = Kernel::Process::Process::current();
        const bool nonblock = (file->get_flags() & kOpenNonBlock) != 0U;
        const bool canonical = (m_termios.c_lflag & Kernel::UAPI::ICANON) != 0U;
        const bool echo = (m_termios.c_lflag & Kernel::UAPI::ECHO) != 0U;
        const bool echoe = (m_termios.c_lflag & Kernel::UAPI::ECHOE) != 0U;
        const bool echok = (m_termios.c_lflag & Kernel::UAPI::ECHOK) != 0U;

        auto* const out_buf = static_cast<char*>(buf);
        size_t total_read = 0U;

        if (!canonical) {
            const uint8_t vmin = m_termios.c_cc[Kernel::UAPI::VMIN];
            const uint8_t vtime = m_termios.c_cc[Kernel::UAPI::VTIME];
            const size_t target_min = (vmin < count) ? vmin : count;
            const uint64_t freq = HAL::Platform::timer_frequency_hz();
            const uint64_t timeout_ticks = (vtime > 0U && freq > 0ULL)
                                               ? ((static_cast<uint64_t>(vtime) * freq) / 10ULL)
                                               : 0ULL;
            uint64_t deadline_ticks = (timeout_ticks > 0ULL)
                                          ? (HAL::Platform::timer_counter_ticks() + timeout_ticks)
                                          : 0ULL;

            while (total_read < count) {
                uint8_t raw_byte = 0U;
                while (total_read < count && try_pop_byte(raw_byte)) {
                    bool skip_char = false;
                    const char chr = translate_input_char(static_cast<char>(raw_byte), skip_char);
                    if (skip_char) {
                        continue;
                    }
                    out_buf[total_read++] = chr;
                    if (echo) {
                        HAL::get_console().putc(chr);
                    }
                    if (timeout_ticks > 0ULL) {
                        deadline_ticks = HAL::Platform::timer_counter_ticks() + timeout_ticks;
                    }
                }

                if (nonblock) {
                    if (total_read > 0U) {
                        break;
                    }
                    if (proc != nullptr && Kernel::Process::has_unblocked_pending_signal(*proc)) {
                        return kEintr;
                    }
                    return kEagain;
                }

                if (vmin == 0U && vtime == 0U) {
                    break;
                }
                if (vmin > 0U && total_read >= target_min) {
                    break;
                }
                if (vmin == 0U && vtime > 0U) {
                    if (total_read > 0U || HAL::Platform::timer_counter_ticks() >= deadline_ticks) {
                        break;
                    }
                } else if (vmin > 0U && vtime > 0U && total_read > 0U) {
                    if (HAL::Platform::timer_counter_ticks() >= deadline_ticks) {
                        break;
                    }
                }

                if (proc != nullptr && Kernel::Process::has_unblocked_pending_signal(*proc)) {
                    return (total_read > 0U) ? static_cast<int64_t>(total_read) : kEintr;
                }

                wait_for_tty_event();
            }

            return static_cast<int64_t>(total_read);
        }

        bool line_done = false;
        while (total_read < count && !line_done) {
            uint8_t raw_byte = 0U;
            if (!try_pop_byte(raw_byte)) {
                if (total_read > 0U) {
                    break;
                }
                if (proc != nullptr && Kernel::Process::has_unblocked_pending_signal(*proc)) {
                    return kEintr;
                }
                if (nonblock) {
                    return kEagain;
                }
                wait_for_tty_event();
                continue;
            }

            if (raw_byte == m_termios.c_cc[Kernel::UAPI::VEOF]) {
                break;
            }

            if (raw_byte == m_termios.c_cc[Kernel::UAPI::VKILL]) {
                while (total_read > 0U) {
                    --total_read;
                    if (echo && echok) {
                        HAL::get_console().write("\b \b", 3U);
                    }
                }
                continue;
            }

            if (raw_byte == '\b' || raw_byte == 0x7FU ||
                raw_byte == m_termios.c_cc[Kernel::UAPI::VERASE]) {
                if (total_read > 0U) {
                    --total_read;
                    if (echo) {
                        if (echoe) {
                            HAL::get_console().write("\b \b", 3U);
                        } else {
                            HAL::get_console().putc('\b');
                        }
                    }
                }
                continue;
            }

            bool skip_char = false;
            const char chr = translate_input_char(static_cast<char>(raw_byte), skip_char);
            if (skip_char) {
                continue;
            }

            out_buf[total_read++] = chr;

            if (chr == '\n') {
                if (echo) {
                    HAL::get_console().write("\r\n", 2U);
                }
                line_done = true;
            } else if (echo) {
                const auto byte_val = static_cast<uint8_t>(chr);
                if (byte_val >= 0x20U && byte_val <= 0x7EU) {
                    HAL::get_console().putc(chr);
                }
            }
        }

        return static_cast<int64_t>(total_read);
    }

    [[nodiscard]] int32_t ioctl(uint64_t request, uint64_t arg) noexcept {
        auto* const proc = Kernel::Process::Process::current();
        const uintptr_t root_paddr = (proc != nullptr)
                                         ? proc->address_space().root_paddr()
                                         : Kernel::MM::AddressSpace::current_root_paddr();
        const auto user_arg = static_cast<uintptr_t>(arg);
        const uint64_t cmd = static_cast<uint64_t>(static_cast<uint32_t>(request));

        switch (cmd) {
        case Kernel::UAPI::TCGETS: {
            const int64_t res =
                Kernel::MM::copy_to_user(root_paddr, user_arg, &m_termios, sizeof(m_termios));
            return (res < 0) ? kEfault : kOk;
        }

        case Kernel::UAPI::TCSETS:
        case Kernel::UAPI::TCSETSW:
        case Kernel::UAPI::TCSETSF: {
            linux_ktermios updated{};
            const int64_t copy_res =
                Kernel::MM::copy_from_user(root_paddr, &updated, user_arg, sizeof(updated));
            if (copy_res < 0) {
                return kEfault;
            }
            {
                const Kernel::Sync::IrqSpinLockGuard irq_guard(g_devfs_tty_lock);
                m_termios = updated;
                if (cmd == Kernel::UAPI::TCSETSF) {
                    flush_rx_unlocked();
                }
            }
            return kOk;
        }

        case Kernel::UAPI::TIOCGWINSZ: {
            constexpr linux_winsize default_ws{
                .ws_row = kDefaultTtyRows,
                .ws_col = kDefaultTtyCols,
                .ws_xpixel = 0U,
                .ws_ypixel = 0U,
            };
            const int64_t res =
                Kernel::MM::copy_to_user(root_paddr, user_arg, &default_ws, sizeof(default_ws));
            return (res < 0) ? kEfault : kOk;
        }

        case Kernel::UAPI::TIOCGPGRP: {
            const auto pgrp = static_cast<int32_t>(Kernel::Process::get_foreground_pgid());
            const int64_t res = Kernel::MM::copy_to_user(root_paddr, user_arg, &pgrp, sizeof(pgrp));
            return (res < 0) ? kEfault : kOk;
        }

        case Kernel::UAPI::TIOCSPGRP: {
            int32_t new_pgrp = 0;
            const int64_t copy_res =
                Kernel::MM::copy_from_user(root_paddr, &new_pgrp, user_arg, sizeof(new_pgrp));
            if (copy_res < 0) {
                return kEfault;
            }
            if (new_pgrp <= 0) {
                return kEinval;
            }
            Kernel::Process::set_foreground_pgid(static_cast<uint32_t>(new_pgrp));
            return kOk;
        }

        case Kernel::UAPI::FIONREAD: {
            const auto avail = static_cast<int32_t>(rx_available());
            const int64_t res =
                Kernel::MM::copy_to_user(root_paddr, user_arg, &avail, sizeof(avail));
            return (res < 0) ? kEfault : kOk;
        }

        default:
            return kEinval;
        }
    }

    [[nodiscard]] int16_t poll(uint32_t acc, int16_t events) noexcept {
        const bool readable = (acc == kOpenReadOnly || acc == kOpenReadWrite);
        const bool writable = (acc == kOpenWriteOnly || acc == kOpenReadWrite);

        const auto event_mask = static_cast<uint16_t>(events);
        constexpr auto kInMask =
            static_cast<uint16_t>(static_cast<uint16_t>(Kernel::UAPI::POLLIN) |
                                  static_cast<uint16_t>(Kernel::UAPI::POLLRDNORM));
        constexpr auto kOutMask =
            static_cast<uint16_t>(static_cast<uint16_t>(Kernel::UAPI::POLLOUT) |
                                  static_cast<uint16_t>(Kernel::UAPI::POLLWRNORM));

        uint16_t revents = 0U;
        if (readable && rx_available() > 0U) {
            revents |= static_cast<uint16_t>(event_mask & kInMask);
        }
        if (writable) {
            revents |= static_cast<uint16_t>(event_mask & kOutMask);
        }
        return static_cast<int16_t>(revents);
    }

  private:
    void flush_rx_unlocked() noexcept {
        m_rx_head = 0U;
        m_rx_tail = 0U;
        m_rx_count = 0U;
    }

    void pump_uart_unlocked() noexcept {
        auto& console = HAL::get_console();
        while (console.has_input() && m_rx_count < kTtyRxBufSize) {
            const uint8_t chr = console.getc();
            if ((m_termios.c_lflag & Kernel::UAPI::ISIG) != 0U) {
                if (chr == m_termios.c_cc[Kernel::UAPI::VINTR]) {
                    if ((m_termios.c_lflag & Kernel::UAPI::ECHO) != 0U) {
                        console.write("^C\r\n", 4U);
                    }
                    flush_rx_unlocked();
                    Kernel::Process::signal_process_group(Kernel::Process::get_foreground_pgid(),
                                                          Kernel::Process::SIG_INT);
                    continue;
                }
                if (chr == m_termios.c_cc[Kernel::UAPI::VQUIT]) {
                    if ((m_termios.c_lflag & Kernel::UAPI::ECHO) != 0U) {
                        console.write("^\\\r\n", 4U);
                    }
                    flush_rx_unlocked();
                    Kernel::Process::signal_process_group(Kernel::Process::get_foreground_pgid(),
                                                          Kernel::Process::SIG_QUIT);
                    continue;
                }
            }
            m_rx_buf[m_rx_tail] = chr;
            m_rx_tail = (m_rx_tail + 1U) % kTtyRxBufSize;
            ++m_rx_count;
        }
    }

    [[nodiscard]] size_t rx_available() noexcept {
        const Kernel::Sync::IrqSpinLockGuard irq_guard(g_devfs_tty_lock);
        pump_uart_unlocked();
        return m_rx_count;
    }

    [[nodiscard]] bool try_pop_byte(uint8_t& out_byte) noexcept {
        const Kernel::Sync::IrqSpinLockGuard irq_guard(g_devfs_tty_lock);
        pump_uart_unlocked();
        if (m_rx_count == 0U) {
            return false;
        }
        out_byte = m_rx_buf[m_rx_head];
        m_rx_head = (m_rx_head + 1U) % kTtyRxBufSize;
        --m_rx_count;
        return true;
    }

    [[nodiscard]] char translate_input_char(char chr, bool& skip_char) const noexcept {
        skip_char = false;
        if (chr == '\r') {
            if ((m_termios.c_iflag & Kernel::UAPI::IGNCR) != 0U) {
                skip_char = true;
                return chr;
            }
            if ((m_termios.c_iflag & Kernel::UAPI::ICRNL) != 0U) {
                return '\n';
            }
        } else if (chr == '\n' && (m_termios.c_iflag & Kernel::UAPI::INLCR) != 0U) {
            return '\r';
        }
        return chr;
    }

    linux_ktermios m_termios{default_termios()};
    uint8_t m_rx_buf[kTtyRxBufSize]{};
    size_t m_rx_head{0U};
    size_t m_rx_tail{0U};
    size_t m_rx_count{0U};
};

Superblock* g_devfs_sb = nullptr;
Inode* g_console_inode = nullptr;
uint64_t g_next_devfs_ino = 10ULL;
bool g_fb0_registered = false;
ConsoleTty g_console_tty{};

#if MILO_ENABLE_VIRTIO_GPU
[[nodiscard]] Kernel::Drivers::Video::Framebuffer* active_fb0() noexcept {
    auto* const fb = HAL::Platform::primary_framebuffer();
    if (fb == nullptr || !fb->is_initialized() || fb->virt_base() == 0U || fb->phys_base() == 0U ||
        fb->size_bytes() == 0U) {
        return nullptr;
    }
    return fb;
}

[[nodiscard]] linux_fb_var_screeninfo
build_var_screeninfo(const Kernel::Drivers::Video::Framebuffer& fb) noexcept {
    const bool has_alpha = (fb.format() == Kernel::Drivers::Video::PixelFormat::ARGB8888);
    linux_fb_var_screeninfo var{};
    var.xres = fb.width();
    var.yres = fb.height();
    var.xres_virtual = fb.width();
    var.yres_virtual = fb.height();
    var.xoffset = 0U;
    var.yoffset = 0U;
    var.bits_per_pixel = fb.geometry().bpp() * 8U;
    var.grayscale = 0U;
    var.red = linux_fb_bitfield{.offset = 16U, .length = 8U, .msb_right = 0U};
    var.green = linux_fb_bitfield{.offset = 8U, .length = 8U, .msb_right = 0U};
    var.blue = linux_fb_bitfield{.offset = 0U, .length = 8U, .msb_right = 0U};
    var.transp = has_alpha ? linux_fb_bitfield{.offset = 24U, .length = 8U, .msb_right = 0U}
                           : linux_fb_bitfield{.offset = 0U, .length = 0U, .msb_right = 0U};
    return var;
}

[[nodiscard]] linux_fb_fix_screeninfo
build_fix_screeninfo(const Kernel::Drivers::Video::Framebuffer& fb) noexcept {
    const size_t page_size = HAL::get_platform_info().page_size;
    const uint32_t mapped_len = static_cast<uint32_t>(fb.allocated_pages() * page_size);
    linux_fb_fix_screeninfo fix{};
    static constexpr char kFb0Id[] = "milo-fb0";
    std::memcpy(fix.id, kFb0Id, sizeof(kFb0Id));
    fix.smem_start = 0ULL;
    fix.smem_len = mapped_len;
    fix.type = Kernel::UAPI::FB_TYPE_PACKED_PIXELS;
    fix.type_aux = 0U;
    fix.visual = Kernel::UAPI::FB_VISUAL_TRUECOLOR;
    fix.xpanstep = 0U;
    fix.ypanstep = 0U;
    fix.ywrapstep = 0U;
    fix.line_length = fb.stride();
    fix.mmio_start = 0ULL;
    fix.mmio_len = 0U;
    fix.accel = Kernel::UAPI::FB_ACCEL_NONE;
    return fix;
}

int64_t fb0_read(File* /*file*/, void* buf, size_t count, uint64_t* offset) noexcept {
    if (offset == nullptr) {
        return kEinval;
    }
    auto* const fb = active_fb0();
    if (fb == nullptr) {
        return kEnodev;
    }
    if (count == 0U) {
        return 0;
    }
    if (buf == nullptr) {
        return kEinval;
    }
    if (*offset >= fb->size_bytes()) {
        return 0;
    }

    const size_t avail = fb->size_bytes() - static_cast<size_t>(*offset);
    const size_t to_copy = (count < avail) ? count : avail;
    std::memcpy(buf, reinterpret_cast<const void*>(fb->virt_base() + static_cast<size_t>(*offset)),
                to_copy);
    *offset += to_copy;
    return static_cast<int64_t>(to_copy);
}

int64_t fb0_write(File* /*file*/, const void* buf, size_t count, uint64_t* offset) noexcept {
    if (offset == nullptr) {
        return kEinval;
    }
    auto* const fb = active_fb0();
    if (fb == nullptr) {
        return kEnodev;
    }
    if (count == 0U) {
        return 0;
    }
    if (buf == nullptr) {
        return kEinval;
    }
    if (*offset >= fb->size_bytes()) {
        return kEnospc;
    }

    const size_t avail = fb->size_bytes() - static_cast<size_t>(*offset);
    const size_t to_copy = (count < avail) ? count : avail;
    std::memcpy(reinterpret_cast<void*>(fb->virt_base() + static_cast<size_t>(*offset)), buf,
                to_copy);
    *offset += to_copy;
    fb->flush();
    return static_cast<int64_t>(to_copy);
}

int64_t fb0_lseek(File* file, int64_t offset, SeekWhence whence) noexcept {
    if (file == nullptr || !file->is_active()) {
        return kEbadf;
    }
    auto* const fb = active_fb0();
    if (fb == nullptr) {
        return kEnodev;
    }

    int64_t base = 0;
    switch (whence) {
    case SeekWhence::kSet:
        base = 0;
        break;
    case SeekWhence::kCur:
        base = static_cast<int64_t>(file->get_offset());
        break;
    case SeekWhence::kEnd:
        base = static_cast<int64_t>(fb->size_bytes());
        break;
    default:
        return kEinval;
    }

    const int64_t target = base + offset;
    if (target < 0) {
        return kEinval;
    }
    file->set_offset(static_cast<uint64_t>(target));
    return target;
}

int32_t fb0_ioctl(File* /*file*/, uint64_t request, uint64_t arg) noexcept {
    auto* const fb = active_fb0();
    if (fb == nullptr) {
        return kEnodev;
    }

    auto* const proc = Kernel::Process::Process::current();
    const uintptr_t root_paddr = (proc != nullptr) ? proc->address_space().root_paddr()
                                                   : Kernel::MM::AddressSpace::current_root_paddr();
    const auto user_arg = static_cast<uintptr_t>(arg);
    const uint64_t cmd = static_cast<uint64_t>(static_cast<uint32_t>(request));

    switch (cmd) {
    case Kernel::UAPI::FBIOGET_VSCREENINFO: {
        const linux_fb_var_screeninfo var = build_var_screeninfo(*fb);
        const int64_t res = Kernel::MM::copy_to_user(root_paddr, user_arg, &var, sizeof(var));
        return (res < 0) ? kEfault : kOk;
    }

    case Kernel::UAPI::FBIOPUT_VSCREENINFO: {
        linux_fb_var_screeninfo req_var{};
        const int64_t copy_res =
            Kernel::MM::copy_from_user(root_paddr, &req_var, user_arg, sizeof(req_var));
        if (copy_res < 0) {
            return kEfault;
        }
        if (req_var.xres != fb->width() || req_var.yres != fb->height() ||
            req_var.bits_per_pixel != (fb->geometry().bpp() * 8U)) {
            return kEinval;
        }
        const linux_fb_var_screeninfo out_var = build_var_screeninfo(*fb);
        const int64_t out_res =
            Kernel::MM::copy_to_user(root_paddr, user_arg, &out_var, sizeof(out_var));
        if (out_res < 0) {
            return kEfault;
        }
        fb->flush();
        return kOk;
    }

    case Kernel::UAPI::FBIOGET_FSCREENINFO: {
        const linux_fb_fix_screeninfo fix = build_fix_screeninfo(*fb);
        const int64_t res = Kernel::MM::copy_to_user(root_paddr, user_arg, &fix, sizeof(fix));
        return (res < 0) ? kEfault : kOk;
    }

    case Kernel::UAPI::FBIOPAN_DISPLAY:
    case Kernel::UAPI::FBIO_FLUSH: {
        fb->flush();
        return kOk;
    }

    default:
        return kEinval;
    }
}

int32_t fb0_fsync(File* /*file*/, int32_t /*datasync*/) noexcept {
    auto* const fb = active_fb0();
    if (fb == nullptr) {
        return kEnodev;
    }
    fb->flush();
    return kOk;
}

int32_t fb0_mmap(File* /*file*/, Kernel::MM::AddressSpace& as, uintptr_t vaddr, size_t length,
                 HAL::PageFlags page_flags, uint64_t file_offset) noexcept {
    auto* const fb = active_fb0();
    if (fb == nullptr) {
        return kEnodev;
    }

    const size_t page_size = HAL::get_platform_info().page_size;
    const uintptr_t page_mask = page_size - 1U;
    if (length == 0U || (length & page_mask) != 0U ||
        (file_offset & static_cast<uint64_t>(page_mask)) != 0ULL) {
        return kEinval;
    }

    const uint64_t len_u64 = static_cast<uint64_t>(length);
    if (file_offset > (UINT64_MAX - len_u64)) {
        return kEinval;
    }

    const uint64_t fb_span_bytes =
        static_cast<uint64_t>(fb->allocated_pages()) * static_cast<uint64_t>(page_size);
    if ((file_offset + len_u64) > fb_span_bytes) {
        return kEinval;
    }

    const size_t num_pages = length / page_size;
    const HAL::PageFlags normal_shared_flags = (page_flags & ~HAL::PageFlags::Device) |
                                               HAL::PageFlags::User | HAL::PageFlags::Read |
                                               HAL::PageFlags::Shared | HAL::PageFlags::Cacheable;

    const uintptr_t base_paddr = fb->phys_base() + static_cast<uintptr_t>(file_offset);

    for (size_t idx = 0U; idx < num_pages; ++idx) {
        const uintptr_t page_paddr = base_paddr + (idx * page_size);
        const uintptr_t page_vaddr = vaddr + (idx * page_size);

        Kernel::MM::page_get(page_paddr);
        if (!as.map_user_page(page_vaddr, page_paddr, normal_shared_flags)) {
            Kernel::MM::page_put(page_paddr);
            for (size_t back = 0U; back < idx; ++back) {
                const uintptr_t prev_paddr = base_paddr + (back * page_size);
                const uintptr_t prev_vaddr = vaddr + (back * page_size);
                (void)as.unmap_user_page(prev_vaddr);
                Kernel::MM::page_put(prev_paddr);
            }
            return kEnomem;
        }
    }

    return kOk;
}
#endif

#if MILO_ENABLE_VIRTIO_INPUT
[[nodiscard]] Kernel::Drivers::Virtio::VirtioInputDevice*
evdev_device_from_file(const File* file) noexcept {
    if (file == nullptr) {
        return nullptr;
    }
    if (file->get_private_data() != nullptr) {
        return static_cast<Kernel::Drivers::Virtio::VirtioInputDevice*>(file->get_private_data());
    }
    if (file->get_inode() != nullptr && file->get_inode()->get_fs_private() != nullptr) {
        return static_cast<Kernel::Drivers::Virtio::VirtioInputDevice*>(
            file->get_inode()->get_fs_private());
    }
    return nullptr;
}

int32_t evdev_open(Inode* inode, File* file) noexcept {
    if (inode == nullptr || file == nullptr || inode->get_fs_private() == nullptr) {
        return kEnodev;
    }
    file->set_private_data(inode->get_fs_private());
    return kOk;
}

int64_t evdev_read(File* file, void* buf, size_t count, uint64_t* /*offset*/) noexcept {
    auto* const dev = evdev_device_from_file(file);
    if (dev == nullptr) {
        return kEnodev;
    }
    if (count < sizeof(linux_input_event)) {
        return kEinval;
    }
    if (buf == nullptr) {
        return kEfault;
    }

    auto* const proc = Kernel::Process::Process::current();
    const bool nonblock = (file->get_flags() & kOpenNonBlock) != 0U;
    const size_t max_events = count / sizeof(linux_input_event);
    auto* const out_events = static_cast<linux_input_event*>(buf);

    Kernel::Input::InputQueue& queue = dev->event_stream_queue();
    size_t copied = 0U;

    while (copied < max_events) {
        Kernel::Input::InputEvent ev{};
        if (!queue.pop(ev)) {
            if (copied > 0U) {
                break;
            }
            if (nonblock || proc == nullptr) {
                return kEagain;
            }
            if (Kernel::Process::has_unblocked_pending_signal(*proc)) {
                return kEintr;
            }
            if (!queue.pop_blocking(ev, false)) {
                if (Kernel::Process::has_unblocked_pending_signal(*proc)) {
                    return kEintr;
                }
                return kEagain;
            }
        }
        out_events[copied++] = ev.to_linux_input_event();
    }

    return static_cast<int64_t>(copied * sizeof(linux_input_event));
}

int64_t evdev_lseek(File* /*file*/, int64_t /*offset*/, SeekWhence /*whence*/) noexcept {
    return kEspipe;
}

int16_t evdev_poll(File* file, int16_t events) noexcept {
    const auto* const dev = evdev_device_from_file(file);
    if (dev == nullptr) {
        return static_cast<int16_t>(Kernel::UAPI::POLLNVAL);
    }
    const auto event_mask = static_cast<uint16_t>(events);
    constexpr auto kInMask = static_cast<uint16_t>(static_cast<uint16_t>(Kernel::UAPI::POLLIN) |
                                                   static_cast<uint16_t>(Kernel::UAPI::POLLRDNORM));
    uint16_t revents = 0U;
    if (!dev->event_stream_queue().empty()) {
        revents |= static_cast<uint16_t>(event_mask & kInMask);
    }
    return static_cast<int16_t>(revents);
}

int32_t evdev_ioctl(File* file, uint64_t request, uint64_t arg) noexcept {
    const auto* const dev = evdev_device_from_file(file);
    if (dev == nullptr) {
        return kEnodev;
    }

    auto* const proc = Kernel::Process::Process::current();
    const uintptr_t root_paddr = (proc != nullptr) ? proc->address_space().root_paddr()
                                                   : Kernel::MM::AddressSpace::current_root_paddr();
    const auto user_arg = static_cast<uintptr_t>(arg);
    const uint64_t cmd = static_cast<uint64_t>(static_cast<uint32_t>(request));

    if (cmd == Kernel::UAPI::EVIOCGVERSION) {
        constexpr int32_t version = Kernel::UAPI::EV_VERSION;
        const int64_t res =
            Kernel::MM::copy_to_user(root_paddr, user_arg, &version, sizeof(version));
        return (res < 0) ? kEfault : kOk;
    }

    if (cmd == Kernel::UAPI::EVIOCGID) {
        const auto& ids = dev->device_ids();
        const linux_input_id id_out{
            .bustype = ids.bustype,
            .vendor = ids.vendor,
            .product = ids.product,
            .version = ids.version,
        };
        const int64_t res = Kernel::MM::copy_to_user(root_paddr, user_arg, &id_out, sizeof(id_out));
        return (res < 0) ? kEfault : kOk;
    }

    size_t max_len = 0U;
    if (Kernel::UAPI::evdev_is_gname(cmd, max_len)) {
        if (max_len == 0U) {
            return kEinval;
        }
        const char* const name_ptr = dev->device_name();
        size_t name_len = 0U;
        while (name_ptr[name_len] != '\0') {
            ++name_len;
        }
        const size_t with_nul = name_len + 1U;
        const size_t copy_len = (with_nul < max_len) ? with_nul : max_len;
        const int64_t res = Kernel::MM::copy_to_user(root_paddr, user_arg, name_ptr, copy_len);
        return (res < 0) ? kEfault : static_cast<int32_t>(copy_len);
    }

    uint32_t ev_type = 0U;
    size_t bit_buf_len = 0U;
    if (Kernel::UAPI::evdev_is_gbit(cmd, ev_type, bit_buf_len)) {
        if (bit_buf_len == 0U || ev_type > Kernel::UAPI::EV_MAX) {
            return kEinval;
        }
        uint8_t bits[64]{};
        if (ev_type == 0U) {
            for (uint32_t t = 0U; t <= Kernel::UAPI::EV_MAX; ++t) {
                if (dev->supports_ev_type(static_cast<uint16_t>(t))) {
                    const size_t byte_idx = t / 8U;
                    if (byte_idx < sizeof(bits)) {
                        bits[byte_idx] |= static_cast<uint8_t>(1U << (t % 8U));
                    }
                }
            }
        } else if (dev->supports_ev_type(static_cast<uint16_t>(ev_type))) {
            bits[0] = 0xFFU;
        }
        const size_t copy_len = (bit_buf_len < sizeof(bits)) ? bit_buf_len : sizeof(bits);
        const int64_t res = Kernel::MM::copy_to_user(root_paddr, user_arg, bits, copy_len);
        return (res < 0) ? kEfault : static_cast<int32_t>(copy_len);
    }

    uint32_t abs_axis = 0U;
    if (Kernel::UAPI::evdev_is_gabs(cmd, abs_axis)) {
        Kernel::Drivers::Virtio::VirtioInputAbsInfo raw_abs{};
        if (abs_axis == Kernel::UAPI::ABS_X) {
            raw_abs = dev->abs_x_info();
        } else if (abs_axis == Kernel::UAPI::ABS_Y) {
            raw_abs = dev->abs_y_info();
        } else {
            return kEinval;
        }
        const linux_input_absinfo abs_out{
            .value = 0,
            .minimum = static_cast<int32_t>(raw_abs.min),
            .maximum = static_cast<int32_t>(raw_abs.max),
            .fuzz = static_cast<int32_t>(raw_abs.fuzz),
            .flat = static_cast<int32_t>(raw_abs.flat),
            .resolution = static_cast<int32_t>(raw_abs.res),
        };
        const int64_t res =
            Kernel::MM::copy_to_user(root_paddr, user_arg, &abs_out, sizeof(abs_out));
        return (res < 0) ? kEfault : kOk;
    }

    char dbg[64] = "[EVDEV_IOCTL] unknown req=0x0000000000000000\r\n";
    static constexpr char kHex[] = "0123456789ABCDEF";
    for (int i = 0; i < 16; ++i) {
        const auto shift = static_cast<unsigned>((15 - i) * 4);
        dbg[28 + i] = kHex[(request >> shift) & 0xFULL];
    }
    HAL::get_console().write(dbg, sizeof(dbg) - 1U);

    return kEinval;
}
#endif

int64_t console_read(File* file, void* buf, size_t count, uint64_t* /*offset*/) noexcept {
    return g_console_tty.read(file, buf, count);
}

int64_t console_write(File* /*file*/, const void* buf, size_t count,
                      uint64_t* /*offset*/) noexcept {
    if (count == 0U) {
        return 0;
    }
    if (buf == nullptr) {
        return kEinval;
    }
    if (Kernel::Log::is_console_muted()) {
        char preview[160]{};
        const auto* src = static_cast<const char*>(buf);
        size_t len = 0U;
        while (len < count && len + 1U < sizeof(preview)) {
            const char ch = src[len];
            preview[len] = (ch == '\r' || ch == '\n') ? ' ' : ch;
            len++;
        }
        preview[len] = '\0';
        Kernel::Log::info("el0", "{}", preview);
        return static_cast<int64_t>(count);
    }
    HAL::get_console().write(static_cast<const char*>(buf), count);
    return static_cast<int64_t>(count);
}

int64_t console_lseek(File* /*file*/, int64_t /*offset*/, SeekWhence /*whence*/) noexcept {
    return kEspipe;
}

int32_t console_ioctl(File* /*file*/, uint64_t request, uint64_t arg) noexcept {
    return g_console_tty.ioctl(request, arg);
}

int16_t console_poll(File* file, int16_t events) noexcept {
    if (file == nullptr) {
        return 0;
    }
    return g_console_tty.poll(file->get_flags() & kOpenAccessMask, events);
}

int64_t devnull_read(File* /*file*/, void* /*buf*/, size_t /*count*/,
                     uint64_t* /*offset*/) noexcept {
    return 0;
}

int64_t devnull_write(File* /*file*/, const void* /*buf*/, size_t count,
                      uint64_t* /*offset*/) noexcept {
    return static_cast<int64_t>(count);
}

int64_t devnull_lseek(File* /*file*/, int64_t /*offset*/, SeekWhence /*whence*/) noexcept {
    return 0;
}

int64_t devzero_read(File* /*file*/, void* buf, size_t count, uint64_t* /*offset*/) noexcept {
    if (count > 0U && buf == nullptr) {
        return kEinval;
    }
    if (count > 0U) {
        std::memset(buf, 0, count);
    }
    return static_cast<int64_t>(count);
}

int64_t devfull_write(File* /*file*/, const void* /*buf*/, size_t /*count*/,
                      uint64_t* /*offset*/) noexcept {
    return kEnospc;
}

int64_t devrandom_read(File* /*file*/, void* buf, size_t count, uint64_t* /*offset*/) noexcept {
    if (count > 0U && buf == nullptr) {
        return kEinval;
    }
    static uint64_t state = 0xD1B54A32D192ED03ULL;
    state ^= HAL::Platform::timer_counter_ticks() + 0x9E3779B97F4A7C15ULL;
    auto* out = static_cast<uint8_t*>(buf);
    size_t idx = 0U;
    while (idx < count) {
        state ^= (state << 13U);
        state ^= (state >> 7U);
        state ^= (state << 17U);
        uint64_t word = state;
        for (size_t b = 0U; b < sizeof(word) && idx < count; ++b) {
            out[idx++] = static_cast<uint8_t>(word & 0xFFU);
            word >>= 8U;
        }
    }
    return static_cast<int64_t>(count);
}

int32_t devfs_readdir(File* file, DirEntryInfo* out_entry) noexcept {
    if (file == nullptr || file->get_dentry() == nullptr || out_entry == nullptr) {
        return kEinval;
    }
    const uint64_t target_idx = file->get_offset();
    uint64_t idx = 0U;
    for (Dentry* child = file->get_dentry()->get_first_child(); child != nullptr;
         child = child->get_next_sibling()) {
        Inode* const child_inode = child->get_inode();
        if (!child->is_active() || child_inode == nullptr) {
            continue;
        }
        if (idx == target_idx) {
            out_entry->ino = child_inode->get_ino();
            out_entry->type = child_inode->get_mode() & kModeTypeMask;
            const StringView child_name = child->name_view();
            for (size_t name_idx = 0U; name_idx <= kMaxNameLen; ++name_idx) {
                out_entry->name[name_idx] =
                    (name_idx < child_name.size()) ? child_name[name_idx] : '\0';
            }
            file->set_offset(target_idx + 1U);
            return kOk;
        }
        ++idx;
    }
    return kEnoent;
}

const FileOperations kDevfsDirFileOps{
    .read = nullptr,
    .write = nullptr,
    .open = nullptr,
    .release = nullptr,
    .lseek = nullptr,
    .ioctl = nullptr,
    .fsync = nullptr,
    .readdir = devfs_readdir,
    .poll = nullptr,
    .mmap = nullptr,
};

const FileOperations kConsoleFileOps{
    .read = console_read,
    .write = console_write,
    .open = nullptr,
    .release = nullptr,
    .lseek = console_lseek,
    .ioctl = console_ioctl,
    .fsync = nullptr,
    .readdir = nullptr,
    .poll = console_poll,
    .mmap = nullptr,
};

const FileOperations kDevNullFileOps{
    .read = devnull_read,
    .write = devnull_write,
    .open = nullptr,
    .release = nullptr,
    .lseek = devnull_lseek,
    .ioctl = nullptr,
    .fsync = nullptr,
    .readdir = nullptr,
    .poll = nullptr,
    .mmap = nullptr,
};

const FileOperations kDevZeroFileOps{
    .read = devzero_read,
    .write = devnull_write,
    .open = nullptr,
    .release = nullptr,
    .lseek = devnull_lseek,
    .ioctl = nullptr,
    .fsync = nullptr,
    .readdir = nullptr,
    .poll = nullptr,
    .mmap = nullptr,
};

const FileOperations kDevFullFileOps{
    .read = devzero_read,
    .write = devfull_write,
    .open = nullptr,
    .release = nullptr,
    .lseek = devnull_lseek,
    .ioctl = nullptr,
    .fsync = nullptr,
    .readdir = nullptr,
    .poll = nullptr,
    .mmap = nullptr,
};

struct KmsgSliceCtx {
    uint8_t* dst{nullptr};
    size_t cap{0U};
    size_t skip{0U};
    size_t copied{0U};
};

void kmsg_slice_write(const char* data, size_t len, void* raw_ctx) noexcept {
    auto* ctx = static_cast<KmsgSliceCtx*>(raw_ctx);
    if (ctx == nullptr || data == nullptr || len == 0U || ctx->copied >= ctx->cap) {
        return;
    }
    if (ctx->skip >= len) {
        ctx->skip -= len;
        return;
    }
    const size_t src_off = ctx->skip;
    ctx->skip = 0U;
    const size_t avail = len - src_off;
    const size_t rem = ctx->cap - ctx->copied;
    const size_t to_copy = (avail < rem) ? avail : rem;
    if (to_copy > 0U) {
        std::memcpy(ctx->dst + ctx->copied, data + src_off, to_copy);
        ctx->copied += to_copy;
    }
}

int64_t devkmsg_read(File* /*file*/, void* buf, size_t count, uint64_t* offset) noexcept {
    if (offset == nullptr || (count > 0U && buf == nullptr)) {
        return kEinval;
    }
    if (count == 0U) {
        return 0;
    }
    KmsgSliceCtx ctx{
        .dst = static_cast<uint8_t*>(buf),
        .cap = count,
        .skip = static_cast<size_t>(*offset),
        .copied = 0U,
    };
    Kernel::Log::dump_jsonl(kmsg_slice_write, &ctx, Kernel::Log::Level::Trace, 0U);
    *offset += ctx.copied;
    return static_cast<int64_t>(ctx.copied);
}

const FileOperations kDevRandomFileOps{
    .read = devrandom_read,
    .write = devnull_write,
    .open = nullptr,
    .release = nullptr,
    .lseek = devnull_lseek,
    .ioctl = nullptr,
    .fsync = nullptr,
    .readdir = nullptr,
    .poll = nullptr,
    .mmap = nullptr,
};

#if MILO_ENABLE_VIRTIO_GPU
const FileOperations kFb0FileOps{
    .read = fb0_read,
    .write = fb0_write,
    .open = nullptr,
    .release = nullptr,
    .lseek = fb0_lseek,
    .ioctl = fb0_ioctl,
    .fsync = fb0_fsync,
    .readdir = nullptr,
    .poll = nullptr,
    .mmap = fb0_mmap,
};
#endif

#if MILO_ENABLE_VIRTIO_INPUT
const FileOperations kEvdevFileOps{
    .read = evdev_read,
    .write = nullptr,
    .open = evdev_open,
    .release = nullptr,
    .lseek = evdev_lseek,
    .ioctl = evdev_ioctl,
    .fsync = nullptr,
    .readdir = nullptr,
    .poll = evdev_poll,
    .mmap = nullptr,
};
#endif

} // namespace

void devfs_reset() noexcept {
    g_devfs_sb = nullptr;
    g_console_inode = nullptr;
    g_next_devfs_ino = 10ULL;
    g_fb0_registered = false;
    console_reset_tty();
}

void console_reset_tty() noexcept {
    g_console_tty.reset();
}

Dentry* devfs_ensure_subdir(StringView name, uint32_t mode) noexcept {
    if (g_devfs_sb == nullptr || g_devfs_sb->get_root() == nullptr || name.empty() ||
        name.size() > kMaxNameLen) {
        return nullptr;
    }

    Dentry* const root = g_devfs_sb->get_root();
    if (Dentry* const existing = root->find_child(name); existing != nullptr) {
        if (existing->get_inode() != nullptr && existing->get_inode()->is_dir()) {
            return existing;
        }
        return nullptr;
    }

    auto dir_inode = RefPtr<Inode>::adopt(vfs_alloc_inode(g_devfs_sb));
    if (!dir_inode) {
        return nullptr;
    }
    dir_inode->set_ino(g_next_devfs_ino++);
    dir_inode->set_mode(kModeDir | (mode & 07777U));
    dir_inode->set_nlink(2U);
    dir_inode->set_f_ops(&kDevfsDirFileOps);

    auto dir_dentry = RefPtr<Dentry>::adopt(vfs_alloc_dentry(g_devfs_sb, root, name));
    if (!dir_dentry) {
        return nullptr;
    }
    dir_dentry->bind_inode(dir_inode.detach());
    Dentry* const attached = dir_dentry.detach();
    root->attach_child(attached);
    if (Inode* const root_inode = root->get_inode(); root_inode != nullptr) {
        root_inode->set_nlink(root_inode->get_nlink() + 1U);
    }
    return attached;
}

int32_t devfs_register_chrdev_at(Dentry* parent_dir, StringView name, uint32_t mode, uint64_t rdev,
                                 const FileOperations* f_ops, void* private_data) noexcept {
    if (g_devfs_sb == nullptr || g_devfs_sb->get_root() == nullptr || f_ops == nullptr) {
        return kEinval;
    }
    if (name.empty() || name.size() > kMaxNameLen) {
        return kEinval;
    }

    Dentry* const dir = (parent_dir != nullptr) ? parent_dir : g_devfs_sb->get_root();
    if (dir->get_inode() == nullptr || !dir->get_inode()->is_dir()) {
        return kEnotdir;
    }
    if (dir->find_child(name) != nullptr) {
        return kEexist;
    }

    auto inode = RefPtr<Inode>::adopt(vfs_alloc_inode(g_devfs_sb));
    if (!inode) {
        return kEnomem;
    }
    inode->set_ino(g_next_devfs_ino++);
    inode->set_mode(kModeChr | (mode & 07777U));
    inode->set_rdev(rdev);
    inode->set_f_ops(f_ops);
    inode->set_fs_private(private_data);

    auto dentry = RefPtr<Dentry>::adopt(vfs_alloc_dentry(g_devfs_sb, dir, name));
    if (!dentry) {
        return kEnomem;
    }
    Inode* const raw_inode = inode.detach();
    dentry->bind_inode(raw_inode);
    dir->attach_child(dentry.detach());

    if (dir == g_devfs_sb->get_root() && name == "console") {
        g_console_inode = raw_inode;
    }
    return kOk;
}

int32_t devfs_register_chrdev(StringView name, uint32_t mode, uint64_t rdev,
                              const FileOperations* f_ops) noexcept {
    return devfs_register_chrdev_at(nullptr, name, mode, rdev, f_ops, nullptr);
}

int32_t devfs_register_input_event(uint32_t event_idx,
                                   Kernel::Drivers::Virtio::VirtioInputDevice* dev) noexcept {
#if MILO_ENABLE_VIRTIO_INPUT
    if (dev == nullptr || event_idx >= 64U) {
        return kEinval;
    }
    Dentry* const input_dir = devfs_ensure_subdir("input", 0755U);
    if (input_dir == nullptr) {
        return kEnomem;
    }

    char node_name[24]{};
    std::memcpy(node_name, "event", 5U);
    size_t pos = 5U;
    if (event_idx == 0U) {
        node_name[pos++] = '0';
    } else {
        char rev[12]{};
        size_t rlen = 0U;
        uint32_t val = event_idx;
        while (val > 0U && rlen < sizeof(rev)) {
            rev[rlen++] = static_cast<char>('0' + (val % 10U));
            val /= 10U;
        }
        while (rlen > 0U) {
            node_name[pos++] = rev[--rlen];
        }
    }
    node_name[pos] = '\0';

    const uint64_t rdev =
        (kEvdevMajor << 8U) | (kEvdevMinorBase + static_cast<uint64_t>(event_idx));
    return devfs_register_chrdev_at(input_dir, StringView(node_name, pos), 0660U, rdev,
                                    &kEvdevFileOps, dev);
#else
    (void)event_idx;
    (void)dev;
    return kEnodev;
#endif
}

void devfs_register_fb0() noexcept {
#if MILO_ENABLE_VIRTIO_GPU
    if (g_fb0_registered || active_fb0() == nullptr) {
        return;
    }
    if (devfs_register_chrdev("fb0", 0660U, Kernel::UAPI::FB0_RDEV, &kFb0FileOps) == kOk) {
        g_fb0_registered = true;
    }
#endif
}

const FileOperations kDevKmsgFileOps{
    .read = devkmsg_read,
    .write = nullptr,
    .open = nullptr,
    .release = nullptr,
    .lseek = devnull_lseek,
    .ioctl = nullptr,
    .fsync = nullptr,
    .readdir = nullptr,
    .poll = nullptr,
    .mmap = nullptr,
};

int32_t devfs_init_and_mount() noexcept {
    if (g_devfs_sb != nullptr) {
        return kEbusy;
    }

    Superblock* superblock = vfs_alloc_superblock();
    if (superblock == nullptr) {
        return kEnomem;
    }
    superblock->set_fs_type("devfs");
    superblock->set_block_size(4096U);
    superblock->set_flags(0U);

    static const SuperblockOperations kDevfsSbOps{
        .sync_fs = nullptr,
        .alloc_inode = nullptr,
        .destroy_inode = nullptr,
        .statfs = [](Superblock* sb, VfsStatfs* out) noexcept -> int32_t {
            if (sb == nullptr || out == nullptr) {
                return kEinval;
            }
            *out = VfsStatfs{};
            out->f_type = Kernel::UAPI::TMPFS_MAGIC;
            out->f_bsize = 4096;
            out->f_namelen = static_cast<int64_t>(kMaxNameLen);
            out->f_frsize = 4096;
            out->f_flags = static_cast<int64_t>(sb->get_flags());
            return kOk;
        },
    };
    static const InodeOperations kDevfsInodeOps{
        .lookup = nullptr,
        .create = nullptr,
        .mkdir = nullptr,
        .unlink = nullptr,
        .rmdir = nullptr,
        .rename = nullptr,
        .truncate = nullptr,
        .readlink = nullptr,
        .mknod = [](Inode*, Dentry*, uint32_t, uint64_t) noexcept -> int32_t { return kEperm; },
        .symlink = [](Inode*, Dentry*, StringView) noexcept -> int32_t { return kEperm; },
        .link = [](Dentry*, Inode*, Dentry*) noexcept -> int32_t { return kEperm; },
    };
    superblock->set_ops(&kDevfsSbOps);

    auto root_inode = RefPtr<Inode>::adopt(vfs_alloc_inode(superblock));
    if (!root_inode) {
        vfs_free_superblock(superblock);
        return kEnomem;
    }
    root_inode->set_ino(1ULL);
    root_inode->set_mode(kModeDir | 0755U);
    root_inode->set_nlink(2U);
    root_inode->set_i_ops(&kDevfsInodeOps);
    root_inode->set_f_ops(&kDevfsDirFileOps);

    auto root_dentry = RefPtr<Dentry>::adopt(vfs_alloc_dentry(superblock, nullptr, "dev"));
    if (!root_dentry) {
        vfs_free_superblock(superblock);
        return kEnomem;
    }
    root_dentry->bind_inode(root_inode.detach());
    superblock->set_root(root_dentry.get());

    const int32_t mount_res = vfs_mount("/dev", superblock);
    if (mount_res != kOk) {
        vfs_free_superblock(superblock);
        return mount_res;
    }

    (void)root_dentry.detach();
    g_devfs_sb = superblock;

    int32_t reg_res = devfs_register_chrdev("console", 0666U, 0x0501ULL, &kConsoleFileOps);
    if (reg_res != kOk) {
        return reg_res;
    }
    reg_res = devfs_register_chrdev("tty", 0666U, 0x0500ULL, &kConsoleFileOps);
    if (reg_res != kOk) {
        return reg_res;
    }
    reg_res = devfs_register_chrdev("null", 0666U, 0x0103ULL, &kDevNullFileOps);
    if (reg_res != kOk) {
        return reg_res;
    }
    reg_res = devfs_register_chrdev("zero", 0666U, 0x0105ULL, &kDevZeroFileOps);
    if (reg_res != kOk) {
        return reg_res;
    }
    reg_res = devfs_register_chrdev("full", 0666U, 0x0107ULL, &kDevFullFileOps);
    if (reg_res != kOk) {
        return reg_res;
    }
    reg_res = devfs_register_chrdev("random", 0666U, 0x0108ULL, &kDevRandomFileOps);
    if (reg_res != kOk) {
        return reg_res;
    }
    reg_res = devfs_register_chrdev("urandom", 0666U, 0x0109ULL, &kDevRandomFileOps);
    if (reg_res != kOk) {
        return reg_res;
    }
    reg_res = devfs_register_chrdev("kmsg", 0444U, 0x010BULL, &kDevKmsgFileOps);
    if (reg_res != kOk) {
        return reg_res;
    }
    (void)devfs_ensure_subdir("input", 0755U);
    (void)devfs_ensure_subdir("shm", 01777U);
    devfs_register_fb0();
    return kOk;
}

int32_t devfs_mount_at(StringView target_path) noexcept {
    if (g_devfs_sb == nullptr) {
        return kEnodev;
    }
    return vfs_mount(target_path, g_devfs_sb);
}

int32_t devfs_open_console(uint32_t flags, File** out_file) noexcept {
    if (out_file == nullptr) {
        return kEinval;
    }
    *out_file = nullptr;

    if (g_devfs_sb != nullptr) {
        const int32_t open_res = vfs_open("/dev/console", flags, 0U, out_file);
        if (open_res == kOk) {
            return kOk;
        }
    }

    // Fallback if devfs has not been mounted yet (e.g., isolated unit test).
    if (g_console_inode == nullptr) {
        Inode* fallback_ino = vfs_alloc_inode(nullptr);
        if (fallback_ino == nullptr) {
            return kEnomem;
        }
        fallback_ino->set_ino(2ULL);
        fallback_ino->set_mode(kModeChr | 0666U);
        fallback_ino->set_rdev(0x0501ULL);
        fallback_ino->set_f_ops(&kConsoleFileOps);
        g_console_inode = fallback_ino;
    }

    auto file = RefPtr<File>::adopt(vfs_alloc_file());
    if (!file) {
        return kEnfile;
    }
    g_console_inode->retain();
    file->set_inode(g_console_inode);
    file->set_flags(flags);
    file->set_f_ops(&kConsoleFileOps);
    *out_file = file.detach();
    return kOk;
}

void console_poll_rx() noexcept {
    g_console_tty.poll_rx();
}

void console_set_foreground_pgid(uint32_t pgid) noexcept {
    ConsoleTty::set_foreground_pgid(pgid);
}

uint32_t console_get_foreground_pgid() noexcept {
    return ConsoleTty::foreground_pgid();
}

namespace {

[[nodiscard]] bool devfs_init_process_stdio(Kernel::Process::FdTable& fds) noexcept {
    File* stdin_file = nullptr;
    File* stdout_file = nullptr;
    File* stderr_file = nullptr;
    if (devfs_open_console(kOpenReadOnly, &stdin_file) != kOk ||
        devfs_open_console(kOpenWriteOnly, &stdout_file) != kOk ||
        devfs_open_console(kOpenWriteOnly, &stderr_file) != kOk) {
        if (stdin_file != nullptr) {
            (void)vfs_close(stdin_file);
        }
        if (stdout_file != nullptr) {
            (void)vfs_close(stdout_file);
        }
        if (stderr_file != nullptr) {
            (void)vfs_close(stderr_file);
        }
        return false;
    }
    (void)fds.install(0U, stdin_file, 0U);
    (void)fds.install(1U, stdout_file, 0U);
    (void)fds.install(2U, stderr_file, 0U);
    return true;
}

class DevfsStdioRegistrar final {
  public:
    DevfsStdioRegistrar() noexcept {
        Kernel::Process::set_default_stdio_initializer(devfs_init_process_stdio);
    }
};

const DevfsStdioRegistrar kDevfsStdioRegistrar{};

} // namespace

} // namespace Kernel::FS