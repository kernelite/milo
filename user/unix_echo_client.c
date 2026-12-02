// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 02000000
#endif

int main(int argc, char** argv) {
    const char* sock_path =
        (argc > 1 && argv[1] != NULL && argv[1][0] != '\0') ? argv[1] : "/tmp/test.sock";
    const char* payload = (argc > 2 && argv[2] != NULL) ? argv[2] : "hello-unix-socket-echo";
    const size_t payload_len = strlen(payload);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        perror("unix_echo_client: socket");
        return 1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) {
        close(fd);
        return 1;
    }
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1U);

    int connected = 0;
    for (int attempt = 0; attempt < 200; ++attempt) {
        if (connect(fd, (const struct sockaddr*)&addr, sizeof(addr)) == 0) {
            connected = 1;
            break;
        }
        if (errno == ENOENT || errno == ECONNREFUSED) {
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 5000000L};
            nanosleep(&ts, NULL);
            continue;
        }
        perror("unix_echo_client: connect");
        close(fd);
        return 1;
    }

    if (!connected) {
        fprintf(stderr, "unix_echo_client: timed out connecting to %s\n", sock_path);
        close(fd);
        return 1;
    }

    size_t sent_total = 0U;
    while (sent_total < payload_len) {
        ssize_t nsent =
            sendto(fd, payload + sent_total, payload_len - sent_total, MSG_NOSIGNAL, NULL, 0);
        if (nsent < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("unix_echo_client: sendto");
            close(fd);
            return 1;
        }
        sent_total += (size_t)nsent;
    }

    char rx_buf[256];
    size_t recv_total = 0U;
    while (recv_total < payload_len && recv_total + 1U < sizeof(rx_buf)) {
        ssize_t nread = recvfrom(fd, rx_buf + recv_total, payload_len - recv_total, 0, NULL, NULL);
        if (nread < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("unix_echo_client: recvfrom");
            close(fd);
            return 1;
        }
        if (nread == 0) {
            break;
        }
        recv_total += (size_t)nread;
    }
    rx_buf[recv_total] = '\0';

    close(fd);

    if (recv_total != payload_len || memcmp(rx_buf, payload, payload_len) != 0) {
        fprintf(stderr, "unix_echo_client: mismatch (got '%s', expected '%s')\n", rx_buf, payload);
        return 1;
    }

    printf("  [EL0 /bin/unix_echo_client] Echo verified: '%s'\n", rx_buf);
    return 0;
}