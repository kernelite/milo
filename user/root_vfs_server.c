// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#define SYS_MILO_IPC_CREATE 512L
#define SYS_MILO_IPC_RECV 514L
#define SYS_MILO_IPC_REPLY 516L
#define SYS_MILO_SVC_REGISTER 531L
#define SYS_MILO_SVC_ROUTE 536L

#define IPC_MAX_MSG_BYTES 512U
#define IPC_NO_TIMEOUT UINT64_MAX
#define IPC_FLAG_EXPECT_REPLY (1U << 2U)

#define SERVICE_NAME_MAX 32U
#define SERVICE_ROUTE_PREFIX_MAX 64U
#define SERVICE_FLAG_OPTIONAL (1U << 0U)
#define SERVICE_KIND_FILESYSTEM 3U
#define SERVICE_ROUTE_PATH_PREFIX 1U

#define SYSCALL_PROXY_OP_FD_READ 0x53590002U
#define SYSCALL_PROXY_OP_FD_WRITE 0x53590003U
#define SYSCALL_PROXY_OP_FD_IOCTL 0x53590004U
#define SYSCALL_PROXY_OP_FD_CLOSE 0x53590005U
#define SYSCALL_PROXY_OP_OPEN 0x53590007U

#define SYSCALL_PROXY_REPLY_CREATE_FD (1U << 0U)
#define SYSCALL_PROXY_MAX_REQ_DATA (IPC_MAX_MSG_BYTES - 80U)
#define SYSCALL_PROXY_MAX_REPLY_DATA (IPC_MAX_MSG_BYTES - 32U)

#define MAX_VFS_HANDLES 16U
#define VFS_BUF_CAP 256U

struct milo_ipc_header {
    uint32_t opcode;
    uint32_t flags;
    uint64_t reply_token;
    uint32_t sender_pid;
    uint32_t payload_len;
    int64_t status;
};

struct milo_ipc_message {
    struct milo_ipc_header header;
    uint8_t payload[IPC_MAX_MSG_BYTES];
};

struct milo_service_desc {
    char name[SERVICE_NAME_MAX];
    uint32_t kind;
    uint32_t flags;
    int32_t endpoint_fd;
    int32_t fallback_errno;
};

struct milo_service_route_desc {
    uint64_t syscall_num;
    uint32_t route_type;
    uint32_t flags;
    char service_name[SERVICE_NAME_MAX];
    char path_prefix[SERVICE_ROUTE_PREFIX_MAX];
};

struct milo_proxy_request {
    uint64_t syscall_num;
    uint64_t remote_handle;
    uint64_t args[6];
    uint32_t data_len;
    uint32_t flags;
    uint32_t caller_pid;
    uint32_t aux;
    uint8_t data[SYSCALL_PROXY_MAX_REQ_DATA];
};

struct milo_proxy_reply {
    int64_t result;
    uint64_t remote_handle;
    uint32_t data_len;
    uint32_t flags;
    uint32_t aux;
    uint32_t reserved;
    uint8_t data[SYSCALL_PROXY_MAX_REPLY_DATA];
};

_Static_assert(sizeof(struct milo_ipc_header) == 32U, "ipc_header ABI mismatch");
_Static_assert(sizeof(struct milo_ipc_message) == 32U + IPC_MAX_MSG_BYTES, "ipc_msg ABI mismatch");
_Static_assert(sizeof(struct milo_service_desc) == 48U, "service_desc ABI mismatch");
_Static_assert(sizeof(struct milo_service_route_desc) == 112U, "route_desc ABI mismatch");
_Static_assert(sizeof(struct milo_proxy_request) == IPC_MAX_MSG_BYTES, "proxy_req ABI mismatch");
_Static_assert(sizeof(struct milo_proxy_reply) == IPC_MAX_MSG_BYTES, "proxy_reply ABI mismatch");

struct vfs_handle_slot {
    int active;
    uint8_t data[VFS_BUF_CAP];
    size_t len;
    size_t offset;
};

static struct vfs_handle_slot g_handles[MAX_VFS_HANDLES];

static void handle_proxy_request(const struct milo_ipc_message* req_msg,
                                 struct milo_ipc_message* reply_msg) {
    struct milo_proxy_request req;
    struct milo_proxy_reply rep;
    memset(&req, 0, sizeof(req));
    memset(&rep, 0, sizeof(rep));
    memcpy(&req, req_msg->payload, sizeof(req));

    switch (req_msg->header.opcode) {
    case SYSCALL_PROXY_OP_OPEN: {
        int found = -1;
        for (size_t i = 0U; i < MAX_VFS_HANDLES; ++i) {
            if (!g_handles[i].active) {
                found = (int)i;
                break;
            }
        }
        if (found < 0) {
            rep.result = -EMFILE;
        } else {
            g_handles[found].active = 1;
            g_handles[found].len = 0U;
            g_handles[found].offset = 0U;
            rep.result = 0;
            rep.remote_handle = (uint64_t)(found + 1);
            rep.flags = SYSCALL_PROXY_REPLY_CREATE_FD;
        }
        break;
    }
    case SYSCALL_PROXY_OP_FD_WRITE: {
        if (req.remote_handle == 0ULL || req.remote_handle > MAX_VFS_HANDLES) {
            rep.result = -EBADF;
            break;
        }
        struct vfs_handle_slot* slot = &g_handles[req.remote_handle - 1ULL];
        if (!slot->active) {
            rep.result = -EBADF;
            break;
        }
        size_t copy_len = req.data_len;
        if (copy_len > SYSCALL_PROXY_MAX_REQ_DATA) {
            copy_len = SYSCALL_PROXY_MAX_REQ_DATA;
        }
        if (copy_len > VFS_BUF_CAP) {
            copy_len = VFS_BUF_CAP;
        }
        memcpy(slot->data, req.data, copy_len);
        slot->len = copy_len;
        slot->offset = 0U;
        rep.result = (int64_t)copy_len;
        break;
    }
    case SYSCALL_PROXY_OP_FD_READ: {
        if (req.remote_handle == 0ULL || req.remote_handle > MAX_VFS_HANDLES) {
            rep.result = -EBADF;
            break;
        }
        struct vfs_handle_slot* slot = &g_handles[req.remote_handle - 1ULL];
        if (!slot->active) {
            rep.result = -EBADF;
            break;
        }
        size_t max_req = (size_t)req.args[0];
        if (max_req > SYSCALL_PROXY_MAX_REPLY_DATA) {
            max_req = SYSCALL_PROXY_MAX_REPLY_DATA;
        }
        size_t avail = (slot->offset < slot->len) ? (slot->len - slot->offset) : 0U;
        size_t to_copy = (avail < max_req) ? avail : max_req;
        if (to_copy > 0U) {
            memcpy(rep.data, slot->data + slot->offset, to_copy);
            slot->offset += to_copy;
        }
        rep.data_len = (uint32_t)to_copy;
        rep.result = (int64_t)to_copy;
        break;
    }
    case SYSCALL_PROXY_OP_FD_IOCTL:
        rep.result = 0;
        break;
    case SYSCALL_PROXY_OP_FD_CLOSE:
        if (req.remote_handle >= 1ULL && req.remote_handle <= MAX_VFS_HANDLES) {
            g_handles[req.remote_handle - 1ULL].active = 0;
        }
        rep.result = 0;
        break;
    default:
        rep.result = -ENOSYS;
        break;
    }

    memset(reply_msg, 0, sizeof(*reply_msg));
    reply_msg->header.opcode = req_msg->header.opcode;
    reply_msg->header.reply_token = req_msg->header.reply_token;
    reply_msg->header.payload_len = sizeof(rep);
    reply_msg->header.status = rep.result;
    memcpy(reply_msg->payload, &rep, sizeof(rep));
}

int main(void) {
    long ep_fd = syscall(SYS_MILO_IPC_CREATE, 0L);
    if (ep_fd < 0) {
        return 1;
    }

    struct milo_service_desc desc;
    memset(&desc, 0, sizeof(desc));
    snprintf(desc.name, sizeof(desc.name), "%s", "fs.vfs");
    desc.kind = SERVICE_KIND_FILESYSTEM;
    desc.flags = SERVICE_FLAG_OPTIONAL;
    desc.endpoint_fd = (int32_t)ep_fd;
    desc.fallback_errno = -ENOSYS;
    if (syscall(SYS_MILO_SVC_REGISTER, (long)&desc) < 0) {
        return 2;
    }

    struct milo_service_route_desc route;
    memset(&route, 0, sizeof(route));
    route.route_type = SERVICE_ROUTE_PATH_PREFIX;
    snprintf(route.service_name, sizeof(route.service_name), "%s", "fs.vfs");
    snprintf(route.path_prefix, sizeof(route.path_prefix), "%s", "/srv/vfs");
    if (syscall(SYS_MILO_SVC_ROUTE, (long)&route) < 0) {
        return 3;
    }

    printf("[root_vfs_server] Ready in EL0 (pid=%d, route=/srv/vfs)\n", (int)getpid());
    fflush(stdout);

    struct milo_ipc_message req_msg;
    struct milo_ipc_message reply_msg;
    for (;;) {
        memset(&req_msg, 0, sizeof(req_msg));
        long rc = syscall(SYS_MILO_IPC_RECV, ep_fd, (long)&req_msg, (long)IPC_NO_TIMEOUT);
        if (rc < 0) {
            if (rc == -EINTR) {
                continue;
            }
            break;
        }
        handle_proxy_request(&req_msg, &reply_msg);
        if ((req_msg.header.flags & IPC_FLAG_EXPECT_REPLY) != 0U) {
            (void)syscall(SYS_MILO_IPC_REPLY, ep_fd, (long)&reply_msg);
        }
    }
    return 0;
}
