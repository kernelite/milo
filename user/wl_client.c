// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#define _GNU_SOURCE
#include "wl_proto.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef SYS_memfd_create
#define SYS_memfd_create 279
#endif
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

#define BUF_WIDTH 320
#define BUF_HEIGHT 240
#define BUF_STRIDE (BUF_WIDTH * 4)
#define BUF_SIZE (BUF_STRIDE * BUF_HEIGHT)

/* Client-allocated Wayland object IDs (ID 1 is wl_display) */
#define ID_REGISTRY 2U
#define ID_SYNC_INIT 3U
#define ID_COMPOSITOR 4U
#define ID_SHM 5U
#define ID_SEAT 6U
#define ID_SYNC_BIND 7U
#define ID_SURFACE 8U
#define ID_SHM_POOL 9U
#define ID_BUFFER 10U
#define ID_POINTER 11U
#define ID_KEYBOARD 12U
#define ID_FRAME_CB_BASE 100U

struct render_worker_state {
    uint32_t* pixels;
    uint32_t width;
    uint32_t height;
    volatile uint32_t req_seq;
    volatile uint32_t done_seq;
    volatile uint32_t frame_index;
    volatile uint32_t stop;
    long worker_tid;
};

static long futex_wait_u32(volatile uint32_t* addr, uint32_t expected) {
    return syscall(SYS_futex, (void*)addr, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, expected, NULL, NULL,
                   0);
}

static long futex_wake_u32(volatile uint32_t* addr, uint32_t count) {
    return syscall(SYS_futex, (void*)addr, FUTEX_WAKE | FUTEX_PRIVATE_FLAG, count, NULL, NULL, 0);
}

static void render_frame_pixels(uint32_t* pixels, uint32_t w, uint32_t h, uint32_t frame) {
    uint32_t box_x = 24U + ((frame * 48U) % (w - 88U));
    uint32_t box_y = 24U + ((frame * 32U) % (h - 88U));

    for (uint32_t y = 0U; y < h; ++y) {
        uint32_t* row = pixels + ((size_t)y * (size_t)w);
        for (uint32_t x = 0U; x < w; ++x) {
            /* Crisp border */
            if (x < 3U || x >= w - 3U || y < 3U || y >= h - 3U) {
                row[x] = 0xFFFACC15U; /* Warm gold border */
                continue;
            }
            /* Animated bright accent square */
            if (x >= box_x && x < box_x + 56U && y >= box_y && y < box_y + 56U) {
                row[x] = 0xFF38BDF8U; /* Sky blue accent */
                continue;
            }
            /* Smooth multi-channel gradient shifted per frame */
            uint32_t r = ((x * 255U) / w + (frame * 37U)) & 0xFFU;
            uint32_t g = ((y * 255U) / h + (frame * 23U)) & 0xFFU;
            uint32_t b = (180U + ((x + y) / 4U)) & 0xFFU;
            row[x] = 0xFF000000U | (r << 16U) | (g << 8U) | b;
        }
    }
}

static void* render_worker_main(void* arg) {
    struct render_worker_state* st = (struct render_worker_state*)arg;
    st->worker_tid = syscall(SYS_gettid);

    uint32_t last_seen = 0U;
    for (;;) {
        while (__atomic_load_n(&st->req_seq, __ATOMIC_ACQUIRE) == last_seen &&
               __atomic_load_n(&st->stop, __ATOMIC_ACQUIRE) == 0U) {
            (void)futex_wait_u32(&st->req_seq, last_seen);
        }
        if (__atomic_load_n(&st->stop, __ATOMIC_ACQUIRE) != 0U) {
            break;
        }
        uint32_t cur = __atomic_load_n(&st->req_seq, __ATOMIC_ACQUIRE);
        uint32_t frame = __atomic_load_n(&st->frame_index, __ATOMIC_ACQUIRE);
        render_frame_pixels(st->pixels, st->width, st->height, frame);
        last_seen = cur;
        __atomic_store_n(&st->done_seq, cur, __ATOMIC_RELEASE);
        (void)futex_wake_u32(&st->done_seq, 1U);
    }
    return NULL;
}

struct client_ctx {
    int sock_fd;
    int epoll_fd;
    uint8_t rx_buf[4096];
    size_t rx_len;

    uint32_t global_compositor;
    uint32_t global_shm;
    uint32_t global_seat;
    uint32_t seat_caps;
    int has_argb8888;
    int sync_init_done;
    int sync_bind_done;
    uint32_t last_frame_cb_done;
    uint32_t buffer_releases;
    uint32_t pointer_events;
    uint32_t keyboard_events;
    int protocol_error;
};

static void dispatch_event(struct client_ctx* c, uint32_t obj_id, uint16_t opcode,
                           const uint8_t* payload, uint32_t payload_len) {
    struct wl_reader r;
    wl_r_init(&r, payload, payload_len);

    if (obj_id == WL_DISPLAY_ID) {
        if (opcode == WL_DISPLAY_EVENT_ERROR) {
            uint32_t err_obj = 0U, code = 0U;
            char msg[128];
            if (wl_r_u32(&r, &err_obj) == 0 && wl_r_u32(&r, &code) == 0 &&
                wl_r_str(&r, msg, sizeof(msg)) == 0) {
                fprintf(stderr, "[wl_client] wl_display.error obj=%u code=%u: %s\n", err_obj, code,
                        msg);
            }
            c->protocol_error = 1;
        }
        return;
    }

    if (obj_id == ID_REGISTRY && opcode == WL_REGISTRY_EVENT_GLOBAL) {
        uint32_t name = 0U, ver = 0U;
        char iface[64];
        if (wl_r_u32(&r, &name) == 0 && wl_r_str(&r, iface, sizeof(iface)) == 0 &&
            wl_r_u32(&r, &ver) == 0) {
            (void)ver;
            if (strcmp(iface, "wl_compositor") == 0) {
                c->global_compositor = name;
            } else if (strcmp(iface, "wl_shm") == 0) {
                c->global_shm = name;
            } else if (strcmp(iface, "wl_seat") == 0) {
                c->global_seat = name;
            }
        }
        return;
    }

    if (obj_id == ID_SHM && opcode == WL_SHM_EVENT_FORMAT) {
        uint32_t fmt = 0U;
        if (wl_r_u32(&r, &fmt) == 0 && fmt == WL_SHM_FORMAT_ARGB8888) {
            c->has_argb8888 = 1;
        }
        return;
    }

    if (obj_id == ID_SEAT && opcode == WL_SEAT_EVENT_CAPABILITIES) {
        uint32_t caps = 0U;
        if (wl_r_u32(&r, &caps) == 0) {
            c->seat_caps = caps;
        }
        return;
    }

    if (obj_id == ID_BUFFER && opcode == WL_BUFFER_EVENT_RELEASE) {
        c->buffer_releases++;
        return;
    }

    if (obj_id == ID_POINTER) {
        if (opcode == WL_POINTER_EVENT_MOTION) {
            uint32_t t = 0U, sx = 0U, sy = 0U;
            if (wl_r_u32(&r, &t) == 0 && wl_r_u32(&r, &sx) == 0 && wl_r_u32(&r, &sy) == 0) {
                c->pointer_events++;
                printf("[wl_client] wl_pointer.motion (%d, %d)\n", wl_fixed_to_int(sx),
                       wl_fixed_to_int(sy));
                fflush(stdout);
            }
        } else if (opcode == WL_POINTER_EVENT_BUTTON) {
            uint32_t ser = 0U, t = 0U, btn = 0U, state = 0U;
            if (wl_r_u32(&r, &ser) == 0 && wl_r_u32(&r, &t) == 0 && wl_r_u32(&r, &btn) == 0 &&
                wl_r_u32(&r, &state) == 0) {
                c->pointer_events++;
                printf("[wl_client] wl_pointer.button btn=%u state=%u\n", btn, state);
                fflush(stdout);
            }
        }
        return;
    }

    if (obj_id == ID_KEYBOARD) {
        if (opcode == WL_KEYBOARD_EVENT_KEY) {
            uint32_t ser = 0U, t = 0U, key = 0U, state = 0U;
            if (wl_r_u32(&r, &ser) == 0 && wl_r_u32(&r, &t) == 0 && wl_r_u32(&r, &key) == 0 &&
                wl_r_u32(&r, &state) == 0) {
                c->keyboard_events++;
                printf("[wl_client] wl_keyboard.key code=%u state=%u\n", key, state);
                fflush(stdout);
            }
        }
        return;
    }

    if (opcode == WL_CALLBACK_EVENT_DONE) {
        if (obj_id == ID_SYNC_INIT) {
            c->sync_init_done = 1;
        } else if (obj_id == ID_SYNC_BIND) {
            c->sync_bind_done = 1;
        } else if (obj_id >= ID_FRAME_CB_BASE) {
            c->last_frame_cb_done = obj_id;
        }
    }
}

static int pump_events(struct client_ctx* c, int timeout_ms) {
    struct epoll_event evs[4];
    int n = epoll_pwait(c->epoll_fd, evs, 4, timeout_ms, NULL);
    if (n < 0) {
        return (errno == EINTR) ? 0 : -1;
    }
    if (n == 0) {
        return 0;
    }

    for (;;) {
        if (c->rx_len >= sizeof(c->rx_buf)) {
            return -1;
        }
        size_t nfd = 0U;
        ssize_t r = wl_recv_chunk(c->sock_fd, c->rx_buf + c->rx_len, sizeof(c->rx_buf) - c->rx_len,
                                  NULL, 0U, &nfd);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            return -1;
        }
        if (r == 0) {
            return -1;
        }
        c->rx_len += (size_t)r;

        size_t consumed = 0U;
        while (c->rx_len - consumed >= WL_MSG_HEADER_BYTES) {
            uint32_t obj_id = 0U, word1 = 0U;
            memcpy(&obj_id, c->rx_buf + consumed, 4);
            memcpy(&word1, c->rx_buf + consumed + 4, 4);
            uint16_t opcode = (uint16_t)(word1 & 0xFFFFU);
            uint32_t msg_size = (word1 >> 16U) & 0xFFFFU;
            if (msg_size < WL_MSG_HEADER_BYTES || msg_size > WL_MAX_MSG_BYTES) {
                return -1;
            }
            if (c->rx_len - consumed < msg_size) {
                break;
            }
            dispatch_event(c, obj_id, opcode, c->rx_buf + consumed + WL_MSG_HEADER_BYTES,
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
    uint32_t num_frames = 3U;
    uint32_t wait_input_ms = 0U;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            cli_socket = argv[++i];
        } else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            num_frames = (uint32_t)strtoul(argv[++i], NULL, 10);
            if (num_frames == 0U) {
                num_frames = 1U;
            }
        } else if (strcmp(argv[i], "--wait-input-ms") == 0 && i + 1 < argc) {
            wait_input_ms = (uint32_t)strtoul(argv[++i], NULL, 10);
        }
    }

    char socket_path[108];
    resolve_socket_path(socket_path, sizeof(socket_path), cli_socket);

    int sock_fd = -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket_path);

    for (int attempt = 0; attempt < 50; ++attempt) {
        sock_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (sock_fd < 0) {
            perror("socket");
            return 1;
        }
        if (connect(sock_fd, (const struct sockaddr*)&addr, sizeof(addr)) == 0) {
            break;
        }
        close(sock_fd);
        sock_fd = -1;
        usleep(40000);
    }
    if (sock_fd < 0) {
        fprintf(stderr, "[wl_client] Failed to connect to %s\n", socket_path);
        return 1;
    }

    int fl = fcntl(sock_fd, F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(sock_fd, F_SETFL, fl | O_NONBLOCK);
    }

    struct client_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.sock_fd = sock_fd;
    ctx.epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (ctx.epoll_fd < 0) {
        perror("epoll_create1");
        close(sock_fd);
        return 1;
    }
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = sock_fd;
    if (epoll_ctl(ctx.epoll_fd, EPOLL_CTL_ADD, sock_fd, &ev) != 0) {
        perror("epoll_ctl");
        close(ctx.epoll_fd);
        close(sock_fd);
        return 1;
    }

    /* 1. Request global registry + initial sync */
    struct wl_writer w;
    wl_w_begin(&w, WL_DISPLAY_ID, WL_DISPLAY_GET_REGISTRY);
    wl_w_u32(&w, ID_REGISTRY);
    if (wl_send_msg(sock_fd, &w, -1) != 0) {
        fprintf(stderr, "[wl_client] Failed to send get_registry\n");
        return 1;
    }
    wl_w_begin(&w, WL_DISPLAY_ID, WL_DISPLAY_SYNC);
    wl_w_u32(&w, ID_SYNC_INIT);
    if (wl_send_msg(sock_fd, &w, -1) != 0) {
        fprintf(stderr, "[wl_client] Failed to send sync\n");
        return 1;
    }

    for (int i = 0; i < 40 && !ctx.sync_init_done && !ctx.protocol_error; ++i) {
        if (pump_events(&ctx, 50) != 0) {
            fprintf(stderr, "[wl_client] Disconnected during registry sync\n");
            return 1;
        }
    }
    if (!ctx.sync_init_done || ctx.global_compositor == 0U || ctx.global_shm == 0U) {
        fprintf(stderr, "[wl_client] Missing required globals (comp=%u shm=%u)\n",
                ctx.global_compositor, ctx.global_shm);
        return 1;
    }

    /* 2. Bind wl_compositor, wl_shm, wl_seat */
    wl_w_begin(&w, ID_REGISTRY, WL_REGISTRY_BIND);
    wl_w_u32(&w, ctx.global_compositor);
    wl_w_str(&w, "wl_compositor");
    wl_w_u32(&w, 4U);
    wl_w_u32(&w, ID_COMPOSITOR);
    (void)wl_send_msg(sock_fd, &w, -1);

    wl_w_begin(&w, ID_REGISTRY, WL_REGISTRY_BIND);
    wl_w_u32(&w, ctx.global_shm);
    wl_w_str(&w, "wl_shm");
    wl_w_u32(&w, 1U);
    wl_w_u32(&w, ID_SHM);
    (void)wl_send_msg(sock_fd, &w, -1);

    if (ctx.global_seat != 0U) {
        wl_w_begin(&w, ID_REGISTRY, WL_REGISTRY_BIND);
        wl_w_u32(&w, ctx.global_seat);
        wl_w_str(&w, "wl_seat");
        wl_w_u32(&w, 5U);
        wl_w_u32(&w, ID_SEAT);
        (void)wl_send_msg(sock_fd, &w, -1);

        wl_w_begin(&w, ID_SEAT, WL_SEAT_GET_POINTER);
        wl_w_u32(&w, ID_POINTER);
        (void)wl_send_msg(sock_fd, &w, -1);

        wl_w_begin(&w, ID_SEAT, WL_SEAT_GET_KEYBOARD);
        wl_w_u32(&w, ID_KEYBOARD);
        (void)wl_send_msg(sock_fd, &w, -1);
    }

    wl_w_begin(&w, WL_DISPLAY_ID, WL_DISPLAY_SYNC);
    wl_w_u32(&w, ID_SYNC_BIND);
    (void)wl_send_msg(sock_fd, &w, -1);

    for (int i = 0; i < 40 && !ctx.sync_bind_done && !ctx.protocol_error; ++i) {
        if (pump_events(&ctx, 50) != 0) {
            fprintf(stderr, "[wl_client] Disconnected during bind sync\n");
            return 1;
        }
    }
    if (!ctx.sync_bind_done || !ctx.has_argb8888) {
        fprintf(stderr, "[wl_client] Compositor did not advertise ARGB8888 format\n");
        return 1;
    }

    /* 3. Create wl_shm backing memfd + MAP_SHARED + transfer FD via SCM_RIGHTS */
    int shm_fd = (int)syscall(SYS_memfd_create, "milo_wl_shm", MFD_CLOEXEC);
    if (shm_fd < 0) {
        perror("memfd_create");
        return 1;
    }
    if (ftruncate(shm_fd, BUF_SIZE) != 0) {
        perror("ftruncate");
        close(shm_fd);
        return 1;
    }
    void* shm_map = mmap(NULL, BUF_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
    if (shm_map == MAP_FAILED) {
        perror("mmap memfd");
        close(shm_fd);
        return 1;
    }

    wl_w_begin(&w, ID_COMPOSITOR, WL_COMPOSITOR_CREATE_SURFACE);
    wl_w_u32(&w, ID_SURFACE);
    (void)wl_send_msg(sock_fd, &w, -1);

    wl_w_begin(&w, ID_SHM, WL_SHM_CREATE_POOL);
    wl_w_u32(&w, ID_SHM_POOL);
    wl_w_i32(&w, BUF_SIZE);
    if (wl_send_msg(sock_fd, &w, shm_fd) != 0) {
        fprintf(stderr, "[wl_client] Failed to pass memfd via SCM_RIGHTS\n");
        munmap(shm_map, BUF_SIZE);
        close(shm_fd);
        return 1;
    }
    /* Close local FD immediately after SCM_RIGHTS transfer; MAP_SHARED remains valid */
    close(shm_fd);

    wl_w_begin(&w, ID_SHM_POOL, WL_SHM_POOL_CREATE_BUFFER);
    wl_w_u32(&w, ID_BUFFER);
    wl_w_i32(&w, 0);
    wl_w_i32(&w, BUF_WIDTH);
    wl_w_i32(&w, BUF_HEIGHT);
    wl_w_i32(&w, BUF_STRIDE);
    wl_w_u32(&w, WL_SHM_FORMAT_ARGB8888);
    (void)wl_send_msg(sock_fd, &w, -1);

    /* 4. Start threaded renderer using pthread (CLONE_THREAD) + futex */
    struct render_worker_state worker;
    memset(&worker, 0, sizeof(worker));
    worker.pixels = (uint32_t*)shm_map;
    worker.width = BUF_WIDTH;
    worker.height = BUF_HEIGHT;

    pthread_t render_tid;
    if (pthread_create(&render_tid, NULL, render_worker_main, &worker) != 0) {
        fprintf(stderr, "[wl_client] pthread_create failed\n");
        munmap(shm_map, BUF_SIZE);
        return 1;
    }

    /* 5. Render & commit frames synchronized with wl_surface.frame callbacks */
    for (uint32_t f = 0U; f < num_frames; ++f) {
        uint32_t seq = f + 1U;
        __atomic_store_n(&worker.frame_index, f, __ATOMIC_RELEASE);
        __atomic_store_n(&worker.req_seq, seq, __ATOMIC_RELEASE);
        (void)futex_wake_u32(&worker.req_seq, 1U);

        while (__atomic_load_n(&worker.done_seq, __ATOMIC_ACQUIRE) < seq) {
            (void)futex_wait_u32(&worker.done_seq, seq - 1U);
        }

        uint32_t cb_id = ID_FRAME_CB_BASE + f;
        wl_w_begin(&w, ID_SURFACE, WL_SURFACE_ATTACH);
        wl_w_u32(&w, ID_BUFFER);
        wl_w_i32(&w, 0);
        wl_w_i32(&w, 0);
        (void)wl_send_msg(sock_fd, &w, -1);

        wl_w_begin(&w, ID_SURFACE, WL_SURFACE_DAMAGE);
        wl_w_i32(&w, 0);
        wl_w_i32(&w, 0);
        wl_w_i32(&w, BUF_WIDTH);
        wl_w_i32(&w, BUF_HEIGHT);
        (void)wl_send_msg(sock_fd, &w, -1);

        wl_w_begin(&w, ID_SURFACE, WL_SURFACE_FRAME);
        wl_w_u32(&w, cb_id);
        (void)wl_send_msg(sock_fd, &w, -1);

        wl_w_begin(&w, ID_SURFACE, WL_SURFACE_COMMIT);
        (void)wl_send_msg(sock_fd, &w, -1);

        for (int tries = 0; tries < 60 && ctx.last_frame_cb_done != cb_id && !ctx.protocol_error;
             ++tries) {
            if (pump_events(&ctx, 50) != 0) {
                fprintf(stderr, "[wl_client] Disconnected awaiting frame %u callback\n", f);
                break;
            }
        }
        if (ctx.last_frame_cb_done != cb_id) {
            fprintf(stderr, "[wl_client] Timed out waiting for frame %u callback\n", f);
            __atomic_store_n(&worker.stop, 1U, __ATOMIC_RELEASE);
            (void)futex_wake_u32(&worker.req_seq, 1U);
            pthread_join(render_tid, NULL);
            munmap(shm_map, BUF_SIZE);
            return 1;
        }
    }

    /* Optional wait window for evdev pointer/keyboard events */
    if (wait_input_ms > 0U) {
        uint32_t steps = (wait_input_ms + 49U) / 50U;
        for (uint32_t s = 0U; s < steps; ++s) {
            if (pump_events(&ctx, 50) != 0) {
                break;
            }
        }
    }

    __atomic_store_n(&worker.stop, 1U, __ATOMIC_RELEASE);
    (void)futex_wake_u32(&worker.req_seq, 1U);
    pthread_join(render_tid, NULL);

    /* Cleanly destroy Wayland resources */
    wl_w_begin(&w, ID_BUFFER, WL_BUFFER_DESTROY);
    (void)wl_send_msg(sock_fd, &w, -1);
    wl_w_begin(&w, ID_SHM_POOL, WL_SHM_POOL_DESTROY);
    (void)wl_send_msg(sock_fd, &w, -1);
    wl_w_begin(&w, ID_SURFACE, WL_SURFACE_DESTROY);
    (void)wl_send_msg(sock_fd, &w, -1);

    munmap(shm_map, BUF_SIZE);
    close(ctx.epoll_fd);
    close(sock_fd);

    printf("[wl_client] Completed %u frame(s) (releases=%u worker_tid=%ld ptr_ev=%u key_ev=%u)\n",
           num_frames, ctx.buffer_releases, worker.worker_tid, ctx.pointer_events,
           ctx.keyboard_events);
    fflush(stdout);
    return (ctx.buffer_releases >= num_frames && worker.worker_tid > 0 && !ctx.protocol_error) ? 0
                                                                                               : 1;
}
