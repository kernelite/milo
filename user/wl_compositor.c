// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#define _GNU_SOURCE
#include "wl_proto.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MAX_CLIENTS 4
#define MAX_POOLS 64
#define MAX_BUFFERS 128
#define MAX_SURFACES 32
#define MAX_REGIONS 32
#define MAX_EVDEV 2
#define CLIENT_RX_CAP 16384
#define CLIENT_FD_CAP 64

enum ep_tag {
    EP_LISTEN = 1,
    EP_EVENTFD = 2,
    EP_TIMERFD = 3,
    EP_EVDEV0 = 4,
    EP_EVDEV1 = 5,
    EP_CLIENT_BASE = 16,
};

struct shm_pool {
    int in_use;
    uint32_t id; /* 0 once client calls wl_shm_pool.destroy while buffers remain live */
    int fd;
    size_t size;
    uint8_t* map;
    int buffer_refs;
};

struct shm_buffer {
    int in_use;
    uint32_t id;
    int pool_index;
    int32_t offset;
    int32_t width;
    int32_t height;
    int32_t stride;
    uint32_t format;
};

struct wl_surface_state {
    int in_use;
    uint32_t id;
    uint32_t pending_buffer_id;
    int has_pending_buffer;
    uint32_t active_buffer_id;
    uint32_t frame_cb_id;
    int is_cursor;
};

struct xdg_surface_state {
    int in_use;
    uint32_t id;
    uint32_t wl_surface_id;
    uint32_t toplevel_id;
    uint32_t pending_serial;
    int configured;
    int acked;
};

struct wl_client {
    int active;
    int fd;
    uint8_t rx_buf[CLIENT_RX_CAP];
    size_t rx_len;
    int rx_fds[CLIENT_FD_CAP];
    size_t rx_fd_count;

    uint32_t registry_id;
    uint32_t compositor_id;
    uint32_t shm_id;
    uint32_t seat_id;
    uint32_t xdg_wm_base_id;
    uint32_t output_id;
    uint32_t subcompositor_id;
    uint32_t pointer_id;
    uint32_t keyboard_id;
    int pointer_entered;
    int keyboard_entered;

    struct shm_pool pools[MAX_POOLS];
    struct shm_buffer buffers[MAX_BUFFERS];
    struct wl_surface_state surfaces[MAX_SURFACES];
    struct xdg_surface_state xdg_surfaces[MAX_SURFACES];
    uint32_t region_ids[MAX_REGIONS];
    uint32_t subsurface_ids[MAX_SURFACES];
};

struct fb_backend {
    int fd;
    uint8_t* map;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t smem_len;
    int active;
};

struct compositor {
    int epoll_fd;
    int listen_fd;
    int wake_efd;
    int timer_fd;
    int evdev_fds[MAX_EVDEV];
    struct fb_backend fb;
    struct wl_client clients[MAX_CLIENTS];

    char socket_path[108];
    uint32_t serial;
    uint32_t frames_committed;
    uint32_t input_events_forwarded;
    uint32_t timer_ticks;
    uint32_t max_frames;
    int shutdown_requested;

    int32_t cursor_x;
    int32_t cursor_y;
    int cursor_visible;

    uint32_t mods_depressed;
    uint32_t mods_locked;
};

static volatile sig_atomic_t g_sig_stop = 0;

static void on_signal(int sig) {
    (void)sig;
    g_sig_stop = 1;
}

static uint32_t now_msec(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0U;
    }
    return (uint32_t)((uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L));
}

static void fb_fill_rect(struct fb_backend* fb, int32_t x, int32_t y, int32_t w, int32_t h,
                         uint32_t argb) {
    if (!fb->active || fb->map == NULL) {
        return;
    }
    if (x < 0) {
        w += x;
        x = 0;
    }
    if (y < 0) {
        h += y;
        y = 0;
    }
    if (w <= 0 || h <= 0) {
        return;
    }
    if ((uint32_t)x >= fb->width || (uint32_t)y >= fb->height) {
        return;
    }
    if ((uint32_t)(x + w) > fb->width) {
        w = (int32_t)fb->width - x;
    }
    if ((uint32_t)(y + h) > fb->height) {
        h = (int32_t)fb->height - y;
    }
    for (int32_t row = 0; row < h; ++row) {
        uint32_t* dst = (uint32_t*)(fb->map + ((size_t)(y + row) * (size_t)fb->stride));
        for (int32_t col = 0; col < w; ++col) {
            dst[x + col] = argb;
        }
    }
}

static void fb_draw_backdrop(struct compositor* comp) {
    if (!comp->fb.active) {
        return;
    }
    /* Dark slate desktop backdrop with teal top bar */
    fb_fill_rect(&comp->fb, 0, 0, (int32_t)comp->fb.width, (int32_t)comp->fb.height, 0xFF18202CU);
    fb_fill_rect(&comp->fb, 0, 0, (int32_t)comp->fb.width, 24, 0xFF1F3B4DU);
    fb_fill_rect(&comp->fb, 0, 24, (int32_t)comp->fb.width, 2, 0xFF38BDF8U);
}

static void fb_draw_cursor(struct compositor* comp) {
    if (!comp->fb.active || !comp->cursor_visible) {
        return;
    }
    int32_t cx = comp->cursor_x;
    int32_t cy = comp->cursor_y;
    fb_fill_rect(&comp->fb, cx - 6, cy - 1, 13, 3, 0xFFFFFFFFU);
    fb_fill_rect(&comp->fb, cx - 1, cy - 6, 3, 13, 0xFFFFFFFFU);
    fb_fill_rect(&comp->fb, cx - 1, cy - 1, 3, 3, 0xFFFF3B30U);
}

static void fb_flush(struct compositor* comp) {
    if (!comp->fb.active) {
        return;
    }
    (void)ioctl(comp->fb.fd, MILO_FBIO_FLUSH, 0);
}

static struct shm_pool* find_pool(struct wl_client* c, uint32_t id) {
    if (id == 0U) {
        return NULL;
    }
    for (int i = 0; i < MAX_POOLS; ++i) {
        if (c->pools[i].in_use && c->pools[i].id == id) {
            return &c->pools[i];
        }
    }
    return NULL;
}

static void release_pool_if_unused(struct shm_pool* pool) {
    if (!pool->in_use || pool->id != 0U || pool->buffer_refs > 0) {
        return;
    }
    if (pool->map != NULL) {
        munmap(pool->map, pool->size);
    }
    if (pool->fd >= 0) {
        close(pool->fd);
    }
    memset(pool, 0, sizeof(*pool));
    pool->fd = -1;
}

static struct shm_buffer* find_buffer(struct wl_client* c, uint32_t id) {
    for (int i = 0; i < MAX_BUFFERS; ++i) {
        if (c->buffers[i].in_use && c->buffers[i].id == id) {
            return &c->buffers[i];
        }
    }
    return NULL;
}

static struct wl_surface_state* find_surface(struct wl_client* c, uint32_t id) {
    for (int i = 0; i < MAX_SURFACES; ++i) {
        if (c->surfaces[i].in_use && c->surfaces[i].id == id) {
            return &c->surfaces[i];
        }
    }
    return NULL;
}

static struct xdg_surface_state* find_xdg_surface(struct wl_client* c, uint32_t id) {
    for (int i = 0; i < MAX_SURFACES; ++i) {
        if (c->xdg_surfaces[i].in_use && c->xdg_surfaces[i].id == id) {
            return &c->xdg_surfaces[i];
        }
    }
    return NULL;
}

static struct xdg_surface_state* find_xdg_surface_by_wl(struct wl_client* c, uint32_t wl_surf_id) {
    for (int i = 0; i < MAX_SURFACES; ++i) {
        if (c->xdg_surfaces[i].in_use && c->xdg_surfaces[i].wl_surface_id == wl_surf_id) {
            return &c->xdg_surfaces[i];
        }
    }
    return NULL;
}

static struct xdg_surface_state* find_xdg_surface_by_toplevel(struct wl_client* c,
                                                              uint32_t toplevel_id) {
    for (int i = 0; i < MAX_SURFACES; ++i) {
        if (c->xdg_surfaces[i].in_use && c->xdg_surfaces[i].toplevel_id == toplevel_id) {
            return &c->xdg_surfaces[i];
        }
    }
    return NULL;
}

static const char kMinimalUsXkbKeymap[] =
    "xkb_keymap {\n"
    "xkb_keycodes \"evdev+aliases(qwerty)\" {\n"
    "    minimum = 8;\n"
    "    maximum = 255;\n"
    "    <ESC>  = 9;\n"
    "    <AE01> = 10; <AE02> = 11; <AE03> = 12; <AE04> = 13; <AE05> = 14;\n"
    "    <AE06> = 15; <AE07> = 16; <AE08> = 17; <AE09> = 18; <AE10> = 19;\n"
    "    <AE11> = 20; <AE12> = 21; <BKSP> = 22; <TAB>  = 23;\n"
    "    <AD01> = 24; <AD02> = 25; <AD03> = 26; <AD04> = 27; <AD05> = 28;\n"
    "    <AD06> = 29; <AD07> = 30; <AD08> = 31; <AD09> = 32; <AD10> = 33;\n"
    "    <AD11> = 34; <AD12> = 35; <RTRN> = 36; <LCTL> = 37;\n"
    "    <AC01> = 38; <AC02> = 39; <AC03> = 40; <AC04> = 41; <AC05> = 42;\n"
    "    <AC06> = 43; <AC07> = 44; <AC08> = 45; <AC09> = 46; <AC10> = 47;\n"
    "    <AC11> = 48; <TLDE> = 49; <LFSH> = 50; <BKSL> = 51;\n"
    "    <AB01> = 52; <AB02> = 53; <AB03> = 54; <AB04> = 55; <AB05> = 56;\n"
    "    <AB06> = 57; <AB07> = 58; <AB08> = 59; <AB09> = 60; <AB10> = 61;\n"
    "    <RTSH> = 62; <LALT> = 64; <SPCE> = 65; <CAPS> = 66;\n"
    "    <FK01> = 67; <FK02> = 68; <FK03> = 69; <FK04> = 70; <FK05> = 71;\n"
    "    <FK06> = 72; <FK07> = 73; <FK08> = 74; <FK09> = 75; <FK10> = 76;\n"
    "    <FK11> = 95; <FK12> = 96; <RCTL> = 105; <RALT> = 108;\n"
    "    <HOME> = 110; <UP>   = 111; <PGUP> = 112; <LEFT> = 113;\n"
    "    <RGHT> = 114; <END>  = 115; <DOWN> = 116; <PGDN> = 117;\n"
    "    <INS>  = 118; <DELE> = 119; <LWIN> = 133; <RWIN> = 134;\n"
    "};\n"
    "xkb_types \"complete\" {\n"
    "    virtual_modifiers NumLock,Alt,LevelThree,LAlt,RAlt,RControl,LControl,"
    "ScrollLock,LevelFive,AltGr,Meta,Super,Hyper;\n"
    "    type \"ONE_LEVEL\" {\n"
    "        modifiers= none;\n"
    "        level_name[Level1]= \"Any\";\n"
    "    };\n"
    "    type \"TWO_LEVEL\" {\n"
    "        modifiers= Shift;\n"
    "        map[Shift]= Level2;\n"
    "        level_name[Level1]= \"Base\";\n"
    "        level_name[Level2]= \"Shift\";\n"
    "    };\n"
    "    type \"ALPHABETIC\" {\n"
    "        modifiers= Shift+Lock;\n"
    "        map[Shift]= Level2;\n"
    "        map[Lock]= Level2;\n"
    "        level_name[Level1]= \"Base\";\n"
    "        level_name[Level2]= \"Caps\";\n"
    "    };\n"
    "};\n"
    "xkb_compatibility \"complete\" {\n"
    "    virtual_modifiers NumLock,Alt,LevelThree,LAlt,RAlt,RControl,LControl,"
    "ScrollLock,LevelFive,AltGr,Meta,Super,Hyper;\n"
    "    interpret.useModMapMods= AnyLevel;\n"
    "    interpret.repeat= False;\n"
    "    interpret Shift_L+AnyOf(all) { action= SetMods(modifiers=Shift); };\n"
    "    interpret Shift_R+AnyOf(all) { action= SetMods(modifiers=Shift); };\n"
    "    interpret Control_L+AnyOf(all) { action= SetMods(modifiers=Control); };\n"
    "    interpret Control_R+AnyOf(all) { action= SetMods(modifiers=Control); };\n"
    "    interpret Alt_L+AnyOf(all) { action= SetMods(modifiers=Mod1); };\n"
    "    interpret Alt_R+AnyOf(all) { action= SetMods(modifiers=Mod1); };\n"
    "    interpret Super_L+AnyOf(all) { action= SetMods(modifiers=Mod4); };\n"
    "    interpret Super_R+AnyOf(all) { action= SetMods(modifiers=Mod4); };\n"
    "    interpret Caps_Lock+AnyOfOrNone(all) { action= LockMods(modifiers=Lock); };\n"
    "    interpret Any+AnyOf(all) { action= SetMods(modifiers=modMapMods,clearLocks); };\n"
    "};\n"
    "xkb_symbols \"pc+us\" {\n"
    "    name[group1]=\"English (US)\";\n"
    "    key <ESC>  { [ Escape ] };\n"
    "    key <AE01> { [ 1, exclam ] };\n"
    "    key <AE02> { [ 2, at ] };\n"
    "    key <AE03> { [ 3, numbersign ] };\n"
    "    key <AE04> { [ 4, dollar ] };\n"
    "    key <AE05> { [ 5, percent ] };\n"
    "    key <AE06> { [ 6, asciicircum ] };\n"
    "    key <AE07> { [ 7, ampersand ] };\n"
    "    key <AE08> { [ 8, asterisk ] };\n"
    "    key <AE09> { [ 9, parenleft ] };\n"
    "    key <AE10> { [ 0, parenright ] };\n"
    "    key <AE11> { [ minus, underscore ] };\n"
    "    key <AE12> { [ equal, plus ] };\n"
    "    key <BKSP> { [ BackSpace ] };\n"
    "    key <TAB>  { [ Tab, ISO_Left_Tab ] };\n"
    "    key <AD01> { [ q, Q ] };\n"
    "    key <AD02> { [ w, W ] };\n"
    "    key <AD03> { [ e, E ] };\n"
    "    key <AD04> { [ r, R ] };\n"
    "    key <AD05> { [ t, T ] };\n"
    "    key <AD06> { [ y, Y ] };\n"
    "    key <AD07> { [ u, U ] };\n"
    "    key <AD08> { [ i, I ] };\n"
    "    key <AD09> { [ o, O ] };\n"
    "    key <AD10> { [ p, P ] };\n"
    "    key <AD11> { [ bracketleft, braceleft ] };\n"
    "    key <AD12> { [ bracketright, braceright ] };\n"
    "    key <RTRN> { [ Return ] };\n"
    "    key <LCTL> { [ Control_L ] };\n"
    "    key <AC01> { [ a, A ] };\n"
    "    key <AC02> { [ s, S ] };\n"
    "    key <AC03> { [ d, D ] };\n"
    "    key <AC04> { [ f, F ] };\n"
    "    key <AC05> { [ g, G ] };\n"
    "    key <AC06> { [ h, H ] };\n"
    "    key <AC07> { [ j, J ] };\n"
    "    key <AC08> { [ k, K ] };\n"
    "    key <AC09> { [ l, L ] };\n"
    "    key <AC10> { [ semicolon, colon ] };\n"
    "    key <AC11> { [ apostrophe, quotedbl ] };\n"
    "    key <TLDE> { [ grave, asciitilde ] };\n"
    "    key <LFSH> { [ Shift_L ] };\n"
    "    key <BKSL> { [ backslash, bar ] };\n"
    "    key <AB01> { [ z, Z ] };\n"
    "    key <AB02> { [ x, X ] };\n"
    "    key <AB03> { [ c, C ] };\n"
    "    key <AB04> { [ v, V ] };\n"
    "    key <AB05> { [ b, B ] };\n"
    "    key <AB06> { [ n, N ] };\n"
    "    key <AB07> { [ m, M ] };\n"
    "    key <AB08> { [ comma, less ] };\n"
    "    key <AB09> { [ period, greater ] };\n"
    "    key <AB10> { [ slash, question ] };\n"
    "    key <RTSH> { [ Shift_R ] };\n"
    "    key <LALT> { [ Alt_L ] };\n"
    "    key <SPCE> { [ space ] };\n"
    "    key <CAPS> { [ Caps_Lock ] };\n"
    "    key <FK01> { [ F1 ] };\n"
    "    key <FK02> { [ F2 ] };\n"
    "    key <FK03> { [ F3 ] };\n"
    "    key <FK04> { [ F4 ] };\n"
    "    key <FK05> { [ F5 ] };\n"
    "    key <FK06> { [ F6 ] };\n"
    "    key <FK07> { [ F7 ] };\n"
    "    key <FK08> { [ F8 ] };\n"
    "    key <FK09> { [ F9 ] };\n"
    "    key <FK10> { [ F10 ] };\n"
    "    key <FK11> { [ F11 ] };\n"
    "    key <FK12> { [ F12 ] };\n"
    "    key <RCTL> { [ Control_R ] };\n"
    "    key <RALT> { [ Alt_R ] };\n"
    "    key <HOME> { [ Home ] };\n"
    "    key <UP>   { [ Up ] };\n"
    "    key <PGUP> { [ Prior ] };\n"
    "    key <LEFT> { [ Left ] };\n"
    "    key <RGHT> { [ Right ] };\n"
    "    key <END>  { [ End ] };\n"
    "    key <DOWN> { [ Down ] };\n"
    "    key <PGDN> { [ Next ] };\n"
    "    key <INS>  { [ Insert ] };\n"
    "    key <DELE> { [ Delete ] };\n"
    "    key <LWIN> { [ Super_L ] };\n"
    "    key <RWIN> { [ Super_R ] };\n"
    "    modifier_map Shift   { <LFSH>, <RTSH> };\n"
    "    modifier_map Lock    { <CAPS> };\n"
    "    modifier_map Control { <LCTL>, <RCTL> };\n"
    "    modifier_map Mod1    { <LALT>, <RALT> };\n"
    "    modifier_map Mod4    { <LWIN>, <RWIN> };\n"
    "};\n"
    "};\n";

static int create_keymap_fd(size_t* out_size) {
    const size_t total = sizeof(kMinimalUsXkbKeymap); /* includes trailing NUL */
    int fd = -1;
#ifdef SYS_memfd_create
    fd = (int)syscall(SYS_memfd_create, "wl-keymap", 1U /* MFD_CLOEXEC */);
#endif
    if (fd < 0) {
        char tmpl[] = "/tmp/wl-keymap-XXXXXX";
        fd = mkstemp(tmpl);
        if (fd >= 0) {
            (void)unlink(tmpl);
        }
    }
    if (fd < 0) {
        return -1;
    }

    size_t written = 0U;
    while (written < total) {
        ssize_t n = write(fd, kMinimalUsXkbKeymap + written, total - written);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return -1;
        }
        if (n == 0) {
            close(fd);
            return -1;
        }
        written += (size_t)n;
    }

    if (lseek(fd, 0, SEEK_SET) < 0) {
        close(fd);
        return -1;
    }
    if (out_size != NULL) {
        *out_size = total;
    }
    return fd;
}

static void send_keyboard_modifiers(struct compositor* comp, struct wl_client* c) {
    if (c->keyboard_id == 0U) {
        return;
    }
    struct wl_writer w;
    wl_w_begin(&w, c->keyboard_id, WL_KEYBOARD_EVENT_MODIFIERS);
    wl_w_u32(&w, ++comp->serial);
    wl_w_u32(&w, comp->mods_depressed);
    wl_w_u32(&w, 0U); /* mods_latched */
    wl_w_u32(&w, comp->mods_locked);
    wl_w_u32(&w, 0U); /* group */
    (void)wl_send_msg(c->fd, &w, -1);
}

static void send_keyboard_keymap(struct wl_client* c) {
    if (c->keyboard_id == 0U) {
        return;
    }
    size_t km_size = 0U;
    int km_fd = create_keymap_fd(&km_size);
    if (km_fd >= 0) {
        struct wl_writer w;
        wl_w_begin(&w, c->keyboard_id, WL_KEYBOARD_EVENT_KEYMAP);
        wl_w_u32(&w, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1);
        wl_w_u32(&w, (uint32_t)km_size);
        (void)wl_send_msg(c->fd, &w, km_fd);
        close(km_fd);
    }
    struct wl_writer rw;
    wl_w_begin(&rw, c->keyboard_id, WL_KEYBOARD_EVENT_REPEAT_INFO);
    wl_w_i32(&rw, 25);  /* 25 chars/sec */
    wl_w_i32(&rw, 600); /* 600 ms delay */
    (void)wl_send_msg(c->fd, &rw, -1);
}

static void send_xdg_configure(struct compositor* comp, struct wl_client* c,
                               struct xdg_surface_state* xdg) {
    if (c->output_id != 0U && xdg->wl_surface_id != 0U) {
        struct wl_writer ew;
        wl_w_begin(&ew, xdg->wl_surface_id, WL_SURFACE_EVENT_ENTER);
        wl_w_u32(&ew, c->output_id);
        (void)wl_send_msg(c->fd, &ew, -1);
    }
    if (xdg->toplevel_id != 0U) {
        struct wl_writer w;
        wl_w_begin(&w, xdg->toplevel_id, XDG_TOPLEVEL_EVENT_CONFIGURE);
        wl_w_i32(&w, 0);
        wl_w_i32(&w, 0);
        /* wl_array with XDG_TOPLEVEL_STATE_ACTIVATED (4) */
        wl_w_u32(&w, 4U);
        wl_w_u32(&w, 4U);
        (void)wl_send_msg(c->fd, &w, -1);
    }
    xdg->pending_serial = ++comp->serial;
    xdg->configured = 1;
    struct wl_writer w;
    wl_w_begin(&w, xdg->id, XDG_SURFACE_EVENT_CONFIGURE);
    wl_w_u32(&w, xdg->pending_serial);
    (void)wl_send_msg(c->fd, &w, -1);
}

static void composite_all(struct compositor* comp) {
    if (!comp->fb.active) {
        return;
    }
    fb_draw_backdrop(comp);

    for (int ci = 0; ci < MAX_CLIENTS; ++ci) {
        struct wl_client* c = &comp->clients[ci];
        if (!c->active) {
            continue;
        }
        for (int si = 0; si < MAX_SURFACES; ++si) {
            struct wl_surface_state* surf = &c->surfaces[si];
            if (!surf->in_use || surf->is_cursor || surf->active_buffer_id == 0U) {
                continue;
            }
            struct shm_buffer* buf = find_buffer(c, surf->active_buffer_id);
            if (buf == NULL || buf->pool_index < 0 || buf->pool_index >= MAX_POOLS) {
                continue;
            }
            struct shm_pool* pool = &c->pools[buf->pool_index];
            if (!pool->in_use || pool->map == NULL) {
                continue;
            }
            if (buf->width <= 0 || buf->height <= 0 || buf->stride < buf->width * 4) {
                continue;
            }
            size_t needed = (size_t)buf->offset + ((size_t)buf->height * (size_t)buf->stride);
            if (buf->offset < 0 || needed > pool->size) {
                continue;
            }

            /* Center client window on /dev/fb0 with a clean frame + titlebar */
            int32_t ox = ((int32_t)comp->fb.width - buf->width) / 2;
            int32_t oy = ((int32_t)comp->fb.height - buf->height) / 2;
            if (ox < 8) {
                ox = 8;
            }
            if (oy < 36) {
                oy = 36;
            }

            fb_fill_rect(&comp->fb, ox - 2, oy - 22, buf->width + 4, buf->height + 24, 0xFF38BDF8U);
            fb_fill_rect(&comp->fb, ox, oy - 20, buf->width, 20, 0xFF0F172AU);
            fb_fill_rect(&comp->fb, ox + 8, oy - 14, 8, 8, 0xFFEF4444U);
            fb_fill_rect(&comp->fb, ox + 22, oy - 14, 8, 8, 0xFFF59E0BU);
            fb_fill_rect(&comp->fb, ox + 36, oy - 14, 8, 8, 0xFF22C55EU);

            const uint8_t* src_base = pool->map + (size_t)buf->offset;
            for (int32_t y = 0; y < buf->height; ++y) {
                int32_t dy = oy + y;
                if (dy < 0 || (uint32_t)dy >= comp->fb.height) {
                    continue;
                }
                const uint32_t* src_row =
                    (const uint32_t*)(src_base + ((size_t)y * (size_t)buf->stride));
                uint32_t* dst_row =
                    (uint32_t*)(comp->fb.map + ((size_t)dy * (size_t)comp->fb.stride));
                for (int32_t x = 0; x < buf->width; ++x) {
                    int32_t dx = ox + x;
                    if (dx < 0 || (uint32_t)dx >= comp->fb.width) {
                        continue;
                    }
                    dst_row[dx] = src_row[x];
                }
            }
        }
    }

    fb_draw_cursor(comp);
    fb_flush(comp);
}

static int client_pop_fd(struct wl_client* c) {
    if (c->rx_fd_count == 0U) {
        return -1;
    }
    int fd = c->rx_fds[0];
    if (c->rx_fd_count > 1U) {
        memmove(&c->rx_fds[0], &c->rx_fds[1], (c->rx_fd_count - 1U) * sizeof(int));
    }
    c->rx_fd_count--;
    return fd;
}

static void client_destroy(struct compositor* comp, int idx) {
    struct wl_client* c = &comp->clients[idx];
    if (!c->active) {
        return;
    }
    for (int i = 0; i < MAX_POOLS; ++i) {
        if (c->pools[i].in_use) {
            if (c->pools[i].map != NULL) {
                munmap(c->pools[i].map, c->pools[i].size);
            }
            if (c->pools[i].fd >= 0) {
                close(c->pools[i].fd);
            }
        }
    }
    for (size_t i = 0U; i < c->rx_fd_count; ++i) {
        if (c->rx_fds[i] >= 0) {
            close(c->rx_fds[i]);
        }
    }
    if (c->fd >= 0) {
        (void)epoll_ctl(comp->epoll_fd, EPOLL_CTL_DEL, c->fd, NULL);
        close(c->fd);
    }
    memset(c, 0, sizeof(*c));
    c->fd = -1;
}

static void send_callback_done(struct wl_client* c, uint32_t cb_id, uint32_t data) {
    struct wl_writer w;
    wl_w_begin(&w, cb_id, WL_CALLBACK_EVENT_DONE);
    wl_w_u32(&w, data);
    (void)wl_send_msg(c->fd, &w, -1);

    wl_w_begin(&w, WL_DISPLAY_ID, WL_DISPLAY_EVENT_DELETE_ID);
    wl_w_u32(&w, cb_id);
    (void)wl_send_msg(c->fd, &w, -1);
}

static void send_global(struct wl_client* c, uint32_t reg_id, uint32_t name, const char* iface,
                        uint32_t ver) {
    struct wl_writer w;
    wl_w_begin(&w, reg_id, WL_REGISTRY_EVENT_GLOBAL);
    wl_w_u32(&w, name);
    wl_w_str(&w, iface);
    wl_w_u32(&w, ver);
    (void)wl_send_msg(c->fd, &w, -1);
}

static void handle_client_message(struct compositor* comp, struct wl_client* c, uint32_t obj_id,
                                  uint16_t opcode, const uint8_t* payload, uint32_t payload_len) {
    struct wl_reader r;
    wl_r_init(&r, payload, payload_len);

    if (obj_id == WL_DISPLAY_ID) {
        if (opcode == WL_DISPLAY_SYNC) {
            uint32_t cb_id = 0U;
            if (wl_r_u32(&r, &cb_id) == 0) {
                send_callback_done(c, cb_id, ++comp->serial);
            }
        } else if (opcode == WL_DISPLAY_GET_REGISTRY) {
            uint32_t reg_id = 0U;
            if (wl_r_u32(&r, &reg_id) == 0) {
                c->registry_id = reg_id;
                send_global(c, reg_id, WL_GLOBAL_COMPOSITOR, "wl_compositor", 4U);
                send_global(c, reg_id, WL_GLOBAL_SHM, "wl_shm", 1U);
                send_global(c, reg_id, WL_GLOBAL_SEAT, "wl_seat", 5U);
                send_global(c, reg_id, WL_GLOBAL_XDG_WM_BASE, "xdg_wm_base", 2U);
                send_global(c, reg_id, WL_GLOBAL_OUTPUT, "wl_output", 3U);
                send_global(c, reg_id, WL_GLOBAL_SUBCOMPOSITOR, "wl_subcompositor", 1U);
            }
        }
        return;
    }

    if (obj_id == c->registry_id && c->registry_id != 0U) {
        if (opcode == WL_REGISTRY_BIND) {
            uint32_t name = 0U;
            char iface[64];
            uint32_t ver = 0U;
            uint32_t new_id = 0U;
            if (wl_r_u32(&r, &name) == 0 && wl_r_str(&r, iface, sizeof(iface)) == 0 &&
                wl_r_u32(&r, &ver) == 0 && wl_r_u32(&r, &new_id) == 0) {
                (void)ver;
                if (name == WL_GLOBAL_COMPOSITOR || strcmp(iface, "wl_compositor") == 0) {
                    c->compositor_id = new_id;
                } else if (name == WL_GLOBAL_SHM || strcmp(iface, "wl_shm") == 0) {
                    c->shm_id = new_id;
                    struct wl_writer w;
                    wl_w_begin(&w, new_id, WL_SHM_EVENT_FORMAT);
                    wl_w_u32(&w, WL_SHM_FORMAT_ARGB8888);
                    (void)wl_send_msg(c->fd, &w, -1);

                    wl_w_begin(&w, new_id, WL_SHM_EVENT_FORMAT);
                    wl_w_u32(&w, WL_SHM_FORMAT_XRGB8888);
                    (void)wl_send_msg(c->fd, &w, -1);
                } else if (name == WL_GLOBAL_SEAT || strcmp(iface, "wl_seat") == 0) {
                    c->seat_id = new_id;
                    struct wl_writer w;
                    wl_w_begin(&w, new_id, WL_SEAT_EVENT_CAPABILITIES);
                    wl_w_u32(&w, WL_SEAT_CAP_POINTER | WL_SEAT_CAP_KEYBOARD);
                    (void)wl_send_msg(c->fd, &w, -1);

                    wl_w_begin(&w, new_id, WL_SEAT_EVENT_NAME);
                    wl_w_str(&w, "seat0");
                    (void)wl_send_msg(c->fd, &w, -1);
                } else if (name == WL_GLOBAL_XDG_WM_BASE || strcmp(iface, "xdg_wm_base") == 0) {
                    c->xdg_wm_base_id = new_id;
                } else if (name == WL_GLOBAL_SUBCOMPOSITOR ||
                           strcmp(iface, "wl_subcompositor") == 0) {
                    c->subcompositor_id = new_id;
                } else if (name == WL_GLOBAL_OUTPUT || strcmp(iface, "wl_output") == 0) {
                    c->output_id = new_id;
                    const int32_t out_w =
                        (comp->fb.active && comp->fb.width > 0U) ? (int32_t)comp->fb.width : 1280;
                    const int32_t out_h =
                        (comp->fb.active && comp->fb.height > 0U) ? (int32_t)comp->fb.height : 800;
                    struct wl_writer w;
                    wl_w_begin(&w, new_id, WL_OUTPUT_EVENT_GEOMETRY);
                    wl_w_i32(&w, 0);
                    wl_w_i32(&w, 0);
                    wl_w_i32(&w, 340);
                    wl_w_i32(&w, 212);
                    wl_w_i32(&w, 0);
                    wl_w_str(&w, "Milo");
                    wl_w_str(&w, "VirtIO-GPU");
                    wl_w_i32(&w, 0);
                    (void)wl_send_msg(c->fd, &w, -1);

                    wl_w_begin(&w, new_id, WL_OUTPUT_EVENT_MODE);
                    wl_w_u32(&w, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED);
                    wl_w_i32(&w, out_w);
                    wl_w_i32(&w, out_h);
                    wl_w_i32(&w, 60000);
                    (void)wl_send_msg(c->fd, &w, -1);

                    if (ver >= 2U) {
                        wl_w_begin(&w, new_id, WL_OUTPUT_EVENT_SCALE);
                        wl_w_i32(&w, 1);
                        (void)wl_send_msg(c->fd, &w, -1);

                        wl_w_begin(&w, new_id, WL_OUTPUT_EVENT_DONE);
                        (void)wl_send_msg(c->fd, &w, -1);
                    }
                }
            }
        }
        return;
    }

    if (obj_id == c->output_id && c->output_id != 0U) {
        if (opcode == WL_OUTPUT_RELEASE) {
            c->output_id = 0U;
        }
        return;
    }

    if (obj_id == c->subcompositor_id && c->subcompositor_id != 0U) {
        if (opcode == WL_SUBCOMPOSITOR_GET_SUBSURFACE) {
            uint32_t sub_id = 0U, surf_id = 0U, parent_id = 0U;
            if (wl_r_u32(&r, &sub_id) == 0 && wl_r_u32(&r, &surf_id) == 0 &&
                wl_r_u32(&r, &parent_id) == 0) {
                for (int i = 0; i < MAX_SURFACES; ++i) {
                    if (c->subsurface_ids[i] == 0U) {
                        c->subsurface_ids[i] = sub_id;
                        break;
                    }
                }
            }
        } else if (opcode == WL_SUBCOMPOSITOR_DESTROY) {
            c->subcompositor_id = 0U;
            struct wl_writer w;
            wl_w_begin(&w, WL_DISPLAY_ID, WL_DISPLAY_EVENT_DELETE_ID);
            wl_w_u32(&w, obj_id);
            (void)wl_send_msg(c->fd, &w, -1);
        }
        return;
    }

    for (int i = 0; i < MAX_SURFACES; ++i) {
        if (c->subsurface_ids[i] == obj_id && obj_id != 0U) {
            if (opcode == WL_SUBSURFACE_DESTROY) {
                c->subsurface_ids[i] = 0U;
                struct wl_writer w;
                wl_w_begin(&w, WL_DISPLAY_ID, WL_DISPLAY_EVENT_DELETE_ID);
                wl_w_u32(&w, obj_id);
                (void)wl_send_msg(c->fd, &w, -1);
            }
            return;
        }
    }

    if (obj_id == c->compositor_id && c->compositor_id != 0U) {
        if (opcode == WL_COMPOSITOR_CREATE_SURFACE) {
            uint32_t surf_id = 0U;
            if (wl_r_u32(&r, &surf_id) == 0) {
                for (int i = 0; i < MAX_SURFACES; ++i) {
                    if (!c->surfaces[i].in_use) {
                        memset(&c->surfaces[i], 0, sizeof(c->surfaces[i]));
                        c->surfaces[i].in_use = 1;
                        c->surfaces[i].id = surf_id;
                        break;
                    }
                }
            }
        } else if (opcode == WL_COMPOSITOR_CREATE_REGION) {
            uint32_t reg_id = 0U;
            if (wl_r_u32(&r, &reg_id) == 0) {
                for (int i = 0; i < MAX_REGIONS; ++i) {
                    if (c->region_ids[i] == 0U) {
                        c->region_ids[i] = reg_id;
                        break;
                    }
                }
            }
        }
        return;
    }

    for (int i = 0; i < MAX_REGIONS; ++i) {
        if (c->region_ids[i] == obj_id && obj_id != 0U) {
            if (opcode == WL_REGION_DESTROY) {
                c->region_ids[i] = 0U;
                struct wl_writer w;
                wl_w_begin(&w, WL_DISPLAY_ID, WL_DISPLAY_EVENT_DELETE_ID);
                wl_w_u32(&w, obj_id);
                (void)wl_send_msg(c->fd, &w, -1);
            }
            return;
        }
    }

    if (obj_id == c->shm_id && c->shm_id != 0U) {
        if (opcode == WL_SHM_CREATE_POOL) {
            uint32_t pool_id = 0U;
            int32_t size = 0;
            int pool_fd = client_pop_fd(c);
            if (wl_r_u32(&r, &pool_id) == 0 && wl_r_i32(&r, &size) == 0 && pool_fd >= 0 &&
                size > 0) {
                void* mapped = mmap(NULL, (size_t)size, PROT_READ, MAP_SHARED, pool_fd, 0);
                if (mapped != MAP_FAILED) {
                    int stored = 0;
                    for (int i = 0; i < MAX_POOLS; ++i) {
                        if (!c->pools[i].in_use) {
                            c->pools[i].in_use = 1;
                            c->pools[i].id = pool_id;
                            c->pools[i].fd = pool_fd;
                            c->pools[i].size = (size_t)size;
                            c->pools[i].map = (uint8_t*)mapped;
                            c->pools[i].buffer_refs = 0;
                            stored = 1;
                            break;
                        }
                    }
                    if (!stored) {
                        munmap(mapped, (size_t)size);
                        close(pool_fd);
                    } else {
                        printf("[wl_compositor] Mapped wl_shm_pool id=%u size=%d via SCM_RIGHTS "
                               "fd=%d\n",
                               pool_id, size, pool_fd);
                        fflush(stdout);
                    }
                } else {
                    fprintf(stderr, "[wl_compositor] mmap wl_shm_pool failed: %s\n",
                            strerror(errno));
                    close(pool_fd);
                }
            } else if (pool_fd >= 0) {
                close(pool_fd);
            }
        }
        return;
    }

    if (obj_id == c->seat_id && c->seat_id != 0U) {
        uint32_t new_id = 0U;
        if (opcode == WL_SEAT_GET_POINTER && wl_r_u32(&r, &new_id) == 0) {
            c->pointer_id = new_id;
            c->pointer_entered = 0;
        } else if (opcode == WL_SEAT_GET_KEYBOARD && wl_r_u32(&r, &new_id) == 0) {
            c->keyboard_id = new_id;
            c->keyboard_entered = 0;
            send_keyboard_keymap(c);
        }
        return;
    }

    if (obj_id == c->pointer_id && c->pointer_id != 0U) {
        if (opcode == WL_POINTER_SET_CURSOR) {
            uint32_t serial = 0U;
            uint32_t surf_id = 0U;
            int32_t hot_x = 0, hot_y = 0;
            if (wl_r_u32(&r, &serial) == 0 && wl_r_u32(&r, &surf_id) == 0 &&
                wl_r_i32(&r, &hot_x) == 0 && wl_r_i32(&r, &hot_y) == 0) {
                (void)serial;
                (void)hot_x;
                (void)hot_y;
                if (surf_id != 0U) {
                    struct wl_surface_state* cursor_surf = find_surface(c, surf_id);
                    if (cursor_surf != NULL) {
                        cursor_surf->is_cursor = 1;
                    }
                }
            }
        } else if (opcode == WL_POINTER_RELEASE) {
            c->pointer_id = 0U;
            c->pointer_entered = 0;
            struct wl_writer w;
            wl_w_begin(&w, WL_DISPLAY_ID, WL_DISPLAY_EVENT_DELETE_ID);
            wl_w_u32(&w, obj_id);
            (void)wl_send_msg(c->fd, &w, -1);
        }
        return;
    }

    if (obj_id == c->keyboard_id && c->keyboard_id != 0U) {
        if (opcode == WL_KEYBOARD_RELEASE) {
            c->keyboard_id = 0U;
            c->keyboard_entered = 0;
            struct wl_writer w;
            wl_w_begin(&w, WL_DISPLAY_ID, WL_DISPLAY_EVENT_DELETE_ID);
            wl_w_u32(&w, obj_id);
            (void)wl_send_msg(c->fd, &w, -1);
        }
        return;
    }

    if (obj_id == c->xdg_wm_base_id && c->xdg_wm_base_id != 0U) {
        if (opcode == XDG_WM_BASE_GET_XDG_SURFACE) {
            uint32_t xdg_id = 0U;
            uint32_t wl_surf_id = 0U;
            if (wl_r_u32(&r, &xdg_id) == 0 && wl_r_u32(&r, &wl_surf_id) == 0) {
                for (int i = 0; i < MAX_SURFACES; ++i) {
                    if (!c->xdg_surfaces[i].in_use) {
                        memset(&c->xdg_surfaces[i], 0, sizeof(c->xdg_surfaces[i]));
                        c->xdg_surfaces[i].in_use = 1;
                        c->xdg_surfaces[i].id = xdg_id;
                        c->xdg_surfaces[i].wl_surface_id = wl_surf_id;
                        break;
                    }
                }
            }
        } else if (opcode == XDG_WM_BASE_DESTROY) {
            c->xdg_wm_base_id = 0U;
        }
        return;
    }

    struct xdg_surface_state* xdg_surf = find_xdg_surface(c, obj_id);
    if (xdg_surf != NULL) {
        if (opcode == XDG_SURFACE_GET_TOPLEVEL) {
            uint32_t toplevel_id = 0U;
            if (wl_r_u32(&r, &toplevel_id) == 0) {
                xdg_surf->toplevel_id = toplevel_id;
            }
        } else if (opcode == XDG_SURFACE_ACK_CONFIGURE) {
            uint32_t serial = 0U;
            if (wl_r_u32(&r, &serial) == 0 && serial == xdg_surf->pending_serial) {
                xdg_surf->acked = 1;
            }
        } else if (opcode == XDG_SURFACE_DESTROY) {
            memset(xdg_surf, 0, sizeof(*xdg_surf));
            struct wl_writer w;
            wl_w_begin(&w, WL_DISPLAY_ID, WL_DISPLAY_EVENT_DELETE_ID);
            wl_w_u32(&w, obj_id);
            (void)wl_send_msg(c->fd, &w, -1);
        }
        return;
    }

    struct xdg_surface_state* xdg_top = find_xdg_surface_by_toplevel(c, obj_id);
    if (xdg_top != NULL) {
        if (opcode == XDG_TOPLEVEL_DESTROY) {
            xdg_top->toplevel_id = 0U;
            struct wl_writer w;
            wl_w_begin(&w, WL_DISPLAY_ID, WL_DISPLAY_EVENT_DELETE_ID);
            wl_w_u32(&w, obj_id);
            (void)wl_send_msg(c->fd, &w, -1);
        }
        return;
    }

    struct shm_pool* pool = find_pool(c, obj_id);
    if (pool != NULL) {
        if (opcode == WL_SHM_POOL_CREATE_BUFFER) {
            uint32_t buf_id = 0U;
            int32_t offset = 0, width = 0, height = 0, stride = 0;
            uint32_t format = 0U;
            if (wl_r_u32(&r, &buf_id) == 0 && wl_r_i32(&r, &offset) == 0 &&
                wl_r_i32(&r, &width) == 0 && wl_r_i32(&r, &height) == 0 &&
                wl_r_i32(&r, &stride) == 0 && wl_r_u32(&r, &format) == 0) {
                for (int i = 0; i < MAX_BUFFERS; ++i) {
                    if (!c->buffers[i].in_use) {
                        c->buffers[i].in_use = 1;
                        c->buffers[i].id = buf_id;
                        c->buffers[i].pool_index = (int)(pool - c->pools);
                        c->buffers[i].offset = offset;
                        c->buffers[i].width = width;
                        c->buffers[i].height = height;
                        c->buffers[i].stride = stride;
                        c->buffers[i].format = format;
                        pool->buffer_refs++;
                        break;
                    }
                }
            }
        } else if (opcode == WL_SHM_POOL_RESIZE) {
            int32_t new_size = 0;
            if (wl_r_i32(&r, &new_size) == 0 && new_size > 0 && (size_t)new_size > pool->size &&
                pool->fd >= 0) {
                void* mapped = mmap(NULL, (size_t)new_size, PROT_READ, MAP_SHARED, pool->fd, 0);
                if (mapped != MAP_FAILED) {
                    if (pool->map != NULL) {
                        munmap(pool->map, pool->size);
                    }
                    pool->map = (uint8_t*)mapped;
                    pool->size = (size_t)new_size;
                }
            }
        } else if (opcode == WL_SHM_POOL_DESTROY) {
            pool->id = 0U;
            release_pool_if_unused(pool);
            struct wl_writer w;
            wl_w_begin(&w, WL_DISPLAY_ID, WL_DISPLAY_EVENT_DELETE_ID);
            wl_w_u32(&w, obj_id);
            (void)wl_send_msg(c->fd, &w, -1);
        }
        return;
    }

    struct shm_buffer* buf = find_buffer(c, obj_id);
    if (buf != NULL) {
        if (opcode == WL_BUFFER_DESTROY) {
            int pool_index = buf->pool_index;
            memset(buf, 0, sizeof(*buf));
            buf->pool_index = -1;
            if (pool_index >= 0 && pool_index < MAX_POOLS) {
                struct shm_pool* bpool = &c->pools[pool_index];
                if (bpool->buffer_refs > 0) {
                    bpool->buffer_refs--;
                }
                release_pool_if_unused(bpool);
            }
            struct wl_writer w;
            wl_w_begin(&w, WL_DISPLAY_ID, WL_DISPLAY_EVENT_DELETE_ID);
            wl_w_u32(&w, obj_id);
            (void)wl_send_msg(c->fd, &w, -1);
        }
        return;
    }

    struct wl_surface_state* surf = find_surface(c, obj_id);
    if (surf != NULL) {
        if (opcode == WL_SURFACE_ATTACH) {
            uint32_t buf_id = 0U;
            int32_t x = 0, y = 0;
            if (wl_r_u32(&r, &buf_id) == 0 && wl_r_i32(&r, &x) == 0 && wl_r_i32(&r, &y) == 0) {
                surf->pending_buffer_id = buf_id;
                surf->has_pending_buffer = 1;
            }
        } else if (opcode == WL_SURFACE_DAMAGE || opcode == WL_SURFACE_DAMAGE_BUFFER) {
            /* Full surface composite on commit */
        } else if (opcode == WL_SURFACE_FRAME) {
            uint32_t cb_id = 0U;
            if (wl_r_u32(&r, &cb_id) == 0) {
                surf->frame_cb_id = cb_id;
            }
        } else if (opcode == WL_SURFACE_COMMIT) {
            if (surf->has_pending_buffer) {
                surf->active_buffer_id = surf->pending_buffer_id;
                surf->has_pending_buffer = 0;
            }
            struct xdg_surface_state* xdg_for_wl = find_xdg_surface_by_wl(c, surf->id);
            if (xdg_for_wl != NULL && !xdg_for_wl->configured && surf->active_buffer_id == 0U) {
                send_xdg_configure(comp, c, xdg_for_wl);
                return;
            }
            composite_all(comp);
            if (surf->active_buffer_id != 0U) {
                comp->frames_committed++;
            }

            /* Ensure pointer/keyboard enter sent once a non-cursor surface is live */
            if (!surf->is_cursor && c->pointer_id != 0U && !c->pointer_entered) {
                struct wl_writer w;
                wl_w_begin(&w, c->pointer_id, WL_POINTER_EVENT_ENTER);
                wl_w_u32(&w, ++comp->serial);
                wl_w_u32(&w, surf->id);
                wl_w_u32(&w, wl_fixed_from_int(comp->cursor_x));
                wl_w_u32(&w, wl_fixed_from_int(comp->cursor_y));
                (void)wl_send_msg(c->fd, &w, -1);
                c->pointer_entered = 1;
            }
            if (!surf->is_cursor && c->keyboard_id != 0U && !c->keyboard_entered) {
                struct wl_writer w;
                wl_w_begin(&w, c->keyboard_id, WL_KEYBOARD_EVENT_ENTER);
                wl_w_u32(&w, ++comp->serial);
                wl_w_u32(&w, surf->id);
                wl_w_u32(&w, 0U); /* empty keys wl_array */
                (void)wl_send_msg(c->fd, &w, -1);
                c->keyboard_entered = 1;
                send_keyboard_modifiers(comp, c);
            }

            if (surf->active_buffer_id != 0U) {
                struct wl_writer w;
                wl_w_begin(&w, surf->active_buffer_id, WL_BUFFER_EVENT_RELEASE);
                (void)wl_send_msg(c->fd, &w, -1);
            }
            if (surf->frame_cb_id != 0U) {
                uint32_t cb_id = surf->frame_cb_id;
                surf->frame_cb_id = 0U;
                send_callback_done(c, cb_id, now_msec());
            }
            printf("[wl_compositor] Committed frame #%u (surface=%u buffer=%u)\n",
                   comp->frames_committed, surf->id, surf->active_buffer_id);
            fflush(stdout);
        } else if (opcode == WL_SURFACE_DESTROY) {
            memset(surf, 0, sizeof(*surf));
            struct wl_writer w;
            wl_w_begin(&w, WL_DISPLAY_ID, WL_DISPLAY_EVENT_DELETE_ID);
            wl_w_u32(&w, obj_id);
            (void)wl_send_msg(c->fd, &w, -1);
        }
    }
}

static void handle_client_readable(struct compositor* comp, int idx) {
    struct wl_client* c = &comp->clients[idx];
    if (!c->active) {
        return;
    }

    for (;;) {
        if (c->rx_len >= sizeof(c->rx_buf)) {
            client_destroy(comp, idx);
            return;
        }
        int new_fds[8];
        size_t nfd = 0U;
        ssize_t n = wl_recv_chunk(c->fd, c->rx_buf + c->rx_len, sizeof(c->rx_buf) - c->rx_len,
                                  new_fds, 8U, &nfd);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            client_destroy(comp, idx);
            return;
        }
        if (n == 0) {
            client_destroy(comp, idx);
            return;
        }

        c->rx_len += (size_t)n;
        for (size_t i = 0U; i < nfd; ++i) {
            if (c->rx_fd_count < CLIENT_FD_CAP) {
                c->rx_fds[c->rx_fd_count++] = new_fds[i];
            } else if (new_fds[i] >= 0) {
                close(new_fds[i]);
            }
        }

        size_t consumed = 0U;
        while (c->rx_len - consumed >= WL_MSG_HEADER_BYTES) {
            uint32_t obj_id = 0U;
            uint32_t word1 = 0U;
            memcpy(&obj_id, c->rx_buf + consumed, 4);
            memcpy(&word1, c->rx_buf + consumed + 4, 4);
            uint16_t opcode = (uint16_t)(word1 & 0xFFFFU);
            uint32_t msg_size = (word1 >> 16U) & 0xFFFFU;
            if (msg_size < WL_MSG_HEADER_BYTES || msg_size > WL_MAX_MSG_BYTES) {
                client_destroy(comp, idx);
                return;
            }
            if (c->rx_len - consumed < msg_size) {
                break;
            }
            handle_client_message(comp, c, obj_id, opcode,
                                  c->rx_buf + consumed + WL_MSG_HEADER_BYTES,
                                  msg_size - WL_MSG_HEADER_BYTES);
            consumed += msg_size;
        }
        if (consumed > 0U) {
            size_t rem = c->rx_len - consumed;
            if (rem > 0U) {
                memmove(c->rx_buf, c->rx_buf + consumed, rem);
            }
            c->rx_len = rem;
        }
    }
}

static void handle_evdev_readable(struct compositor* comp, int ev_idx) {
    int fd = comp->evdev_fds[ev_idx];
    if (fd < 0) {
        return;
    }

    struct input_event evs[16];
    int cursor_moved = 0;
    for (;;) {
        ssize_t n = read(fd, evs, sizeof(evs));
        if (n <= 0) {
            break;
        }
        size_t count = (size_t)n / sizeof(struct input_event);
        for (size_t i = 0U; i < count; ++i) {
            uint16_t type = evs[i].type;
            uint16_t code = evs[i].code;
            int32_t val = evs[i].value;

            if (type == EV_ABS) {
                int32_t max_w = comp->fb.active ? (int32_t)comp->fb.width : 1280;
                int32_t max_h = comp->fb.active ? (int32_t)comp->fb.height : 800;
                if (code == ABS_X) {
                    comp->cursor_x = (int32_t)(((int64_t)val * (int64_t)max_w) / 32768LL);
                    comp->cursor_visible = 1;
                    cursor_moved = 1;
                } else if (code == ABS_Y) {
                    comp->cursor_y = (int32_t)(((int64_t)val * (int64_t)max_h) / 32768LL);
                    comp->cursor_visible = 1;
                    cursor_moved = 1;
                }
            } else if (type == EV_REL) {
                if (code == REL_X) {
                    comp->cursor_x += val;
                    comp->cursor_visible = 1;
                    cursor_moved = 1;
                } else if (code == REL_Y) {
                    comp->cursor_y += val;
                    comp->cursor_visible = 1;
                    cursor_moved = 1;
                }
            } else if (type == EV_KEY) {
                if (code == KEY_ESC && val != 0) {
                    uint64_t one = 1ULL;
                    comp->shutdown_requested = 1;
                    (void)write(comp->wake_efd, &one, sizeof(one));
                }
                int is_btn = (code >= BTN_MOUSE && code < BTN_JOYSTICK);
                int mods_changed = 0;
                if (!is_btn) {
                    uint32_t mod_bit = 0U;
                    if (code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT) {
                        mod_bit = 0x01U; /* Shift */
                    } else if (code == KEY_LEFTCTRL || code == KEY_RIGHTCTRL) {
                        mod_bit = 0x04U; /* Control */
                    } else if (code == KEY_LEFTALT || code == KEY_RIGHTALT) {
                        mod_bit = 0x08U; /* Mod1 */
                    } else if (code == KEY_LEFTMETA || code == KEY_RIGHTMETA) {
                        mod_bit = 0x40U; /* Mod4 */
                    }
                    if (mod_bit != 0U) {
                        uint32_t next_depressed = (val != 0) ? (comp->mods_depressed | mod_bit)
                                                             : (comp->mods_depressed & ~mod_bit);
                        if (next_depressed != comp->mods_depressed) {
                            comp->mods_depressed = next_depressed;
                            mods_changed = 1;
                        }
                    } else if (code == KEY_CAPSLOCK && val == 1) {
                        comp->mods_locked ^= 0x02U; /* Lock */
                        mods_changed = 1;
                    }
                }
                for (int ci = 0; ci < MAX_CLIENTS; ++ci) {
                    struct wl_client* c = &comp->clients[ci];
                    if (!c->active) {
                        continue;
                    }
                    if (is_btn && c->pointer_id != 0U) {
                        struct wl_writer w;
                        wl_w_begin(&w, c->pointer_id, WL_POINTER_EVENT_BUTTON);
                        wl_w_u32(&w, ++comp->serial);
                        wl_w_u32(&w, now_msec());
                        wl_w_u32(&w, (uint32_t)code);
                        wl_w_u32(&w, (val != 0) ? 1U : 0U);
                        (void)wl_send_msg(c->fd, &w, -1);

                        wl_w_begin(&w, c->pointer_id, WL_POINTER_EVENT_FRAME);
                        (void)wl_send_msg(c->fd, &w, -1);
                        comp->input_events_forwarded++;
                    } else if (!is_btn && c->keyboard_id != 0U) {
                        struct wl_writer w;
                        wl_w_begin(&w, c->keyboard_id, WL_KEYBOARD_EVENT_KEY);
                        wl_w_u32(&w, ++comp->serial);
                        wl_w_u32(&w, now_msec());
                        wl_w_u32(&w, (uint32_t)code);
                        wl_w_u32(&w, (val != 0) ? 1U : 0U);
                        (void)wl_send_msg(c->fd, &w, -1);
                        if (mods_changed) {
                            send_keyboard_modifiers(comp, c);
                        }
                        comp->input_events_forwarded++;
                    }
                }
            }
        }
    }

    if (cursor_moved) {
        if (comp->cursor_x < 0) {
            comp->cursor_x = 0;
        }
        if (comp->cursor_y < 0) {
            comp->cursor_y = 0;
        }
        if (comp->fb.active) {
            if (comp->cursor_x >= (int32_t)comp->fb.width) {
                comp->cursor_x = (int32_t)comp->fb.width - 1;
            }
            if (comp->cursor_y >= (int32_t)comp->fb.height) {
                comp->cursor_y = (int32_t)comp->fb.height - 1;
            }
        }
        for (int ci = 0; ci < MAX_CLIENTS; ++ci) {
            struct wl_client* c = &comp->clients[ci];
            if (!c->active || c->pointer_id == 0U) {
                continue;
            }
            struct wl_writer w;
            wl_w_begin(&w, c->pointer_id, WL_POINTER_EVENT_MOTION);
            wl_w_u32(&w, now_msec());
            wl_w_u32(&w, wl_fixed_from_int(comp->cursor_x));
            wl_w_u32(&w, wl_fixed_from_int(comp->cursor_y));
            (void)wl_send_msg(c->fd, &w, -1);

            wl_w_begin(&w, c->pointer_id, WL_POINTER_EVENT_FRAME);
            (void)wl_send_msg(c->fd, &w, -1);
            comp->input_events_forwarded++;
        }
        composite_all(comp);
    }
}

static int any_active_clients(const struct compositor* comp) {
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        if (comp->clients[i].active) {
            return 1;
        }
    }
    return 0;
}

static int init_fb(struct compositor* comp, int no_fb) {
    comp->fb.fd = -1;
    comp->fb.active = 0;
    if (no_fb) {
        return 0;
    }

    int fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "[wl_compositor] /dev/fb0 unavailable (%s); continuing headless\n",
                strerror(errno));
        return 0;
    }

    struct milo_fb_var_screeninfo vinfo;
    struct milo_fb_fix_screeninfo finfo;
    memset(&vinfo, 0, sizeof(vinfo));
    memset(&finfo, 0, sizeof(finfo));
    if (ioctl(fd, MILO_FBIOGET_VSCREENINFO, &vinfo) != 0 ||
        ioctl(fd, MILO_FBIOGET_FSCREENINFO, &finfo) != 0 || vinfo.xres == 0U || vinfo.yres == 0U ||
        finfo.smem_len == 0U) {
        close(fd);
        return -1;
    }

    void* map = mmap(NULL, finfo.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        return -1;
    }

    comp->fb.fd = fd;
    comp->fb.map = (uint8_t*)map;
    comp->fb.width = vinfo.xres;
    comp->fb.height = vinfo.yres;
    comp->fb.stride = finfo.line_length;
    comp->fb.smem_len = finfo.smem_len;
    comp->fb.active = 1;
    comp->cursor_x = (int32_t)(vinfo.xres / 2U);
    comp->cursor_y = (int32_t)(vinfo.yres / 2U);
    comp->cursor_visible = 1;

    fb_draw_backdrop(comp);
    fb_draw_cursor(comp);
    fb_flush(comp);
    printf("[wl_compositor] Initialized /dev/fb0 %ux%u (stride=%u)\n", vinfo.xres, vinfo.yres,
           finfo.line_length);
    fflush(stdout);
    return 0;
}

static void resolve_socket_path(char* dst, size_t cap, const char* cli_socket) {
    if (cli_socket != NULL && cli_socket[0] != '\0') {
        snprintf(dst, cap, "%s", cli_socket);
        return;
    }
    const char* xdg = getenv("XDG_RUNTIME_DIR");
    const char* disp = getenv("WAYLAND_DISPLAY");
    if (xdg == NULL || xdg[0] == '\0') {
        xdg = "/tmp";
    }
    if (disp == NULL || disp[0] == '\0') {
        disp = "wayland-0";
    }
    if (disp[0] == '/') {
        snprintf(dst, cap, "%s", disp);
    } else {
        snprintf(dst, cap, "%s/%s", xdg, disp);
    }
}

int main(int argc, char** argv) {
    const char* cli_socket = NULL;
    const char* ready_file = NULL;
    uint32_t max_frames = 0U;
    uint32_t timeout_ms = 0U;
    int no_fb = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            cli_socket = argv[++i];
        } else if (strcmp(argv[i], "--max-frames") == 0 && i + 1 < argc) {
            max_frames = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--timeout-ms") == 0 && i + 1 < argc) {
            timeout_ms = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--ready-file") == 0 && i + 1 < argc) {
            ready_file = argv[++i];
        } else if (strcmp(argv[i], "--no-fb") == 0) {
            no_fb = 1;
        }
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
    signal(SIGPIPE, SIG_IGN);

    static struct compositor comp;
    memset(&comp, 0, sizeof(comp));
    comp.epoll_fd = -1;
    comp.listen_fd = -1;
    comp.wake_efd = -1;
    comp.timer_fd = -1;
    comp.evdev_fds[0] = -1;
    comp.evdev_fds[1] = -1;
    comp.max_frames = max_frames;
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        comp.clients[i].fd = -1;
    }

    resolve_socket_path(comp.socket_path, sizeof(comp.socket_path), cli_socket);
    if (init_fb(&comp, no_fb) != 0) {
        fprintf(stderr, "[wl_compositor] Failed to initialize /dev/fb0\n");
        return 1;
    }

    comp.epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (comp.epoll_fd < 0) {
        perror("epoll_create1");
        return 1;
    }

    comp.wake_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (comp.wake_efd < 0) {
        perror("eventfd");
        return 1;
    }
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.u64 = EP_EVENTFD;
    if (epoll_ctl(comp.epoll_fd, EPOLL_CTL_ADD, comp.wake_efd, &ev) != 0) {
        perror("epoll_ctl eventfd");
        return 1;
    }

    comp.timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (comp.timer_fd < 0) {
        perror("timerfd_create");
        return 1;
    }
    struct itimerspec its;
    memset(&its, 0, sizeof(its));
    its.it_value.tv_nsec = 50000000L;    /* 50 ms */
    its.it_interval.tv_nsec = 50000000L; /* 50 ms periodic heartbeat */
    if (timerfd_settime(comp.timer_fd, 0, &its, NULL) != 0) {
        perror("timerfd_settime");
        return 1;
    }
    ev.events = EPOLLIN;
    ev.data.u64 = EP_TIMERFD;
    if (epoll_ctl(comp.epoll_fd, EPOLL_CTL_ADD, comp.timer_fd, &ev) != 0) {
        perror("epoll_ctl timerfd");
        return 1;
    }

    static const char* const evdev_paths[MAX_EVDEV] = {
        "/dev/input/event0",
        "/dev/input/event1",
    };
    for (int i = 0; i < MAX_EVDEV; ++i) {
        int efd = open(evdev_paths[i], O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (efd >= 0) {
            comp.evdev_fds[i] = efd;
            ev.events = EPOLLIN;
            ev.data.u64 = (uint64_t)(EP_EVDEV0 + i);
            (void)epoll_ctl(comp.epoll_fd, EPOLL_CTL_ADD, efd, &ev);
        }
    }

    (void)unlink(comp.socket_path);
    comp.listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (comp.listen_fd < 0) {
        perror("socket AF_UNIX");
        return 1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", comp.socket_path);
    if (bind(comp.listen_fd, (const struct sockaddr*)&addr, sizeof(addr)) != 0) {
        perror("bind");
        return 1;
    }
    if (listen(comp.listen_fd, 8) != 0) {
        perror("listen");
        return 1;
    }
    ev.events = EPOLLIN;
    ev.data.u64 = EP_LISTEN;
    if (epoll_ctl(comp.epoll_fd, EPOLL_CTL_ADD, comp.listen_fd, &ev) != 0) {
        perror("epoll_ctl listen");
        return 1;
    }

    if (ready_file != NULL && ready_file[0] != '\0') {
        int rfd = open(ready_file, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (rfd >= 0) {
            (void)write(rfd, "ready\n", 6);
            close(rfd);
        }
    }

    printf("[wl_compositor] Listening on %s (epoll + eventfd + timerfd + evdev)\n",
           comp.socket_path);
    fflush(stdout);

    uint32_t start_ms = now_msec();
    uint32_t done_ms = 0U;
    struct epoll_event events[16];

    while (!g_sig_stop && !comp.shutdown_requested) {
        int n = epoll_pwait(comp.epoll_fd, events, 16, 100, NULL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("epoll_pwait");
            break;
        }

        for (int i = 0; i < n; ++i) {
            uint64_t tag = events[i].data.u64;
            if (tag == EP_LISTEN) {
                for (;;) {
                    int cfd = accept4(comp.listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
                    if (cfd < 0) {
                        break;
                    }
                    int slot = -1;
                    for (int ci = 0; ci < MAX_CLIENTS; ++ci) {
                        if (!comp.clients[ci].active) {
                            slot = ci;
                            break;
                        }
                    }
                    if (slot < 0) {
                        close(cfd);
                        continue;
                    }
                    memset(&comp.clients[slot], 0, sizeof(comp.clients[slot]));
                    comp.clients[slot].active = 1;
                    comp.clients[slot].fd = cfd;
                    struct epoll_event cev;
                    memset(&cev, 0, sizeof(cev));
                    cev.events = EPOLLIN;
                    cev.data.u64 = (uint64_t)(EP_CLIENT_BASE + slot);
                    if (epoll_ctl(comp.epoll_fd, EPOLL_CTL_ADD, cfd, &cev) != 0) {
                        close(cfd);
                        comp.clients[slot].active = 0;
                        comp.clients[slot].fd = -1;
                    }
                }
            } else if (tag == EP_EVENTFD) {
                uint64_t val = 0ULL;
                (void)read(comp.wake_efd, &val, sizeof(val));
            } else if (tag == EP_TIMERFD) {
                uint64_t exp = 0ULL;
                if (read(comp.timer_fd, &exp, sizeof(exp)) == (ssize_t)sizeof(exp)) {
                    comp.timer_ticks += (uint32_t)exp;
                }
            } else if (tag == EP_EVDEV0) {
                handle_evdev_readable(&comp, 0);
            } else if (tag == EP_EVDEV1) {
                handle_evdev_readable(&comp, 1);
            } else if (tag >= EP_CLIENT_BASE && tag < EP_CLIENT_BASE + MAX_CLIENTS) {
                handle_client_readable(&comp, (int)(tag - EP_CLIENT_BASE));
            }
        }

        uint32_t cur_ms = now_msec();
        if (comp.max_frames > 0U && comp.frames_committed >= comp.max_frames) {
            if (done_ms == 0U) {
                done_ms = cur_ms;
            }
            if (!any_active_clients(&comp) || (cur_ms - done_ms) >= 500U) {
                break;
            }
        }
        if (timeout_ms > 0U && (cur_ms - start_ms) >= timeout_ms) {
            break;
        }
    }

    printf("[wl_compositor] Shutting down (frames=%u input_events=%u timer_ticks=%u)\n",
           comp.frames_committed, comp.input_events_forwarded, comp.timer_ticks);
    fflush(stdout);

    for (int i = 0; i < MAX_CLIENTS; ++i) {
        client_destroy(&comp, i);
    }
    for (int i = 0; i < MAX_EVDEV; ++i) {
        if (comp.evdev_fds[i] >= 0) {
            close(comp.evdev_fds[i]);
        }
    }
    if (comp.listen_fd >= 0) {
        close(comp.listen_fd);
    }
    if (comp.timer_fd >= 0) {
        close(comp.timer_fd);
    }
    if (comp.wake_efd >= 0) {
        close(comp.wake_efd);
    }
    if (comp.epoll_fd >= 0) {
        close(comp.epoll_fd);
    }
    if (comp.fb.active) {
        munmap(comp.fb.map, comp.fb.smem_len);
        close(comp.fb.fd);
    }
    (void)unlink(comp.socket_path);
    if (ready_file != NULL && ready_file[0] != '\0') {
        (void)unlink(ready_file);
    }
    return 0;
}
