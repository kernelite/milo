// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef SOCK_NONBLOCK
#define SOCK_NONBLOCK 04000
#endif

#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 02000000
#endif

int main(int argc, char** argv) {
    const char* sock_path =
        (argc > 1 && argv[1] != NULL && argv[1][0] != '\0') ? argv[1] : "/tmp/test.sock";

    unlink(sock_path);

    int srv_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (srv_fd < 0) {
        perror("unix_echo_server: socket");
        return 1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) {
        close(srv_fd);
        return 1;
    }
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1U);

    if (bind(srv_fd, (const struct sockaddr*)&addr, sizeof(addr)) != 0) {
        perror("unix_echo_server: bind");
        close(srv_fd);
        return 1;
    }

    if (listen(srv_fd, 4) != 0) {
        perror("unix_echo_server: listen");
        close(srv_fd);
        return 1;
    }

    struct pollfd pfd = {
        .fd = srv_fd,
        .events = POLLIN,
        .revents = 0,
    };
    int prc = 0;
    do {
        prc = poll(&pfd, 1, 1000);
    } while (prc < 0 && errno == EINTR);

    if (prc <= 0 || (pfd.revents & POLLIN) == 0) {
        fprintf(stderr, "unix_echo_server: poll failed (prc=%d revents=0x%x)\n", prc,
                (unsigned)pfd.revents);
        close(srv_fd);
        return 1;
    }

    struct sockaddr_un peer_addr;
    socklen_t peer_len = sizeof(peer_addr);
    memset(&peer_addr, 0, sizeof(peer_addr));

    int conn_fd = accept4(srv_fd, (struct sockaddr*)&peer_addr, &peer_len, SOCK_CLOEXEC);
    if (conn_fd < 0) {
        perror("unix_echo_server: accept4");
        close(srv_fd);
        return 1;
    }

    char buf[256];
    for (;;) {
        ssize_t nread = recvfrom(conn_fd, buf, sizeof(buf), 0, NULL, NULL);
        if (nread < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("unix_echo_server: recvfrom");
            close(conn_fd);
            close(srv_fd);
            return 1;
        }
        if (nread == 0) {
            break;
        }

        size_t sent_total = 0U;
        while (sent_total < (size_t)nread) {
            ssize_t nsent = sendto(conn_fd, buf + sent_total, (size_t)nread - sent_total,
                                   MSG_NOSIGNAL, NULL, 0);
            if (nsent < 0) {
                if (errno == EINTR) {
                    continue;
                }
                perror("unix_echo_server: sendto");
                close(conn_fd);
                close(srv_fd);
                return 1;
            }
            sent_total += (size_t)nsent;
        }
    }

    close(conn_fd);
    close(srv_fd);
    return 0;
}