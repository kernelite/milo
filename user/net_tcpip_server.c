// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#define SYS_MILO_IPC_CREATE 512L
#define SYS_MILO_IPC_RECV 514L
#define SYS_MILO_IPC_REPLY 516L
#define SYS_MILO_SVC_REGISTER 531L

#define IPC_MAX_MSG_BYTES 512U
#define IPC_NO_TIMEOUT UINT64_MAX
#define IPC_FLAG_EXPECT_REPLY (1U << 2U)

#define SERVICE_NAME_MAX 32U
#define SERVICE_FLAG_OPTIONAL (1U << 0U)
#define SERVICE_KIND_NETSTACK 1U

#define SYSCALL_PROXY_OP_FD_READ 0x53590002U
#define SYSCALL_PROXY_OP_FD_WRITE 0x53590003U
#define SYSCALL_PROXY_OP_FD_CLOSE 0x53590005U
#define SYSCALL_PROXY_OP_SOCK_OP 0x53590006U

#define SYSCALL_PROXY_REPLY_CREATE_FD (1U << 0U)
#define SYSCALL_PROXY_REPLY_IS_SOCKET (1U << 1U)
#define SYSCALL_PROXY_MAX_REQ_DATA (IPC_MAX_MSG_BYTES - 80U)
#define SYSCALL_PROXY_MAX_REPLY_DATA (IPC_MAX_MSG_BYTES - 32U)

#define LINUX_SYS_SOCKET 198ULL
#define LINUX_SYS_BIND 200ULL
#define LINUX_SYS_CONNECT 203ULL
#define LINUX_SYS_GETSOCKNAME 204ULL
#define LINUX_SYS_SENDTO 206ULL
#define LINUX_SYS_RECVFROM 207ULL
#define LINUX_SYS_SETSOCKOPT 208ULL
#define LINUX_SYS_GETSOCKOPT 209ULL
#define LINUX_SYS_SHUTDOWN 210ULL

#define MAX_SOCK_SLOTS 16U
#define SOCK_BUF_CAP 256U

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
_Static_assert(sizeof(struct milo_proxy_request) == IPC_MAX_MSG_BYTES, "proxy_req ABI mismatch");
_Static_assert(sizeof(struct milo_proxy_reply) == IPC_MAX_MSG_BYTES, "proxy_reply ABI mismatch");

struct sock_slot {
    int active;
    uint8_t local_addr[16];
    uint32_t local_addr_len;
    uint8_t data[SOCK_BUF_CAP];
    size_t len;
};

static struct sock_slot g_socks[MAX_SOCK_SLOTS];

static struct sock_slot* lookup_sock(uint64_t handle) {
    if (handle == 0ULL || handle > MAX_SOCK_SLOTS) {
        return NULL;
    }
    struct sock_slot* s = &g_socks[handle - 1ULL];
    return s->active ? s : NULL;
}

static void handle_net_request(const struct milo_ipc_message* req_msg,
                               struct milo_ipc_message* reply_msg) {
    struct milo_proxy_request req;
    struct milo_proxy_reply rep;
    memset(&req, 0, sizeof(req));
    memset(&rep, 0, sizeof(rep));
    memcpy(&req, req_msg->payload, sizeof(req));

    if (req_msg->header.opcode == SYSCALL_PROXY_OP_SOCK_OP) {
        switch (req.syscall_num) {
        case LINUX_SYS_SOCKET: {
            int found = -1;
            for (size_t i = 0U; i < MAX_SOCK_SLOTS; ++i) {
                if (!g_socks[i].active) {
                    found = (int)i;
                    break;
                }
            }
            if (found < 0) {
                rep.result = -EMFILE;
            } else {
                memset(&g_socks[found], 0, sizeof(g_socks[found]));
                g_socks[found].active = 1;
                rep.result = 0;
                rep.remote_handle = (uint64_t)(found + 1);
                rep.flags = SYSCALL_PROXY_REPLY_CREATE_FD | SYSCALL_PROXY_REPLY_IS_SOCKET;
            }
            break;
        }
        case LINUX_SYS_BIND:
        case LINUX_SYS_CONNECT: {
            struct sock_slot* s = lookup_sock(req.remote_handle);
            if (s == NULL) {
                rep.result = -EBADF;
                break;
            }
            uint32_t alen = req.data_len;
            if (alen > sizeof(s->local_addr)) {
                alen = sizeof(s->local_addr);
            }
            memcpy(s->local_addr, req.data, alen);
            s->local_addr_len = alen;
            rep.result = 0;
            break;
        }
        case LINUX_SYS_GETSOCKNAME: {
            struct sock_slot* s = lookup_sock(req.remote_handle);
            if (s == NULL) {
                rep.result = -EBADF;
                break;
            }
            uint32_t alen = s->local_addr_len;
            if (alen > SYSCALL_PROXY_MAX_REPLY_DATA) {
                alen = SYSCALL_PROXY_MAX_REPLY_DATA;
            }
            memcpy(rep.data, s->local_addr, alen);
            rep.data_len = alen;
            rep.aux = alen;
            rep.result = 0;
            break;
        }
        case LINUX_SYS_SENDTO: {
            struct sock_slot* s = lookup_sock(req.remote_handle);
            if (s == NULL) {
                rep.result = -EBADF;
                break;
            }
            size_t len = req.data_len;
            if (len > SOCK_BUF_CAP) {
                len = SOCK_BUF_CAP;
            }
            memcpy(s->data, req.data, len);
            s->len = len;
            rep.result = (int64_t)len;
            break;
        }
        case LINUX_SYS_RECVFROM: {
            struct sock_slot* s = lookup_sock(req.remote_handle);
            if (s == NULL) {
                rep.result = -EBADF;
                break;
            }
            size_t len = s->len;
            if (len > SYSCALL_PROXY_MAX_REPLY_DATA) {
                len = SYSCALL_PROXY_MAX_REPLY_DATA;
            }
            memcpy(rep.data, s->data, len);
            rep.data_len = (uint32_t)len;
            s->len = 0U;
            rep.result = (int64_t)len;
            break;
        }
        case LINUX_SYS_SETSOCKOPT:
        case LINUX_SYS_GETSOCKOPT:
        case LINUX_SYS_SHUTDOWN:
            rep.result = 0;
            break;
        default:
            rep.result = -ENOSYS;
            break;
        }
    } else if (req_msg->header.opcode == SYSCALL_PROXY_OP_FD_WRITE) {
        struct sock_slot* s = lookup_sock(req.remote_handle);
        if (s == NULL) {
            rep.result = -EBADF;
        } else {
            size_t len = req.data_len;
            if (len > SOCK_BUF_CAP) {
                len = SOCK_BUF_CAP;
            }
            memcpy(s->data, req.data, len);
            s->len = len;
            rep.result = (int64_t)len;
        }
    } else if (req_msg->header.opcode == SYSCALL_PROXY_OP_FD_READ) {
        struct sock_slot* s = lookup_sock(req.remote_handle);
        if (s == NULL) {
            rep.result = -EBADF;
        } else {
            size_t len = s->len;
            if (len > SYSCALL_PROXY_MAX_REPLY_DATA) {
                len = SYSCALL_PROXY_MAX_REPLY_DATA;
            }
            memcpy(rep.data, s->data, len);
            rep.data_len = (uint32_t)len;
            s->len = 0U;
            rep.result = (int64_t)len;
        }
    } else if (req_msg->header.opcode == SYSCALL_PROXY_OP_FD_CLOSE) {
        if (req.remote_handle >= 1ULL && req.remote_handle <= MAX_SOCK_SLOTS) {
            g_socks[req.remote_handle - 1ULL].active = 0;
        }
        rep.result = 0;
    } else {
        rep.result = -ENOSYS;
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
    snprintf(desc.name, sizeof(desc.name), "%s", "net.tcpip");
    desc.kind = SERVICE_KIND_NETSTACK;
    desc.flags = SERVICE_FLAG_OPTIONAL;
    desc.endpoint_fd = (int32_t)ep_fd;
    desc.fallback_errno = -ENETDOWN;
    if (syscall(SYS_MILO_SVC_REGISTER, (long)&desc) < 0) {
        return 2;
    }

    printf("[net_tcpip_server] Ready in EL0 (pid=%d, svc=net.tcpip)\n", (int)getpid());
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
        handle_net_request(&req_msg, &reply_msg);
        if ((req_msg.header.flags & IPC_FLAG_EXPECT_REPLY) != 0U) {
            (void)syscall(SYS_MILO_IPC_REPLY, ep_fd, (long)&reply_msg);
        }
    }
    return 0;
}
