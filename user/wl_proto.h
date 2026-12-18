// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#ifndef MILO_USER_WL_PROTO_H
#define MILO_USER_WL_PROTO_H

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

/* -------------------------------------------------------------------------
 * Minimal Wayland Wire Protocol Constants & Helpers (LP64 Little-Endian)
 * Wire header: [uint32_t object_id][uint32_t (size_bytes << 16) | opcode]
 * ------------------------------------------------------------------------- */

#define WL_DISPLAY_ID 1U

/* wl_display requests / events */
#define WL_DISPLAY_SYNC 0U
#define WL_DISPLAY_GET_REGISTRY 1U
#define WL_DISPLAY_EVENT_ERROR 0U
#define WL_DISPLAY_EVENT_DELETE_ID 1U

/* wl_registry requests / events */
#define WL_REGISTRY_BIND 0U
#define WL_REGISTRY_EVENT_GLOBAL 0U
#define WL_REGISTRY_EVENT_GLOBAL_REMOVE 1U

/* wl_callback events */
#define WL_CALLBACK_EVENT_DONE 0U

/* wl_compositor requests */
#define WL_COMPOSITOR_CREATE_SURFACE 0U
#define WL_COMPOSITOR_CREATE_REGION 1U

/* wl_region requests */
#define WL_REGION_DESTROY 0U
#define WL_REGION_ADD 1U
#define WL_REGION_SUBTRACT 2U

/* wl_shm requests / events & pixel formats */
#define WL_SHM_CREATE_POOL 0U
#define WL_SHM_EVENT_FORMAT 0U
#define WL_SHM_FORMAT_ARGB8888 0U
#define WL_SHM_FORMAT_XRGB8888 1U

/* wl_shm_pool requests */
#define WL_SHM_POOL_CREATE_BUFFER 0U
#define WL_SHM_POOL_DESTROY 1U
#define WL_SHM_POOL_RESIZE 2U

/* wl_buffer requests / events */
#define WL_BUFFER_DESTROY 0U
#define WL_BUFFER_EVENT_RELEASE 0U

/* wl_surface requests / events */
#define WL_SURFACE_DESTROY 0U
#define WL_SURFACE_ATTACH 1U
#define WL_SURFACE_DAMAGE 2U
#define WL_SURFACE_FRAME 3U
#define WL_SURFACE_COMMIT 6U
#define WL_SURFACE_DAMAGE_BUFFER 9U
#define WL_SURFACE_EVENT_ENTER 0U
#define WL_SURFACE_EVENT_LEAVE 1U

/* xdg_wm_base requests / events */
#define XDG_WM_BASE_DESTROY 0U
#define XDG_WM_BASE_CREATE_POSITIONER 1U
#define XDG_WM_BASE_GET_XDG_SURFACE 2U
#define XDG_WM_BASE_PONG 3U
#define XDG_WM_BASE_EVENT_PING 0U

/* xdg_surface requests / events */
#define XDG_SURFACE_DESTROY 0U
#define XDG_SURFACE_GET_TOPLEVEL 1U
#define XDG_SURFACE_SET_WINDOW_GEOMETRY 3U
#define XDG_SURFACE_ACK_CONFIGURE 4U
#define XDG_SURFACE_EVENT_CONFIGURE 0U

/* xdg_toplevel requests / events */
#define XDG_TOPLEVEL_DESTROY 0U
#define XDG_TOPLEVEL_SET_TITLE 2U
#define XDG_TOPLEVEL_SET_APP_ID 3U
#define XDG_TOPLEVEL_EVENT_CONFIGURE 0U
#define XDG_TOPLEVEL_EVENT_CLOSE 1U

/* wl_seat requests / events & capability flags */
#define WL_SEAT_GET_POINTER 0U
#define WL_SEAT_GET_KEYBOARD 1U
#define WL_SEAT_EVENT_CAPABILITIES 0U
#define WL_SEAT_EVENT_NAME 1U
#define WL_SEAT_CAP_POINTER 1U
#define WL_SEAT_CAP_KEYBOARD 2U

/* wl_pointer requests / events */
#define WL_POINTER_SET_CURSOR 0U
#define WL_POINTER_RELEASE 1U
#define WL_POINTER_EVENT_ENTER 0U
#define WL_POINTER_EVENT_LEAVE 1U
#define WL_POINTER_EVENT_MOTION 2U
#define WL_POINTER_EVENT_BUTTON 3U
#define WL_POINTER_EVENT_FRAME 5U

/* wl_keyboard requests / events */
#define WL_KEYBOARD_RELEASE 0U
#define WL_KEYBOARD_EVENT_KEYMAP 0U
#define WL_KEYBOARD_EVENT_ENTER 1U
#define WL_KEYBOARD_EVENT_LEAVE 2U
#define WL_KEYBOARD_EVENT_KEY 3U
#define WL_KEYBOARD_EVENT_MODIFIERS 4U
#define WL_KEYBOARD_EVENT_REPEAT_INFO 5U
#define WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP 0U
#define WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 1U

/* wl_output requests / events */
#define WL_OUTPUT_RELEASE 0U
#define WL_OUTPUT_EVENT_GEOMETRY 0U
#define WL_OUTPUT_EVENT_MODE 1U
#define WL_OUTPUT_EVENT_DONE 2U
#define WL_OUTPUT_EVENT_SCALE 3U
#define WL_OUTPUT_MODE_CURRENT 1U
#define WL_OUTPUT_MODE_PREFERRED 2U

/* wl_subcompositor / wl_subsurface requests */
#define WL_SUBCOMPOSITOR_DESTROY 0U
#define WL_SUBCOMPOSITOR_GET_SUBSURFACE 1U
#define WL_SUBSURFACE_DESTROY 0U
#define WL_SUBSURFACE_SET_POSITION 1U

/* Global advertisement names */
#define WL_GLOBAL_COMPOSITOR 1U
#define WL_GLOBAL_SHM 2U
#define WL_GLOBAL_SEAT 3U
#define WL_GLOBAL_XDG_WM_BASE 4U
#define WL_GLOBAL_OUTPUT 5U
#define WL_GLOBAL_SUBCOMPOSITOR 6U

#define WL_MSG_HEADER_BYTES 8U
#define WL_MAX_MSG_BYTES 512U

static inline uint32_t wl_align4(uint32_t n) {
    return (n + 3U) & ~3U;
}

static inline uint32_t wl_fixed_from_int(int32_t v) {
    return (uint32_t)(v * 256);
}

static inline int32_t wl_fixed_to_int(uint32_t f) {
    return ((int32_t)f) / 256;
}

struct wl_writer {
    uint8_t buf[WL_MAX_MSG_BYTES];
    uint32_t len;
};

static inline void wl_w_begin(struct wl_writer* w, uint32_t obj_id, uint16_t opcode) {
    memset(w->buf, 0, sizeof(w->buf));
    memcpy(w->buf + 0, &obj_id, 4);
    uint32_t word1 = (uint32_t)opcode;
    memcpy(w->buf + 4, &word1, 4);
    w->len = WL_MSG_HEADER_BYTES;
}

static inline int wl_w_u32(struct wl_writer* w, uint32_t v) {
    if (w->len + 4U > sizeof(w->buf)) {
        return -1;
    }
    memcpy(w->buf + w->len, &v, 4);
    w->len += 4U;
    return 0;
}

static inline int wl_w_i32(struct wl_writer* w, int32_t v) {
    return wl_w_u32(w, (uint32_t)v);
}

static inline int wl_w_str(struct wl_writer* w, const char* s) {
    uint32_t slen = (uint32_t)strlen(s) + 1U;
    uint32_t padded = wl_align4(slen);
    if (w->len + 4U + padded > sizeof(w->buf)) {
        return -1;
    }
    memcpy(w->buf + w->len, &slen, 4);
    w->len += 4U;
    memcpy(w->buf + w->len, s, slen);
    if (padded > slen) {
        memset(w->buf + w->len + slen, 0, padded - slen);
    }
    w->len += padded;
    return 0;
}

static inline uint32_t wl_w_finish(struct wl_writer* w) {
    uint32_t word1 = 0U;
    memcpy(&word1, w->buf + 4, 4);
    word1 = (word1 & 0xFFFFU) | (w->len << 16U);
    memcpy(w->buf + 4, &word1, 4);
    return w->len;
}

struct wl_reader {
    const uint8_t* data;
    uint32_t len;
    uint32_t pos;
};

static inline void wl_r_init(struct wl_reader* r, const uint8_t* payload, uint32_t payload_len) {
    r->data = payload;
    r->len = payload_len;
    r->pos = 0U;
}

static inline int wl_r_u32(struct wl_reader* r, uint32_t* out) {
    if (r->pos + 4U > r->len) {
        return -1;
    }
    memcpy(out, r->data + r->pos, 4);
    r->pos += 4U;
    return 0;
}

static inline int wl_r_i32(struct wl_reader* r, int32_t* out) {
    uint32_t tmp = 0U;
    if (wl_r_u32(r, &tmp) != 0) {
        return -1;
    }
    *out = (int32_t)tmp;
    return 0;
}

static inline int wl_r_str(struct wl_reader* r, char* out, size_t out_cap) {
    uint32_t slen = 0U;
    if (wl_r_u32(r, &slen) != 0) {
        return -1;
    }
    uint32_t padded = wl_align4(slen);
    if (r->pos + padded > r->len) {
        return -1;
    }
    if (out != NULL && out_cap > 0U) {
        size_t copy_len = (slen > 0U) ? (size_t)(slen - 1U) : 0U;
        if (copy_len >= out_cap) {
            copy_len = out_cap - 1U;
        }
        if (copy_len > 0U) {
            memcpy(out, r->data + r->pos, copy_len);
        }
        out[copy_len] = '\0';
    }
    r->pos += padded;
    return 0;
}

static inline int wl_send_msg(int sock_fd, struct wl_writer* w, int pass_fd) {
    uint32_t total = wl_w_finish(w);
    uint32_t sent = 0U;
    int fd_to_send = pass_fd;

    while (sent < total) {
        struct iovec iov;
        iov.iov_base = w->buf + sent;
        iov.iov_len = total - sent;

        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;

        union {
            char buf[CMSG_SPACE(sizeof(int))];
            struct cmsghdr align;
        } ctrl;

        if (fd_to_send >= 0) {
            memset(&ctrl, 0, sizeof(ctrl));
            msg.msg_control = ctrl.buf;
            msg.msg_controllen = sizeof(ctrl.buf);
            struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type = SCM_RIGHTS;
            cmsg->cmsg_len = CMSG_LEN(sizeof(int));
            memcpy(CMSG_DATA(cmsg), &fd_to_send, sizeof(int));
        }

        ssize_t n = sendmsg(sock_fd, &msg, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                usleep(1000);
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        sent += (uint32_t)n;
        fd_to_send = -1;
    }
    return 0;
}

static inline ssize_t wl_recv_chunk(int sock_fd, uint8_t* dst, size_t dst_cap, int* out_fds,
                                    size_t max_fds, size_t* out_nfd) {
    if (out_nfd != NULL) {
        *out_nfd = 0U;
    }
    struct iovec iov;
    iov.iov_base = dst;
    iov.iov_len = dst_cap;

    union {
        char buf[CMSG_SPACE(sizeof(int) * 8U)];
        struct cmsghdr align;
    } ctrl;
    memset(&ctrl, 0, sizeof(ctrl));

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctrl.buf;
    msg.msg_controllen = sizeof(ctrl.buf);

    ssize_t n = recvmsg(sock_fd, &msg, MSG_CMSG_CLOEXEC);
    if (n <= 0) {
        return n;
    }

    size_t nfd = 0U;
    for (struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != NULL; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
            size_t data_bytes = (size_t)cmsg->cmsg_len - CMSG_LEN(0);
            size_t count = data_bytes / sizeof(int);
            const unsigned char* raw = CMSG_DATA(cmsg);
            for (size_t i = 0U; i < count; ++i) {
                int rfd = -1;
                memcpy(&rfd, raw + (i * sizeof(int)), sizeof(int));
                if (out_fds != NULL && nfd < max_fds) {
                    out_fds[nfd++] = rfd;
                } else if (rfd >= 0) {
                    close(rfd);
                }
            }
        }
    }
    if (out_nfd != NULL) {
        *out_nfd = nfd;
    }
    return n;
}

/* -------------------------------------------------------------------------
 * Milo /dev/fb0 UAPI (Linux fbdev compatible)
 * ------------------------------------------------------------------------- */

#define MILO_FBIOGET_VSCREENINFO 0x4600UL
#define MILO_FBIOGET_FSCREENINFO 0x4602UL
#define MILO_FBIO_FLUSH 0x4620UL

struct milo_fb_bitfield {
    uint32_t offset;
    uint32_t length;
    uint32_t msb_right;
};

struct milo_fb_var_screeninfo {
    uint32_t xres;
    uint32_t yres;
    uint32_t xres_virtual;
    uint32_t yres_virtual;
    uint32_t xoffset;
    uint32_t yoffset;
    uint32_t bits_per_pixel;
    uint32_t grayscale;
    struct milo_fb_bitfield red;
    struct milo_fb_bitfield green;
    struct milo_fb_bitfield blue;
    struct milo_fb_bitfield transp;
    uint32_t nonstd;
    uint32_t activate;
    uint32_t height;
    uint32_t width;
    uint32_t accel_flags;
    uint32_t pixclock;
    uint32_t left_margin;
    uint32_t right_margin;
    uint32_t upper_margin;
    uint32_t lower_margin;
    uint32_t hsync_len;
    uint32_t vsync_len;
    uint32_t sync;
    uint32_t vmode;
    uint32_t rotate;
    uint32_t colorspace;
    uint32_t reserved[4];
};

struct milo_fb_fix_screeninfo {
    char id[16];
    uint64_t smem_start;
    uint32_t smem_len;
    uint32_t type;
    uint32_t type_aux;
    uint32_t visual;
    uint16_t xpanstep;
    uint16_t ypanstep;
    uint16_t ywrapstep;
    uint16_t pad0;
    uint32_t line_length;
    uint32_t pad1;
    uint64_t mmio_start;
    uint32_t mmio_len;
    uint32_t accel;
    uint16_t capabilities;
    uint16_t reserved[2];
    uint16_t pad2;
};

#endif /* MILO_USER_WL_PROTO_H */
